"""Generate configuration on the user's computer without embedding old credentials."""

from getpass import getpass
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import re

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305


ROOT = Path(__file__).resolve().parent
PORT = 8787


def cpp_key(name, data):
    values = ", ".join(f"0x{byte:02x}" for byte in data)
    return f"static const uint8_t {name}[{len(data)}] = {{{values}}};"


def write_private(path, content):
    with open(
        path, "x", encoding="utf-8", opener=lambda file, flags: os.open(file, flags, 0o600)
    ) as output:
        output.write(content)


def main():
    header = ROOT / "FallDetector_Secure" / "Secrets.h"
    config = ROOT / "gateway_config.json"
    if header.exists() or config.exists():
        raise SystemExit("Konfigurasi sudah ada. Gunakan konfigurasi itu agar kunci tetap sama.")

    ip = IPv4Address(input("IPv4 Wi-Fi laptop (dari ipconfig): ").strip())
    if ip.is_unspecified or ip.is_loopback or ip.is_multicast or int(ip) == 0xFFFFFFFF:
        raise SystemExit("Masukkan IPv4 adaptor Wi-Fi laptop yang terhubung ke ESP32.")

    ssid = input("Nama Wi-Fi (SSID): ")
    password = getpass("Password Wi-Fi: ")
    token = getpass("Token bot Telegram yang sudah ada: ").strip()
    owner_id = input("Chat ID untuk pesan startup (opsional, Enter untuk lewati): ").strip()
    if not ssid or any(ord(c) < 32 for c in ssid + password):
        raise SystemExit("SSID harus diisi dan pengaturan Wi-Fi harus berupa teks biasa.")
    if not re.fullmatch(r"[0-9]+:[A-Za-z0-9_-]{20,}", token):
        raise SystemExit("Format token Telegram tidak valid.")
    if owner_id and not re.fullmatch(r"[0-9]{1,16}", owner_id):
        raise SystemExit("Chat ID startup harus berisi angka.")

    shared = ChaCha20Poly1305.generate_key()
    device = Ed25519PrivateKey.generate()
    gateway = Ed25519PrivateKey.generate()
    headers = ["#pragma once", "#include <stdint.h>", ""]
    settings = {
        "WIFI_SSID": ssid,
        "WIFI_PASSWORD": password,
        "BOT_TOKEN": token,
        "CHAT_ID_PEMILIK": owner_id,
        "FD_GATEWAY_URL": f"http://{ip}:{PORT}/alert",
    }
    headers.extend(
        f"static const char {key}[] = {json.dumps(value, ensure_ascii=False)};"
        for key, value in settings.items()
    )
    headers.extend([
        "",
        cpp_key("FD_SHARED_KEY", shared),
        cpp_key("FD_ESP32_SEED", device.private_bytes_raw()),
        cpp_key("FD_GATEWAY_PUBLIC", gateway.public_key().public_bytes_raw()),
    ])
    config_content = json.dumps({
        "bind_ip": str(ip),
        "port": PORT,
        "telegram_token": token,
        "shared_key": shared.hex(),
        "device_public": device.public_key().public_bytes_raw().hex(),
        "gateway_seed": gateway.private_bytes_raw().hex(),
    }, indent=2)
    write_private(header, "\n".join(headers) + "\n")
    try:
        write_private(config, config_content + "\n")
    except OSError:
        header.unlink()
        raise

    print("Konfigurasi dibuat. Jalankan gateway.py lalu buka FallDetector_Secure.ino.")


if __name__ == "__main__":
    main()
