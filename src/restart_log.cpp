#include "restart_log.h"

#include <LittleFS.h>
#include <esp_system.h>
#include <time.h>

static const char*    LOG_PATH = "/restart.log";
static const uint32_t LOG_MAGIC = 0x574F4C32;       // "WOL2": cambia se cambia LogRecord
static const uint32_t SNAPSHOT_MAGIC = 0x574F4C31;  // "WOL1"
static const size_t   TELEGRAM_TEXT_BUDGET = 3500;  // limite messaggio: 4096 caratteri

// Lookup table dei motivi, nello stesso ordine di RestartReason
static const char* const REASON_TEXT[] = {
    "Accensione, tasto EN o flash",
    "Watchdog: loop bloccato",
    "Crash del firmware",
    "Calo di tensione (brownout)",
    "Reset di altro tipo",
    "WiFi non connesso entro 5 min",
    "WiFi assente da 10 min",
    "Telegram irraggiungibile da 1 ora",
    "Memoria insufficiente da 5 min",
};

// File: LogHeader seguito da al massimo RESTART_LOG_SIZE LogRecord.
struct LogHeader {
    uint32_t magic;
    uint32_t count;  // record totali scritti; il piu' recente e' nello slot (count-1) % SIZE
};

// Record compatto: heap in KB su 9 bit (max 511 KB, l'ESP32 ne ha 320),
// motivo come indice nella lookup table. Riavvii consecutivi con lo stesso
// motivo aggiornano lo stesso record: repeat++ e dati dell'ultimo evento.
struct __attribute__((packed)) LogRecord {
    uint32_t lastTime;            // epoch ultimo evento, 0 = n/d
    uint32_t firstTime;           // epoch primo evento del gruppo, 0 = n/d
    uint32_t uptimeS;
    uint16_t repeat;              // satura a 65535
    uint32_t freeHeapK    : 9;
    uint32_t minFreeHeapK : 9;
    uint32_t maxAllocK    : 9;
    uint32_t reason       : 5;
    int8_t   rssi;
    uint8_t  healthFailures : 6;
    uint8_t  hasSnapshot    : 1;  // 0 = dati persi (corrente staccata)
    uint8_t  wifiConnected  : 1;
};
static_assert(sizeof(LogRecord) == 20, "LogRecord deve restare di 20 byte");

struct RtcState {
    uint32_t       magic;
    DeviceSnapshot snap;
};

RTC_NOINIT_ATTR static RtcState rtc;
static bool fsReady = false;

// ============================================================
//                      FILE DI LOG
// ============================================================
static size_t slotOffset(uint32_t slot) {
    return sizeof(LogHeader) + slot * sizeof(LogRecord);
}

static bool readHeader(File& f, LogHeader& h) {
    f.seek(0);
    if (f.read((uint8_t*)&h, sizeof(h)) == sizeof(h) && h.magic == LOG_MAGIC) {
        return true;
    }
    h.magic = LOG_MAGIC;
    h.count = 0;
    return false;
}

static bool readRecord(File& f, uint32_t slot, LogRecord& r) {
    return f.seek(slotOffset(slot)) &&
           f.read((uint8_t*)&r, sizeof(r)) == sizeof(r);
}

// Record dal piu' recente (i = 0) al piu' vecchio
static uint32_t storedCount(const LogHeader& h) {
    return min(h.count, RESTART_LOG_SIZE);
}

static uint32_t slotFromNewest(const LogHeader& h, uint32_t i) {
    return (h.count - 1 - i) % RESTART_LOG_SIZE;
}

static uint16_t toKB(uint32_t bytes) {
    return min<uint32_t>(bytes / 1024, 511);
}

