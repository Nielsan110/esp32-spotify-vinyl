// =====================================================================
//  ESP32-C3 Pocket Spotify & Vinyl Display — Hybrid (BLE + WiFi + Tombol)
//
//  3 mode tampilan (via tombol GPIO 7 atau desk_agent.py --mode):
//    0 = Piringan hitam (Picture Disc) + bilinear halus + cincin 720-titik + jarum retro
//    1 = Kartu Now Playing ala Spotify + latar gradasi warna cover
//    2 = Lirik tersinkron ala Spotify + animasi geser + bar kontrol bawah
//
//  Sumber data:
//    - Utama   : Bluetooth LE / USB Serial dari PC (desk_agent.py)
//    - Cadangan: WiFi langsung ke Spotify Web API + lirik LRCLIB (tanpa PC)
// =====================================================================

#include <Arduino_GFX_Library.h>
#include <esp32c3/rom/tjpgd.h>
#include <math.h>
#include <string.h>
#include "config.h"
#if USE_BLE
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include "host/ble_gap.h"
#include "esp_mac.h"
#endif
#if USE_WIFI
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>   // perlu library "ArduinoJson" v7 (Tools > Manage Libraries)
#include <Preferences.h>   // simpan refresh token terbaru di NVS
#endif

#define SW      240
#define SH      240
#define BAND_H  40           // 6 pita per frame (240 / 40) = 19.2 KB RAM (sisakan heap utk TLS)
#define C       120
#define RD      115          // jari-jari piringan (diameter 230 px)
#define RL      42           // jari-jari label tengah (~36% diameter, mirip LP asli)
#define ART     128
#define ART_CHUNKS 32        // 128*128*2 / 1024 (dikecilkan dari 160 utk sisakan RAM TLS WiFi)

// Init hasil kalibrasi panel (display_tuning.json)
static const uint8_t st7789_rich_init[] = {
    BEGIN_WRITE,
    WRITE_C8_D8, ST7789_COLMOD, 0x55,
    WRITE_C8_D8, 0x26, 0x02, // Gamma 1.8
    WRITE_C8_D8, 0xBB, 0x3F, // VCOM = 63
    WRITE_C8_D8, 0xC2, 0x01, // VDV/VRH enable
    WRITE_C8_D8, 0xC3, 0x0F, // VRH = 15
    WRITE_C8_D8, 0xC4, 0x21, // VDV = 33
    WRITE_COMMAND_8, ST7789_SLPOUT,
    END_WRITE,
    DELAY, ST7789_SLPOUT_DELAY,
    BEGIN_WRITE,
    WRITE_COMMAND_8, ST7789_DISPON,
    END_WRITE
};

Arduino_DataBus *bus = new Arduino_ESP32SPI(
    PIN_DC, PIN_CS, PIN_SCK, PIN_MOSI, GFX_NOT_DEFINED
);
Arduino_GFX *panel = new Arduino_ST7789(
    bus, PIN_RST, SCREEN_ROT, true /* IPS */,
    SW, SH, 0, 0, 0, 80,
    st7789_rich_init, sizeof(st7789_rich_init)
);

// BandCanvas: buffer 60 baris untuk hemat RAM tanpa kedip layar
static uint16_t bandBuf[SW * BAND_H] __attribute__((aligned(16)));
static int      bandY0 = 0;

