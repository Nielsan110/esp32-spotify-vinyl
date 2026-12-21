#!/usr/bin/env python3
"""
Host agent untuk ESP32-C3 Pocket Spotify & Vinyl Display (ST7789 240x240).

Membaca lagu yang sedang diputar di Windows lewat SMTC (Spotify, Browser, VLC,
dll. — tanpa API key atau akun Premium), mengambil lirik tersinkron dari LRCLIB
(dengan konversi teks Jepang ke Romaji), dan mengirim cover JPEG (~5-7 KB) serta
info lagu ke ESP32-C3 lewat Bluetooth LE atau USB Serial.

Pasang dependensi:
    pip install -r requirements.txt

Contoh jalankan (Bluetooth LE):
    python tools/desk_agent.py --ble "ESP32 Vinyl" --mode vinyl --no-udp --no-audio
    python tools/desk_agent.py --ble "ESP32 Vinyl" --mode album --no-udp --no-audio
    python tools/desk_agent.py --ble "ESP32 Vinyl" --mode lyrics --no-udp --no-audio
"""

import argparse
import datetime
import hashlib
import asyncio
import json
import re
import socket
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request
import warnings

import numpy as np

PORT = 4210
BANDS = 32
RATE = 48000
CHUNK = 1024
SERIAL_MAGIC = bytes([0xA5, 0x5A])   # penanda awal bingkai di aliran serial
MAGIC_SPEC = b"SP"
MAGIC_NOW = b"NP"
MAGIC_ART = b"AR"
MAGIC_JPG = b"JP"
MAGIC_MODE = b"MD"
MAGIC_LYR = b"LY"
MAGIC_BG  = b"BG"
ART_SIZE = 160
ART_CHUNK = 1024                 # 50 paket RGB565 (kompatibilitas lama / UDP)
JPG_CHUNK = 1000                 # ~5-7 paket JPEG (8x lebih cepat & bebas garis hitam)
JPG_MAX_BYTES = 14000
VERSION = 1
MODE = {"n": 0}   # 0 = vinyl, 1 = album ala Spotify, 2 = lirik ala Spotify (lihat --mode)

EDGES = np.logspace(np.log10(40), np.log10(16000), BANDS + 1)
DB_FLOOR, DB_CEIL = -68.0, -18.0
TILT_DB = np.linspace(0.0, 14.0, BANDS)
ATTACK, RELEASE = 0.55, 0.12
# Lirik dimunculkan sedikit lebih awal. Baris yang pas-pasan selalu terasa
# telat, karena mata perlu waktu membaca sebelum suaranya tiba.
LYRIC_LEAD = 0.35

# Permintaan geser dari joystick di board, dalam detik. Ditumpuk oleh
# pembaca serial, dikuras oleh gelung seek.
SEEK = {"delta": 0.0, "toggle": False, "skip": 0}
seek_lock = threading.Lock()

# Pengirim tambahan opsional: tiap fungsi dijalankan di thread sendiri dengan
# link serial/BLE sebagai argumen supaya satu koneksi ke board dipakai bersama.
EXTRA_THREADS = []
# Handler perintah balik berkode 2 huruf dari board: {kode: fn(paket)}.
COMMAND_HANDLERS = {}

MAXLEN = 58                      # potong teks: satu paket harus tetap kecil

state = {"title": "", "artist": "", "album": "", "pos": 0.0, "dur": 0.0,
         "playing": False, "lyrics": [], "key": None, "status": ""}
lock = threading.Lock()

art = {"id": int(time.time()) & 0xFFFF, "data": b"", "jpg": b"", "hash": None, "bg": (72, 22, 115),
       "new": threading.Event(), "resend": threading.Event()}
lyrics_needed = threading.Event()


_BAYER8 = None


def _bayer8_centered():
    global _BAYER8
    if _BAYER8 is None:
        b2 = np.array([[0, 2], [3, 1]], dtype=np.float32)
        b4 = np.block([[4 * b2, 4 * b2 + 2], [4 * b2 + 3, 4 * b2 + 1]])
        b8 = np.block([[4 * b4, 4 * b4 + 2], [4 * b4 + 3, 4 * b4 + 1]])
        _BAYER8 = (b8 + 0.5) / 64.0 - 0.5   # [-0.5, 0.5)
    return _BAYER8