static void appendRecord(RestartReason reason, bool hasSnapshot) {
    if (!fsReady) {
        return;
    }

    LogHeader h;
    File f = LittleFS.open(LOG_PATH, "r+");
    if (!f || !readHeader(f, h)) {
        // File assente o di un formato precedente: si riparte da zero
        f.close();
        f = LittleFS.open(LOG_PATH, "w+");
        if (!f) {
            return;
        }
        h.magic = LOG_MAGIC;
        h.count = 0;
    }

    LogRecord r;
    uint32_t slot = 0;
    bool merged = false;
    if (h.count > 0) {
        slot = (h.count - 1) % RESTART_LOG_SIZE;
        merged = readRecord(f, slot, r) && r.reason == (uint8_t)reason;
    }

    if (merged) {
        if (r.repeat < UINT16_MAX) r.repeat++;
    } else {
        // Record nuovo: a buffer pieno sovrascrive il piu' vecchio
        slot = h.count % RESTART_LOG_SIZE;
        memset(&r, 0, sizeof(r));
        r.reason = (uint8_t)reason;
        r.repeat = 1;
        r.firstTime = hasSnapshot ? rtc.snap.time : 0;
        h.count++;
    }

    r.hasSnapshot = hasSnapshot;
    if (hasSnapshot) {
        const DeviceSnapshot& s = rtc.snap;
        r.lastTime = s.time;
        r.uptimeS = s.uptimeS;
        r.freeHeapK = toKB(s.freeHeap);
        r.minFreeHeapK = toKB(s.minFreeHeap);
        r.maxAllocK = toKB(s.maxAllocHeap);
        r.rssi = s.rssi;
        r.healthFailures = min<uint8_t>(s.healthFailures, 63);
        r.wifiConnected = s.wifiConnected;
    } else {
        r.lastTime = 0;
    }

    // Prima l'header: per un file nuovo il record segue subito dopo
    f.seek(0);
    f.write((const uint8_t*)&h, sizeof(h));
    f.seek(slotOffset(slot));
    f.write((const uint8_t*)&r, sizeof(r));
    f.close();
}

static void formatTime(uint32_t epoch, const char* fmt, char* buf, size_t len) {
    if (epoch == 0) {
        strlcpy(buf, "", len);
        return;
    }
    const time_t t = epoch;
    struct tm tmLocal;
    localtime_r(&t, &tmLocal);
    strftime(buf, len, fmt, &tmLocal);
}

// ============================================================
//                         API
// ============================================================
const char* restartReasonText(RestartReason reason) {
    const size_t i = (size_t)reason;
    return i < sizeof(REASON_TEXT) / sizeof(REASON_TEXT[0]) ? REASON_TEXT[i] : "Sconosciuto";
}

void restartLogBegin() {
    // true = formatta la partizione se non contiene un filesystem valido
    fsReady = LittleFS.begin(true);
    if (!fsReady) {
        Serial.println("ATTENZIONE: LittleFS non disponibile, storico disattivato");
    }

    const bool snapValid = (rtc.magic == SNAPSHOT_MAGIC);
    bool unexpected = true;
    RestartReason reason = RestartReason::Other;

    switch (esp_reset_reason()) {
        case ESP_RST_SW:
            unexpected = false;  // gia' registrato da restartLogSave()
            break;
        case ESP_RST_TASK_WDT:
        case ESP_RST_INT_WDT:
        case ESP_RST_WDT:
            reason = RestartReason::Watchdog;
            break;
        case ESP_RST_PANIC:
            reason = RestartReason::Panic;
            break;
        case ESP_RST_BROWNOUT:
            reason = RestartReason::Brownout;
            break;
        case ESP_RST_POWERON:
            reason = RestartReason::PowerOn;
            break;
        default:
            break;
    }

    if (unexpected) {
        appendRecord(reason, snapValid);
    }

    memset(&rtc, 0, sizeof(rtc));
    rtc.magic = SNAPSHOT_MAGIC;
}

void restartLogUpdate(const DeviceSnapshot& snap) {
    rtc.snap = snap;
}

void restartLogSave(RestartReason reason) {
    appendRecord(reason, true);
}

