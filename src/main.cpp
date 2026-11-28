/*
 * ESP32 Wake-on-LAN via Telegram Bot
 *
 * Riceve comandi da un bot Telegram e invia magic packet WoL
 * al PC di casa per accenderlo da remoto.
 *
 * Framework: Arduino (C++17) - Build: PlatformIO
 * Piattaforma: espressif32@6.7.0 (Arduino Core 2.0.17)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <LittleFS.h>
#include "config.h"
#include "restart_log.h"

// ============ Costanti ============
static const unsigned long BOT_POLL_INTERVAL_MS = 1000;
static const int           BOT_LONG_POLL_S = 30;             // Telegram tiene aperta la richiesta
static const unsigned int  BOT_RESPONSE_TIMEOUT_MS = 5000;
static const int           BOT_MAX_MESSAGE_LENGTH = 4096;
static const unsigned long TLS_HANDSHAKE_TIMEOUT_S = 15;
static const unsigned long OFFSET_RESET_IDLE_MS = 3600000;   // 1 ora

// Riconnessione e reset automatici
static const unsigned long WIFI_RECONNECT_INTERVAL_MS = 30000;
static const unsigned long WIFI_CONNECT_TIMEOUT_MS = 300000;     // 5 min all'avvio
static const unsigned long WIFI_DOWN_RESTART_MS = 600000;        // 10 min disconnesso
static const unsigned long HEALTH_CHECK_INTERVAL_MS = 600000;    // getMe ogni 10 min
static const int           HEALTH_CHECK_MAX_FAILURES = 6;        // 6 x 10 min = 1 ora
static const uint32_t      WDT_TIMEOUT_S = 300;                  // 5 min loop bloccato
static const uint32_t      LOW_MEM_BLOCK_B = 45000;              // il TLS richiede ~40 KB contigui
static const unsigned long LOW_MEM_RESTART_MS = 300000;          // 5 min sotto soglia

// Diagnostica
static const unsigned long SNAPSHOT_INTERVAL_MS = 5000;
static const char*         TIMEZONE = "CET-1CEST,M3.5.0,M10.5.0/3";  // Italia
static const uint32_t      LOG_MESSAGE_ENTRIES = 15;             // /log: ultimi N record
static const char*         CSV_PATH = "/storico_riavvii.csv";    // temporaneo per /logcsv
static const size_t        CSV_CHUNK_CHARS = 3500;               // per messaggio (max Telegram 4096)
static const unsigned long CSV_CHUNK_DELAY_MS = 1000;
static const uint16_t WOL_PORT = 9;
static const IPAddress BROADCAST_IP(255, 255, 255, 255);

// ============ Globali ============
static WiFiClientSecure secured_client;
static UniversalTelegramBot bot(BOT_TOKEN, secured_client);
static WiFiUDP udp;

static unsigned long lastBotPoll = 0;
static unsigned long lastMessageTime = 0;
static unsigned long wifiDownSince = 0;
static unsigned long lastWifiReconnect = 0;
static unsigned long lastHealthCheck = 0;
static int healthFailures = 0;
static unsigned long lastSnapshot = 0;
static unsigned long lowMemSince = 0;
static int8_t lastRssi = 0;
static uint8_t targetMac[6];

// ============ Forward declarations ============
void connectWiFi();
void handleWiFiDown();
void pollTelegram();
void checkTelegramHealth();
void restartDevice(RestartReason reason);
void sendLogCsv(const String& chat_id);
void updateSnapshot();
void checkMemory();
bool testDnsResolution();
void initTelegram();
String commandList();
void parseMac(const char* macStr, uint8_t* mac);
void sendMagicPacket();
bool isAuthorized(const String& chat_id);
void handleMessages(int numNewMessages);
void handleCommand(const String& chat_id, const String& from_name, const String& text);

// ============================================================
//                          SETUP
// ============================================================
void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("\n\n=== ESP32 WoL Telegram Bot ===");

    // Fuso orario subito, per mostrare lo storico in ora locale
    setenv("TZ", TIMEZONE, 1);
    tzset();

    // Registra il motivo del riavvio (se non previsto)
    restartLogBegin();
    Serial.println("Storico riavvii:\n" + restartLogFormat(10));

    // Watchdog hardware: riavvia se il loop resta bloccato troppo a lungo
    esp_task_wdt_init(WDT_TIMEOUT_S, true);
    esp_task_wdt_add(NULL);

    // Parse del MAC del PC target
    parseMac(TARGET_MAC, targetMac);
    Serial.print("Target MAC: ");
    Serial.println(TARGET_MAC);

    // Connessione WiFi
    connectWiFi();

    // Ora reale per lo storico riavvii (sincronizzazione NTP in background)
    configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");

    // Verifica risoluzione DNS prima di andare avanti
    if (!testDnsResolution()) {
        Serial.println("ATTENZIONE: DNS non funziona, il bot potrebbe fallire");
    }

    // Inizializza UDP per il Wake-on-LAN
    udp.begin(WOL_PORT);

    // Stabilizza lo stack TLS prima di usarlo
    delay(2000);

    // Inizializza Telegram (TLS, pulizia coda, benvenuto)
    initTelegram();

    Serial.println("Setup completato. In ascolto comandi...");
}

// ============================================================
//                          LOOP
// ============================================================
void loop() {
    esp_task_wdt_reset();

    if (millis() - lastSnapshot > SNAPSHOT_INTERVAL_MS) {
        updateSnapshot();
        checkMemory();
    }

    if (WiFi.status() != WL_CONNECTED) {
        handleWiFiDown();
        delay(100);
        return;
    }
    if (wifiDownSince != 0) {
        Serial.println("[WiFi] Riconnesso, IP: " + WiFi.localIP().toString());
        wifiDownSince = 0;
    }

    pollTelegram();
    checkTelegramHealth();
}

// ============================================================
//                  POLLING E CONTROLLI DI SALUTE
// ============================================================
void pollTelegram() {
    if (millis() - lastBotPoll > BOT_POLL_INTERVAL_MS) {
        int n = bot.getUpdates(bot.last_message_received + 1);
        if (n > 0) {
            Serial.println("[POLL] Ricevuti " + String(n) + " messaggi");
            while (n) {
                handleMessages(n);
                n = bot.getUpdates(bot.last_message_received + 1);
            }
            lastMessageTime = millis();
        }

        // Telegram, dopo una settimana senza update, assegna id casuali
        // (anche inferiori all'ultimo visto): con l'offset vecchio verrebbero
        // scartati come gia' confermati. Dopo 1h di inattivita' l'ultimo update
        // e' sicuramente confermato, quindi azzerare l'offset e' sicuro.
        if (bot.last_message_received != 0 &&
            millis() - lastMessageTime > OFFSET_RESET_IDLE_MS) {
            bot.last_message_received = 0;
        }
        lastBotPoll = millis();
    }
}

// getUpdates restituisce 0 sia senza messaggi sia in caso di errore:
// getMe periodico verifica che Telegram risponda davvero.
void checkTelegramHealth() {
    if (millis() - lastHealthCheck < HEALTH_CHECK_INTERVAL_MS) {
        return;
    }
    lastHealthCheck = millis();

    if (bot.getMe()) {
        healthFailures = 0;
        return;
    }
    healthFailures++;
    Serial.println("[HEALTH] Telegram non risponde (" + String(healthFailures) +
                   "/" + String(HEALTH_CHECK_MAX_FAILURES) + ")");
    if (healthFailures >= HEALTH_CHECK_MAX_FAILURES) {
        restartDevice(RestartReason::TelegramDown);
    }
}

void handleWiFiDown() {
    if (wifiDownSince == 0) {
        Serial.println("[WiFi] Disconnesso");
        wifiDownSince = millis();
        lastWifiReconnect = millis();
    }
    if (millis() - wifiDownSince > WIFI_DOWN_RESTART_MS) {
        restartDevice(RestartReason::WifiLost);
    }
    if (millis() - lastWifiReconnect > WIFI_RECONNECT_INTERVAL_MS) {
        Serial.println("[WiFi] Tentativo di riconnessione...");
        WiFi.reconnect();
        lastWifiReconnect = millis();
    }
}

// Memoria esaurita o frammentata: senza un blocco contiguo sufficiente
// la connessione TLS fallisce e il bot smette di ricevere comandi.
void checkMemory() {
    const uint32_t maxBlock = ESP.getMaxAllocHeap();
    if (maxBlock >= LOW_MEM_BLOCK_B) {
        if (lowMemSince != 0) {
            Serial.println("[MEM] Memoria tornata sopra soglia");
            lowMemSince = 0;
        }
        return;
    }
    if (lowMemSince == 0) {
        Serial.println("[MEM] Memoria bassa: blocco max " + String(maxBlock) +
                       " B, libera " + String(ESP.getFreeHeap()) + " B");
        lowMemSince = millis();
    }
    if (millis() - lowMemSince > LOW_MEM_RESTART_MS) {
        restartDevice(RestartReason::LowMemory);
    }
}

void restartDevice(RestartReason reason) {
    Serial.println("[RESTART] " + String(restartReasonText(reason)));
    updateSnapshot();
    restartLogSave(reason);
    Serial.flush();
    delay(1000);
    ESP.restart();
}

// ============================================================
//                        DIAGNOSTICA
// ============================================================
void updateSnapshot() {
    const bool connected = (WiFi.status() == WL_CONNECTED);
    if (connected) {
        lastRssi = WiFi.RSSI();
    }
    const time_t now = time(nullptr);

    DeviceSnapshot snap;
    snap.time = (now > 1700000000) ? (uint32_t)now : 0;  // 0 = NTP non sincronizzato
    snap.uptimeS = millis() / 1000;
    snap.freeHeap = ESP.getFreeHeap();
    snap.maxAllocHeap = ESP.getMaxAllocHeap();
    snap.minFreeHeap = ESP.getMinFreeHeap();
    snap.rssi = lastRssi;
    snap.wifiConnected = connected;
    snap.healthFailures = healthFailures;
    restartLogUpdate(snap);

    lastSnapshot = millis();
}

// ============================================================
//                       FUNZIONI DI RETE
// ============================================================
void connectWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    Serial.print("Connessione WiFi");
    const unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED) {
        if (millis() - start > WIFI_CONNECT_TIMEOUT_MS) {
            restartDevice(RestartReason::WifiBootTimeout);
        }
        esp_task_wdt_reset();
        delay(500);
        Serial.print(".");
    }
    Serial.println();
    Serial.println("WiFi connesso");
    Serial.println("  IP:      " + WiFi.localIP().toString());
    Serial.println("  Gateway: " + WiFi.gatewayIP().toString());
    Serial.println("  Subnet:  " + WiFi.subnetMask().toString());
    Serial.println("  RSSI:    " + String(WiFi.RSSI()) + " dBm");
}

bool testDnsResolution() {
    Serial.print("Test risoluzione api.telegram.org... ");
    IPAddress telegramIp;
    if (WiFi.hostByName("api.telegram.org", telegramIp)) {
        Serial.println("OK -> " + telegramIp.toString());
        return true;
    } else {
        Serial.println("FALLITO");
        return false;
    }
}

// ============================================================
//                    INIZIALIZZAZIONE BOT
// ============================================================
void initTelegram() {
    // TLS senza validazione certificato (sufficiente per uso domestico)
    secured_client.setInsecure();
    secured_client.setHandshakeTimeout(TLS_HANDSHAKE_TIMEOUT_S);  // default 120 s

    // Default 1500: troppo poco per inviare lo storico con /log
    bot.maxMessageLength = BOT_MAX_MESSAGE_LENGTH;

    // Default della libreria 1500 ms: troppo poco con rete lenta
    bot.waitForResponse = BOT_RESPONSE_TIMEOUT_MS;

    // Salta tutti i messaggi arretrati nella coda Telegram.
    // getUpdates(-1) chiede solo l'ultimo update e segna come "letti"
    // tutti i precedenti, evitando bug di parsing su code troppo grandi.
    Serial.println("Pulizia coda messaggi arretrati...");
    int skipped = bot.getUpdates(-1);
    Serial.println("  Saltati: " + String(skipped) + " messaggi");

    // Long polling attivato solo ora, altrimenti la pulizia coda
    // attenderebbe BOT_LONG_POLL_S secondi a coda vuota
    bot.longPoll = BOT_LONG_POLL_S;

    // Messaggio di benvenuto all'utente autorizzato
    Serial.print("Invio messaggio di benvenuto... ");
    String welcomeMsg = "ESP32 WoL avviato\n";
    welcomeMsg += "IP: " + WiFi.localIP().toString() + "\n";
    welcomeMsg += "RSSI: " + String(WiFi.RSSI()) + " dBm\n\n";
    welcomeMsg += "Motivo avvio:\n" + restartLogFormat(1) + "\n";
    welcomeMsg += commandList();

    bool sent = bot.sendMessage(AUTHORIZED_CHAT_ID, welcomeMsg, "");
    Serial.println(sent ? "OK" : "FALLITO");
}

// ============================================================
//                       WAKE-ON-LAN
// ============================================================
void parseMac(const char* macStr, uint8_t* mac) {
    sscanf(macStr, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
           &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]);
}

void sendMagicPacket() {
    // Magic packet: 6 byte 0xFF seguiti da 16 ripetizioni del MAC target
    uint8_t packet[102];
    for (int i = 0; i < 6; i++) {
        packet[i] = 0xFF;
    }
    for (int i = 1; i <= 16; i++) {
        memcpy(&packet[i * 6], targetMac, 6);
    }

    udp.beginPacket(BROADCAST_IP, WOL_PORT);
    udp.write(packet, sizeof(packet));
    udp.endPacket();

    Serial.println("[WoL] Magic packet inviato a " + String(TARGET_MAC));
}

// ============================================================
//                    GESTIONE COMANDI BOT
// ============================================================
bool isAuthorized(const String& chat_id) {
    return chat_id == String(AUTHORIZED_CHAT_ID);
}

void handleMessages(int numNewMessages) {
    for (int i = 0; i < numNewMessages; i++) {
        const String chat_id = String(bot.messages[i].chat_id);
        const String text = bot.messages[i].text;
        const String from_name = bot.messages[i].from_name;

        Serial.println("[BOT] Da " + from_name + " (" + chat_id + "): " + text);

        if (!isAuthorized(chat_id)) {
            bot.sendMessage(chat_id, "Accesso negato.", "");
            Serial.println("[BOT] Accesso negato per chat_id: " + chat_id);
            continue;
        }

        handleCommand(chat_id, from_name, text);
    }
}

// Usato da /help e dal messaggio di benvenuto
String commandList() {
    String msg = "Comandi disponibili:\n";
    msg += "/accendi - Accende il PC via WoL\n";
    msg += "/stato   - Stato della connessione\n";
    msg += "/info    - Diagnostica ESP32\n";
    msg += "/log     - Ultimi riavvii\n";
    msg += "/logcsv  - Storico completo (testo CSV)\n";
    msg += "/cancellalog - Cancella lo storico\n";
    msg += "/help    - Mostra questo messaggio";
    return msg;
}

void handleCommand(const String& chat_id, const String& from_name, const String& text) {
    if (text == "/start" || text == "/help") {
        String msg = "Ciao " + from_name + "!\n\n";
        msg += commandList();
        bot.sendMessage(chat_id, msg, "");
        return;
    }

    if (text == "/accendi") {
        bot.sendMessage(chat_id, "Invio magic packet...", "");
        sendMagicPacket();
        delay(100);
        sendMagicPacket();  // doppio invio per affidabilita'
        bot.sendMessage(chat_id,
            "Magic packet inviato.\nIl PC dovrebbe accendersi entro 30-60 secondi.",
            "");
        return;
    }

    if (text == "/stato") {
        String msg = "Bot attivo\n";
        msg += "WiFi: " + String(WIFI_SSID) + "\n";
        msg += "IP ESP32: " + WiFi.localIP().toString() + "\n";
        msg += "RSSI: " + String(WiFi.RSSI()) + " dBm";
        bot.sendMessage(chat_id, msg, "");
        return;
    }

    if (text == "/info") {
        String info = "ESP32 Diagnostica\n";
        info += "IP: " + WiFi.localIP().toString() + "\n";
        info += "Gateway: " + WiFi.gatewayIP().toString() + "\n";
        info += "DNS: " + WiFi.dnsIP().toString() + "\n";
        info += "MAC ESP32: " + WiFi.macAddress() + "\n";
        info += "RSSI: " + String(WiFi.RSSI()) + " dBm\n";
        info += "Uptime: " + String(millis() / 1000) + " s\n";
        info += "Free heap: " + String(ESP.getFreeHeap()) + " bytes\n";
        info += "Min heap: " + String(ESP.getMinFreeHeap()) + " bytes\n";
        info += "Blocco max: " + String(ESP.getMaxAllocHeap()) + " bytes\n";
        info += "Target MAC: " + String(TARGET_MAC);
        bot.sendMessage(chat_id, info, "");
        return;
    }

    if (text == "/log") {
        bot.sendMessage(chat_id, "Storico riavvii\n\n" + restartLogFormat(LOG_MESSAGE_ENTRIES), "");
        return;
    }

    if (text == "/logcsv") {
        sendLogCsv(chat_id);
        return;
    }

    if (text == "/cancellalog") {
        restartLogClear();
        bot.sendMessage(chat_id, "Storico riavvii cancellato.", "");
        return;
    }

    bot.sendMessage(chat_id, "Comando non riconosciuto. Usa /help", "");
}

// ============================================================
//                    INVIO STORICO CSV
// ============================================================
// Il CSV viene inviato come testo, diviso in piu' messaggi sotto il limite
// di 4096 caratteri di Telegram, spezzando solo tra una riga e l'altra.
void sendLogCsv(const String& chat_id) {
    if (!restartLogWriteCsv(CSV_PATH)) {
        bot.sendMessage(chat_id, "Storico vuoto o non leggibile.", "");
        return;
    }

    File csv = LittleFS.open(CSV_PATH, "r");
    String chunk;
    int records = -1;  // la prima riga e' l'intestazione
    bool ok = true;

    while (ok && csv.available()) {
        const String line = csv.readStringUntil('\n') + "\n";
        records++;
        if (chunk.length() + line.length() > CSV_CHUNK_CHARS) {
            ok = bot.sendMessage(chat_id, chunk, "");
            chunk = "";
            esp_task_wdt_reset();
            delay(CSV_CHUNK_DELAY_MS);  // limite Telegram: ~1 messaggio/s per chat
        }
        chunk += line;
    }
    if (ok && chunk.length() > 0) {
        ok = bot.sendMessage(chat_id, chunk, "");
    }
    csv.close();
    LittleFS.remove(CSV_PATH);

    bot.sendMessage(chat_id, ok ? "Fine storico: " + String(records) + " record."
                                : String("Invio dello storico interrotto."), "");
}
