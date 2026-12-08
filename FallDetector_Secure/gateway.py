"""Receiver for one FallDetector ESP32 on the project LAN."""

import hashlib
import json
import sqlite3
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

from cryptography.exceptions import InvalidSignature, InvalidTag
from cryptography.hazmat.primitives.asymmetric.ed25519 import (
    Ed25519PrivateKey,
    Ed25519PublicKey,
)
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305


ROOT = Path(__file__).resolve().parent
HEADER_SIZE = 16
SIGNED_SIZE = 42
PACKET_SIZE = SIGNED_SIZE + 64
SENT, REJECTED, UNKNOWN, RETRY = 1, 2, 3, 4


def send_telegram(token, chat_id, centi_g):
    text = f"Peringatan FallDetector: indikasi jatuh terdeteksi ({centi_g / 100:.2f} g)."
    payload = json.dumps({"chat_id": chat_id, "text": text}).encode()
    request = Request(
        f"https://api.telegram.org/bot{token}/sendMessage",
        data=payload,
        headers={"Content-Type": "application/json"},
    )
    try:
        with urlopen(request, timeout=7) as response:
            reply = json.loads(response.read())
            return (SENT, 0) if reply.get("ok") is True else (UNKNOWN, 0)
    except HTTPError as error:
        with error:
            if error.code == 429:
                delay = 10
                try:
                    retry_after = json.loads(error.read()).get("parameters", {}).get("retry_after")
                    if type(retry_after) is int and retry_after > 0:
                        delay = retry_after
                except (ValueError, AttributeError, OSError):
                    pass
                return RETRY, time.time() + delay
            return (REJECTED, 0) if 400 <= error.code < 500 else (UNKNOWN, 0)
    except (URLError, OSError, ValueError, AttributeError):
        # A timeout may occur after Telegram accepted the message.
        return UNKNOWN, 0


class Gateway:
    def __init__(self, config, database):
        self.aead = ChaCha20Poly1305(bytes.fromhex(config["shared_key"]))
        self.device_key = Ed25519PublicKey.from_public_bytes(bytes.fromhex(config["device_public"]))
        self.ack_key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(config["gateway_seed"]))
        self.token = config["telegram_token"]
        self.db = database
        self.db.execute(
            """
            CREATE TABLE IF NOT EXISTS deliveries (
                nonce BLOB PRIMARY KEY,
                packet_hash BLOB NOT NULL,
                status INTEGER NOT NULL,
                retry_at REAL NOT NULL
            )
            """
        )

    def receive(self, packet):
        header = packet[:HEADER_SIZE]
        nonce = header[4:]
        if header[:4] != b"FD01" or nonce[:4] != b"\0" * 4 or not any(nonce[4:]):
            raise ValueError("invalid header")

        start = time.perf_counter_ns()
        self.device_key.verify(packet[SIGNED_SIZE:], packet[:SIGNED_SIZE])
        verified = time.perf_counter_ns()
        data = self.aead.decrypt(nonce, packet[HEADER_SIZE:SIGNED_SIZE], header)
        decrypted = time.perf_counter_ns()

        chat_id = int.from_bytes(data[:8], "big")
        centi_g = int.from_bytes(data[8:], "big")
        if not 0 < chat_id < (1 << 52) or not 250 <= centi_g <= 1386:
            raise ValueError("invalid alert data")

        packet_hash = hashlib.sha256(packet).digest()
        row = self.db.execute(
            "SELECT packet_hash, status, retry_at FROM deliveries WHERE nonce=?", (nonce,)
        ).fetchone()
        if row:
            saved_hash, status, retry_at = row
            if saved_hash != packet_hash:
                raise ValueError("nonce matched a different authenticated packet")
            if status != RETRY or time.time() < retry_at:
                return self.ack(nonce, status)

        print(
            f"KRIPTO GATEWAY | verifikasi_us={(verified - start) / 1000:.2f}"
            f" | dekripsi_us={(decrypted - verified) / 1000:.2f}"
            f" | paket_b={len(packet)}",
            flush=True,
        )

        # Commit UNKNOWN before calling Telegram. A retry after interruption
        # receives the saved result without another possible duplicate delivery.
        with self.db:
            self.db.execute(
                """
                INSERT INTO deliveries VALUES (?, ?, ?, 0)
                ON CONFLICT(nonce) DO UPDATE SET status=excluded.status, retry_at=0
                """,
                (nonce, packet_hash, UNKNOWN),
            )
        status, retry_at = send_telegram(self.token, chat_id, centi_g)
        with self.db:
            self.db.execute(
                "UPDATE deliveries SET status=?, retry_at=? WHERE nonce=?",
                (status, retry_at, nonce),
            )
        print(f"TELEGRAM | status={status}", flush=True)
        return self.ack(nonce, status)

    def ack(self, nonce, status):
        message = b"FDA1" + nonce + bytes([status])
        return message + self.ack_key.sign(message)


class Handler(BaseHTTPRequestHandler):
    def setup(self):
        self.request.settimeout(10)
        super().setup()

    def do_POST(self):
        if self.path != "/alert":
            self.respond(404)
            return
        if (
            self.headers.get_content_type() != "application/octet-stream"
            or self.headers.get("Transfer-Encoding") is not None
            or self.headers.get_all("Content-Length") != [str(PACKET_SIZE)]
        ):
            self.respond(400)
            return
        try:
            packet = self.rfile.read(PACKET_SIZE)
            if len(packet) != PACKET_SIZE:
                return
            ack = self.server.gateway.receive(packet)
        except (InvalidSignature, InvalidTag, ValueError):
            self.respond(403)
            return
        except (OSError, sqlite3.Error):
            self.respond(503)
            return
        self.respond(200, ack)

    def respond(self, status, body=b""):
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except OSError:
            pass


def main():
    try:
        config = json.loads((ROOT / "gateway_config.json").read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise SystemExit("Jalankan configure.py untuk membuat gateway_config.json.")
    key_id = hashlib.sha256(bytes.fromhex(config["device_public"])).hexdigest()[:16]
    with sqlite3.connect(ROOT / f"deliveries-{key_id}.sqlite3") as database:
        gateway = Gateway(config, database)
        with HTTPServer((config["bind_ip"], config["port"]), Handler) as server:
            server.gateway = gateway
            print(f"FallDetector siap pada http://{config['bind_ip']}:{config['port']}/alert")
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