String restartLogFormat(uint32_t maxEntries) {
    File f = fsReady ? LittleFS.open(LOG_PATH, "r") : File();
    LogHeader h;
    if (!f || !readHeader(f, h) || h.count == 0) {
        return "Nessun riavvio registrato.";
    }

    const uint32_t stored = storedCount(h);
    const uint32_t wanted = min(stored, maxEntries);
    String out;
    char line[128];
    uint32_t shown = 0;

    for (; shown < wanted && out.length() < TELEGRAM_TEXT_BUDGET; shown++) {
        LogRecord r;
        if (!readRecord(f, slotFromNewest(h, shown), r)) {
            break;
        }

        char last[16];
        formatTime(r.lastTime, "%d/%m %H:%M", last, sizeof(last));
        const char* lastStr = last[0] ? last : "ora n/d";
        const char* reasonStr = restartReasonText((RestartReason)r.reason);
        if (r.repeat > 1) {
            char first[16];
            formatTime(r.firstTime, "%d/%m %H:%M", first, sizeof(first));
            snprintf(line, sizeof(line), "%u) %s - %s (x%u, dal %s)\n",
                     shown + 1, lastStr, reasonStr, r.repeat, first[0] ? first : "n/d");
        } else {
            snprintf(line, sizeof(line), "%u) %s - %s\n", shown + 1, lastStr, reasonStr);
        }
        out += line;

        if (!r.hasSnapshot) {
            out += "   nessun dato (corrente staccata)\n";
            continue;
        }
        const uint32_t up = r.uptimeS;
        snprintf(line, sizeof(line),
                 "   up %ud %02uh%02um | WiFi %s %d dBm | err Telegram %u\n"
                 "   heap %uK min %uK blocco %uK\n",
                 up / 86400, (up / 3600) % 24, (up / 60) % 60,
                 r.wifiConnected ? "ok" : "OFF", r.rssi, r.healthFailures,
                 r.freeHeapK, r.minFreeHeapK, r.maxAllocK);
        out += line;
    }

    if (stored > shown && maxEntries > 1) {
        out += "(altri " + String(stored - shown) + " record: /logcsv)\n";
    }
    return out;
}

bool restartLogWriteCsv(const char* path) {
    File f = fsReady ? LittleFS.open(LOG_PATH, "r") : File();
    LogHeader h;
    if (!f || !readHeader(f, h) || h.count == 0) {
        return false;
    }
    File csv = LittleFS.open(path, "w");
    if (!csv) {
        return false;
    }

    // Separatore ';' (Excel in italiano), ore locali
    csv.print("n;primo_evento;ultimo_evento;ripetizioni;motivo;uptime_s;wifi;"
              "rssi_dbm;heap_kb;heap_min_kb;blocco_max_kb;errori_telegram\n");

    const uint32_t stored = storedCount(h);
    char line[192];
    for (uint32_t n = 0; n < stored; n++) {
        LogRecord r;
        if (!readRecord(f, slotFromNewest(h, stored - 1 - n), r)) {
            break;
        }
        char first[20], last[20];
        formatTime(r.firstTime, "%Y-%m-%d %H:%M", first, sizeof(first));
        formatTime(r.lastTime, "%Y-%m-%d %H:%M", last, sizeof(last));
        const char* reasonStr = restartReasonText((RestartReason)r.reason);

        if (r.hasSnapshot) {
            snprintf(line, sizeof(line), "%u;%s;%s;%u;%s;%u;%s;%d;%u;%u;%u;%u\n",
                     n + 1, first, last, r.repeat, reasonStr, r.uptimeS,
                     r.wifiConnected ? "ok" : "off", r.rssi,
                     r.freeHeapK, r.minFreeHeapK, r.maxAllocK, r.healthFailures);
        } else {
            snprintf(line, sizeof(line), "%u;%s;%s;%u;%s;;;;;;;\n",
                     n + 1, first, last, r.repeat, reasonStr);
        }
        csv.print(line);
    }
    csv.close();
    return true;
}

void restartLogClear() {
    if (fsReady) {
        LittleFS.remove(LOG_PATH);
    }
}
