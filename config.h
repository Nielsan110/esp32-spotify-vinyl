#pragma once
// =====================================================================
//  Piringan hitam - Adaptasi vinyl-cover untuk ESP32-C3 + ST7789 240x240
//  Sampul album 160x160 & info lagu dari desk_agent.py lewat USB Serial.
// =====================================================================

// ---------- Layar ST7789 7-pin (tanpa CS) ----------
#define PIN_SCK    4
#define PIN_MOSI   6
#define PIN_DC     3
#define PIN_CS     GFX_NOT_DEFINED
#define PIN_RST    10
#define PIN_BLK    5
#define BRIGHTNESS 92        // 0..255 (PWM di GPIO 5, hasil kalibrasi)
#define SPI_HZ     26000000  // 26 MHz: kurangi derau SPI agar radio BLE stabil
#define SCREEN_ROT 2         // putar 180 derajat

// ---------- Protokol Serial & Bluetooth LE (sama dengan desk_agent.py) ----------
#define SYNC0      0xA5
#define SYNC1      0x5A
#define SERIAL_BAUD 921600

#define USE_BLE    1
#define BLE_NAME   "ESP32 Vinyl"
#define BLE_SVC    "6e400001-7a1e-4c1d-9a5f-5649a7e2b201"
#define BLE_RX     "6e400002-7a1e-4c1d-9a5f-5649a7e2b201"
#define BLE_TX     "6e400003-7a1e-4c1d-9a5f-5649a7e2b201"

// ---------- Rasa & Hemat Daya ----------
#define RPM            33.3f    // kecepatan piringan saat lagu diputar
#define QUIET_MS       12000    // 12 detik (cocok dengan heartbeat BLE hemat daya tiap 4s)
#define DIM_PAUSE_MS   30000    // redupkan layar setelah Pause 30 detik
#define OFF_PAUSE_MS   90000    // matikan backlight setelah Pause 90 detik
#define OFF_IDLE_MS    60000    // matikan backlight jika tanpa koneksi 60 detik
