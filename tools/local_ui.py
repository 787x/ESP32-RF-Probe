"""Serve only the embedded UI on loopback. An optional USB bridge uses a one-run token."""
import argparse
import hmac
import json
import secrets
import time
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from pathlib import Path
from threading import Lock

from probe import frame, usb_reply

PAGE = Path(__file__).resolve().parents[1] / "components/probe/index.html"


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/":
            return self.send_error(404)
        self.answer(PAGE.read_bytes(), "text/html; charset=utf-8")

    def answer(self, data, mime):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        self.connection.settimeout(6)
        if (self.path != "/rpc" or not self.server.device
                or self.headers.get("Origin") != self.server.origin
                or self.headers.get("Host") != self.server.origin[7:]
                or self.headers.get("Content-Type") != "application/octet-stream"):
            return self.send_error(403)
        try:
            n = int(self.headers.get("Content-Length", "0"))
            if not 0 < n <= 12288:
                raise ValueError()
            version, ident, key, body = self.rfile.read(n).split(b" ", 3)
            if (not hmac.compare_digest(key, self.server.key.encode()) or version != b"RP1"
                    or b"\n" in body or not ident or not all(
                        c in b"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-"
                        for c in ident
                    )):
                return self.send_error(403)
            port = self.server.device
            with self.server.lock:
                port.write(frame(b"RP1 " + ident + b" - " + body))
                # Reserve half the original deadline for a lost response.
                budget = port.timeout if port.timeout is not None else 3
                deadline = time.monotonic() + budget
                result = usb_reply(port, ident.decode(), budget / 2)
                if result is None and time.monotonic() < deadline:
                    port.write(frame(b"RP1 " + ident + b" - ?"))
                    result = usb_reply(port, ident.decode(), deadline - time.monotonic())
            if result is not None:
                self.answer(json.dumps(result).encode(), "application/json")
                return
            self.send_error(504)
        except (ValueError, OSError):
            self.send_error(400)


def create(port, device=None):
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.origin = "http://127.0.0.1:" + str(server.server_port)
    server.key = secrets.token_hex(16)
    server.device = device
    server.lock = Lock()
    return server


if __name__ == "__main__":
    args = argparse.ArgumentParser()
    args.add_argument("--port", type=int, default=8765)
    args.add_argument("--usb", help="optional bridge, e.g. COM6. Close other clients first.")
    opt = args.parse_args()
    device = None
    if opt.usb:
        import serial
        device = serial.Serial(timeout=3, write_timeout=3)
        device.port = opt.usb
        device.dtr = device.rts = False
        device.open()
    with create(opt.port, device) as server:
        print(server.origin)
        if device:
            print("Local bridge token:", server.key)
        try:
            server.serve_forever()
        finally:
            if device:
                device.close()
