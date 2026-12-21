# ESP32-C3 Pocket Spotify & Vinyl Display

![ESP32-C3 Pocket Spotify & Vinyl Display](assets/preview.jpg)

![3 Display Modes Preview](assets/ui-modes.gif)

---

<details open>
<summary><strong>🇬🇧 English</strong> (click to expand / collapse)</summary>

<br>

A wireless pocket music display powered by **ESP32-C3 SuperMini + ST7789 1.3" 240x240 IPS + LiPo battery + physical mode button** inside a compact enclosure. Works **hybrid**: connects wirelessly over **Bluetooth LE** (or USB Serial) to Windows (`desk_agent.py` via SMTC for Spotify, YouTube/Browser, VLC), and automatically falls back to **standalone WiFi + Spotify Web API + LRCLIB synced lyrics** when no PC is connected.

### Features
- **3 Display Modes** (switch anytime with the **`GPIO 7` physical button** or `--mode`):
  - `vinyl`: spinning 33⅓ RPM *Picture Disc* with 2×2 bilinear-filtered cover art, 1px concentric grooves, subtle specular sheen (*4x4 Bayer dithering*), solid 720-step orange progress ring, center label, and an **animated retro tonearm that lifts/drops automatically on Play/Pause**.
  - `album`: **Spotify-style Now Playing** card with dynamic cover-tinted gradient background, rounded album art, green checkmark badge, progress bar, and transport icons.
  - `lyrics`: **Spotify-style Synced Lyrics** (via LRCLIB) with smooth slide-up animation, dominant cover-colored background, bottom player bar with title + controls, and **automatic Japanese (Kanji/Hiragana/Katakana) to Romaji conversion** in PC mode.
- **Two-Way Mode Button (`GPIO 7` → `GND`)**: short click wakes the screen or cycles `Vinyl → Album → Lyrics` (automatically synced back to `desk_agent.py` over BLE/USB); **long press (0.8s)** toggles manual deep sleep (`ST7789 SLPIN`).
- **Hybrid Standalone WiFi Mode**: if no PC connects over BLE within 20 seconds (`BLE_IDLE_TO_WIFI_MS`), the board switches one-way to WiFi (TX 8.5 dBm + Modem Sleep for low power) and pulls live playback, album art, and synced LRCLIB lyrics directly from Spotify *(requires Spotify Premium; reboot to return to BLE)*.
- **Fast, Tear-Free Cover Transfer**: covers are compressed to baseline JPEG (~5–7 KB over BLE, or streamed directly from Spotify CDN in WiFi mode) and decoded using the ESP32-C3's built-in ROM TJpgDec.
- **Battery-Friendly Power Management**: ST7789 panel deep sleep (`DISPOFF`/`SLPIN` <0.1 mA), smart FPS (1 FPS in Album/Lyrics, smooth full FPS in spinning Vinyl, instant <20 ms wake), WiFi Modem Sleep + 5s Spotify polling, skips cover transfer in BLE `lyrics` mode, auto-dim after 30s paused, and auto-sleep after 90s paused or 60s idle.
- **Live Display Calibration Tool (`esp_tuner.py`)**: tune PWM backlight, VCOM, VRH, VDV, and gamma on ST7789 panels in real time.

### Wiring

#### 1. ESP32-C3 SuperMini → ST7789 240x240 IPS (7-pin, no CS) + Mode Button
| Pin | ESP32-C3 | Notes |
| :--- | :--- | :--- |
| **GND** | **GND** | Ground |
| **VCC** | **3V3** | Must be 3.3V (do not use 5V) |
| **SCL** | **GPIO 4** | SPI Clock |
| **SDA** | **GPIO 6** | SPI MOSI |
| **RES** | **GPIO 10** | Display Reset |
| **DC** | **GPIO 3** | Data/Command |
| **BLK** | **GPIO 5** | Backlight PWM |
| **BTN** *(optional)* | **GPIO 7** → **GND** | Mode switch button (`Vinyl → Album → Lyrics`, internal pull-up) |

#### 2. 3.7V LiPo/18650 Battery + TP4056 Charger (HW-373 v1.2.1)
| TP4056 | Connect to | Notes |
| :--- | :--- | :--- |
| **B+** / **B-** | Battery **+** / **-** | Observe polarity |
| **OUT+** | ESP32 **5V** *(via ON/OFF switch)* | On-board regulator steps 4.2V → 3.3V |
| **OUT-** | ESP32 **GND** | Ground |