class BandCanvas : public Arduino_GFX {
public:
  BandCanvas() : Arduino_GFX(SW, SH) {}
  bool begin(int32_t speed = GFX_NOT_DEFINED) override { (void)speed; return true; }
  void writePixelPreclipped(int16_t x, int16_t y, uint16_t color) override {
    int ry = y - bandY0;
    if ((unsigned)ry < BAND_H && (unsigned)x < SW) {
      bandBuf[ry * SW + x] = color;
    }
  }
  void writeFastHLine(int16_t x, int16_t y, int16_t w, uint16_t color) override {
    int ry = y - bandY0;
    if ((unsigned)ry >= BAND_H || w <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (x + w > SW) w = SW - x;
    if (w <= 0) return;
    uint16_t *p = bandBuf + ry * SW + x;
    while (w--) *p++ = color;
  }
  void writeFastVLine(int16_t x, int16_t y, int16_t h, uint16_t color) override {
    if ((unsigned)x >= SW || h <= 0) return;
    int y1 = y + h;
    if (y < bandY0) y = bandY0;
    if (y1 > bandY0 + BAND_H) y1 = bandY0 + BAND_H;
    for (int yy = y; yy < y1; yy++) bandBuf[(yy - bandY0) * SW + x] = color;
  }
  void flushBand() {
    panel->draw16bitRGBBitmap(0, bandY0, bandBuf, SW, BAND_H);
  }
};

static BandCanvas canvas;
static Arduino_GFX *gfx = &canvas;

// Buffer sampul album 160x160 RGB565 (51.2 KB)
static uint16_t art[ART * ART];
static uint8_t  got[(ART_CHUNKS + 7) / 8];
static int      artId = -1, artHave = 0;

// Kilau 1/4 resolusi (3.6 KB) + tabel akar isq[] (13.2 KB) untuk alur piringan 1px
#define VFX_W (SW / 4)
#define VFX_H (SH / 4)
static uint8_t  sheenMap[VFX_W * VFX_H];
static uint8_t  isq[RD * RD + 1];
static uint8_t  grooveKind[RD + 1];
static const uint8_t bayer4[16] = {
   0,  8,  2, 10,
  12,  4, 14,  6,
   3, 11,  1,  9,
  15,  7, 13,  5
};
static uint16_t shade[256];
static uint8_t  panelLut[256]; // kalibrasi gamma/kontras panel ST7789 untuk cover WiFi
static uint8_t  sheenGain = 64;
static uint8_t  dispMode = 0; // 0=vinyl, 1=album, 2=lyrics
static bool     userPickedMode = false; // tombol GPIO7 menimpa mode dari agent/WiFi sampai reboot
#define NA 720                 // 720 langkah (keliling 722px -> cincin progres mulus tanpa titik bolong)
static int16_t  COS[NA], SIN[NA];
static int16_t  rowHW[SH];

// ---------------------------------------------------------- lagu
#define MAXLEN 58
#define LYRLEN 95
static char     sTitle[MAXLEN + 1] = "", sArtist[MAXLEN + 1] = "";
static char     lyrPrev[LYRLEN + 1] = "", lyrCur[LYRLEN + 1] = "", lyrNext[LYRLEN + 1] = "";
static float    lyrSlideY = 0.0f;
static float    curBgR = 64.0f, curBgG = 28.0f, curBgB = 96.0f;
static bool     hostBgValid = false;
static uint8_t  hostBgR = 72, hostBgG = 22, hostBgB = 115;
static uint8_t  userBrightness = BRIGHTNESS;
static uint8_t  curAppliedBlk = 255;
static bool     panelAsleep = false;
static bool     manualSleep = false;
static uint32_t pausedSinceMs = 0, lastActiveMs = 0;
static bool     playing = false;
static uint32_t posMs = 0, durMs = 0, lastNow = 0, posAnchorMs = 0;
#if USE_WIFI
static bool     wifiMode = false;   // true saat sumber data dari WiFi/Spotify (BLE mati)
#endif

// ---------- Penerima & dekoder JPEG ROM (cover ~5-7 KB) ----------
#define JPG_MAX_CHUNKS 14
#define JPG_CHUNK_SZ   1000
#define JPG_MAX_BYTES  (JPG_MAX_CHUNKS * JPG_CHUNK_SZ)
static uint8_t  jpgBuf[JPG_MAX_BYTES];
static uint16_t jpgLen[JPG_MAX_CHUNKS];
static uint16_t jpgGotMask = 0;
static int      jpgId = -1;
static uint8_t  jpgTotal = 0;
static uint32_t jpgWork[800]; // 3200 B aligned untuk ROM TJpgDec
static bool     jpgApplyLut = false;

struct JpgReader { const uint8_t *data; uint32_t len; uint32_t pos; };

static UINT jpgInFunc(JDEC *jd, BYTE *buff, UINT nbyte) {
  JpgReader *r = (JpgReader *)jd->device;
  uint32_t rem = (r->pos < r->len) ? (r->len - r->pos) : 0;
  if (nbyte > rem) nbyte = rem;
  if (buff && nbyte) memcpy(buff, r->data + r->pos, nbyte);
  r->pos += nbyte;
  return nbyte;
}

static UINT jpgOutFunc(JDEC *jd, void *bitmap, JRECT *rect) {
  static const int8_t b4[4][4] = {
    {-8,  0, -6,  2},
    { 4, -4,  6, -2},
    {-5,  3, -7,  1},
    { 7, -1,  5, -3},
  };
  const uint8_t *src = (const uint8_t *)bitmap;
  // Petakan tiap piksel keluaran ke rentang penuh [dx0..dx1) x [dy0..dy1)
  // supaya tidak ada garis kosong/pecah saat outW < ART (mis. 150 -> 160).
  int outW = jd->width  >> jd->scale; if (outW < 1) outW = 1;
  int outH = jd->height >> jd->scale; if (outH < 1) outH = 1;
  for (int y = rect->top; y <= rect->bottom; y++) {
    int dy0 = (y * ART) / outH;
    int dy1 = ((y + 1) * ART) / outH;
    if (dy1 <= dy0) dy1 = dy0 + 1;
    if (dy1 > ART) dy1 = ART;
    for (int x = rect->left; x <= rect->right; x++) {
      int r = *src++, g = *src++, b = *src++;
      if (jpgApplyLut) {
        r = panelLut[r];
        g = panelLut[g];
        b = panelLut[b];
      }
      int dx0 = (x * ART) / outW;
      int dx1 = ((x + 1) * ART) / outW;
      if (dx1 <= dx0) dx1 = dx0 + 1;
      if (dx1 > ART) dx1 = ART;
      for (int dy = dy0; dy < dy1; dy++) {
        uint16_t *row = art + dy * ART;
        for (int dx = dx0; dx < dx1; dx++) {
          int d = b4[dy & 3][dx & 3];
          int rr = r + (d >> 1); if (rr < 0) rr = 0; else if (rr > 255) rr = 255;
          int gg = g + (d >> 2); if (gg < 0) gg = 0; else if (gg > 255) gg = 255;
          int bb = b + (d >> 1); if (bb < 0) bb = 0; else if (bb > 255) bb = 255;
          row[dx] = (uint16_t)(((rr >> 3) << 11) | ((gg >> 2) << 5) | (bb >> 3));
        }
      }
    }
  }
  return 1;
}

static void asciiCopyN(char *dst, int maxc, const uint8_t *src, int n) {
  int j = 0;
  for (int i = 0; i < n && j < maxc; i++) {
    uint8_t ch = src[i];
    if (ch == 0) break;
    if (ch >= 0x20 && ch < 0x7F) dst[j++] = (char)ch;
    else if (ch >= 0xC0)         dst[j++] = '?';
  }
  dst[j] = 0;
}
static void asciiCopy(char *dst, const uint8_t *src, int n) { asciiCopyN(dst, MAXLEN, src, n); }
static void sendModeToHost(uint8_t m);

static void handlePacket(const uint8_t *buf, int len) {
  if (len < 4 || buf[2] != 1) return;

  if (buf[0] == 'J' && buf[1] == 'P' && len > 7) {
    int id = buf[3] | (buf[4] << 8), idx = buf[5], n = buf[6];
    int dlen = len - 7;
    if (n <= 0 || n > JPG_MAX_CHUNKS || idx >= n || dlen > JPG_CHUNK_SZ) return;
    if (id != jpgId) {
      jpgId = id;
      jpgTotal = (uint8_t)n;
      jpgGotMask = 0;
      memset(jpgLen, 0, sizeof(jpgLen));
    }
    memcpy(jpgBuf + idx * JPG_CHUNK_SZ, buf + 7, dlen);
    jpgLen[idx] = (uint16_t)dlen;
    jpgGotMask |= (uint16_t)(1u << idx);
    uint16_t fullMask = (uint16_t)((1u << jpgTotal) - 1u);
    if (jpgGotMask == fullMask) {
      // Rapatkan chunk ke buffer kontigu lalu dekode sekaligus agar tidak belang
      uint32_t totalLen = 0;
      for (uint8_t i = 0; i < jpgTotal; i++) {
        uint32_t srcOff = (uint32_t)i * JPG_CHUNK_SZ;
        if (totalLen != srcOff) memmove(jpgBuf + totalLen, jpgBuf + srcOff, jpgLen[i]);
        totalLen += jpgLen[i];
      }
      JpgReader rdr = { jpgBuf, totalLen, 0 };
      JDEC jdec;
      jpgApplyLut = false;          // BLE cover sudah dikalibrasi oleh desk_agent.py
      if (jd_prepare(&jdec, jpgInFunc, jpgWork, sizeof(jpgWork), &rdr) == JDR_OK) {
        if (jd_decomp(&jdec, jpgOutFunc, 0) == JDR_OK) {
          artId = id;
          artHave = ART_CHUNKS;
        }
      }
      jpgGotMask = 0;
    }
  } else if (buf[0] == 'A' && buf[1] == 'R' && len >= 7 + 1024) {
    int id = buf[3] | (buf[4] << 8), idx = buf[5], n = buf[6];
    if (n != ART_CHUNKS || idx >= n) return;
    if (id != artId) {
      artId = id;
      artHave = 0;
      memset(got, 0, sizeof(got));
      for (auto &p : art) p = RGB565(24, 22, 24);
    }
    if (got[idx >> 3] & (1 << (idx & 7))) return;
    memcpy(art + idx * 512, buf + 7, 1024);
    got[idx >> 3] |= 1 << (idx & 7);
    artHave++;
  } else if (buf[0] == 'N' && buf[1] == 'P' && len >= 12) {
    playing = buf[3] & 1;
    memcpy(&posMs, buf + 4, 4);
    memcpy(&durMs, buf + 8, 4);
    int p = 12;
    char *dst[2] = { sTitle, sArtist };
    for (int f = 0; f < 2 && p < len; f++) {
      int e = p;
      while (e < len && buf[e]) e++;
      asciiCopy(dst[f], buf + p, e - p);
      p = e + 1;
    }
    lastNow = millis();
    posAnchorMs = lastNow;
  } else if (buf[0] == 'C' && buf[1] == 'F' && len >= 10) {
    uint8_t blk    = buf[3];
    uint8_t gamset = buf[4];
    uint8_t vcom   = buf[5];
    uint8_t vrh    = buf[6];
    uint8_t vdv    = buf[7];
    uint8_t inv    = buf[8];
    uint8_t bgr    = buf[9];
    if (len >= 11) sheenGain = buf[10];

    userBrightness = blk;
    curAppliedBlk = blk;
    analogWrite(PIN_BLK, blk);
    bus->beginWrite();
    bus->writeC8D8(0x26, gamset);
    bus->writeC8D8(0xBB, vcom);
    bus->writeC8D8(0xC2, 0x01);
    bus->writeC8D8(0xC3, vrh);
    bus->writeC8D8(0xC4, vdv);
    bus->writeCommand(inv ? ST7789_INVON : ST7789_INVOFF);
    bus->writeC8D8(ST7789_MADCTL, ((SCREEN_ROT == 2) ? (ST7789_MADCTL_MX | ST7789_MADCTL_MY) : 0x00) | (bgr ? 0x08 : 0x00));
    bus->endWrite();
  } else if (buf[0] == 'M' && buf[1] == 'D' && len >= 4) {
    uint8_t hostMode = (buf[3] <= 2) ? buf[3] : 0;
    if (!userPickedMode) dispMode = hostMode; // tombol menang bila sudah dipakai
    else if (hostMode != dispMode) sendModeToHost(dispMode); // sinkronkan balik mode tombol ke host
  } else if (buf[0] == 'B' && buf[1] == 'G' && len >= 6) {
    // 6-byte warna latar langsung dari host (mode lyrics tanpa kirim cover)
    hostBgR = buf[3];
    hostBgG = buf[4];
    hostBgB = buf[5];
    hostBgValid = true;
  } else if (buf[0] == 'L' && buf[1] == 'Y' && len >= 4) {
    char oldCur[LYRLEN + 1];
    strcpy(oldCur, lyrCur);
    int p = 3;
    char *dst[3] = { lyrPrev, lyrCur, lyrNext };
    for (int f = 0; f < 3 && p < len; f++) {
      int e = p;
      while (e < len && buf[e]) e++;
      asciiCopyN(dst[f], LYRLEN, buf + p, e - p);
      p = e + 1;
    }
    if (strcmp(oldCur, lyrCur) != 0 && lyrCur[0]) {
      lyrSlideY = 26.0f;
    }
  }
}

// Parser bingkai generik: A5 5A <len16LE> <payload>
struct FrameParser {
  uint8_t  pkt[1150];
  uint8_t  st = 0;
  uint16_t want = 0, gotBytes = 0;

  void feed(uint8_t b) {
    if (st == 0) {
      if (b == SYNC0) st = 1;
    } else if (st == 1) {
      if (b == SYNC1) st = 2;
      else st = (b == SYNC0) ? 1 : 0;
    } else if (st == 2) {
      want = b;
      st = 3;
    } else if (st == 3) {
      want |= ((uint16_t)b << 8);
      if (want == 0 || want > sizeof(pkt)) st = 0;
      else { gotBytes = 0; st = 4; }
    } else {
      pkt[gotBytes++] = b;
      if (gotBytes >= want) {
        handlePacket(pkt, want);
        st = 0;
      }
    }
  }
};

static FrameParser serParser;

static void pollSerial() {
  while (Serial.available() > 0) serParser.feed((uint8_t)Serial.read());
}

#if USE_BLE
#define BLE_RING 8192
static uint8_t bleRing[BLE_RING];
static volatile uint16_t bleHead = 0, bleTail = 0;
static FrameParser bleParser;
static volatile uint8_t bleConns = 0;
static BLECharacteristic *bleTxChar = nullptr;

class BleRxCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    String v = c->getValue();
    for (size_t i = 0; i < v.length(); i++) {
      uint16_t nx = (bleHead + 1) % BLE_RING;
      if (nx == bleTail) break;
      bleRing[bleHead] = (uint8_t)v[i];
      bleHead = nx;
    }
  }
};

class BleConnCB : public BLEServerCallbacks {
  void onConnect(BLEServer *, ble_gap_conn_desc *d) override {
    bleConns++;
    ble_gap_upd_params p = {};
    p.itvl_min = 12;  // 15 ms
    p.itvl_max = 24;  // 30 ms
    p.latency = 0;
    p.supervision_timeout = 600;
    ble_gap_update_params(d->conn_handle, &p);
  }
  void onDisconnect(BLEServer *) override {
    if (bleConns) bleConns--;
    BLEDevice::startAdvertising();
  }
};

static void bleBegin() {
  // Geser alamat MAC BLE agar tidak bentrok dengan cache pairing lama di Windows
  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY) == ESP_OK) {
    mac[5] ^= 0x42;
    esp_base_mac_addr_set(mac);
  }
  BLEDevice::init(BLE_NAME);
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new BleConnCB());
  BLEService *svc = server->createService(BLE_SVC);
  BLECharacteristic *txc = svc->createCharacteristic(BLE_TX, BLECharacteristic::PROPERTY_NOTIFY);
  txc->addDescriptor(new BLE2902());
  bleTxChar = txc;
  BLECharacteristic *rxc = svc->createCharacteristic(
      BLE_RX, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rxc->setCallbacks(new BleRxCB());
  svc->start();
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SVC);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

