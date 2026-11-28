/*
 * Storico dei riavvii, salvato in flash (LittleFS sulla partizione "spiffs",
 * ~1,4 MB altrimenti inutilizzata): sopravvive anche allo stacco di corrente.
 *
 * Buffer circolare di RESTART_LOG_SIZE record compatti da 20 byte: a buffer
 * pieno il record piu' vecchio viene sovrascritto. Riavvii consecutivi con lo
 * stesso motivo sono raggruppati in un solo record con contatore.
 */
#ifndef RESTART_LOG_H
#define RESTART_LOG_H

#include <Arduino.h>

static const uint32_t RESTART_LOG_SIZE = 1000;   // 1000 x 20 B = ~20 KB

// Motivi del riavvio: nel record si salva solo l'indice (lookup table).
// Aggiungere nuovi valori solo in fondo, per non alterare i log esistenti.
enum class RestartReason : uint8_t {
    PowerOn,          // accensione, tasto EN o flash
    Watchdog,
    Panic,
    Brownout,
    Other,
    WifiBootTimeout,
    WifiLost,
    TelegramDown,
    LowMemory,
};

const char* restartReasonText(RestartReason reason);

// Stato del dispositivo, da aggiornare periodicamente con restartLogUpdate().
// Tenuto in memoria RTC: sopravvive a watchdog e crash (non allo stacco di
// corrente), cosi' anche i riavvii non previsti hanno i dati dell'ultimo istante.
struct DeviceSnapshot {
    uint32_t time;            // epoch UTC, 0 se l'ora NTP non era disponibile
    uint32_t uptimeS;
    uint32_t freeHeap;
    uint32_t maxAllocHeap;    // blocco di memoria contiguo piu' grande
    uint32_t minFreeHeap;     // heap libero minimo dall'avvio
    int8_t   rssi;            // ultimo RSSI letto con WiFi connesso
    bool     wifiConnected;
    uint8_t  healthFailures;  // controlli Telegram falliti di fila
};

// Da chiamare all'avvio: monta il filesystem e registra i riavvii non
// previsti (watchdog, crash, calo di tensione, accensione).
void restartLogBegin();

void restartLogUpdate(const DeviceSnapshot& snap);

// Da chiamare subito prima di ESP.restart(), dopo restartLogUpdate().
void restartLogSave(RestartReason reason);

// Testo degli ultimi maxEntries record, dal piu' recente (il primo e' il
// motivo dell'avvio attuale). Limitato a ~3500 caratteri per Telegram.
String restartLogFormat(uint32_t maxEntries);

// Scrive l'intero storico in CSV, dal record piu' vecchio.
// Ritorna false se lo storico e' vuoto o in caso di errore.
bool restartLogWriteCsv(const char* path);

void restartLogClear();

#endif
