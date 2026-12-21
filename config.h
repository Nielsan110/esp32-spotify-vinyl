#pragma once
// =====================================================================
//  Konfigurasi ESP32-C3 Pocket Spotify & Vinyl Display (ST7789 240x240)
//  Mendukung Bluetooth LE / USB Serial (desk_agent.py) dan mode cadangan
//  WiFi + Spotify Web API + lirik LRCLIB + tombol ganti mode GPIO 7.
// =====================================================================

// ---------- Layar ST7789 7-pin (tanpa CS) & Tombol ----------
#define PIN_SCK    4
#define PIN_MOSI   6
#define PIN_DC     3
#define PIN_CS     GFX_NOT_DEFINED
#define PIN_RST    10
#define PIN_BLK    5
#define PIN_BTN    7           // klik singkat = ganti mode, tahan 0.8s = tidur/bangun layar
#define BRIGHTNESS 72          // 0..255 (hemat baterai ~20%, tetap terang & tajam)
#define SPI_HZ     26000000    // 26 MHz: kurangi derau SPI agar radio BLE stabil
#define SCREEN_ROT 2           // putar 180 derajat

// ---------- Protokol Serial & Bluetooth LE (sama dengan desk_agent.py) ----------
#define SYNC0       0xA5
#define SYNC1       0x5A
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

// =====================================================================
//  Mode Hybrid: WiFi + Spotify Web API (cadangan saat tanpa PC/BLE)
//  Butuh akun Spotify Premium (endpoint currently-playing menolak akun gratis).
//  Isi kredensial di secrets.h (salin dari secrets.h.example, atau jalankan:
//    python tools/get_refresh_token.py <client_id>)
// =====================================================================
#define USE_WIFI   1            // 0 = matikan total mode WiFi (hemat flash/RAM)

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID              ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS              ""
#endif
#ifndef SPOTIFY_CLIENT_ID
#define SPOTIFY_CLIENT_ID      ""
#endif
#ifndef SPOTIFY_REFRESH_TOKEN
#define SPOTIFY_REFRESH_TOKEN  ""
#endif

// ---------- Perilaku pergantian radio BLE -> WiFi (satu arah; reboot untuk kembali ke BLE) ----------
#define WIFI_MODE_DEFAULT    1      // tampilan awal mode WiFi: 0=vinyl, 1=album, 2=lyrics
#define BLE_IDLE_TO_WIFI_MS  20000  // tanpa koneksi BLE selama ini -> pindah ke WiFi
#define SPOTIFY_POLL_MS      5000   // jarak polling currently-playing (5s hemat baterai & TLS)