> **Safety note:** Turn OFF the battery switch before plugging USB into the ESP32-C3. To charge the battery, plug your charger into the **TP4056** USB-C port.

### Flashing the Firmware
Install the `esp32:esp32` Arduino core plus two libraries: `GFX Library for Arduino` (`Arduino_GFX`) and `ArduinoJson` (v7).

*(Optional — for standalone WiFi + Spotify mode)*:
1. Copy `secrets.h.example` to `secrets.h` (gitignored so your credentials never leak).
2. Create an app at <https://developer.spotify.com/dashboard>, add Redirect URI `http://127.0.0.1:8888/callback`, and copy your **Client ID**.
3. Run the PKCE token helper (writes directly to `secrets.h`):
   ```powershell
   python tools/get_refresh_token.py <client_id>
   ```
4. Fill in `WIFI_SSID` and `WIFI_PASS` in `secrets.h`. *(Without Spotify Premium, set `#define USE_WIFI 0` in `config.h` and use PC BLE/USB mode.)*

Upload via `arduino-cli` (`CDCOnBoot=cdc` and `PartitionScheme=huge_app` are required):
```powershell
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app --upload -p COM3 .
```

### Running on Windows (PC BLE / USB Mode)
1. Install Python dependencies:
   ```powershell
   pip install -r requirements.txt
   ```
2. Run wirelessly over **Bluetooth LE** (you can switch modes anytime with the `GPIO 7` button):
   ```powershell
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode vinyl --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode album --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode lyrics --no-udp --no-audio
   ```
3. Or over **USB Serial** (`COM3`):
   ```powershell
   python tools/desk_agent.py --serial COM3 --mode vinyl --no-udp --no-audio
   ```

### Display Color Calibration
If your ST7789 panel looks washed out or too bright, launch the live calibration app (while connected over USB):
```powershell
python esp_tuner.py
```
Saved settings are written to `display_tuning.json`.

</details>

<details>
<summary><strong>🇮🇩 Bahasa Indonesia</strong> (klik untuk buka / tutup)</summary>

<br>

Layar musik saku portabel (*pocket display*) tanpa kabel berbasis **ESP32-C3 SuperMini + ST7789 1.3" 240x240 IPS + baterai LiPo + tombol ganti mode fisik** dalam casing mini. Mendukung mode **hybrid**: terhubung lewat **Bluetooth LE** (atau USB Serial) ke Windows (`desk_agent.py` via SMTC untuk Spotify, YouTube/Browser, VLC), dan otomatis pindah ke **WiFi mandiri + Spotify Web API + lirik LRCLIB** saat sedang tanpa PC.

### Fitur
- **3 Mode Tampilan** (bisa diganti kapan saja lewat **tombol fisik `GPIO 7`** atau `--mode`):
  - `vinyl`: piringan hitam *Picture Disc* 33⅓ RPM dengan cover berputar halus (*bilinear 2×2*), alur piringan 1px, kilau cahaya halus (*Bayer 4x4 dithering*), cincin progres oranye 720-titik yang mulus, label tengah jadul, dan **jarum pemutar retro yang mengayun otomatis saat Play/Pause**.
  - `album`: tampilan **Now Playing ala Spotify** dengan latar gradasi dinamis mengikuti warna cover, cover bersudut membulat, centang hijau, bar progres, dan tombol kontrol.
  - `lyrics`: tampilan **Lirik Tersinkron ala Spotify** (dari LRCLIB) dengan animasi *slide* ke atas, latar warna dominan cover, bar judul + kontrol di bawah, dan **konversi otomatis bahasa Jepang (Kanji/Hiragana/Katakana) ke Romaji** di mode PC.