static void pollBle() {
#if USE_WIFI
  if (wifiMode) return;             // BLE dimatikan saat mode WiFi aktif
#endif
  if (!ble_gap_adv_active() && !ble_gap_conn_active()) {
    BLEDevice::startAdvertising();
  }
  while (bleTail != bleHead) {
    uint8_t b = bleRing[bleTail];
    bleTail = (bleTail + 1) % BLE_RING;
    bleParser.feed(b);
  }
}
#endif

// ============================================================ WiFi + Spotify
#if USE_WIFI
static Preferences spPrefs;
static String   spRefresh;              // refresh token terkini (NVS > config.h)
static String   spAccess;               // access token sementara
static uint32_t spAccessExpMs = 0;      // kapan access token kedaluwarsa (millis)
static String   spLastCover;            // URL cover terakhir (hindari unduh ulang)
static uint32_t spLastPollMs = 0;
static int      spArtSeq = 0x7000;      // id cover unik (beda dari id dari BLE)
static bool     spWarned403 = false;

// ---------- Lirik tersinkron LRCLIB untuk mode WiFi ----------
#define MAX_LYR_LINES 96
static uint32_t lyrTime[MAX_LYR_LINES];
static char     lyrText[MAX_LYR_LINES][64];
static int      lyrCount = 0;
static String   spLyrKey;
static String   spRawTitle, spRawArtist;

static String urlEncode(const String &s) {
  String out;
  out.reserve(s.length() * 2);
  const char *hex = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else if (c == ' ') {
      out += "%20";
    } else {
      out += '%';
      out += hex[(c >> 4) & 0xF];
      out += hex[c & 0xF];
    }
  }
  return out;
}

static void parseSyncedLyrics(const char *s) {
  lyrCount = 0;
  if (!s || !s[0]) return;
  const char *p = s;
  while (*p && lyrCount < MAX_LYR_LINES) {
    while (*p == '\r' || *p == '\n' || *p == ' ') p++;
    if (!*p) break;
    const char *eol = p;
    while (*eol && *eol != '\n' && *eol != '\r') eol++;
    if (*p == '[') {
      int mm = 0, ss = 0, cs = 0;
      const char *q = p + 1;
      if (q < eol && isdigit((unsigned char)*q)) {
        while (q < eol && isdigit((unsigned char)*q)) { mm = mm * 10 + (*q - '0'); q++; }
        if (q < eol && *q == ':') {
          q++;
          while (q < eol && isdigit((unsigned char)*q)) { ss = ss * 10 + (*q - '0'); q++; }
          if (q < eol && *q == '.') {
            q++;
            int mul = 100;
            while (q < eol && isdigit((unsigned char)*q)) {
              if (mul > 0) { cs += (*q - '0') * mul; mul /= 10; }
              q++;
            }
          }
          if (q < eol && *q == ']') {
            q++;
            while (q < eol && *q == ' ') q++;
            lyrTime[lyrCount] = (uint32_t)mm * 60000UL + (uint32_t)ss * 1000UL + (uint32_t)cs;
            asciiCopyN(lyrText[lyrCount], 63, (const uint8_t *)q, (int)(eol - q));
            lyrCount++;
          }
        }
      }
    }
    p = eol;
  }
}

static void spotifyFetchLyrics() {
  if (WiFi.status() != WL_CONNECTED || spRawTitle.isEmpty()) return;
  String key = spRawTitle + "|" + spRawArtist;
  if (spLyrKey == key) return;
  spLyrKey = key;
  lyrCount = 0;
  lyrPrev[0] = 0; lyrNext[0] = 0;
  strcpy(lyrCur, "Mencari lirik...");

  String url = "https://lrclib.net/api/get?artist_name=" + urlEncode(spRawArtist) +
               "&track_name=" + urlEncode(spRawTitle);
  if (durMs >= 1000) url += "&duration=" + String(durMs / 1000);

  WiFiClientSecure tls; tls.setInsecure();
  HTTPClient http; http.setConnectTimeout(6000); http.setTimeout(6000);
  if (!http.begin(tls, url)) { strcpy(lyrCur, "Lirik tidak tersedia"); return; }
  http.useHTTP10(true);
  http.addHeader("User-Agent", "esp32-spotify-vinyl (personal device)");
  int code = http.GET();
  if (code == 200) {
    JsonDocument filter;
    filter["instrumental"] = true;
    filter["syncedLyrics"] = true;
    JsonDocument doc;
    if (!deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter))) {
      if (doc["instrumental"] | false) {
        strcpy(lyrCur, "Instrumental");
      } else {
        const char *sl = doc["syncedLyrics"] | "";
        parseSyncedLyrics(sl);
        if (lyrCount == 0) strcpy(lyrCur, "Lirik tidak tersedia");
      }
    } else {
      strcpy(lyrCur, "Lirik tidak tersedia");
    }
  } else {
    strcpy(lyrCur, "Lirik tidak tersedia");
  }
  http.end();
}

static void updateWifiLyrics(uint32_t livePos) {
  if (!wifiMode || dispMode != 2) return;
  if (!spRawTitle.isEmpty() && spLyrKey != (spRawTitle + "|" + spRawArtist)) {
    spotifyFetchLyrics();
  }
  if (lyrCount <= 0) return;
  uint32_t t = livePos + 350; // LYRIC_LEAD 0.35s agar pas dengan vokal
  int lo = 0, hi = lyrCount - 1, idx = -1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    if (lyrTime[mid] <= t) { idx = mid; lo = mid + 1; }
    else                   { hi = mid - 1; }
  }
  char oldCur[LYRLEN + 1];
  strcpy(oldCur, lyrCur);
  if (idx < 0) {
    lyrPrev[0] = 0;
    strcpy(lyrCur, "...");
    strncpy(lyrNext, lyrText[0], LYRLEN); lyrNext[LYRLEN] = 0;
  } else {
    if (idx > 0) { strncpy(lyrPrev, lyrText[idx - 1], LYRLEN); lyrPrev[LYRLEN] = 0; }
    else lyrPrev[0] = 0;
    strncpy(lyrCur, lyrText[idx], LYRLEN); lyrCur[LYRLEN] = 0;
    if (idx + 1 < lyrCount) { strncpy(lyrNext, lyrText[idx + 1], LYRLEN); lyrNext[LYRLEN] = 0; }
    else lyrNext[0] = 0;
  }
  if (strcmp(oldCur, lyrCur) != 0 && lyrCur[0]) lyrSlideY = 26.0f;
}

// --- Dekoder JPEG streaming: ROM TJpgDec membaca byte langsung dari stream TLS,
//     jadi cover 640px bisa diskalakan /4 ke 160px tanpa buffer besar di RAM. ---
struct SpStreamJpg { WiFiClientSecure *tls; Stream *s; int rem; uint32_t to; };
static UINT spJpgIn(JDEC *jd, BYTE *buff, UINT nbyte) {
  SpStreamJpg *r = (SpStreamJpg *)jd->device;
  if (r->rem == 0) return 0;
  if (r->rem > 0 && (int)nbyte > r->rem) nbyte = (UINT)r->rem;
  uint32_t got = 0, t0 = millis();
  uint8_t skip[64];
  while (got < nbyte) {
    int avail = r->s->available();
    if (avail <= 0) {
      if (!r->tls->connected()) break;    // EOF segera saat server menutup koneksi
      if (millis() - t0 > r->to) break;   // berhenti bila stream macet melebihi timeout
      delay(1);
      continue;
    }
    t0 = millis();
    uint32_t chunk = (uint32_t)min(avail, (int)(nbyte - got));
    if (buff) {
      got += r->s->readBytes(buff + got, chunk);
    } else {
      uint32_t want = min((uint32_t)sizeof(skip), chunk);
      got += r->s->readBytes(skip, want);
    }
  }
  if (r->rem > 0) r->rem -= (int)got;
  return got;
}

static bool spotifyRefresh() {
  if (spRefresh.isEmpty() || sizeof(SPOTIFY_CLIENT_ID) <= 1) return false;
  WiFiClientSecure tls; tls.setInsecure();
  HTTPClient http; http.setConnectTimeout(8000); http.setTimeout(8000);
  if (!http.begin(tls, "https://accounts.spotify.com/api/token")) return false;
  http.useHTTP10(true);   // pakai HTTP/1.0 supaya bebas chunked encoding di getStream()
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = "grant_type=refresh_token&refresh_token=" + spRefresh +
                "&client_id=" SPOTIFY_CLIENT_ID;
  int code = http.POST(body);
  bool ok = false;
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getStream())) {
      const char *at = doc["access_token"] | "";
      int ein = doc["expires_in"] | 3600;
      if (at[0]) {
        spAccess = at;
        spAccessExpMs = millis() + (uint32_t)(ein > 120 ? ein - 60 : 60) * 1000UL;
        ok = true;
      }
      const char *nr = doc["refresh_token"] | "";   // PKCE merotasi refresh token
      if (nr[0] && spRefresh != nr) { spRefresh = nr; spPrefs.putString("rt", spRefresh); }
    }
  }
  http.end();
  return ok;
}

