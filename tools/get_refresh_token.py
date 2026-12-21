#!/usr/bin/env python3
"""
Ambil refresh token Spotify lewat alur PKCE. TIDAK butuh Client Secret.

Kenapa PKCE: alur "Authorization Code" biasa mengharuskan Client Secret
tertanam di perangkat. Board yang duduk di meja bukan tempat menyimpan
rahasia -- siapa pun yang bisa membaca flash-nya bisa membacanya juga.
PKCE dibuat persis untuk keadaan itu: hanya Client ID yang dipakai, dan
bukti kepemilikan dibangun dari angka acak sekali pakai.

Sebelum menjalankan:
  1. Buat app di https://developer.spotify.com/dashboard
  2. Tambahkan Redirect URI persis:  http://127.0.0.1:8888/callback
     (Spotify menolak "localhost" untuk loopback, harus 127.0.0.1)
  3. Salin Client ID dari halaman Settings. Client Secret TIDAK diperlukan.

Jalankan:
  python get_refresh_token.py <client_id>

Catatan: di alur PKCE, Spotify MENGGANTI refresh token setiap kali token
diperbarui. Firmware menyimpan yang terbaru ke NVS sendiri, jadi nilai di
config.h hanya dipakai sekali saat pertama.
"""

import base64
import hashlib
import http.server
import json
import os
import re
import secrets
import socket
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request
import webbrowser

PORT = 8888
REDIRECT_URI = f"http://127.0.0.1:{PORT}/callback"
SCOPES = "user-read-currently-playing user-read-playback-state"

result = {}
done = threading.Event()


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path != "/callback":
            self.send_response(404)
            self.end_headers()
            return
        q = urllib.parse.parse_qs(parsed.query)
        result["code"] = q.get("code", [None])[0]
        result["state"] = q.get("state", [None])[0]
        result["error"] = q.get("error", [None])[0]

        ok = bool(result["code"])
        body = "Berhasil. Kembali ke terminal." if ok else f"Gagal: {result['error']}"
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.end_headers()
        self.wfile.write(
            f"<meta charset=utf-8><body style='font-family:system-ui;padding:40px'>"
            f"<h2>{body}</h2></body>".encode("utf-8"))
        done.set()

    def log_message(self, *args):
        pass


def port_is_free(port: int) -> bool:
    with socket.socket() as s:
        try:
            s.bind(("127.0.0.1", port))
            return True
        except OSError:
            return False


def b64url(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).decode().rstrip("=")


def main():
    if not port_is_free(PORT):
        sys.exit(f"Port {PORT} sedang dipakai proses lain. Tutup dulu, lalu ulangi.")

    client_id = sys.argv[1].strip() if len(sys.argv) > 1 else ""
    if not client_id:
        client_id = input("Client ID : ").strip()
    if not re.fullmatch(r"[0-9a-fA-F]{32}", client_id):
        sys.exit(f"Client ID harus 32 karakter heksa; yang diberikan "
                 f"{len(client_id)} karakter.\n"
                 f"Ambil dari halaman Settings app di dashboard Spotify.")
    print(f"Client ID : {client_id}")
    print("Client Secret tidak diperlukan pada alur ini.\n")

    # PKCE: verifier acak disimpan di sini, hanya turunan hash-nya yang
    # dikirim ke Spotify. Saat menukar kode, verifier aslinya dikirim sebagai
    # bukti bahwa permintaan ini berasal dari proses yang sama.
    verifier = b64url(secrets.token_bytes(64))
    challenge = b64url(hashlib.sha256(verifier.encode()).digest())
    state = secrets.token_urlsafe(16)

    auth_url = "https://accounts.spotify.com/authorize?" + urllib.parse.urlencode({
        "client_id": client_id,
        "response_type": "code",
        "redirect_uri": REDIRECT_URI,
        "scope": SCOPES,
        "state": state,
        "code_challenge_method": "S256",
        "code_challenge": challenge,
    })

    server = http.server.HTTPServer(("127.0.0.1", PORT), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    print("Membuka browser untuk meminta izin...")
    print("Kalau tidak terbuka sendiri, buka tautan ini:\n")
    print(auth_url + "\n")
    webbrowser.open(auth_url)

    if not done.wait(timeout=300):
        sys.exit("Tidak ada balasan dalam 5 menit.")
    server.shutdown()

    if result.get("error"):
        sys.exit(f"Spotify menolak: {result['error']}")
    if result.get("state") != state:
        sys.exit("State tidak cocok - callback ditolak.")

    data = urllib.parse.urlencode({
        "grant_type": "authorization_code",
        "code": result["code"],
        "redirect_uri": REDIRECT_URI,
        "client_id": client_id,
        "code_verifier": verifier,
    }).encode()
    req = urllib.request.Request(
        "https://accounts.spotify.com/api/token",
        data=data,
        headers={"Content-Type": "application/x-www-form-urlencoded"},
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            tok = json.load(r)
    except urllib.error.HTTPError as e:
        sys.exit(f"Penukaran token gagal ({e.code}): {e.read().decode()}")

    refresh = tok.get("refresh_token")
    if not refresh:
        sys.exit(f"Tidak ada refresh_token di balasan: {tok}")

    # Tulis langsung ke secrets.h (diabaikan oleh .gitignore supaya aman di GitHub).
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    cfg = os.path.join(root, "secrets.h")
    example = os.path.join(root, "secrets.h.example")
    written = False
    try:
        if not os.path.isfile(cfg):
            if os.path.isfile(example):
                src = open(example, encoding="utf-8").read()
            else:
                src = (
                    '#pragma once\n'
                    '#define WIFI_SSID              ""\n'
                    '#define WIFI_PASS              ""\n'
                    '#define SPOTIFY_CLIENT_ID      ""\n'
                    '#define SPOTIFY_REFRESH_TOKEN  ""\n'
                )
        else:
            src = open(cfg, encoding="utf-8").read()
        src = re.sub(r'(#define\s+SPOTIFY_CLIENT_ID\s+)"[^"]*"',
                     lambda m: m.group(1) + f'"{client_id}"', src)
        src = re.sub(r'(#define\s+SPOTIFY_REFRESH_TOKEN\s+)"[^"]*"',
                     lambda m: m.group(1) + f'"{refresh}"', src)
        open(cfg, "w", encoding="utf-8").write(src)
        written = True
    except OSError as e:
        print(f"Gagal menulis secrets.h: {e}")

    print("\n" + "=" * 64)
    if written:
        print(f"SUDAH DITULIS ke {cfg}")
        print("Jangan lupa isi WIFI_SSID & WIFI_PASS di secrets.h, lalu compile dan flash.")
    else:
        print("Salin dua baris ini ke secrets.h:\n")
        print(f'#define SPOTIFY_CLIENT_ID      "{client_id}"')
        print(f'#define SPOTIFY_REFRESH_TOKEN  "{refresh}"')
    print("=" * 64)
    print("\nJangan bagikan refresh token itu - siapa pun yang memilikinya bisa")
    print("membaca aktivitas pemutaran akun Spotify-mu.")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nberhenti.")
