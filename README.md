# ESP32 Wake-on-LAN via Telegram

C++ firmware for the ESP32 that turns on your home PC remotely: it receives a
command from a Telegram bot and sends a Wake-on-LAN *magic packet* on the local
network. Designed to run 24/7, with automatic reconnection and restart diagnostics.

```
Telegram ──(HTTPS, long polling)──> ESP32 ──(UDP broadcast, magic packet)──> PC
```

## Features

- **Remote control via Telegram**, with no port forwarding or public IP: the ESP32 polls Telegram using long polling.
- **Restricted access** to a single authorized chat ID; anyone else gets "Access denied".
- **Magic packet sent twice** for extra reliability.
- **24/7 reliability**: watchdog, WiFi reconnection, periodic Telegram health check, and automatic restart when contiguous memory drops below what TLS needs.
- **Restart history stored in flash** (LittleFS): a circular buffer of 1000 20-byte records that survives power loss. It records the reason (watchdog, panic, brownout, WiFi lost, Telegram unreachable, low memory), NTP time, uptime, heap and RSSI.

## Bot commands

| Command | Description |
|---|---|
| `/accendi` | Send the magic packet to the PC |
| `/stato` | Bot status, WiFi network, IP and RSSI |
| `/info` | Diagnostics: gateway, DNS, uptime, heap, MAC |
| `/log` | Last 15 restarts |
| `/logcsv` | Full restart history as CSV |
| `/cancellalog` | Clear the restart history |
| `/help` | List commands |

> Command names and bot replies are in Italian.

## Requirements

- An ESP32 board (tested on `esp32dev`)
- [PlatformIO](https://platformio.org/)
- A Telegram bot (created with @BotFather)
- A PC with Wake-on-LAN enabled in BIOS/UEFI and in the operating system

## Quick start

```bash
cp include/config.h.example include/config.h   # then fill in your values
pio run                                        # build
pio run -t upload                              # flash
pio device monitor                             # serial monitor
```

Full setup instructions are in [docs/INSTALL.md](docs/INSTALL.md).

## Project layout

```
src/main.cpp              main logic: WiFi, bot, commands, magic packet, watchdog
src/restart_log.cpp       restart history on LittleFS
include/restart_log.h     restart history interface
include/config.h.example  configuration template (config.h is not versioned)
platformio.ini            build configuration
```

## Security notes

- `include/config.h` contains credentials and is excluded from Git: never commit it.
- The TLS connection to Telegram uses `setInsecure()`, so **the server certificate is not verified**. This is a common simplification on the ESP32; for stricter use, replace it with `setCACert()` and Telegram's root certificate.
- The bot only answers the configured chat ID, but anyone who knows the bot token can control the bot: if the token is exposed, regenerate it with @BotFather.

## License

[MIT](LICENSE)
