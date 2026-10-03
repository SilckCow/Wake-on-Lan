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
#include "config.h"

// ============ Costanti ============
static const unsigned long BOT_POLL_INTERVAL_MS = 1000;
static const unsigned long WIFI_RECONNECT_INTERVAL_MS = 5000;
static const uint16_t WOL_PORT = 9;
static const IPAddress DNS_PRIMARY(1, 1, 1, 1);   // Cloudflare
static const IPAddress DNS_SECONDARY(8, 8, 8, 8); // Google
static const IPAddress BROADCAST_IP(255, 255, 255, 255);

// ============ Globali ============
static WiFiClientSecure secured_client;
static UniversalTelegramBot bot(BOT_TOKEN, secured_client);
static WiFiUDP udp;

static unsigned long lastBotPoll = 0;
static uint8_t targetMac[6];

// ============ Forward declarations ============
void connectWiFi();
void configureDNS();
bool testDnsResolution();
void initTelegram();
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

    // Parse del MAC del PC target
    parseMac(TARGET_MAC, targetMac);
    Serial.print("Target MAC: ");
    Serial.println(TARGET_MAC);

    // Connessione WiFi
    connectWiFi();

    // DNS pubblici per evitare problemi col DHCP del router
    configureDNS();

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
    // Polling Telegram
    if (millis() - lastBotPoll > BOT_POLL_INTERVAL_MS) {
        int n = bot.getUpdates(bot.last_message_received + 1);
        if (n > 0) {
            Serial.println("[POLL] Ricevuti " + String(n) + " messaggi");
            while (n) {
                handleMessages(n);
                n = bot.getUpdates(bot.last_message_received + 1);
            }
        }
        lastBotPoll = millis();
    }

    // Riconnessione WiFi se cade
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WiFi] Disconnesso, riconnessione...");
        WiFi.reconnect();
        delay(WIFI_RECONNECT_INTERVAL_MS);
    }
}

// ============================================================
//                       FUNZIONI DI RETE
// ============================================================
void connectWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    Serial.print("Connessione WiFi");
    while (WiFi.status() != WL_CONNECTED) {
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

void configureDNS() {
    WiFi.config(WiFi.localIP(), WiFi.gatewayIP(), WiFi.subnetMask(),
                DNS_PRIMARY, DNS_SECONDARY);
    Serial.println("  DNS:     " + DNS_PRIMARY.toString() +
                   " / " + DNS_SECONDARY.toString());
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

    // Salta tutti i messaggi arretrati nella coda Telegram.
    // getUpdates(-1) chiede solo l'ultimo update e segna come "letti"
    // tutti i precedenti, evitando bug di parsing su code troppo grandi.
    Serial.println("Pulizia coda messaggi arretrati...");
    int skipped = bot.getUpdates(-1);
    Serial.println("  Saltati: " + String(skipped) + " messaggi");

    // Messaggio di benvenuto all'utente autorizzato
    Serial.print("Invio messaggio di benvenuto... ");
    String welcomeMsg = "ESP32 WoL avviato\n";
    welcomeMsg += "IP: " + WiFi.localIP().toString() + "\n";
    welcomeMsg += "RSSI: " + String(WiFi.RSSI()) + " dBm";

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

void handleCommand(const String& chat_id, const String& from_name, const String& text) {
    if (text == "/start" || text == "/help") {
        String msg = "Ciao " + from_name + "!\n\n";
        msg += "Comandi disponibili:\n";
        msg += "/accendi - Accende il PC via WoL\n";
        msg += "/stato   - Stato della connessione\n";
        msg += "/info    - Diagnostica ESP32\n";
        msg += "/help    - Mostra questo messaggio";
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
        info += "Target MAC: " + String(TARGET_MAC);
        bot.sendMessage(chat_id, info, "");
        return;
    }

    bot.sendMessage(chat_id, "Comando non riconosciuto. Usa /help", "");
}