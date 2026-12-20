"""
Alat kalibrasi warna & backlight panel ST7789 240x240 lewat USB Serial.
Mengatur PWM backlight, VCOM, VRH, VDV, gamma, dan kontras secara langsung,
lalu menyimpan hasilnya ke display_tuning.json.
"""

import asyncio
import io
import json
import os
import struct
import threading
import time
import tkinter as tk
from tkinter import ttk, filedialog, messagebox

import numpy as np
import serial
from PIL import Image, ImageEnhance
from winsdk.windows.media.control import (
    GlobalSystemMediaTransportControlsSessionManager as MediaManager,
)
from winsdk.windows.storage.streams import Buffer, DataReader, InputStreamOptions

PORT = "COM3"
BAUD = 921600
SYNC = bytes([0xA5, 0x5A])
ART_SIZE = 160
ART_CHUNK = 1024
SAVE_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "display_tuning.json")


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
    gradasi halus tidak jadi garis patah (banding) di panel 16-bit."""
    a = np.asarray(im, dtype=np.float32)
    h, w = a.shape[:2]
    bayer = _bayer8_centered()
    m = np.tile(bayer, ((h + 7) // 8, (w + 7) // 8))[:h, :w, None]
    step = np.array([8.0, 4.0, 8.0], dtype=np.float32)  # R5,G6,B5
    a = np.clip(a + m * step, 0.0, 255.0).astype(np.uint16)
    return (((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)).astype("<u2")


async def fetch_smtc_now():
    mgr = await MediaManager.request_async()
    sess = mgr.get_current_session()
    if not sess:
        return None, "Siap Kalibrasi", "Putar lagu atau pilih gambar", False
    info = await sess.try_get_media_properties_async()
    pb = sess.get_playback_info()
    title = info.title or "Tanpa Judul"
    artist = info.artist or ""
    playing = pb.playback_status == 4
    raw = None
    if info.thumbnail:
        try:
            stream = await info.thumbnail.open_read_async()
            buf = Buffer(stream.size)
            await stream.read_async(buf, buf.capacity, InputStreamOptions.NONE)
            reader = DataReader.from_buffer(buf)
            data = bytearray(buf.length)
            reader.read_bytes(data)
            raw = bytes(data)
        except Exception:
            raw = None
    return raw, title, artist, playing


class EspTunerApp:
    def __init__(self, root: tk.Tk):
        self.root = root
        self.root.title("ESP32-C3 ST7789 Display Tuner")
        self.root.geometry("460x660")
        self.root.resizable(False, False)

        self.ser = None
        self.ser_lock = threading.Lock()
        self.raw_img_bytes = None
        self.title_str = "Kalibrasi Layar"
        self.artist_str = "Geser slider untuk cek warna"
        self.playing = True
        self.art_id = int(time.time()) & 0xFFFF
        self._hw_after = None
        self._img_after = None

        # Default values
        self.v_blk = tk.IntVar(value=75)
        self.v_gamset = tk.StringVar(value="0x01 (Gamma 2.2)")
        self.v_vcom = tk.IntVar(value=0x20)
        self.v_vrh = tk.IntVar(value=0x0B)
        self.v_vdv = tk.IntVar(value=0x20)
        self.v_inv = tk.BooleanVar(value=True)
        self.v_bgr = tk.BooleanVar(value=False)
        self.v_sheen = tk.IntVar(value=64)   # 64 = 1.0x kilau (dikirim lewat CF)
        self.v_mode = tk.IntVar(value=0)     # 0 = piringan vinyl, 1 = kartu album
        self.mode_n = 0                      # salinan datar untuk utas keepalive

        self.v_bright = tk.DoubleVar(value=1.00)
        self.v_contrast = tk.DoubleVar(value=1.10)
        self.v_sat = tk.DoubleVar(value=1.20)
        self.v_gamma = tk.DoubleVar(value=1.00)
        self.v_wcap = tk.IntVar(value=255)

        self.load_saved()
        self.build_ui()
        self.connect_serial()
        self.load_smtc_cover()
        self.start_keepalive()

    def load_saved(self):
        if not os.path.exists(SAVE_PATH):
            return
        try:
            with open(SAVE_PATH, "r", encoding="utf-8") as f:
                d = json.load(f)
            self.v_blk.set(d.get("blk", 75))
            gmap = {1: "0x01 (Gamma 2.2)", 2: "0x02 (Gamma 1.8)", 4: "0x04 (Gamma 2.5)", 8: "0x08 (Gamma 1.0)"}
            self.v_gamset.set(gmap.get(d.get("gamset", 1), "0x01 (Gamma 2.2)"))
            self.v_vcom.set(d.get("vcom", 0x20))
            self.v_vrh.set(d.get("vrh", 0x0B))
            self.v_vdv.set(d.get("vdv", 0x20))
            self.v_inv.set(bool(d.get("inv", True)))
            self.v_bgr.set(bool(d.get("bgr", False)))
            self.v_sheen.set(int(d.get("sheen", 64)))
            self.mode_n = int(d.get("mode", 0)) & 1
            self.v_mode.set(self.mode_n)
            self.v_bright.set(d.get("sw_bright", 1.0))
            self.v_contrast.set(d.get("sw_contrast", 1.1))
            self.v_sat.set(d.get("sw_sat", 1.2))
            self.v_gamma.set(d.get("sw_gamma", 1.0))
            self.v_wcap.set(d.get("sw_wcap", 255))
        except Exception:
            pass

    def build_ui(self):
        pad = {"padx": 10, "pady": 4}

        # Status bar
        self.lbl_status = ttk.Label(self.root, text="Menghubungkan ke COM3...", font=("Segoe UI", 9, "bold"))
        self.lbl_status.pack(fill="x", padx=12, pady=(8, 4))

        # Hardware ST7789 frame
        f_hw = ttk.LabelFrame(self.root, text="Setelan Hardware Layar ST7789 (Langsung Berubah)")
        f_hw.pack(fill="x", **pad)

        self._add_slider(f_hw, "Backlight (GPIO 5)", self.v_blk, 5, 255, 1, self.schedule_hw, fmt="{:.0f}")
        self._add_slider(f_hw, "VCOM (0xBB) - Kontras/Hitam", self.v_vcom, 0, 63, 1, self.schedule_hw, fmt="0x{:02X}", is_hex=True)
        self._add_slider(f_hw, "VRH (0xC3) - Tegangan Warna", self.v_vrh, 0, 63, 1, self.schedule_hw, fmt="0x{:02X}", is_hex=True)
        self._add_slider(f_hw, "VDV (0xC4) - Offset VCOM", self.v_vdv, 0, 63, 1, self.schedule_hw, fmt="0x{:02X}", is_hex=True)

        row_g = ttk.Frame(f_hw)
        row_g.pack(fill="x", padx=8, pady=4)
        ttk.Label(row_g, text="Gamma Hardware (0x26):").pack(side="left")
        cb = ttk.Combobox(
            row_g,
            textvariable=self.v_gamset,
            values=["0x01 (Gamma 2.2)", "0x02 (Gamma 1.8)", "0x04 (Gamma 2.5)", "0x08 (Gamma 1.0)"],
            state="readonly",
            width=20,
        )
        cb.pack(side="right")
        cb.bind("<<ComboboxSelected>>", lambda e: self.schedule_hw())

        row_chk = ttk.Frame(f_hw)
        row_chk.pack(fill="x", padx=8, pady=4)
        ttk.Checkbutton(row_chk, text="IPS Invert (0x21)", variable=self.v_inv, command=self.schedule_hw).pack(side="left", padx=(0, 16))
        ttk.Checkbutton(row_chk, text="Mode BGR (tukar Merah-Biru)", variable=self.v_bgr, command=self.schedule_hw).pack(side="left")

        self._add_slider(f_hw, "Kilau Vinyl (64=normal, 0=mati)", self.v_sheen, 0, 160, 1, self.schedule_hw, fmt="{:.0f}")

        row_mode = ttk.Frame(f_hw)
        row_mode.pack(fill="x", padx=8, pady=4)
        ttk.Label(row_mode, text="Mode Tampilan:").pack(side="left")
        ttk.Radiobutton(row_mode, text="Piringan Vinyl", variable=self.v_mode, value=0, command=self.send_mode).pack(side="left", padx=(8, 8))
        ttk.Radiobutton(row_mode, text="Kartu Album (Spotify)", variable=self.v_mode, value=1, command=self.send_mode).pack(side="left")

        # Software image tuning frame
        f_sw = ttk.LabelFrame(self.root, text="Setelan Warna Gambar Cover (Software)")
        f_sw.pack(fill="x", **pad)

        self._add_slider(f_sw, "Terang (Brightness)", self.v_bright, 0.50, 1.80, 0.05, self.schedule_img)
        self._add_slider(f_sw, "Kontras (Contrast)", self.v_contrast, 0.50, 2.00, 0.05, self.schedule_img)
        self._add_slider(f_sw, "Kepekatan (Saturation)", self.v_sat, 0.00, 2.50, 0.05, self.schedule_img)
        self._add_slider(f_sw, "Gamma (<1 terang, >1 gelap)", self.v_gamma, 0.45, 2.00, 0.05, self.schedule_img)
        self._add_slider(f_sw, "Batas Putih Maks", self.v_wcap, 180, 255, 1, self.schedule_img, fmt="{:.0f}")

        # Buttons
        f_btn = ttk.Frame(self.root)
        f_btn.pack(fill="x", padx=10, pady=8)

        ttk.Button(f_btn, text="Ambil Cover Lagu Aktif", command=self.load_smtc_cover).pack(side="left", expand=True, fill="x", padx=2)
        ttk.Button(f_btn, text="Pilih File Gambar...", command=self.pick_image_file).pack(side="left", expand=True, fill="x", padx=2)

        f_btn2 = ttk.Frame(self.root)
        f_btn2.pack(fill="x", padx=10, pady=(0, 8))

        ttk.Button(f_btn2, text="Reset Standar", command=self.reset_defaults).pack(side="left", expand=True, fill="x", padx=2)
        ttk.Button(f_btn2, text="SIMPAN SETELAN INI", command=self.save_settings).pack(side="left", expand=True, fill="x", padx=2)

        self.lbl_info = ttk.Label(self.root, text="", foreground="#333", font=("Consolas", 8))
        self.lbl_info.pack(fill="x", padx=12, pady=(2, 8))

    def _add_slider(self, parent, label, var, lo, hi, step, cb, fmt="{:.2f}", is_hex=False):
        row = ttk.Frame(parent)
        row.pack(fill="x", padx=8, pady=2)
        ttk.Label(row, text=label, width=28).pack(side="left")
        val_lbl = ttk.Label(row, width=7, anchor="e")
        val_lbl.pack(side="right")

        def on_move(v):
            num = int(round(float(v))) if is_hex or fmt == "{:.0f}" else float(v)
            val_lbl.config(text=fmt.format(num))
            cb()

        s = ttk.Scale(row, from_=lo, to=hi, variable=var, command=on_move)
        s.pack(side="left", fill="x", expand=True, padx=4)
        init_num = int(round(var.get())) if is_hex or fmt == "{:.0f}" else var.get()
        val_lbl.config(text=fmt.format(init_num))

    def connect_serial(self):
        try:
            s = serial.Serial()
            s.port = PORT
            s.baudrate = BAUD
            s.dtr = False
            s.rts = False
            s.timeout = 0
            s.write_timeout = 0.3
            s.open()
            s.dtr = False
            s.rts = False
            self.ser = s
            self.lbl_status.config(text=f"Terhubung ke ESP32-C3 ({PORT})", foreground="green")
            self.send_hw()
            self.send_mode()
        except Exception as e:
            self.lbl_status.config(text=f"Gagal buka {PORT}: {e}", foreground="red")

    def send_pkt(self, payload: bytes):
        if not self.ser:
            return
        frame = SYNC + len(payload).to_bytes(2, "little") + payload
        try:
            with self.ser_lock:
                self.ser.write(frame)
        except Exception:
            pass

    def get_gamset_byte(self) -> int:
        txt = self.v_gamset.get()
        if "0x02" in txt:
            return 0x02
        if "0x04" in txt:
            return 0x04
        if "0x08" in txt:
            return 0x08
        return 0x01

    def schedule_hw(self):
        if self._hw_after:
            self.root.after_cancel(self._hw_after)
        self._hw_after = self.root.after(40, self.send_hw)

    def send_hw(self):
        self._hw_after = None
        pkt = b"CF" + bytes([
            1,
            int(self.v_blk.get()) & 0xFF,
            self.get_gamset_byte(),
            int(self.v_vcom.get()) & 0x3F,
            int(self.v_vrh.get()) & 0x3F,
            int(self.v_vdv.get()) & 0x3F,
            1 if self.v_inv.get() else 0,
            1 if self.v_bgr.get() else 0,
            int(self.v_sheen.get()) & 0xFF,
        ])
        self.send_pkt(pkt)
        self.update_summary()

    def send_mode(self):
        self.mode_n = int(self.v_mode.get()) & 1
        self.send_pkt(b"MD" + bytes([1, self.mode_n]))

    def schedule_img(self):
        if self._img_after:
            self.root.after_cancel(self._img_after)
        self._img_after = self.root.after(220, self.send_cover_async)

    def send_cover_async(self):
        self._img_after = None
        threading.Thread(target=self._send_cover_worker, daemon=True).start()

    def _send_cover_worker(self):
        if self.raw_img_bytes:
            im = Image.open(io.BytesIO(self.raw_img_bytes)).convert("RGB")
        else:
            # Test pattern warna-warni kalau belum ada cover
            im = Image.new("RGB", (160, 160), (20, 20, 24))
        w, h = im.size
        m = min(w, h)
        im = im.crop(((w - m) // 2, (h - m) // 2, (w + m) // 2, (h + m) // 2))
        im = im.resize((ART_SIZE, ART_SIZE), Image.LANCZOS)

        im = ImageEnhance.Brightness(im).enhance(float(self.v_bright.get()))
        im = ImageEnhance.Color(im).enhance(float(self.v_sat.get()))
        im = ImageEnhance.Contrast(im).enhance(float(self.v_contrast.get()))
        gamma = float(self.v_gamma.get())
        wcap = float(self.v_wcap.get())
        lut = [int(round(((i / 255.0) ** gamma) * wcap)) for i in range(256)]
        im = im.point(lut * 3)

        data = rgb565_dither(im).tobytes()

        self.art_id = (self.art_id + 1) & 0xFFFF
        aid = self.art_id
        n = len(data) // ART_CHUNK
        for i in range(n):
            hdr = b"AR" + struct.pack("<BHBB", 1, aid, i, n)
            self.send_pkt(hdr + data[i * ART_CHUNK : (i + 1) * ART_CHUNK])
            time.sleep(0.015)

        self.root.after(0, self.update_summary)

    def load_smtc_cover(self):
        def worker():
            raw, title, artist, playing = asyncio.run(fetch_smtc_now())
            if raw:
                self.raw_img_bytes = raw
            self.title_str = title
            self.artist_str = artist
            self.playing = playing
            self._send_cover_worker()
        threading.Thread(target=worker, daemon=True).start()

    def pick_image_file(self):
        p = filedialog.askopenfilename(
            title="Pilih Gambar untuk Tes Warna",
            filetypes=[("Gambar", "*.jpg;*.jpeg;*.png;*.webp;*.bmp")],
        )
        if not p:
            return
        with open(p, "rb") as f:
            self.raw_img_bytes = f.read()
        self.title_str = os.path.basename(p)[:24]
        self.artist_str = "Gambar Tes"
        self.send_cover_async()

    def start_keepalive(self):
        def loop():
            while True:
                t = self.title_str.encode("utf-8")[:58]
                a = self.artist_str.encode("utf-8")[:58]
                flags = 1 if self.playing else 0
                pkt = b"NP" + struct.pack("<BBII", 1, flags, 45000, 120000) + t + b"\x00" + a + b"\x00"
                self.send_pkt(pkt)
                self.send_pkt(b"MD" + bytes([1, self.mode_n]))   # board rebooted? kirim ulang mode
                time.sleep(0.5)
        threading.Thread(target=loop, daemon=True).start()

    def reset_defaults(self):
        self.v_blk.set(75)
        self.v_gamset.set("0x01 (Gamma 2.2)")
        self.v_vcom.set(0x20)
        self.v_vrh.set(0x0B)
        self.v_vdv.set(0x20)
        self.v_inv.set(True)
        self.v_bgr.set(False)
        self.v_sheen.set(64)
        self.v_mode.set(0)
        self.mode_n = 0
        self.v_bright.set(1.00)
        self.v_contrast.set(1.10)
        self.v_sat.set(1.20)
        self.v_gamma.set(1.00)
        self.v_wcap.set(255)
        self.send_hw()
        self.send_mode()
        self.send_cover_async()

    def current_dict(self):
        return {
            "blk": int(self.v_blk.get()),
            "gamset": self.get_gamset_byte(),
            "vcom": int(self.v_vcom.get()),
            "vrh": int(self.v_vrh.get()),
            "vdv": int(self.v_vdv.get()),
            "inv": bool(self.v_inv.get()),
            "bgr": bool(self.v_bgr.get()),
            "sheen": int(self.v_sheen.get()),
            "mode": int(self.v_mode.get()),
            "sw_bright": round(float(self.v_bright.get()), 2),
            "sw_contrast": round(float(self.v_contrast.get()), 2),
            "sw_sat": round(float(self.v_sat.get()), 2),
            "sw_gamma": round(float(self.v_gamma.get()), 2),
            "sw_wcap": int(self.v_wcap.get()),
        }

    def update_summary(self):
        d = self.current_dict()
        self.lbl_info.config(
            text=f"HW: BLK={d['blk']} GAM=0x{d['gamset']:02X} VCOM=0x{d['vcom']:02X} VRH=0x{d['vrh']:02X} VDV=0x{d['vdv']:02X} Sheen={d['sheen']}\n"
                 f"SW: Br={d['sw_bright']} Ct={d['sw_contrast']} Sat={d['sw_sat']} Gam={d['sw_gamma']} WCap={d['sw_wcap']}"
        )

    def save_settings(self):
        d = self.current_dict()
        with open(SAVE_PATH, "w", encoding="utf-8") as f:
            json.dump(d, f, indent=2)
        messagebox.showinfo("Tersimpan!", f"Setelan disimpan ke:\n{SAVE_PATH}\n\nBilang ke aku kalau sudah cocok biar langsung dipasang permanen.")


if __name__ == "__main__":
    root = tk.Tk()
    app = EspTunerApp(root)
    root.mainloop()
