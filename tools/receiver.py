"""Local RP1 JSON/JSONL HTTP and UDP receiver with idempotent HR3 archival."""
import argparse
import hashlib
import json
import sqlite3
from http.server import BaseHTTPRequestHandler, HTTPServer
from socketserver import DatagramRequestHandler, UDPServer
from threading import Thread

from history_decode import decode


def store(path, raw):
    if len(raw) > 16384:
        raise ValueError("oversize")
    record = json.loads(raw)
    if "hr3" in record:
        if record["gap"]:
            raise ValueError("gap requires manual reconciliation")
        wire = bytes.fromhex(record["hr3"])
        parsed = decode(wire)
        if not parsed["id"] or str(parsed["id"]) != record["id"] or str(parsed["generation"]) != record["generation"]:
            raise ValueError("inconsistent HR3 identity")
        key = record["generation"] + "/" + record["id"]
        content = wire
    else:
        key = "stats/" + hashlib.sha256(raw).hexdigest()
        content = raw
    db = sqlite3.connect(path)
    try:
        with db:
            db.execute("CREATE TABLE IF NOT EXISTS archive (k TEXT PRIMARY KEY, data BLOB)")
            db.execute("INSERT OR IGNORE INTO archive VALUES (?,?)", (key, content))
            if db.execute("SELECT data FROM archive WHERE k=?", (key,)).fetchone()[0] != content:
                raise ValueError("identity conflict")
    finally:
        db.close()
    return key


class Post(BaseHTTPRequestHandler):
    def do_POST(self):
        self.connection.settimeout(5)
        try:
            n = int(self.headers["Content-Length"])
            if not 0 < n <= 16384:
                raise ValueError()
            key = store(self.server.path, self.rfile.read(n))
            answer = json.dumps(dict(stored=key)).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(answer)))
            self.end_headers()
            self.wfile.write(answer)
        except (KeyError, ValueError, TypeError, OSError):
            self.send_error(400)


class Datagram(DatagramRequestHandler):
    def handle(self):
        try:
            print(store(self.server.path, self.rfile.read()))
        except (KeyError, ValueError, TypeError):
            print("rejected datagram")

    def finish(self):
        self.rfile.close()
        self.wfile.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9010)
    parser.add_argument("--db", default="probe.sqlite")
    a = parser.parse_args()
    addr = (a.bind, a.port)
    with HTTPServer(addr, Post) as http, UDPServer(addr, Datagram) as udp:
        http.path = udp.path = a.db
        Thread(target=udp.serve_forever, daemon=True).start()
        http.serve_forever()
