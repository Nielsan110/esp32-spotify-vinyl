<p align="right">
  <a href="README.md">🇬🇧 English</a> &nbsp;|&nbsp; <strong>🇮🇩 Bahasa Indonesia</strong>
</p>

# ESP32-C3 Pocket Spotify & Vinyl Display

Layar musik saku portabel (*pocket display*) tanpa kabel berbasis **ESP32-C3 SuperMini + ST7789 1.3" 240x240 IPS + baterai LiPo** dalam casing mini. Terhubung lewat **Bluetooth LE** (dan tetap mendukung USB Serial) untuk menampilkan musik yang sedang diputar di Windows (Spotify, YouTube/Browser, VLC, dll. lewat Windows SMTC).

![ESP32-C3 Pocket Spotify & Vinyl Display](assets/preview.jpg)

## Fitur

![Preview 3 Mode Tampilan](assets/ui-modes.gif)

- **3 Mode Tampilan (`--mode`)**:
  - `vinyl`: piringan hitam *Picture Disc* dengan cover lagu berputar 33⅓ RPM, alur piringan 1px, kilau cahaya halus (*Bayer 4x4 dithering*), cincin progres oranye, label tengah jadul, dan **jarum pemutar retro yang mengayun otomatis saat Play/Pause**.
  - `album`: tampilan **Now Playing ala Spotify** dengan latar gradasi dinamis mengikuti warna cover, cover bersudut membulat, centang hijau, bar progres, dan tombol kontrol.
  - `lyrics`: tampilan **Lirik Tersinkron ala Spotify** (dari LRCLIB) dengan animasi *slide* ke atas, latar warna dominan cover, bar judul + kontrol di bawah, dan **konversi otomatis bahasa Jepang (Kanji/Hiragana/Katakana) ke Romaji**.
- **Transfer Cover Cepat & Bebas Garis Hitam**: cover dikompres jadi JPEG (~5–7 KB) dan didekode pakai dekoder JPEG bawaan ROM ESP32-C3 dengan kontrol aliran BLE.
- **Hemat Baterai**: di mode `lyrics`, cover tidak dikirim (cukup 6 byte warna latar), FPS adaptif, layar redup otomatis saat Pause 30 detik, dan backlight mati saat Pause 90 detik / idle 60 detik.
- **Nirkabel lewat Bluetooth LE** (`ESP32 Vinyl`) + dukungan **USB Serial**.
- **Hemat RAM dengan BandCanvas 60 baris** (tetap tajam 240x240 tanpa kedip, ~180 KB RAM bebas untuk BLE).
- **Aplikasi Kalibrasi Layar (`esp_tuner.py`)** untuk mengatur backlight PWM, VCOM, VRH, VDV, dan gamma panel ST7789 secara langsung.

## Jalur Kabel (Wiring)

### 1. ESP32-C3 SuperMini → Layar IPS 240x240 ST7789 (7 pin, tanpa CS)
| Pin Layar | ESP32-C3 | Keterangan |
| :--- | :--- | :--- |
| **GND** | **GND** | Ground |
| **VCC** | **3V3** | Wajib 3.3V (jangan 5V) |
| **SCL** | **GPIO 4** | SPI Clock |
| **SDA** | **GPIO 6** | SPI MOSI |
| **RES** | **GPIO 10** | Reset layar |
| **DC** | **GPIO 3** | Data/Command |
| **BLK** | **GPIO 5** | Backlight PWM |

### 2. Baterai 3.7V LiPo/18650 + Modul Cas TP4056 (HW-373 v1.2.1)
| TP4056 | Sambung ke | Keterangan |
| :--- | :--- | :--- |
| **B+** / **B-** | **+** / **-** Baterai | Jangan terbalik kutub |
| **OUT+** | **5V** ESP32 *(lewat saklar ON/OFF)* | Regulator board menurunkan 4.2V → 3.3V |
| **OUT-** | **GND** ESP32 | Ground |

> **Catatan aman:** Matikan saklar baterai sebelum mencolok kabel USB ke ESP32-C3. Untuk mengecas baterai, colok charger ke port USB-C modul **TP4056**.

## Cara Upload Firmware
Pastikan sudah memasang core `esp32:esp32` dan library `GFX Library for Arduino` (`Arduino_GFX`).

Upload menggunakan `arduino-cli` (wajib aktifkan `CDCOnBoot=cdc` dan `PartitionScheme=huge_app`):
```powershell
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app --upload -p COM3 .
```

## Cara Menjalankan di Windows
1. Install dependensi Python:
   ```powershell
   pip install -r requirements.txt
   ```
2. Jalankan agen tanpa kabel lewat **Bluetooth LE** (pilih `vinyl`, `album`, atau `lyrics`):
   ```powershell
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode vinyl --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode album --no-udp --no-audio
   python tools/desk_agent.py --ble "ESP32 Vinyl" --mode lyrics --no-udp --no-audio
   ```
3. Atau lewat **kabel USB** (`COM3`):
   ```powershell
   python tools/desk_agent.py --serial COM3 --mode lyrics --no-udp --no-audio
   ```

## Kalibrasi Warna Layar
Jika panel ST7789 terlihat terlalu terang atau pudar, buka alat kalibrasi langsung (saat terhubung via USB):
```powershell
python esp_tuner.py
```
Hasil setelan tersimpan di `display_tuning.json`.