static void spotifyFetchCover(const char *url, int width) {
  int scale = (width >= 320) ? 2 : (width >= 160) ? 1 : 0;  // 640->160, 300->150, 64->64
  WiFiClientSecure tls; tls.setInsecure();
  HTTPClient http; http.setConnectTimeout(8000); http.setTimeout(8000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(tls, url)) return;
  http.useHTTP10(true);   // pakai HTTP/1.0 supaya stream JPEG tidak terpotong chunked encoding
  int code = http.GET();
  if (code == 200) {
    for (auto &p : art) p = RGB565(24, 22, 24);   // netral untuk pinggir bila hasil < 160
    SpStreamJpg r{ &tls, http.getStreamPtr(), http.getSize(), 4000 };
    JDEC jd;
    jpgApplyLut = true;            // kalibrasi gamma/kontras ST7789 untuk cover langsung dari Spotify
    if (jd_prepare(&jd, spJpgIn, jpgWork, sizeof(jpgWork), &r) == JDR_OK) {
      if (jd_decomp(&jd, jpgOutFunc, (uint8_t)scale) == JDR_OK) {
        artId = ++spArtSeq;
        artHave = ART_CHUNKS;
        hostBgValid = false;   // biar warna latar dihitung ulang dari cover baru
      }
    }
    jpgApplyLut = false;
  }
  http.end();
}

static void spotifyPoll() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (spAccess.isEmpty() || millis() >= spAccessExpMs) {
    if (!spotifyRefresh()) return;
  }
  WiFiClientSecure tls; tls.setInsecure();
  HTTPClient http; http.setConnectTimeout(8000); http.setTimeout(8000);
  if (!http.begin(tls, "https://api.spotify.com/v1/me/player/currently-playing?market=from_token"))
    return;
  http.useHTTP10(true);   // pakai HTTP/1.0 agar JSON getStream() bersih tanpa chunked framing
  http.addHeader("Authorization", String("Bearer ") + spAccess);
  int code = http.GET();
  if (code == 200) {
    JsonDocument filter;   // ambil field penting saja -> lewati available_markets yg besar
    filter["is_playing"] = true;
    filter["progress_ms"] = true;
    filter["item"]["name"] = true;
    filter["item"]["duration_ms"] = true;
    filter["item"]["artists"][0]["name"] = true;
    filter["item"]["album"]["images"][0]["url"] = true;
    filter["item"]["album"]["images"][0]["width"] = true;
    JsonDocument doc;
    DeserializationError e =
        deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    if (!e && !doc["item"].isNull()) {
      playing = doc["is_playing"] | false;
      durMs   = doc["item"]["duration_ms"] | 0;
      posMs   = doc["progress_ms"] | 0;
      const char *tn = doc["item"]["name"] | "";
      const char *an = doc["item"]["artists"][0]["name"] | "";
      spRawTitle  = tn;
      spRawArtist = an;
      asciiCopy(sTitle,  (const uint8_t *)tn, strlen(tn));
      asciiCopy(sArtist, (const uint8_t *)an, strlen(an));
      lastNow = millis();
      posAnchorMs = lastNow;
      // Pilih cover terbesar -> skala pas ke 160 px
      const char *bestUrl = nullptr; int bestW = 0;
      for (JsonObject im : doc["item"]["album"]["images"].as<JsonArray>()) {
        int w = im["width"] | 0; const char *u = im["url"] | "";
        if (u[0] && w > bestW) { bestW = w; bestUrl = u; }
      }
      if (bestUrl && spLastCover != bestUrl) {
        spLastCover = bestUrl;
        http.end();                 // tutup dulu, buka koneksi baru untuk gambar
        spotifyFetchCover(bestUrl, bestW);
        return;
      }
    }
  } else if (code == 204) {
    playing = false;                // tak ada yang diputar; biarkan "alive" jadi false
  } else if (code == 401) {
    spAccess = "";                  // paksa refresh di poll berikutnya
  } else if (code == 403) {
    if (!spWarned403) {
      spWarned403 = true;           // akun gratis / scope kurang -> currently-playing ditolak
      Serial.println("[spotify] HTTP 403: butuh akun Premium & email terdaftar di Spotify Dashboard");
    }
  }
  http.end();
}

static void radioToWifi() {
#if USE_BLE
  BLEDevice::deinit(true);          // bebaskan RAM BLE untuk WiFi+TLS
#endif
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);   // C3 SuperMini: TX penuh bikin gagal asosiasi
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);                 // matikan sleep saat proses sambung, aktifkan setelah terhubung
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiMode = true;
  lastActiveMs = millis();          // jangan langsung redup saat baru mulai nyambung WiFi
  spLastPollMs = 0;                 // poll secepatnya begitu WiFi nyambung
  if (!userPickedMode) dispMode = (WIFI_MODE_DEFAULT <= 2) ? WIFI_MODE_DEFAULT : 0; // tombol menang bila sudah dipakai
}

static void wifiSourceLoop() {
  // Switch SATU ARAH (BLE -> WiFi). Setelah BLEDevice::deinit(true), BLE tidak
  // bisa dihidupkan ulang tanpa reboot. Untuk kembali ke mode PC/BLE: reboot board.
  static bool wifiPsEnabled = false;
  if (WiFi.status() != WL_CONNECTED) {
    wifiPsEnabled = false;
    return;
  }
  if (!wifiPsEnabled) {
    WiFi.setSleep(true);                // Modem Sleep (WIFI_PS_MIN_MODEM): hemat >50% daya WiFi
    wifiPsEnabled = true;
  }
  uint32_t pollGap = spWarned403 ? 30000UL : (uint32_t)SPOTIFY_POLL_MS;
  if (spLastPollMs == 0 || millis() - spLastPollMs >= pollGap) {
    spotifyPoll();
    spLastPollMs = millis();        // hitung jeda setelah poll+cover selesai
  }
}

static void maintainSource() {
  if (!wifiMode) {
#if USE_BLE
    uint8_t conns = bleConns;
#else
    uint8_t conns = 0;
#endif
    // Tunggu BLE_IDLE_TO_WIFI_MS sejak boot DAN sejak paket BLE terakhir agar PC sempat nyambung
    bool bleIdle   = (conns == 0) && (millis() > BLE_IDLE_TO_WIFI_MS)
                     && (!lastNow || millis() - lastNow > BLE_IDLE_TO_WIFI_MS);
    bool haveCreds = (sizeof(SPOTIFY_CLIENT_ID) > 1) && !spRefresh.isEmpty();
    if (bleIdle && haveCreds) radioToWifi();
  } else {
    wifiSourceLoop();
  }
}
#endif  // USE_WIFI

// ---------------------------------------------------------- tabel
static void buildTables() {
  for (int i = 0; i < 256; i++) {
    shade[i] = RGB565(i, i, min(255, i + i / 8));
    // LUT warna ST7789 yang sama dengan desk_agent.py (bright 1.06, contrast 1.09, gamma 1.45, wcap 237)
    float v = ((i * 1.06f) - 128.0f) * 1.09f + 128.0f;
    if (v < 0.0f) v = 0.0f; else if (v > 255.0f) v = 255.0f;
    int lv = (int)(powf(v / 255.0f, 1.45f) * 237.0f + 0.5f);
    panelLut[i] = (uint8_t)constrain(lv, 0, 255);
  }
  for (int i = 0; i < NA; i++) {
    float a = i * TWO_PI / NA - HALF_PI;
    COS[i] = (int16_t)(cosf(a) * 1024);
    SIN[i] = (int16_t)(sinf(a) * 1024);
  }
  for (int i = 0, r = 0; i <= RD * RD; i++) {
    while ((r + 1) * (r + 1) <= i) r++;
    isq[i] = (uint8_t)r;
  }
  for (int r = 0; r <= RD; r++) {
    if (r < RL + 3 || r == 68 || r == 92 || r >= RD - 3) grooveKind[r] = 2;
    else if (r & 1)                                      grooveKind[r] = 1;
    else                                                 grooveKind[r] = 0;
  }
  for (int y = 0; y < SH; y++) {
    int dy = y - C;
    rowHW[y] = dy * dy <= RD * RD ? (int16_t)sqrtf((float)(RD * RD - dy * dy)) : -1;
  }

  const float cs2 = cosf(2.0f * -0.8f);
  const float sn2 = sinf(2.0f * -0.8f);
  for (int vy = 0; vy < VFX_H; vy++) {
    int dy = (vy * 4 + 2) - C;
    for (int vx = 0; vx < VFX_W; vx++) {
      int dx = (vx * 4 + 2) - C;
      int r2 = dx * dx + dy * dy;
      uint8_t sh = 0;
      if (r2 >= RL * RL && r2 <= RD * RD) {
        float t = ((dx * dx - dy * dy) * cs2 + 2.0f * dx * dy * sn2) / (float)r2;
        if (t > 0.08f) {
          float s = (t - 0.08f) / 0.92f;
          if (s > 1.0f) s = 1.0f;
          float ss = s * s * (3.0f - 2.0f * s);
          int lvl = (int)(ss * 54.0f + 0.5f);
          if (lvl >= 1) sh = (uint8_t)min(lvl, 56);
        }
      }
      sheenMap[vy * VFX_W + vx] = sh;
    }
  }
}

