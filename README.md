# ESP32 Wake-on-LAN via Telegram

Firmware C++ per ESP32 che riceve comandi da bot Telegram
e invia magic packet WoL al PC di casa.

## Build
```bash
pio run                  # compila
pio run -t upload        # flasha
pio device monitor       # monitor seriale
```

## Setup
Vedi docs/INSTALL.md