def rgb565_dither(im):
    """PIL RGB -> array RGB565 (<u2) dengan Bayer 8x8 ordered dithering supaya
    gradasi halus di sampul tidak jadi garis patah (banding) di panel 16-bit."""
    a = np.asarray(im, dtype=np.float32)
    h, w = a.shape[:2]
    bayer = _bayer8_centered()
    m = np.tile(bayer, ((h + 7) // 8, (w + 7) // 8))[:h, :w, None]
    step = np.array([8.0, 4.0, 8.0], dtype=np.float32)  # R5,G6,B5
    a = np.clip(a + m * step, 0.0, 255.0).astype(np.uint16)
    return (((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)).astype("<u2")


# -------------------------------------------------------------- sampul
async def read_thumbnail(props):
    """Byte gambar mentah (biasanya JPEG) dari SMTC, atau None."""
    from winsdk.windows.storage.streams import (
        Buffer, DataReader, InputStreamOptions,
    )
    ref = props.thumbnail
    if ref is None:
        return None
    stream = await ref.open_read_async()
    size = int(stream.size)
    if size <= 0:
        return None
    buf = await stream.read_async(Buffer(size), size, InputStreamOptions.READ_AHEAD)
    reader = DataReader.from_buffer(buf)
    data = bytearray(buf.length)
    reader.read_bytes(data)
    return bytes(data)


def _prep_cover_im(raw):
    """Potong persegi di tengah, kecilkan ke 160x160, dan poles warna hasil kalibrasi IPS."""
    import io
    from PIL import Image, ImageEnhance
    im = Image.open(io.BytesIO(raw)).convert("RGB")
    w, h = im.size
    m = min(w, h)
    im = im.crop(((w - m) // 2, (h - m) // 2, (w + m) // 2, (h + m) // 2))
    im = im.resize((ART_SIZE, ART_SIZE), Image.LANCZOS)
    # Setelan warna hasil kalibrasi (display_tuning.json)
    im = ImageEnhance.Brightness(im).enhance(1.06)
    im = ImageEnhance.Color(im).enhance(1.00)
    im = ImageEnhance.Contrast(im).enhance(1.09)
    lut = [int(round(((i / 255.0) ** 1.45) * 237.0)) for i in range(256)]
    return im.point(lut * 3)


def to_rgb565(raw):
    """Ubah ke RGB565 little-endian dengan Bayer dithering."""
    return rgb565_dither(_prep_cover_im(raw)).tobytes()


def to_jpeg(raw):
    """Kompres sampul terkalibrasi jadi baseline JPEG <= 14 KB (~5-7 KB, 8x lebih cepat di BLE)."""
    import io
    im = _prep_cover_im(raw)
    for q in (84, 74, 64, 52):
        buf = io.BytesIO()
        im.save(buf, format="JPEG", quality=q, subsampling=2, progressive=False, optimize=False)
        out = buf.getvalue()
        if len(out) <= JPG_MAX_BYTES:
            return out
    return out


def extract_vivid_bg(raw):
    """Ambil 1 warna latar dominan paling hidup (3 byte RGB) untuk mode lirik hemat BLE."""
    import io
    from PIL import Image
    im = Image.open(io.BytesIO(raw)).convert("RGB").resize((32, 32), Image.BILINEAR)
    a = np.asarray(im, dtype=np.int32)
    mx = a.max(axis=2)
    mn = a.min(axis=2)
    sat = mx - mn
    mask = (mx >= 35) & (mn <= 225)
    if not np.any(mask):
        return (72, 22, 115)
    w = (sat[mask] ** 2 + 8).astype(np.float64)
    rgb = a[mask].astype(np.float64)
    r, g, b = (rgb * w[:, None]).sum(axis=0) / w.sum()
    m = max(r, g, b, 1.0)
    scale = 132.0 / m
    return (
        int(max(14, min(150, r * scale))),
        int(max(14, min(140, g * scale))),
        int(max(14, min(160, b * scale))),
    )


def publish_art(raw):
    h = hash(raw)
    if h == art["hash"]:
        return
    try:
        bg = extract_vivid_bg(raw)
        # Di mode lyrics, tidak perlu konversi/kirim cover sama sekali
        if MODE["n"] == 2:
            data, jpg = b"", b""
        else:
            jpg = to_jpeg(raw)
            data = to_rgb565(raw)
    except Exception as e:
        print(f"  sampul gagal dibaca: {e}")
        return
    art.update(hash=h, data=data, jpg=jpg, bg=bg, id=(art["id"] + 1) & 0xFFFF)
    art["new"].set()
    if MODE["n"] == 2:
        print(f"  warna latar lirik: RGB{bg} (cover dilewati, hemat daya)")
    else:
        print(f"  sampul baru dikirim ({len(jpg)/1024:.1f} KB JPEG)")


def art_thread(targets, link=None):
    """Siarkan sampul: di mode lyrics cukup kirim 6 byte warna latar (BG), bukan 51 KB."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    burst = 0
    last_serial_aid = -1
    while True:
        wait_t = (1.0 if burst else 10.0) if targets else 2.0
        if art["new"].wait(timeout=wait_t):
            art["new"].clear()
            burst = 3 if targets else 1
        data, jpg, aid, bg = art["data"], art["jpg"], art["id"], art["bg"]
        send_udp = bool(targets)
        send_ser = bool(link) and (aid != last_serial_aid or art["resend"].is_set())
        if not send_udp and not send_ser:
            continue
        if MODE["n"] == 2:
            # Mode lirik: cukup kirim 6 byte BG (hemat >99% data Bluetooth!)
            bg_pkt = MAGIC_BG + bytes([VERSION, bg[0], bg[1], bg[2]])
            if send_udp:
                send(sock, bg_pkt, targets)
            if send_ser:
                link.send(bg_pkt)
                last_serial_aid = aid
                art["resend"].clear()
            burst = max(0, burst - 1)
            continue
        if send_ser and jpg and len(jpg) <= JPG_MAX_BYTES:
            # Kirim JPEG terkompresi (~5-7 chunk) lewat BLE/Serial: jauh lebih cepat & bebas garis hitam!
            n_jpg = (len(jpg) + JPG_CHUNK - 1) // JPG_CHUNK
            for i in range(n_jpg):
                hdr = MAGIC_JPG + struct.pack("<BHBB", VERSION, aid, i, n_jpg)
                pkt = hdr + jpg[i * JPG_CHUNK:(i + 1) * JPG_CHUNK]
                link.send(pkt)
                time.sleep(0.005)
            last_serial_aid = aid
            art["resend"].clear()
            if not send_udp:
                burst = max(0, burst - 1)
                continue
        if not data:
            continue
        n = len(data) // ART_CHUNK
        for i in range(n):
            hdr = MAGIC_ART + struct.pack("<BHBB", VERSION, aid, i, n)
            pkt = hdr + data[i * ART_CHUNK:(i + 1) * ART_CHUNK]
            if send_udp:
                send(sock, pkt, targets)
            if send_ser and not (jpg and len(jpg) <= JPG_MAX_BYTES):
                link.send(pkt)
            if send_ser and isinstance(link, BleLink):
                time.sleep(0.015)
            elif send_ser:
                time.sleep(0.010)
            else:
                time.sleep(0.004)
        if send_ser:
            last_serial_aid = aid
            art["resend"].clear()
        burst = max(0, burst - 1)


# --------------------------------------------------------------- lirik
def fetch_lyrics(artist, title, album, dur):
    """Ambil lirik tersinkron dari LRCLIB. Kembalikan [(ms, teks), ...]."""
    q = urllib.parse.urlencode({
        "artist_name": artist, "track_name": title,
        "album_name": album or "", "duration": int(dur),
    })
    req = urllib.request.Request(
        "https://lrclib.net/api/get?" + q,
        headers={"User-Agent": "desk-oled-agent (personal device)"})
    try:
        with urllib.request.urlopen(req, timeout=12) as r:
            d = json.load(r)
    except Exception:
        return [], "lirik tidak ditemukan"

    if d.get("instrumental"):
        return [], "instrumental"
    synced = d.get("syncedLyrics") or ""
    if not synced:
        return [], "lirik tanpa waktu"

    out = []
    for line in synced.splitlines():
        m = re.match(r"\[(\d+):(\d+(?:\.\d+)?)\]\s*(.*)", line.strip())
        if not m:
            continue
        ms = int(m.group(1)) * 60000 + int(float(m.group(2)) * 1000)
        out.append((ms, m.group(3)[:MAXLEN]))
    out.sort()
    return out, ("" if out else "lirik tanpa waktu")


def line_at(lyrics, pos_ms):
    lo, hi, best = 0, len(lyrics) - 1, ""
    while lo <= hi:
        mid = (lo + hi) // 2
        if lyrics[mid][0] <= pos_ms:
            best = lyrics[mid][1]
            lo = mid + 1
        else:
            hi = mid - 1
    return best


def lyrics_window(lyrics, pos_ms, status):
    if not lyrics:
        return "", (status or "Lirik tidak tersedia"), ""
    lo, hi, idx = 0, len(lyrics) - 1, -1
    while lo <= hi:
        mid = (lo + hi) // 2
        if lyrics[mid][0] <= pos_ms:
            idx = mid
            lo = mid + 1
        else:
            hi = mid - 1
    if idx < 0:
        nxt = lyrics[0][1] if lyrics else ""
        return "", "...", nxt
    prev_l = lyrics[idx - 1][1] if idx > 0 else ""
    cur_l  = lyrics[idx][1]
    next_l = lyrics[idx + 1][1] if idx + 1 < len(lyrics) else ""
    return prev_l, cur_l, next_l


def pack_lyrics():
    with lock:
        pos, dur, playing = state["pos"], state["dur"], state["playing"]
        pos_t = state.get("pos_t", 0.0)
        lyr, status = state["lyrics"], state["status"]
    if playing and pos_t:
        pos += time.monotonic() - pos_t
    if dur > 0.5:
        pos = min(pos, dur)
    prev_l, cur_l, next_l = lyrics_window(lyr, int((pos + LYRIC_LEAD) * 1000), status)
    body = bytes([VERSION])
    for s in (prev_l, cur_l, next_l):
        body += to_display_ascii(s).encode("ascii", "ignore")[:95] + b"\x00"
    return MAGIC_LYR + body


# ---------------------------------------------------------------- SMTC
async def poll_media_once(mgr):
    cur = mgr.get_current_session()
    # Kalau sesi aktif sedang Pause/berubah (mis. tab Edge/Chrome kena fokus),
    # tapi ada aplikasi lain yang masih Play (mis. Spotify), tetap ikuti yang Play!
    try:
        cur_playing = cur is not None and int(cur.get_playback_info().playback_status) == 4
        if not cur_playing:
            for s in mgr.get_sessions():
                try:
                    if int(s.get_playback_info().playback_status) == 4:
                        cur = s
                        break
                except Exception:
                    pass
    except Exception:
        pass
    if cur is None:
        return None
    props = await cur.try_get_media_properties_async()
    info = cur.get_playback_info()
    tl = cur.get_timeline_properties()

    def secs(v):
        if v is None:
            return 0.0
        return v.total_seconds() if hasattr(v, "total_seconds") else v.duration / 1e7

    start_s = secs(tl.start_time)
    end_s = secs(tl.end_time)
    dur_s = max(0.0, end_s - start_s)
    raw_pos_s = max(0.0, secs(tl.position) - start_s)

    # tl.position BUKAN posisi sekarang -- itu posisi pada saat
    # tl.last_updated_time, dan pemutar sering tidak memperbaruinya selama
    # lagu diputar terus-menerus. Izinkan age sampai durasi lagu (bukan 30 detik).
    age = 0.0
    try:
        lut = tl.last_updated_time
        if lut is not None:
            age = (datetime.datetime.now(datetime.timezone.utc) - lut).total_seconds()
    except Exception:
        age = 0.0
    max_age = max(dur_s + 5.0, 3600.0)
    if not (0.0 <= age <= max_age):
        age = 0.0

    pos_s = raw_pos_s + (age if int(info.playback_status) == 4 else 0.0)
    if dur_s > 0.5:
        pos_s = min(pos_s, dur_s)

    try:
        raw = await read_thumbnail(props)
        if raw:
            publish_art(raw)
    except Exception:
        pass                             # sampul itu bonus, lagu tetap jalan

    return {
        "title": (props.title or "")[:MAXLEN],
        "artist": (props.artist or "")[:MAXLEN],
        "album": (props.album_title or "")[:MAXLEN],
        "pos": pos_s,
        # Saat posisi itu dibaca. Dipakai untuk melanjutkannya sendiri di
        # antara dua pembacaan, alih-alih memakai angka basi.
        "pos_t": time.monotonic(),
        "dur": dur_s,
        # 4 = Playing di enum GlobalSystemMediaTransportControlsSessionPlaybackStatus
        "playing": int(info.playback_status) == 4,
    }


def media_thread():
    from winsdk.windows.media.control import (
        GlobalSystemMediaTransportControlsSessionManager as Manager,
    )

    # Digeser di gelungnya sendiri, 12x per detik. Kalau ditumpangkan ke
    # gelung polling SMTC yang 2x per detik, jog-nya terasa tersendat.
    async def seek_loop(mgr):
        while True:
            with seek_lock:
                d = SEEK["delta"]
                tog = SEEK["toggle"]
                skip = SEEK["skip"]
                SEEK["delta"] = 0.0
                SEEK["toggle"] = False
                SEEK["skip"] = 0
            if skip:
                cur = mgr.get_current_session()
                if cur is not None:
                    try:
                        if skip > 0:
                            await cur.try_skip_next_async()
                        else:
                            await cur.try_skip_previous_async()
                    except Exception as e:
                        print(f"  ganti lagu gagal: {e}")
            if tog:
                cur = mgr.get_current_session()
                if cur is not None:
                    try:
                        await cur.try_toggle_play_pause_async()
                    except Exception as e:
                        print(f"  putar/jeda gagal: {e}")
            if d:
                with lock:
                    pos, dur = state["pos"], state["dur"]
                    pt, playing = state.get("pos_t", 0.0), state["playing"]
                live = pos + ((time.monotonic() - pt) if (playing and pt) else 0.0)
                t = max(0.0, live + d)
                if dur > 0.5:
                    t = min(t, dur - 0.5)
                cur = mgr.get_current_session()
                if cur is not None:
                    try:
                        await cur.try_change_playback_position_async(int(t * 1e7))
                        # Diterapkan juga di sini supaya lirik ikut pindah
                        # seketika, tanpa menunggu SMTC melapor balik.
                        with lock:
                            state["pos"] = t
                            state["pos_t"] = time.monotonic()
                    except Exception as e:
                        print(f"  geser gagal: {e}")
            await asyncio.sleep(0.08)

    async def run():
        mgr = await Manager.request_async()
        asyncio.ensure_future(seek_loop(mgr))
        fb_pos, stalled, last_pos = 0.0, 0, -1.0
        prev = time.monotonic()
        while True:
            now_t = time.monotonic()
            dt = now_t - prev
            prev = now_t
            try:
                m = await poll_media_once(mgr)
            except Exception:
                m = None
            if m and m["title"]:
                key = (m["artist"], m["title"])
                with lock:
                    changed = key != state["key"]
                if changed:
                    fb_pos, stalled, last_pos = 0.0, 0, -1.0

                # Spotify mengisi posisi dengan rajin, tapi banyak pemutar lain
                # -- browser terutama -- tidak mengisinya sama sekali, atau
                # melaporkannya beku di satu angka. Kalau begitu, hitung
                # sendiri sejak lagu berganti: perkiraan yang berjalan jauh
                # lebih berguna daripada angka yang diam di 0:00.
                if m["playing"]:
                    fb_pos += dt
                if abs(m["pos"] - last_pos) < 0.05:
                    stalled += 1
                else:
                    stalled, last_pos = 0, m["pos"]

                if m["dur"] <= 0.5 or stalled >= 3:
                    m = dict(m)
                    m["pos"] = fb_pos
                    if m["dur"] <= 0.5:
                        m["dur"] = 0.0          # durasi memang tidak diketahui
                else:
                    fb_pos = m["pos"]           # ikut sumber selama ia melapor

                with lock:
                    state.update(m)
                if changed or (MODE["n"] == 2 and lyrics_needed.is_set()):
                    lyrics_needed.clear()
                    if MODE["n"] == 2:
                        lyr, status = fetch_lyrics(m["artist"], m["title"],
                                                   m["album"], m["dur"] or 0)
                        print(f"  lagu baru: {len(lyr)} baris lirik"
                              f"{' (' + status + ')' if status else ''}")
                    else:
                        lyr, status = [], ""
                        print(f"  lagu baru: {m['title']} (lirik dilewati, hemat daya)")
                    with lock:
                        state["key"] = key
                        state["lyrics"] = lyr
                        state["status"] = status
            else:
                with lock:
                    state["title"] = ""
                    state["key"] = None
                    state["lyrics"] = []
            await asyncio.sleep(0.5)

    asyncio.run(run())


import functools

try:
    import pykakasi as _pykakasi
    _KKS = _pykakasi.kakasi()
except Exception:
    _KKS = None

try:
    from unidecode import unidecode as _unidecode
except Exception:
    _unidecode = None


@functools.lru_cache(maxsize=512)
def to_display_ascii(text):
    """Ubah huruf Jepang (Kanji/Hiragana/Katakana) jadi Romaji + rapikan non-ASCII."""
    if not text:
        return ""
    s = str(text)
    if s.isascii():
        return s
    has_jp = any(("\u3040" <= ch <= "\u30ff") or ("\u4e00" <= ch <= "\u9fff") for ch in s)
    if has_jp and _KKS is not None:
        try:
            parts = [it["hepburn"].strip() for it in _KKS.convert(s) if it.get("hepburn", "").strip()]
            s = " ".join(parts)
        except Exception:
            pass
    if _unidecode is not None:
        try:
            s = _unidecode(s)
        except Exception:
            pass
    return " ".join(s.split())


# --------------------------------------------------------------- paket
def pack_now():
    with lock:
        title, artist = state["title"], state["artist"]
        pos, dur, playing = state["pos"], state["dur"], state["playing"]
        pos_t = state.get("pos_t", 0.0)
        lyr, status = state["lyrics"], state["status"]
    # Posisi dilanjutkan sendiri sejak terakhir dibaca. Tanpa ini, keempat
    # paket dalam satu detik membawa angka yang sama, dan liriknya melompat
    # sedetik sekali alih-alih mengalir.
    if playing and pos_t:
        pos += time.monotonic() - pos_t
    if dur > 0.5:
        pos = min(pos, dur)
    # Hemat paket: hanya isi baris lirik di paket NP kalau sedang mode lirik
    third = (line_at(lyr, int((pos + LYRIC_LEAD) * 1000)) if lyr else (status or state["album"])) if MODE["n"] == 2 else ""
    flags = 1 if playing else 0
    body = struct.pack("<BBII", VERSION, flags, int(pos * 1000), int(dur * 1000))
    for s in (title, artist, third):
        body += to_display_ascii(s).encode("ascii", "ignore")[:MAXLEN] + b"\x00"
    return MAGIC_NOW + body


# ------------------------------------------------------------- spektrum
def build_bin_map(nfft, rate):
    freqs = np.fft.rfftfreq(nfft, 1.0 / rate)
    idx = []
    for i in range(BANDS):
        sel = np.where((freqs >= EDGES[i]) & (freqs < EDGES[i + 1]))[0]
        if sel.size == 0:
            sel = np.array([np.argmin(np.abs(freqs - (EDGES[i] + EDGES[i + 1]) / 2))])
        idx.append(sel)
    return idx


def levels_from_chunk(mono, binmap, window):
    spec = np.abs(np.fft.rfft(mono * window)) / len(window)
    vals = np.array([spec[s].max() for s in binmap])
    db = 20.0 * np.log10(np.maximum(vals, 1e-9)) + TILT_DB
    return np.clip((db - DB_FLOOR) / (DB_CEIL - DB_FLOOR), 0.0, 1.0)


def pick_loopback():
    import soundcard as sc
    mics = sc.all_microphones(include_loopback=True)
    loop = [m for m in mics if getattr(m, "isloopback", False)]
    if not loop:
        return None
    try:
        default = sc.default_speaker().name
        for m in loop:
            if default.lower() in m.name.lower() or m.name.lower() in default.lower():
                return m
    except Exception:
        pass
    return loop[0]


def local_ip():
    """Alamat IP kartu jaringan yang dipakai keluar. Tidak mengirim apa pun."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except OSError:
        return ""
    finally:
        s.close()


# --------------------------------------------------------------- serial
# UDP punya batas pesan sendiri; aliran serial tidak. Jadi tiap paket
# dibungkus penanda + panjang, supaya penerima bisa menemukan awal bingkai
# lagi setelah byte apa pun tercecer.
def take_commands(buf):
    """Urai bingkai perintah dari board (tombol / jog) yang sudah lengkap di buf."""
    while True:
        i = buf.find(SERIAL_MAGIC)
        if i < 0:
            del buf[:max(0, len(buf) - 1)]
            return
        if len(buf) < i + 4:
            return
        ln = int.from_bytes(buf[i + 2:i + 4], "little")
        if ln > 512:
            del buf[:i + 2]
            continue
        if len(buf) < i + 4 + ln:
            return
        pkt = bytes(buf[i + 4:i + 4 + ln])
        del buf[:i + 4 + ln]
        if len(pkt) >= 4 and pkt[0:2] == b"PP":
            with seek_lock:
                SEEK["toggle"] = True
        elif len(pkt) >= 4 and pkt[0:2] in (b"NX", b"PV"):
            with seek_lock:
                SEEK["skip"] = 1 if pkt[0:2] == b"NX" else -1
        elif len(pkt) >= 8 and pkt[0:2] == b"SK":
            ms = int.from_bytes(pkt[4:8], "little", signed=True)
            with seek_lock:
                SEEK["delta"] += ms / 1000.0
        elif len(pkt) >= 4 and pkt[0:2] == MAGIC_MODE:
            nm = pkt[3]
            if nm in (0, 1, 2) and nm != MODE["n"]:
                MODE["n"] = nm
                mname = ("vinyl", "album", "lyrics")[nm]
                print(f"mode board  : {mname} (dari tombol ESP32)", flush=True)
                if nm == 2:
                    lyrics_needed.set()
                else:
                    art["hash"] = None
                    art["resend"].set()
                    art["new"].set()
        elif bytes(pkt[0:2]) in COMMAND_HANDLERS:
            COMMAND_HANDLERS[bytes(pkt[0:2])](pkt)


# ------------------------------------------------------------------ BLE
# Bingkai paket yang sama dengan serial, dikirim lewat karakteristik GATT
# (lihat config.h). Tanpa pairing: cukup nyalakan Bluetooth laptop.
BLE_RX = "6e400002-7a1e-4c1d-9a5f-5649a7e2b201"   # laptop -> board
BLE_TX = "6e400003-7a1e-4c1d-9a5f-5649a7e2b201"   # board -> laptop
# Bluetooth dan WiFi laptop berbagi SATU antena 2,4 GHz (bergantian). Tiap
# kiriman BLE merebut giliran WiFi, jadi lalu lintasnya ditekan serendah
# mungkin: spektrum 5x/detik, dan saat game online jalan spektrum dimatikan
# dan lagu cukup sedetik sekali.
BLE_SPEC_GAP = 0.2
BLE_NOW_GAP = 0.5
BLE_NOW_GAP_GAME = 1.0
GAMES = ("VALORANT-Win64-Shipping.exe",)
GAME = {"on": False}


def game_watch():
    import subprocess
    was = None
    while True:
        try:
            out = subprocess.run(["tasklist", "/NH", "/FO", "CSV"], capture_output=True, text=True,
                                 creationflags=0x08000000).stdout.lower()   # CREATE_NO_WINDOW
            GAME["on"] = any(f'"{g.lower()}"' in out for g in GAMES)
        except Exception:
            pass
        if GAME["on"] != was:
            was = GAME["on"]
            print("mode game   : " + ("NYALA, kiriman Bluetooth dikurangi" if was else "mati"), flush=True)
        time.sleep(5)


def wireless_allow(link, data):
    """Penghemat kiriman nirkabel (BLE / WiFi unicast): spektrum maks 5x/detik,
    lagu 2x/detik (board memajukan posisinya sendiri), dan saat game jalan
    spektrum mati + lagu sedetik sekali. link butuh last_spec & last_now."""
    now = time.monotonic()
    if data[:2] == MAGIC_SPEC:
        if GAME["on"] or now - link.last_spec < BLE_SPEC_GAP:
            return False
        link.last_spec = now
    elif data[:2] == MAGIC_NOW:
        if now - link.last_now < (BLE_NOW_GAP_GAME if GAME["on"] else BLE_NOW_GAP):
            return False
        link.last_now = now
    return True


class WifiLink:
    """Kirim UDP LANGSUNG ke board (unicast), bukan siaran: siaran dikirim
    WiFi dengan laju paling lambat ke semua perangkat dan menyumbat jaringan.
    Board dicari lewat nama mDNS (mis. esp32-vinyl.local). Perintah tombol
    dari board datang sebagai balasan ke port soket ini, jadi firewall
    Windows tak perlu dibuka."""

    def __init__(self, host, port=PORT):
        self.host, self.port = host, port
        self.addr = None
        self.last_spec = self.last_now = 0.0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("0.0.0.0", 0))
        threading.Thread(target=self._resolve_loop, daemon=True).start()
        threading.Thread(target=self._read_loop, daemon=True).start()
        print(f"wifi        : mencari {host}")

    def _resolve_loop(self):
        # Diulang berkala: IP board bisa berganti setelah router memberi DHCP baru.
        while True:
            try:
                ip = socket.gethostbyname(self.host)
                if (ip, self.port) != self.addr:
                    self.addr = (ip, self.port)
                    print(f"wifi        : board di {ip}")
            except OSError:
                if self.addr is None:
                    time.sleep(3)
                    continue
            time.sleep(30)

    def _read_loop(self):
        buf = bytearray()
        while True:
            try:
                d, src = self.sock.recvfrom(512)
            except OSError:
                time.sleep(0.5)
                continue
            if self.addr and src[0] == self.addr[0]:
                buf.extend(d)
                take_commands(buf)

    def send(self, data):
        if not self.addr or not wireless_allow(self, data):
            return
        try:
            self.sock.sendto(data, self.addr)
        except OSError:
            pass


class BleLink:
    def __init__(self, name):
        import asyncio as aio
        self.name = name
        self.loop = aio.new_event_loop()
        self.queue = None
        self.last_spec = self.last_now = 0.0
        self.ready = False
        threading.Thread(target=self._run, daemon=True).start()
        print(f"bluetooth   : mencari \"{name}\"")

    def _run(self):
        import asyncio as aio
        aio.set_event_loop(self.loop)
        self.queue = aio.Queue(maxsize=64)
        self.loop.run_until_complete(self._main())

    async def _main(self):
        import asyncio as aio
        from bleak import BleakClient, BleakScanner
        buf = bytearray()
        radio_off = False
        while True:
            # Bluetooth laptop bisa dimatikan kapan saja (mis. demi ping game);
            # tunggu sampai nyala lagi, jangan biarkan thread ini mati.
            try:
                dev = await BleakScanner.find_device_by_name(self.name, timeout=8.0)
                radio_off = False
            except Exception as e:
                if not radio_off:
                    print(f"bluetooth   : tidak tersedia ({e.__class__.__name__}), menunggu dinyalakan")
                    radio_off = True
                await aio.sleep(5)
                continue
            if dev is None:
                await aio.sleep(2)
                continue
            gone = aio.Event()
            try:
                async with BleakClient(dev, disconnected_callback=lambda _c: gone.set()) as cl:
                    try:
                        await cl.start_notify(BLE_TX, lambda _h, d: (buf.extend(d), take_commands(buf)))
                    except Exception as e:
                        print(f"bluetooth   : gagal listen tombol ({e.__class__.__name__}: {e})", flush=True)
                    chunk = max(20, (cl.mtu_size or 23) - 3)
                    conn_req = self._power_optimized(cl)
                    print(f"bluetooth   : tersambung ke {dev.address} (potongan {chunk} B)")
                    self.ready = True
                    art["resend"].set()   # langsung kirim ulang cover begitu BLE nyambung
                    while not gone.is_set():
                        try:
                            data = await aio.wait_for(self.queue.get(), 0.5)
                        except aio.TimeoutError:
                            continue
                        for i in range(0, len(data), chunk):
                            last = (i + chunk) >= len(data)
                            await cl.write_gatt_char(BLE_RX, data[i:i + chunk], response=last)
            except Exception as e:
                print(f"bluetooth   : putus ({e.__class__.__name__}: {e})")
            self.ready = False
            conn_req = None                # melepas permintaan interval panjang
            print("bluetooth   : menyambung ulang...")
            await aio.sleep(1)

    @staticmethod
    def _power_optimized(cl):
        """Minta Windows memakai interval sambungan panjang (PowerOptimized).
        Bawaannya 7,5-30 ms: radio Bluetooth bangun terus, dan karena antenanya
        dipakai bergantian dengan WiFi, ping game melonjak (terukur 2,5 ms ->
        12,8 ms rata-rata, puncak 264 ms). Objek permintaan harus tetap
        dipegang selama tersambung; dilepas = Windows kembali ke bawaan."""
        try:
            from winrt.windows.devices.bluetooth import BluetoothLEPreferredConnectionParameters as P
            req = cl._backend._requester.request_preferred_connection_parameters(P.balanced)
            print(f"bluetooth   : mode seimbang diminta (status {req.status.name})")
            return req
        except Exception as e:
            print(f"bluetooth   : mode hemat radio tak tersedia ({e.__class__.__name__})")
            return None

    def send(self, data):
        if not self.ready or self.queue is None or not wireless_allow(self, data):
            return
        frame = SERIAL_MAGIC + len(data).to_bytes(2, "little") + data

        def put():
            # Antrean penuh = tautan tersendat: buang yang tertua, yang baru lebih berguna.
            if self.queue.full():
                self.queue.get_nowait()
            self.queue.put_nowait(frame)
        self.loop.call_soon_threadsafe(put)


class SerialLink:
    """Tautan USB serial yang TAHAN putus: kalau COM3 sedang dipakai (tuner
    dibuka / firmware di-flash) atau board sejenak lepas, link ini TIDAK mati
    -- ia menutup port, menunggu, lalu membuka & menyambung ulang sendiri.
    Jadi daemon tak perlu di-restart manual tiap kali selesai nge-flash."""

    def __init__(self, port):
        import serial
        self._serial = serial
        self.port = port
        self.s = None
        # Port ini dibaca oleh utas pembaca DAN ditulis oleh utas audio.
        # Tanpa pengunci keduanya bisa bertabrakan, dan tabrakannya muncul
        # sebagai kiriman yang tertunda -- di layar board itu terlihat
        # sebagai teks yang berkedip, bukan sebagai galat.
        self.lock = threading.Lock()
        self._open()      # percobaan pertama; TIDAK melempar kalau port sibuk
        print(f"serial      : {port} (DTR/RTS dimatikan, auto-sambung-ulang)")
        threading.Thread(target=self._read_loop, daemon=True).start()

    def _open(self):
        # DTR dan RTS DIMATIKAN. Pada USB bawaan ESP32-C3 kombinasi keduanya
        # justru menjatuhkan chip ke mode bootloader -- persis yang dulu
        # membuat board terlihat mati setelah diprogram.
        try:
            s = self._serial.Serial()
            s.port = self.port
            s.baudrate = 921600
            s.dtr = False
            s.rts = False
            s.timeout = 0
            s.write_timeout = 0.2
            s.open()
            s.dtr = False
            s.rts = False
            with self.lock:
                self.s = s
            # Board baru saja reboot (mis. habis flash) -> dorong ulang sampul.
            art["resend"].set()
            art["new"].set()
            return True
        except Exception:
            with self.lock:
                self.s = None
            return False

    def _drop(self):
        with self.lock:
            s, self.s = self.s, None
        try:
            if s:
                s.close()
        except Exception:
            pass

    # Arah balik: board mengirim permintaan geser saat joystick diputar
    # seperti piringan DJ. Bingkainya sama dengan arah sebaliknya.
    def _read_loop(self):
        buf = bytearray()
        backoff = 0.5
        while True:
            if self.s is None:
                if self._open():
                    print(f"serial      : {self.port} tersambung lagi")
                    backoff = 0.5
                else:
                    time.sleep(backoff)
                    backoff = min(backoff * 1.5, 5.0)
                continue
            try:
                with self.lock:
                    n = self.s.in_waiting
                    d = self.s.read(n) if n else b""
            except Exception:
                print(f"serial      : {self.port} lepas (dipakai flash/tuner?), menyambung ulang...")
                self._drop()
                continue
            if not d:
                time.sleep(0.01)
                continue
            buf.extend(d)
            take_commands(buf)

    def send(self, data):
        if self.s is None:
            return            # sedang terputus; utas pembaca yang menyambung ulang
        try:
            with self.lock:
                self.s.write(SERIAL_MAGIC + len(data).to_bytes(2, "little") + data)
        except self._serial.SerialTimeoutException:
            pass              # buffer tulis penuh sesaat (board sibuk terima) -- BUKAN putus
        except Exception:
            self._drop()      # board dicabut / sedang diprogram; jangan mati, sambung ulang


def send(sock, data, targets):
    """Kirim ke semua tujuan, abaikan yang gagal.

    Siaran ke 255.255.255.255 bisa menolak sesaat di Windows saat adapter
    berganti (WinError 10065). Itu keadaan sementara, bukan alasan untuk
    mematikan agen -- pengiriman berikutnya biasanya lolos lagi.
    """
    ok = False
    for t in targets:
        try:
            sock.sendto(data, t)
            ok = True
        except OSError:
            pass
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ip")
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("--serial", default=None,
                    help="kirim juga lewat kabel USB, mis. --serial COM3")
    ap.add_argument("--ble", default=None,
                    help="kirim lewat Bluetooth LE ke board bernama ini, mis. --ble \"ESP32 Vinyl\"")
    ap.add_argument("--wifi-board", default=None,
                    help="kirim UDP langsung (unicast) ke board ini, mis. --wifi-board esp32-vinyl.local")
    ap.add_argument("--mode", choices=["vinyl", "album", "lyrics"], default="vinyl",
                    help="tampilan board: vinyl (piringan), album (kartu Spotify), atau lyrics (lirik Spotify)")
    ap.add_argument("--no-audio", action="store_true")
    ap.add_argument("--no-udp", action="store_true",
                    help="jangan siarkan ke WiFi (cukup --serial/--ble). Siaran UDP dikirim WiFi "
                         "dengan laju paling lambat dan membuat ping game melonjak")
    args = ap.parse_args()
    MODE["n"] = {"vinyl": 0, "album": 1, "lyrics": 2}[args.mode]
    mode_pkt = MAGIC_MODE + struct.pack("<BB", VERSION, MODE["n"])
    print(f"mode board  : {args.mode}")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if args.no_udp:
        targets = []
    elif args.ip:
        targets = [(args.ip, args.port)]
    else:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        # Siaran subnet lebih andal daripada 255.255.255.255 di mesin dengan
        # banyak adapter; yang global tetap dipakai sebagai cadangan.
        targets = []
        ip = local_ip()
        if ip:
            targets.append((ip.rsplit(".", 1)[0] + ".255", args.port))
        targets.append(("255.255.255.255", args.port))
    print("mengirim ke : " + (", ".join(f"{h}:{p}" for h, p in targets) or "tidak lewat WiFi"))

    link = None
    if args.serial:
        try:
            link = SerialLink(args.serial)
        except Exception as e:
            print(f"serial gagal : {e}")
    elif args.ble:
        link = BleLink(args.ble)
    elif args.wifi_board:
        link = WifiLink(args.wifi_board)
    for fn in EXTRA_THREADS:
        threading.Thread(target=fn, args=(link,), daemon=True).start()

    threading.Thread(target=media_thread, daemon=True).start()
    if targets or isinstance(link, (SerialLink, BleLink, WifiLink)):
        threading.Thread(target=art_thread, args=(targets, link if isinstance(link, (SerialLink, BleLink, WifiLink)) else None), daemon=True).start()
    threading.Thread(target=game_watch, daemon=True).start()
    print("membaca lagu dari Windows (SMTC), bukan dari API Spotify\n")

    last_mode_t = 0.0
    last_lyr_pkt = b""
    last_lyr_t = 0.0
    last_np_sig = None
    last_np_t = 0.0

    def send_aux(force_mode=False):
        nonlocal last_mode_t, last_lyr_pkt, last_lyr_t
        now = time.monotonic()
        if force_mode or (now - last_mode_t >= 12.0):
            last_mode_t = now
            mp = MAGIC_MODE + struct.pack("<BB", VERSION, MODE["n"])
            send(sock, mp, targets)
            if link: link.send(mp)
        if MODE["n"] == 2:
            lpkt = pack_lyrics()
            if lpkt != last_lyr_pkt or (now - last_lyr_t >= 4.0):
                last_lyr_pkt = lpkt
                last_lyr_t = now
                send(sock, lpkt, targets)
                if link: link.send(lpkt)

    def send_smart_now():
        nonlocal last_np_sig, last_np_t
        now = time.monotonic()
        with lock:
            sig = (state["title"], state["artist"], state["playing"], round(state["dur"]))
        # Kirim NP segera kalau lagu/status berubah, atau heartbeat pelan tiap 4 detik (BLE) / 0.5 detik (USB)
        gap = 4.0 if isinstance(link, BleLink) else 0.5
        if sig != last_np_sig or (now - last_np_t >= gap):
            changed_sig = (sig != last_np_sig)
            pkt = pack_now()
            send(sock, pkt, targets)
            if link: link.send(pkt)
            last_np_sig = sig
            last_np_t = now
            send_aux(force_mode=changed_sig)
        else:
            send_aux(force_mode=False)

    if args.no_audio:
        while True:
            send_smart_now()
            time.sleep(0.25)

    import soundcard as sc
    try:
        warnings.filterwarnings("ignore", category=sc.SoundcardRuntimeWarning)
    except AttributeError:
        pass
    binmap = build_bin_map(CHUNK, RATE)
    window = np.hanning(CHUNK)
    smooth = np.zeros(BANDS)
    last_now = 0.0

    def send_now():
        nowpkt = pack_now()
        send(sock, nowpkt, targets)
        if link: link.send(nowpkt)
        send_aux()

    # Perangkat audio bisa berganti di tengah jalan (headset dicolok/dicabut):
    # WASAPI lalu melempar AUDCLNT_E_DEVICE_INVALIDATED (0x88890004). Itu
    # bukan alasan agen mati -- cari perangkat loopback lagi dan lanjut.
    while True:
        mic = pick_loopback()
        if mic is None:
            print("audio       : tidak ada perangkat loopback, coba lagi 3 detik")
            for _ in range(12):
                send_now()
                time.sleep(0.25)
            continue
        print(f"audio dari  : {mic.name}\n")
        try:
            with mic.recorder(samplerate=RATE, channels=1, blocksize=CHUNK) as rec:
                while True:
                    data = rec.record(numframes=CHUNK)
                    mono = data[:, 0] if data.ndim > 1 else data
                    norm = levels_from_chunk(mono, binmap, window)
                    rising = norm > smooth
                    smooth = np.where(rising, smooth + (norm - smooth) * ATTACK,
                                              smooth + (norm - smooth) * RELEASE)
                    spec = MAGIC_SPEC + bytes([VERSION, BANDS])                  + (smooth * 255).astype(np.uint8).tobytes()
                    send(sock, spec, targets)
                    if link: link.send(spec)

                    # Metadata jauh lebih jarang berubah daripada spektrum.
                    now = time.time()
                    if now - last_now > 0.25:
                        last_now = now
                        send_now()
        except RuntimeError as e:
            print(f"audio       : perangkat berubah ({e}), mencari lagi")
            time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nberhenti.")
