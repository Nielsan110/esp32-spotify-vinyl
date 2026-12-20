<p align="right">
  <strong>🇬🇧 English</strong> &nbsp;|&nbsp; <a href="README.id.md">🇮🇩 Bahasa Indonesia</a>
</p>

# ESP32-C3 Pocket Spotify & Vinyl Display

A wireless pocket music display powered by **ESP32-C3 SuperMini + ST7789 1.3" 240x240 IPS + LiPo battery** inside a compact enclosure. Connects over **Bluetooth LE** (with USB Serial fallback) to mirror whatever is playing on Windows (Spotify, YouTube/Browser, VLC, etc. via Windows SMTC).

![ESP32-C3 Pocket Spotify & Vinyl Display](assets/preview.jpg)

## Features

![3 Display Modes Preview](assets/ui-modes.gif)

- **3 Display Modes (`--mode`)**:
  - `vinyl`: spinning 33⅓ RPM *Picture Disc* with album cover art, 1px concentric grooves, subtle specular sheen (*4x4 Bayer dithering*), orange progress ring, center label, and an **animated retro tonearm that lifts/drops automatically on Play/Pause**.
  - `album`: **Spotify-style Now Playing** card with dynamic cover-tinted gradient background, rounded album art, green checkmark badge, progress bar, and transport icons.
  - `lyrics`: **Spotify-style Synced Lyrics** (via LRCLIB) with smooth slide-up animation, dominant cover-colored background, bottom player bar with title + controls, and **automatic Japanese (Kanji/Hiragana/Katakana) to Romaji conversion**.
- **Fast, Tear-Free Cover Transfer**: covers are compressed to baseline JPEG (~5–7 KB) and decoded using the ESP32-C3's built-in ROM TJpgDec with BLE write-with-response flow control.
- **Battery-Friendly Power Management**: skips cover transfer in `lyrics` mode (sends 6-byte background color only), adaptive FPS, auto-dim after 30s paused, and auto-backlight-off after 90s paused or 60s idle.
- **Wireless Bluetooth LE** (`ESP32 Vinyl`) + **USB Serial** support.
- **Low-RAM 60-Line BandCanvas**: crisp 240x240 zero-flicker rendering while keeping ~180 KB RAM free for NimBLE.
- **Live Display Calibration Tool (`esp_tuner.py`)**: tune PWM backlight, VCOM, VRH, VDV, and gamma on ST7789 panels in real time.

## Wiring

### 1. ESP32-C3 SuperMini → ST7789 240x240 IPS (7-pin, no CS)
| Display Pin | ESP32-C3 | Notes |
| :--- | :--- | :--- |
| **GND** | **GND** | Ground |
| **VCC** | **3V3** | Must be 3.3V (do not use 5V) |
| **SCL** | **GPIO 4** | SPI Clock |
| **SDA** | **GPIO 6** | SPI MOSI |
| **RES** | **GPIO 10** | Display Reset |
| **DC** | **GPIO 3** | Data/Command |
| **BLK** | **GPIO 5** | Backlight PWM |

### 2. 3.7V LiPo/18650 Battery + TP4056 Charger (HW-373 v1.2.1)
| TP4056 | Connect to | Notes |
| :--- | :--- | :--- |
| **B+** / **B-** | Battery **+** / **-** | Observe polarity |
| **OUT+** | ESP32 **5V** *(via ON/OFF switch)* | On-board regulator steps 4.2V → 3.3V |
| **OUT-** | ESP32 **GND** | Ground |

> **Safety note:** Turn OFF the battery switch before plugging USB into the ESP32-C3. To charge the battery, plug your charger into the **TP4056** USB-C port.

## Flashing the Firmware
Make sure you have the `esp32:esp32` Arduino core and `GFX Library for Arduino` (`Arduino_GFX`) installed.

Upload via `arduino-cli` (`CDCOnBoot=cdc` and `PartitionScheme=huge_app` are required):
```powershell
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app --upload -p COM3 .
```

## Running on Windows
1. Install Python dependencies:
   ```powershell
   pip install -r requirements.txt
   ```
2. Run the host agent wirelessly over **Bluetooth LE** (choose `vinyl`, `album`, or `lyrics`):
   ```powershell
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode vinyl --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode album --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode lyrics --no-udp --no-audio
   ```
3. Or over **USB Serial** (`COM3`):
   ```powershell
   python tools/desk_agent.py --serial COM3 --mode lyrics --no-udp --no-audio
   ```

## Display Color Calibration
If your ST7789 panel looks washed out or too bright, launch the live calibration app (while connected over USB):
```powershell
python esp_tuner.py
```
Saved settings are written to `display_tuning.json`.