static inline uint16_t addSheenDither(uint16_t px, uint8_t lvl, uint32_t dith) {
  uint32_t r = (px >> 11) & 0x1F;
  uint32_t g = (px >> 5)  & 0x3F;
  uint32_t b = px & 0x1F;
  r += ((31 - r) * lvl + dith) >> 8;
  g += ((63 - g) * lvl + dith) >> 8;
  b += ((31 - b) * lvl + dith) >> 8;
  if (r > 31) r = 31;
  if (g > 63) g = 63;
  if (b > 31) b = 31;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

// ---------------------------------------------------------- mode 0: vinyl
static void drawCabinetBgBand() {
  int y1 = bandY0 + BAND_H;
  for (int y = bandY0; y < y1; y++) {
    int wave = (y & 7) < 3 ? 2 : 0;
    uint16_t col = RGB565(24 + wave, 15 + wave, 10);
    uint16_t *row = bandBuf + (y - bandY0) * SW;
    for (int x = 0; x < SW; x++) row[x] = col;
  }
  gfx->drawRect(0, 0, SW, SH, RGB565(72, 46, 26));
  gfx->drawRect(1, 1, SW - 2, SH - 2, RGB565(45, 28, 16));
  const int pts[4][2] = {{11, 11}, {SW - 12, 11}, {11, SH - 12}, {SW - 12, SH - 12}};
  for (int i = 0; i < 4; i++) {
    gfx->fillCircle(pts[i][0], pts[i][1], 4, RGB565(130, 96, 48));
    gfx->fillCircle(pts[i][0], pts[i][1], 2, RGB565(78, 56, 28));
  }
}

// Sampling bilinear cepat 2x2 (4-bit fraksi) agar cover piringan berputar halus tidak pecah
static inline uint16_t sampleArtBilinear(int32_t u, int32_t v) {
  int32_t x0 = u >> 16;
  int32_t y0 = v >> 16;
  if ((uint32_t)x0 >= ART || (uint32_t)y0 >= ART) return 0;
  int32_t x1 = (x0 + 1 < ART) ? (x0 + 1) : x0;
  int32_t y1 = (y0 + 1 < ART) ? (y0 + 1) : y0;
  uint32_t fx = (uint32_t)((u >> 12) & 0xF);
  uint32_t fy = (uint32_t)((v >> 12) & 0xF);
  uint32_t w00 = (16 - fx) * (16 - fy);
  uint32_t w10 = fx * (16 - fy);
  uint32_t w01 = (16 - fx) * fy;
  uint32_t w11 = fx * fy;
  uint16_t c00 = art[y0 * ART + x0];
  uint16_t c10 = art[y0 * ART + x1];
  uint16_t c01 = art[y1 * ART + x0];
  uint16_t c11 = art[y1 * ART + x1];
  uint32_t r = ((c00 >> 11) * w00 + (c10 >> 11) * w10 + (c01 >> 11) * w01 + (c11 >> 11) * w11 + 128) >> 8;
  uint32_t g = (((c00 >> 5) & 0x3F) * w00 + ((c10 >> 5) & 0x3F) * w10 + ((c01 >> 5) & 0x3F) * w01 + ((c11 >> 5) & 0x3F) * w11 + 128) >> 8;
  uint32_t b = ((c00 & 0x1F) * w00 + (c10 & 0x1F) * w10 + (c01 & 0x1F) * w01 + (c11 & 0x1F) * w11 + 128) >> 8;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static void drawDiscBand(float ang) {
  const bool have = artHave > 0;
  const float scale = (float)ART / (2.0f * (float)RD);
  const int32_t c = (int32_t)(cosf(ang) * scale * 65536.0f);
  const int32_t s = (int32_t)(sinf(ang) * scale * 65536.0f);

  const uint16_t colLabelBg   = RGB565(214, 190, 148);
  const uint16_t colLabelRing = RGB565(142, 40, 36);
  const uint16_t colLabelEdge = RGB565(22, 16, 12);
  const uint16_t colSpindle   = RGB565(185, 185, 190);

  const int rLabelSq = RL * RL;
  const int rRingOut = (RL - 2) * (RL - 2);
  const int rRingIn  = (RL - 4) * (RL - 4);
  const int rEdgeSq  = (RL - 1) * (RL - 1);

  int y1 = bandY0 + BAND_H;
  for (int y = bandY0; y < y1; y++) {
    int hw = rowHW[y];
    if (hw < 0) continue;
    int dy = y - C, dx = -hw;
    uint16_t *row = bandBuf + (y - bandY0) * SW + C;
    const uint8_t *shRow = sheenMap + (y >> 2) * VFX_W;
    const uint8_t *bRow = bayer4 + ((y & 3) << 2);

    int32_t u = dx * c + dy * s + ((ART / 2) << 16);
    int32_t v = -dx * s + dy * c + ((ART / 2) << 16);
    int32_t r2 = dx * dx + dy * dy;

    for (; dx <= hw; dx++, u += c, v -= s, r2 += 2 * dx - 1) {
      if (r2 < rLabelSq) {
        uint16_t px;
        if (r2 < 16)             px = 0;
        else if (r2 < 36)        px = colSpindle;
        else if (r2 >= rEdgeSq)  px = colLabelEdge;
        else if (r2 >= rRingIn && r2 <= rRingOut) px = colLabelRing;
        else                     px = colLabelBg;
        row[dx] = px;
      } else {
        int r = isq[r2 > RD * RD ? RD * RD : r2];
        uint8_t gk = grooveKind[r];
        uint8_t sh = shRow[(dx + C) >> 2];
        if (have) {
          uint16_t px = sampleArtBilinear(u, v);
          if (gk == 1)      px = px - ((px >> 3) & 0x18E3);
          else if (gk == 2) px = (px >> 1) & 0x7BEF;
          if (sh > 0 && sheenGain > 0) {
            uint32_t lvl = ((uint32_t)sh * sheenGain) >> 6;
            if (lvl) {
              if (lvl > 191) lvl = 191;
              uint32_t dith = (uint32_t)bRow[(dx + C) & 3] << 4;
              px = addSheenDither(px, (uint8_t)lvl, dith);
            }
          }
          row[dx] = px;
        } else {
          int b = (gk == 2) ? 8 : (gk == 1 ? 15 : 20);
          if (sh > 0 && sheenGain > 0) b += (int)(((uint32_t)sh * sheenGain) >> 6);
          if (b > 255) b = 255;
          row[dx] = shade[b];
        }
      }
    }
  }
}

static void drawProgressBand(uint32_t livePos, uint32_t dur) {
  if (dur < 1000) return;
  int n = (int)((uint64_t)livePos * NA / dur);
  if (n > NA) n = NA;
  const uint16_t colDone = RGB565(246, 146, 38);
  const uint16_t colRest = RGB565(36, 32, 30);
  const uint16_t colEdge = RGB565(18, 14, 12);
  for (int k = 0; k < NA; k++) {
    uint16_t col = (k < n) ? colDone : colRest;
    int cs = COS[k], sn = SIN[k];
    // Garis pemisah gelap 1px di dalam cincin (RD - 3)
    {
      int y = C + ((sn * (RD - 3)) >> 10);
      int ry = y - bandY0;
      if ((unsigned)ry < BAND_H) {
        int x = C + ((cs * (RD - 3)) >> 10);
        if ((unsigned)x < SW) bandBuf[ry * SW + x] = colEdge;
      }
    }
    // Cincin progres solid 3px (RD - 2 .. RD) dengan 720 titik rapat (nol bolong)
    for (int r = RD - 2; r <= RD; r++) {
      int y = C + ((sn * r) >> 10);
      int ry = y - bandY0;
      if ((unsigned)ry < BAND_H) {
        int x = C + ((cs * r) >> 10);
        if ((unsigned)x < SW) bandBuf[ry * SW + x] = col;
      }
    }
  }
}

static void drawThickLine(int x0, int y0, int x1, int y1, int halfW, uint16_t col) {
  int dx = abs(x1 - x0), dy = abs(y1 - y0);
  if (dx >= dy) {
    for (int o = -halfW; o <= halfW; o++) gfx->drawLine(x0, y0 + o, x1, y1 + o, col);
  } else {
    for (int o = -halfW; o <= halfW; o++) gfx->drawLine(x0 + o, y0, x1 + o, y1, col);
  }
}

static void drawTonearm(float armAng) {
  const int PX = 214, PY = 26;
  const float L1 = 84.0f, L2 = 34.0f;
  float ca = cosf(armAng), sa = sinf(armAng);
  float bendAng = armAng + 0.28f;
  float cb = cosf(bendAng), sb = sinf(bendAng);

  int cwX = PX - (int)(ca * 14.0f), cwY = PY - (int)(sa * 14.0f);
  int ex = PX + (int)(ca * L1), ey = PY + (int)(sa * L1);
  int tx = ex + (int)(cb * L2), ty = ey + (int)(sb * L2);

  gfx->fillCircle(231, 134, 4, RGB565(90, 72, 42));
  gfx->drawCircle(231, 134, 4, RGB565(175, 140, 78));

  const uint16_t colShadow = RGB565(18, 14, 12);
  drawThickLine(PX + 3, PY + 4, ex + 3, ey + 4, 2, colShadow);
  drawThickLine(ex + 3, ey + 4, tx + 3, ty + 4, 2, colShadow);
  gfx->fillCircle(tx + 3, ty + 4, 6, colShadow);

  gfx->fillCircle(PX, PY, 15, RGB565(36, 26, 18));
  gfx->drawCircle(PX, PY, 15, RGB565(150, 114, 58));
  gfx->fillCircle(PX, PY, 11, RGB565(75, 64, 52));
  gfx->drawCircle(PX, PY, 11, RGB565(185, 162, 118));

  drawThickLine(PX, PY, cwX, cwY, 3, RGB565(95, 92, 88));
  gfx->fillCircle(cwX, cwY, 4, RGB565(150, 145, 138));

  drawThickLine(PX, PY, ex, ey, 2, RGB565(96, 94, 92));
  drawThickLine(ex, ey, tx, ty, 2, RGB565(96, 94, 92));
  gfx->drawLine(PX, PY, ex, ey, RGB565(228, 226, 222));
  gfx->drawLine(ex, ey, tx, ty, RGB565(228, 226, 222));
  gfx->drawLine(PX - 1, PY, ex - 1, ey, RGB565(190, 188, 184));

  gfx->fillCircle(PX, PY, 6, RGB565(165, 162, 158));
  gfx->fillCircle(PX - 1, PY - 1, 3, RGB565(235, 232, 225));

  int hx0 = ex + (int)(cb * (L2 - 11.0f));
  int hy0 = ey + (int)(sb * (L2 - 11.0f));
  drawThickLine(hx0, hy0, tx, ty, 4, RGB565(42, 18, 16));
  drawThickLine(hx0, hy0, tx, ty, 3, RGB565(168, 36, 34));
  gfx->drawLine(hx0, hy0, tx, ty, RGB565(225, 86, 76));
  int lx = tx + (int)(sb * 7.0f), ly = ty - (int)(cb * 7.0f);
  gfx->drawLine(tx, ty, lx, ly, RGB565(210, 205, 195));
  gfx->fillCircle(tx, ty, 2, RGB565(240, 236, 225));
}

static void drawCenterLabelText(bool alive) {
  gfx->setTextSize(1);
  if (!alive) {
    const char *t1 = "SIAP", *t2 = "PUTAR";
    gfx->setTextColor(RGB565(45, 28, 18));
    gfx->setCursor(C - (int)strlen(t1) * 3, C - 22); gfx->print(t1);
    gfx->setTextColor(RGB565(120, 42, 34));
    gfx->setCursor(C - (int)strlen(t2) * 3, C + 14); gfx->print(t2);
    return;
  }
  auto drawCentered = [](const char *s, int y, int maxch, uint16_t col) {
    char win[16];
    int len = strlen(s);
    if (len == 0) return;
    if (len <= maxch) strcpy(win, s);
    else {
      int off = (millis() / 400) % (len + 3);
      for (int k = 0; k < maxch; k++) win[k] = (off + k < len) ? s[off + k] : ' ';
      win[maxch] = 0;
    }
    gfx->setTextColor(col);
    gfx->setCursor(C - (int)strlen(win) * 3, y);
    gfx->print(win);
  };
  drawCentered(sTitle,  C - 22, 10, RGB565(32, 20, 14));
  drawCentered(sArtist, C + 14, 10, RGB565(115, 42, 34));
}

// ---------------------------------------------------------- helper teks & warna
static void fmtTime(uint32_t ms, char *out) {
  int s = (int)(ms / 1000); int m = s / 60; s %= 60; if (m > 99) m = 99;
  int i = 0;
  if (m >= 10) out[i++] = '0' + (m / 10);
  out[i++] = '0' + (m % 10);
  out[i++] = ':';
  out[i++] = '0' + (s / 10);
  out[i++] = '0' + (s % 10);
  out[i] = 0;
}

static void drawScrollTextLeft(const char *s, int x, int y, int maxch, char *win, uint16_t col) {
  int len = strlen(s);
  if (len == 0) return;
  if (len <= maxch) {
    strncpy(win, s, maxch); win[maxch] = 0;
  } else {
    int off = (millis() / 380) % (len + 4);
    for (int k = 0; k < maxch; k++) win[k] = (off + k < len) ? s[off + k] : ' ';
    win[maxch] = 0;
  }
  gfx->setTextColor(col);
  gfx->setCursor(x, y);
  gfx->print(win);
}

static void getCoverTint(uint8_t &tr, uint8_t &tg, uint8_t &tb, bool vivid) {
  if (vivid && hostBgValid) {
    tr = hostBgR; tg = hostBgG; tb = hostBgB;
    return;
  }
  if (artHave == 0) { tr = 72; tg = 22; tb = 115; return; }
  uint64_t sr = 0, sg = 0, sb = 0, sw = 0;
  for (int y = 6; y < ART - 6; y += 6) {
    const uint16_t *row = art + y * ART;
    for (int x = 6; x < ART - 6; x += 6) {
      uint16_t p = row[x];
      int r = ((p >> 11) & 0x1F) * 255 / 31;
      int g = ((p >> 5)  & 0x3F) * 255 / 63;
      int b = (p & 0x1F) * 255 / 31;
      int mx = max(r, max(g, b)), mn = min(r, min(g, b));
      int sat = mx - mn;
      if (mx < 35 || mn > 225) continue;
      uint32_t w = (uint32_t)(sat * sat) + 8;
      sr += (uint64_t)r * w; sg += (uint64_t)g * w; sb += (uint64_t)b * w; sw += w;
    }
  }
  if (sw == 0) { tr = 72; tg = 22; tb = 115; return; }
  int r = (int)(sr / sw), g = (int)(sg / sw), b = (int)(sb / sw);
  int mx = max(r, max(g, b));
  int targetMax = vivid ? 132 : 108;
  if (mx > 0) { r = r * targetMax / mx; g = g * targetMax / mx; b = b * targetMax / mx; }
  tr = (uint8_t)constrain(r, 14, 150);
  tg = (uint8_t)constrain(g, 14, 140);
  tb = (uint8_t)constrain(b, 14, 160);
}

static uint16_t blendColor(uint8_t br, uint8_t bg, uint8_t bb, uint8_t tr, uint8_t tg, uint8_t tb, int pct) {
  int r = br + (((int)tr - (int)br) * pct) / 100;
  int g = bg + (((int)tg - (int)bg) * pct) / 100;
  int b = bb + (((int)tb - (int)bb) * pct) / 100;
  return RGB565(constrain(r, 0, 255), constrain(g, 0, 255), constrain(b, 0, 255));
}

static void fillGradBand(int yStart, int yEnd, int r0, int g0, int b0, int r1, int g1, int b1) {
  int a = max(bandY0, yStart);
  int z = min(bandY0 + BAND_H, yEnd);
  int span = max(1, yEnd - yStart);
  for (int y = a; y < z; y++) {
    int t = ((y - yStart) * 256) / span;
    int r8 = r0 + ((r1 - r0) * t >> 8);
    int g8 = g0 + ((g1 - g0) * t >> 8);
    int b8 = b0 + ((b1 - b0) * t >> 8);
    const uint8_t *bRow = bayer4 + ((y & 3) << 2);
    uint16_t *row = bandBuf + (y - bandY0) * SW;
    for (int x = 0; x < SW; x++) {
      int d = bRow[x & 3];
      int r5 = min(31, (r8 * 31 + d * 16) >> 8);
      int g6 = min(63, (g8 * 63 + d * 16) >> 8);
      int b5 = min(31, (b8 * 31 + d * 16) >> 8);
      row[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    }
  }
}

// ---------------------------------------------------------- mode 1: album Spotify
static void drawAlbumBand(bool alive, uint32_t livePos, uint32_t dur, uint8_t topR, uint8_t topG, uint8_t topB) {
  fillGradBand(0, SH, topR, topG, topB, 16, 16, 18);

  const int CS = 126, CX0 = (SW - CS) / 2, CY0 = 10, CR = 6;
  gfx->fillRoundRect(CX0 + 2, CY0 + 3, CS, CS, CR, RGB565(10, 10, 12));

  if (artHave > 0) {
    const uint32_t step = ((uint32_t)ART << 16) / CS;
    int dy0 = max(0, bandY0 - CY0);
    int dy1 = min(CS, bandY0 + BAND_H - CY0);
    for (int dy = dy0; dy < dy1; dy++) {
      int sy = min(ART - 1, (int)((dy * step) >> 16));
      const uint16_t *srcRow = art + sy * ART;
      uint16_t *dstRow = bandBuf + (CY0 + dy - bandY0) * SW + CX0;
      int inset = 0;
      if (dy < CR) { int ry = CR - dy; inset = CR - (int)sqrtf((float)(CR * CR - ry * ry)); }
      else if (dy >= CS - CR) { int ry = dy - (CS - 1 - CR); inset = CR - (int)sqrtf((float)(CR * CR - ry * ry)); }
      uint32_t ux = inset * step;
      for (int dx = inset; dx < CS - inset; dx++, ux += step) {
        int sx = min(ART - 1, (int)(ux >> 16));
        dstRow[dx] = srcRow[sx];
      }
    }
  } else {
    gfx->fillRoundRect(CX0, CY0, CS, CS, CR, RGB565(36, 36, 42));
    gfx->setTextSize(1);
    gfx->setTextColor(RGB565(140, 140, 150));
    gfx->setCursor(CX0 + CS / 2 - 24, CY0 + CS / 2 - 3);
    gfx->print("NO COVER");
  }

  char win[36];
  const int M = 18;
  gfx->setTextSize(2);
  drawScrollTextLeft(alive ? sTitle : "Siap Putar", M, 145, 14, win, RGB565(248, 248, 250));
  gfx->setTextSize(1);
  drawScrollTextLeft(alive ? sArtist : "Menunggu lagu...", M, 165, 29, win, RGB565(178, 178, 188));

  const int GX = SW - M - 9, GY = 157;
  gfx->fillCircle(GX, GY, 8, RGB565(30, 215, 96));
  gfx->drawLine(GX - 4, GY,     GX - 1, GY + 3, RGB565(16, 18, 18));
  gfx->drawLine(GX - 4, GY + 1, GX - 1, GY + 4, RGB565(16, 18, 18));
  gfx->drawLine(GX - 1, GY + 3, GX + 4, GY - 2, RGB565(16, 18, 18));
  gfx->drawLine(GX - 1, GY + 4, GX + 4, GY - 1, RGB565(16, 18, 18));

  const int barY = 181, bx0 = M, bx1 = SW - M, bw = bx1 - bx0;
  gfx->fillRect(bx0, barY, bw, 2, RGB565(74, 74, 82));
  if (dur >= 1000) {
    int fw = constrain((int)((uint64_t)livePos * bw / dur), 0, bw);
    gfx->fillRect(bx0, barY, fw, 2, RGB565(245, 245, 248));
    gfx->fillCircle(bx0 + fw, barY + 1, 3, RGB565(250, 250, 252));
    char te[8], td[8]; fmtTime(livePos, te); fmtTime(dur, td);
    gfx->setTextSize(1); gfx->setTextColor(RGB565(165, 165, 175));
    gfx->setCursor(bx0, barY + 6); gfx->print(te);
    gfx->setCursor(bx1 - (int)strlen(td) * 6, barY + 6); gfx->print(td);
  }

  const int CYB = 215;
  const uint16_t colIcon = RGB565(236, 236, 242), colDim = RGB565(155, 155, 165);
  gfx->fillCircle(C, CYB, 14, RGB565(248, 248, 252));
  if (alive && playing) {
    gfx->fillRect(C - 5, CYB - 6, 3, 12, RGB565(16, 16, 18));
    gfx->fillRect(C + 2, CYB - 6, 3, 12, RGB565(16, 16, 18));
  } else {
    gfx->fillTriangle(C - 4, CYB - 6, C - 4, CYB + 6, C + 6, CYB, RGB565(16, 16, 18));
  }
  const int PX = C - 44, NX = C + 44, SX = 34, RX = SW - 34;
  gfx->fillRect(PX - 7, CYB - 6, 2, 12, colIcon);
  gfx->fillTriangle(PX + 5, CYB - 6, PX + 5, CYB + 6, PX - 5, CYB, colIcon);
  gfx->fillTriangle(NX - 5, CYB - 6, NX - 5, CYB + 6, NX + 5, CYB, colIcon);
  gfx->fillRect(NX + 5, CYB - 6, 2, 12, colIcon);
  gfx->drawLine(SX - 6, CYB - 4, SX + 6, CYB + 4, colDim);
  gfx->drawLine(SX - 6, CYB + 4, SX + 6, CYB - 4, colDim);
  gfx->drawRoundRect(RX - 7, CYB - 5, 14, 10, 3, colDim);
}

// ---------------------------------------------------------- mode 2: lirik Spotify
static int drawWrappedLyrics(const char *s, int x, int y, int maxCols, int maxLines, int lineH, int textSize, uint16_t col, int clipMaxY) {
  if (!s || !s[0]) return y;
  gfx->setTextSize(textSize);
  gfx->setTextColor(col);
  int len = strlen(s), pos = 0, drawn = 0;
  char line[40];
  while (pos < len && drawn < maxLines) {
    while (pos < len && s[pos] == ' ') pos++;
    if (pos >= len) break;
    int take = min(maxCols, len - pos);
    if (pos + take < len && s[pos + take] != ' ') {
      int sp = take;
      while (sp > 0 && s[pos + sp] != ' ') sp--;
      if (sp > 0) take = sp;
    }
    int n = min(take, (int)sizeof(line) - 1);
    memcpy(line, s + pos, n); line[n] = 0;
    while (n > 0 && line[n - 1] == ' ') line[--n] = 0;
    if (y >= 4 && y + (textSize * 8) <= clipMaxY) {
      gfx->setCursor(x, y);
      gfx->print(line);
    }
    y += lineH; pos += take; drawn++;
  }
  return y;
}

static void drawLyricsBand(bool alive, uint32_t livePos, uint32_t dur, int bgR, int bgG, int bgB, int slideOff) {
  const int BAR_TOP = 182;
  int botR = bgR * 76 / 100, botG = bgG * 76 / 100, botB = bgB * 76 / 100;
  fillGradBand(0, BAR_TOP, bgR, bgG, bgB, botR, botG, botB);

  const int M = 14;
  uint16_t colPrev = blendColor(bgR, bgG, bgB, 255, 255, 255, 45);
  uint16_t colCur  = RGB565(252, 252, 255);
  uint16_t colNext = blendColor(bgR, bgG, bgB, 255, 255, 255, 75);

  if (!alive) {
    drawWrappedLyrics("Menunggu lagu...", M, 76, 17, 2, 20, 2, colCur, BAR_TOP - 4);
  } else {
    drawWrappedLyrics(lyrPrev, M, 8 + slideOff, 34, 2, 11, 1, colPrev, BAR_TOP - 4);
    const char *curTxt = lyrCur[0] ? lyrCur : sTitle;
    int nextY = drawWrappedLyrics(curTxt, M, 42 + slideOff, 17, 4, 20, 2, colCur, BAR_TOP - 4);
    if (nextY < 114 + slideOff) nextY = 114 + slideOff;
    drawWrappedLyrics(lyrNext, M, nextY + 5, 34, 3, 11, 1, colNext, BAR_TOP - 4);
  }

  // Bar gelap bawah (y = 182..239)
  int a = max(bandY0, BAR_TOP), z = min(bandY0 + BAND_H, SH);
  for (int y = a; y < z; y++) {
    uint16_t col = (y == BAR_TOP) ? RGB565(34, 34, 38) : RGB565(12, 12, 14);
    uint16_t *row = bandBuf + (y - bandY0) * SW;
    for (int x = 0; x < SW; x++) row[x] = col;
  }

  char titleWin[38];
  gfx->setTextSize(1);
  if (alive && sTitle[0]) {
    char titleFull[124];
    if (sArtist[0]) snprintf(titleFull, sizeof(titleFull), "%s - %s", sTitle, sArtist);
    else            snprintf(titleFull, sizeof(titleFull), "%s", sTitle);
    drawScrollTextLeft(titleFull, 10, BAR_TOP + 5, 36, titleWin, RGB565(238, 238, 245));
  } else {
    drawScrollTextLeft("Spotify Lyrics", 10, BAR_TOP + 5, 36, titleWin, RGB565(150, 150, 160));
  }

  const int barY = BAR_TOP + 18, bx0 = 38, bx1 = SW - 38, bw = bx1 - bx0;
  gfx->fillRect(bx0, barY, bw, 2, RGB565(64, 64, 70));
  if (dur >= 1000) {
    int fw = constrain((int)((uint64_t)livePos * bw / dur), 0, bw);
    gfx->fillRect(bx0, barY, fw, 2, RGB565(242, 242, 248));
    gfx->fillCircle(bx0 + fw, barY + 1, 2, RGB565(252, 252, 255));
    char te[8], td[8]; fmtTime(livePos, te); fmtTime(dur, td);
    gfx->setTextSize(1); gfx->setTextColor(RGB565(150, 150, 160));
    gfx->setCursor(8, barY - 2); gfx->print(te);
    gfx->setCursor(SW - 8 - (int)strlen(td) * 6, barY - 2); gfx->print(td);
  }

  const int CYB = BAR_TOP + 40;
  const uint16_t colIcon = RGB565(236, 236, 242), colDim = RGB565(145, 145, 155);
  gfx->fillCircle(C, CYB, 11, RGB565(248, 248, 252));
  if (alive && playing) {
    gfx->fillRect(C - 4, CYB - 5, 3, 10, RGB565(14, 14, 16));
    gfx->fillRect(C + 1, CYB - 5, 3, 10, RGB565(14, 14, 16));
  } else {
    gfx->fillTriangle(C - 3, CYB - 5, C - 3, CYB + 5, C + 5, CYB, RGB565(14, 14, 16));
  }
  const int PX = C - 36, NX = C + 36, SX = 34, RX = SW - 34;
  gfx->fillRect(PX - 6, CYB - 5, 2, 10, colIcon);
  gfx->fillTriangle(PX + 4, CYB - 5, PX + 4, CYB + 5, PX - 4, CYB, colIcon);
  gfx->fillTriangle(NX - 4, CYB - 5, NX - 4, CYB + 5, NX + 4, CYB, colIcon);
  gfx->fillRect(NX + 4, CYB - 5, 2, 10, colIcon);
  gfx->drawLine(SX - 5, CYB - 3, SX + 5, CYB + 3, colDim);
  gfx->drawLine(SX - 5, CYB + 3, SX + 5, CYB - 3, colDim);
  gfx->drawRoundRect(RX - 6, CYB - 4, 12, 8, 2, colDim);
}

// Deklarasi awal agar bisa dipanggil di dalam smartSleep()
static void pollButton();

// Jeda hemat daya sambil tetap cepat merespons tombol & paket BLE/Serial (tiap 20 ms)
static void smartSleep(uint32_t totalMs) {
  uint32_t t0 = millis();
  uint32_t snapNow = lastNow;
  uint32_t snapActive = lastActiveMs;
  bool snapSleep = manualSleep;
  float snapSlide = lyrSlideY;
  uint8_t snapMode = dispMode;
  bool snapPlay = playing;
  while (millis() - t0 < totalMs) {
    delay(20);
    pollButton();
    pollSerial();
#if USE_BLE
    pollBle();
#endif
    // Langsung bangun kalau tombol ditekan, lagu/lirik/mode berubah, atau Play/Pause
    if (lyrSlideY > snapSlide + 1.0f || dispMode != snapMode || playing != snapPlay ||
        lastNow != snapNow || lastActiveMs != snapActive || manualSleep != snapSleep) {
      break;
    }
  }
}

static void setPowerState(bool needFastCpu, uint8_t targetBlk) {
  (void)needFastCpu;
  // Tidurkan chip panel ST7789 (DISPOFF + SLPIN -> <0.1 mA) saat layar mati total
  if (targetBlk == 0) {
    if (curAppliedBlk != 0) {
      curAppliedBlk = 0;
      analogWrite(PIN_BLK, 0);
    }
    if (!panelAsleep) {
      bus->beginWrite();
      bus->writeCommand(ST7789_DISPOFF);
      bus->writeCommand(ST7789_SLPIN);
      bus->endWrite();
      panelAsleep = true;
    }
    return;
  }
  if (panelAsleep) {
    bus->beginWrite();
    bus->writeCommand(ST7789_SLPOUT);
    bus->endWrite();
    delay(120);
    bus->beginWrite();
    bus->writeCommand(ST7789_DISPON);
    bus->endWrite();
    panelAsleep = false;
  }
  if (targetBlk != curAppliedBlk) {
    curAppliedBlk = targetBlk;
    analogWrite(PIN_BLK, targetBlk);
  }
}

// ---------------------------------------------------------- utama
void setup() {
  Serial.begin(SERIAL_BAUD);
  Serial.setRxBufferSize(4096);

#if USE_BLE
  bleBegin();
#endif
#if USE_WIFI
  spPrefs.begin("spotify", false);
  // Jika refresh token di secrets.h berubah, perbarui NVS agar token lama tidak menang
  {
    String cfgTok = SPOTIFY_REFRESH_TOKEN;
    String seed   = spPrefs.getString("seed", "");
    if (cfgTok.length() && cfgTok != seed) {
      spRefresh = cfgTok;
      spPrefs.putString("rt", cfgTok);
      spPrefs.putString("seed", cfgTok);
    } else {
      spRefresh = spPrefs.getString("rt", cfgTok);
      if (spRefresh.isEmpty()) spRefresh = cfgTok;
    }
  }
#endif

  pinMode(PIN_BTN, INPUT_PULLUP);   // tombol ganti mode di GPIO7
  pinMode(PIN_BLK, OUTPUT);
  analogWriteFrequency(PIN_BLK, 5000);
  curAppliedBlk = userBrightness;
  analogWrite(PIN_BLK, userBrightness);
  lastActiveMs = millis();

  buildTables();
  panel->begin(SPI_HZ);
}

static void sendModeToHost(uint8_t m) {
  uint8_t frame[8] = { SYNC0, SYNC1, 4, 0, 'M', 'D', 1, m };
  Serial.write(frame, sizeof(frame));
#if USE_BLE
  bool inWifi = false;
#if USE_WIFI
  inWifi = wifiMode;
#endif
  if (!inWifi && bleTxChar && bleConns > 0) {
    bleTxChar->setValue(frame, sizeof(frame));
    bleTxChar->notify();
  }
#endif
}

// Tombol GPIO7:
//   - Klik singkat: bangunkan layar (jika tidur), atau ganti mode (vinyl -> album -> lyrics)
//   - Tahan 0.8 detik: matikan / nyalakan layar manual (hemat baterai instan)
#define BTN_DEBOUNCE_MS 20
#define BTN_LONG_MS     800
static void pollButton() {
  static bool     btnStable    = HIGH;
  static uint32_t btnChanged   = 0;
  static uint32_t btnDownMs    = 0;
  static bool     btnLongFired = false;
  bool raw = digitalRead(PIN_BTN);
  uint32_t t = millis();
  if (raw != btnStable && (t - btnChanged) > BTN_DEBOUNCE_MS) {
    btnChanged = t;
    btnStable  = raw;
    if (raw == LOW) {
      btnDownMs = t;
      btnLongFired = false;
    } else if (!btnLongFired) {
      // Klik singkat saat tombol dilepas
      if (manualSleep || curAppliedBlk == 0) {
        manualSleep   = false;            // bangunkan layar tanpa ganti mode
        lastActiveMs  = t;
        pausedSinceMs = 0;
      } else {
        dispMode = (dispMode + 1) % 3;
        userPickedMode = true;            // mulai sekarang tombol menimpa mode agent/WiFi
        lastActiveMs  = t;
        pausedSinceMs = 0;
        sendModeToHost(dispMode);         // beri tahu desk_agent.py (BLE/Serial)
      }
    }
  }
  if (btnStable == LOW && !btnLongFired && (t - btnDownMs) >= BTN_LONG_MS) {
    btnLongFired = true;
    manualSleep = !manualSleep;
    if (!manualSleep) {
      lastActiveMs  = t;
      pausedSinceMs = 0;
    }
  }
}

void loop() {
  static uint32_t last = millis();
  static float ang = 0, omega = 0, armAng = 1.36f;

  pollButton();
  pollSerial();
#if USE_BLE
  pollBle();
#endif
#if USE_WIFI
  maintainSource();   // pilih sumber: BLE (PC) atau WiFi (Spotify) + fallback otomatis
#endif

  uint32_t now = millis();
  float dt = min((now - last) / 1000.0f, 0.1f);
  last = now;

  bool alive = lastNow && (now >= lastNow) && (now - lastNow < QUIET_MS);

  // Hitung auto-redup & auto-mati layar untuk hemat baterai
  uint8_t targetBlk = manualSleep ? 0 : userBrightness;
  if (!manualSleep) {
    if (alive && playing) {
      pausedSinceMs = 0;
      lastActiveMs = now;
    } else if (alive && !playing) {
      if (pausedSinceMs == 0) pausedSinceMs = now;
      uint32_t pDur = now - pausedSinceMs;
      if (pDur >= OFF_PAUSE_MS)      targetBlk = 0;
      else if (pDur >= DIM_PAUSE_MS) targetBlk = min((uint8_t)18, userBrightness);
    } else {
      pausedSinceMs = 0;
      if (now - lastActiveMs >= OFF_IDLE_MS) targetBlk = 0;
      else if (now - lastActiveMs >= 20000)  targetBlk = min((uint8_t)18, userBrightness);
    }
  }

  // Jika layar mati (tidur), matikan ST7789 (SLPIN) dan lewati gambar layar
  if (targetBlk == 0) {
    setPowerState(false, 0);
    smartSleep(400);   // poll tombol tiap 20 ms di dalam smartSleep
    return;
  }

  uint32_t livePos = posMs, dur = durMs;
  if (playing && posAnchorMs && now >= posAnchorMs) livePos += (now - posAnchorMs);
  if (dur >= 1000 && livePos > dur) livePos = dur;

  if (dispMode == 1) {
    setPowerState(false, targetBlk);
    uint8_t topR, topG, topB;
    getCoverTint(topR, topG, topB, false);
    for (bandY0 = 0; bandY0 < SH; bandY0 += BAND_H) {
      drawAlbumBand(alive, livePos, dur, topR, topG, topB);
      canvas.flushBand();
      pollSerial();
#if USE_BLE
      pollBle();
#endif
    }
    smartSleep((alive && playing) ? 950 : 1800); // ~1 FPS saat Play (hemat SPI/CPU), bangun <20ms saat berubah
    return;
  }

  if (dispMode == 2) {
#if USE_WIFI
    if (alive) updateWifiLyrics(livePos);
#endif
    uint8_t tgtR, tgtG, tgtB;
    getCoverTint(tgtR, tgtG, tgtB, true);
    bool bgMoving = fabsf((float)tgtR - curBgR) > 1.0f || fabsf((float)tgtG - curBgG) > 1.0f || fabsf((float)tgtB - curBgB) > 1.0f;
    bool animating = (lyrSlideY > 0.4f) || bgMoving;
    setPowerState(animating, targetBlk);

    float lerpK = min(1.0f, dt * 4.5f);
    curBgR += ((float)tgtR - curBgR) * lerpK;
    curBgG += ((float)tgtG - curBgG) * lerpK;
    curBgB += ((float)tgtB - curBgB) * lerpK;
    lyrSlideY *= expf(-dt * 10.0f);
    if (lyrSlideY < 0.4f) lyrSlideY = 0.0f;
    int slideOff = (int)(lyrSlideY + 0.5f);
    for (bandY0 = 0; bandY0 < SH; bandY0 += BAND_H) {
      drawLyricsBand(alive, livePos, dur, (int)curBgR, (int)curBgG, (int)curBgB, slideOff);
      canvas.flushBand();
      pollSerial();
#if USE_BLE
      pollBle();
#endif
    }
    if (animating) {
      delay(4);
    } else {
      uint32_t lyrSleep = (alive && playing) ? 950 : 1800; // 1 FPS hemat baterai di BLE (bangun instan saat LY baru)
#if USE_WIFI
      if (wifiMode && alive && playing && lyrCount > 0) lyrSleep = 250; // jaga ketepatan lirik lokal di WiFi
#endif
      smartSleep(lyrSleep);
    }
    return;
  }

  // Mode 0: piringan hitam berputar + jarum retro
  float target = (alive && playing) ? RPM * TWO_PI / 60.0f : 0.0f;
  omega += (target - omega) * min(1.0f, dt * 2.0f);
  if (!playing && fabsf(omega) < 0.01f) omega = 0.0f;
  ang = fmodf(ang + omega * dt, TWO_PI);

  float frac = (alive && dur >= 1000) ? ((float)livePos / (float)dur) : 0.0f;
  float armTarget = (alive && playing) ? (1.54f + frac * 0.36f) : 1.36f;
  armAng += (armTarget - armAng) * min(1.0f, dt * 4.5f);

  bool vinylMoving = (fabsf(omega) > 0.01f) || (fabsf(armTarget - armAng) > 0.008f);
  setPowerState(vinylMoving, targetBlk);

  for (bandY0 = 0; bandY0 < SH; bandY0 += BAND_H) {
    drawCabinetBgBand();
    drawDiscBand(ang);
    if (alive) drawProgressBand(livePos, dur);
    drawCenterLabelText(alive);
    drawTonearm(armAng);
    canvas.flushBand();
    pollButton();
    pollSerial();
#if USE_BLE
    pollBle();
#endif
  }
  if (vinylMoving) delay(2);         // putaran piringan tetap mulus penuh saat Play
  else             smartSleep(1500); // piringan diam: hemat daya, bangun <20ms saat tombol/lagu berubah
}
