# Installation

## 1. Prepare the PC to be woken up

1. **BIOS/UEFI**: enable *Wake on LAN* (sometimes called *Power On By PCI-E* or *Resume by LAN*).
2. **Operating system**:
   - *Windows*: Device Manager → network adapter → Properties → Power Management: enable "Allow this device to wake the computer" and "Only allow a magic packet to wake the computer". Under the Advanced tab, enable "Wake on Magic Packet". Disable Fast Startup if the PC does not wake from a full shutdown.
   - *Linux*: `sudo ethtool -s <interface> wol g` (make it persistent).
3. The PC must be connected **via Ethernet cable**: WoL over WiFi is rarely supported.
4. Note the network adapter's **MAC address** and the PC's **local IP** (ideally static or reserved in your router).

## 2. Create the Telegram bot

1. On Telegram, open **@BotFather** and send `/newbot`.
2. Follow the instructions and copy the **token** (format `1234567890:ABC...`).
3. To find your **chat ID**, send a message to your bot and open
   `https://api.telegram.org/bot<TOKEN>/getUpdates`: look for `"chat":{"id": ...}` in the JSON.
   Alternatively, use a bot such as @userinfobot.

## 3. Configure the firmware

```bash
cp include/config.h.example include/config.h
```

Edit `include/config.h`:

| Macro | Meaning |
|---|---|
| `WIFI_SSID` / `WIFI_PASSWORD` | 2.4 GHz WiFi network the ESP32 connects to |
| `BOT_TOKEN` | Token obtained from @BotFather |
| `AUTHORIZED_CHAT_ID` | The only chat ID allowed to send commands |
| `TARGET_MAC` | PC MAC address, format `AA:BB:CC:DD:EE:FF` |
| `TARGET_IP` | PC local IP address |

`config.h` is listed in `.gitignore` and will never be committed.

## 4. Build and upload

```bash
pio run                 # build
pio run -t upload       # upload to the ESP32
pio device monitor      # serial log at 115200 baud
```

On first boot the bot sends a welcome message to the authorized chat ID.
Try `/accendi`: the PC should start within 30-60 seconds.

## Troubleshooting

| Problem | What to check |
|---|---|
| The PC does not turn on | WoL enabled in BIOS and OS, Ethernet cable connected, correct MAC, PC and ESP32 on the same subnet |
| No welcome message | SSID/password, 2.4 GHz network, correct token and chat ID; check the serial monitor |
| "Accesso negato" (access denied) | The sender's chat ID does not match `AUTHORIZED_CHAT_ID` |
| Frequent restarts | Use `/log` to see the reason (WiFi, Telegram, memory, brownout → try a better power supply) |