- **Tombol Mode Dua Arah (`GPIO 7` → `GND`)**: klik singkat untuk membangunkan layar atau ganti `Vinyl → Album → Lyrics` (otomatis sinkron balik ke `desk_agent.py` lewat BLE/USB); **tahan 0,8 detik** untuk matikan/nyalakan layar manual (`ST7789 SLPIN`).
- **Mode Hybrid WiFi Mandiri**: jika tidak ada PC yang tersambung lewat BLE selama 20 detik (`BLE_IDLE_TO_WIFI_MS`), board otomatis beralih satu arah ke WiFi (TX 8.5 dBm + Modem Sleep hemat daya) dan menarik lagu, cover, serta lirik LRCLIB langsung dari Spotify *(butuh Spotify Premium; reboot board untuk kembali ke mode PC/BLE)*.
- **Transfer Cover Cepat & Bebas Garis Hitam**: cover dikompres jadi JPEG (~5–7 KB lewat BLE, atau streaming langsung dari CDN Spotify di mode WiFi) dan didekode pakai dekoder JPEG bawaan ROM ESP32-C3.
- **Hemat Baterai Maksimal**: panel ST7789 ikut masuk mode tidur (`DISPOFF`/`SLPIN` <0,1 mA), FPS pintar (1 FPS di Album/Lyrics, penuh halus saat Vinyl berputar, bangun <20 ms), WiFi Modem Sleep + poll Spotify 5 detik, lewati cover di mode `lyrics` BLE, redup otomatis saat Pause 30 detik, dan tidur otomatis saat Pause 90 detik / idle 60 detik.
- **Aplikasi Kalibrasi Layar (`esp_tuner.py`)** untuk mengatur backlight PWM, VCOM, VRH, VDV, dan gamma panel ST7789 secara langsung.

### Jalur Kabel (Wiring)

#### 1. ESP32-C3 SuperMini → Layar IPS 240x240 ST7789 (7 pin, tanpa CS) + Tombol Mode
| Pin | ESP32-C3 | Keterangan |
| :--- | :--- | :--- |
| **GND** | **GND** | Ground |
| **VCC** | **3V3** | Wajib 3.3V (jangan 5V) |
| **SCL** | **GPIO 4** | SPI Clock |
| **SDA** | **GPIO 6** | SPI MOSI |
| **RES** | **GPIO 10** | Reset layar |
| **DC** | **GPIO 3** | Data/Command |
| **BLK** | **GPIO 5** | Backlight PWM |
| **Tombol** *(opsional)* | **GPIO 7** → **GND** | Ganti mode (`Vinyl → Album → Lyrics`, pakai `INPUT_PULLUP`) |

#### 2. Baterai 3.7V LiPo/18650 + Modul Cas TP4056 (HW-373 v1.2.1)
| TP4056 | Sambung ke | Keterangan |
| :--- | :--- | :--- |
| **B+** / **B-** | **+** / **-** Baterai | Jangan terbalik kutub |
| **OUT+** | **5V** ESP32 *(lewat saklar ON/OFF)* | Regulator board menurunkan 4.2V → 3.3V |
| **OUT-** | **GND** ESP32 | Ground |

> **Catatan aman:** Matikan saklar baterai sebelum mencolok kabel USB ke ESP32-C3. Untuk mengecas baterai, colok charger ke port USB-C modul **TP4056**.

### Cara Upload Firmware
Pastikan sudah memasang core `esp32:esp32` dan dua library: `GFX Library for Arduino` (`Arduino_GFX`) serta `ArduinoJson` (v7).

*(Opsional — untuk mode WiFi + Spotify mandiri)*:
1. Salin `secrets.h.example` menjadi `secrets.h` (otomatis diabaikan `.gitignore` agar token tidak ikut ter-push ke GitHub).
2. Buat app di <https://developer.spotify.com/dashboard>, tambahkan Redirect URI `http://127.0.0.1:8888/callback`, lalu salin **Client ID**.
3. Ambil refresh token otomatis ke `secrets.h`:
   ```powershell
   python tools/get_refresh_token.py <client_id>
   ```
4. Isi `WIFI_SSID` dan `WIFI_PASS` di `secrets.h`. *(Tanpa Spotify Premium, set `#define USE_WIFI 0` di `config.h` dan gunakan mode PC BLE/USB.)*

Upload menggunakan `arduino-cli` (wajib aktifkan `CDCOnBoot=cdc` dan `PartitionScheme=huge_app`):
```powershell
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app --upload -p COM3 .
```

### Cara Menjalankan di Windows (Mode PC BLE / USB)
1. Install dependensi Python:
   ```powershell
   pip install -r requirements.txt
   ```
2. Jalankan agen tanpa kabel lewat **Bluetooth LE** (mode bisa diganti kapan saja pakai tombol `GPIO 7`):
   ```powershell
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode vinyl --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode album --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode lyrics --no-udp --no-audio
   ```
3. Atau lewat **kabel USB** (`COM3`):
   ```powershell
   python tools/desk_agent.py --serial COM3 --mode vinyl --no-udp --no-audio
   ```

### Kalibrasi Warna Layar
Jika panel ST7789 terlihat terlalu terang atau pudar, buka alat kalibrasi langsung (saat terhubung via USB):
```powershell
python esp_tuner.py
```
Hasil setelan tersimpan di `display_tuning.json`.

</details>
