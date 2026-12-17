"""RP1 HTTP/HTTPS and UDP receiver with idempotent HR3 archival and durable prefix ACK."""
import argparse
import hashlib
import hmac
import json
import sqlite3
import ssl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from socketserver import DatagramRequestHandler, UDPServer
from threading import Lock, Thread

from history_decode import decode

_DB_LOCK = Lock()


def _init_db(db):
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA synchronous=FULL")
    db.execute("CREATE TABLE IF NOT EXISTS archive (k TEXT PRIMARY KEY, data BLOB)")
    db.execute(
        "CREATE TABLE IF NOT EXISTS records ("
        "device TEXT NOT NULL, generation TEXT NOT NULL, rec_id INTEGER NOT NULL, "
        "data BLOB NOT NULL, PRIMARY KEY (device, generation, rec_id))"
    )
    db.execute(
        "CREATE TABLE IF NOT EXISTS progress ("
        "device TEXT NOT NULL, generation TEXT NOT NULL, client INTEGER NOT NULL, "
        "durable_through INTEGER NOT NULL, PRIMARY KEY (device, generation, client))"
    )


def _advance_contiguous_prefix(db, device, generation, client):
    row = db.execute(
        "SELECT durable_through FROM progress WHERE device=? AND generation=? AND client=?",
        (device, generation, client),
    ).fetchone()
    cur = int(row[0]) if row else 0
    while True:
        nxt = db.execute(
            "SELECT 1 FROM records WHERE device=? AND generation=? AND rec_id=?",
            (device, generation, cur + 1),
        ).fetchone()
        if not nxt:
            break
        cur += 1
    db.execute(
        "INSERT INTO progress(device, generation, client, durable_through) VALUES(?,?,?,?) "
        "ON CONFLICT(device, generation, client) DO UPDATE SET durable_through=excluded.durable_through",
        (device, generation, client, cur),
    )
    return cur


def ingest(path, raw, device="default", client=0):
    if len(raw) > 16384:
        raise ValueError("oversize")
    client = int(client)
    if not 0 <= client <= 3:
        raise ValueError("invalid client")
    generation = None
    rec_id = None
    if raw[:1] == b"{":
        record = json.loads(raw)
        if "hr3" in record:
            if record.get("gap"):
                raise ValueError("gap requires manual reconciliation")
            wire = bytes.fromhex(record["hr3"])
            parsed = decode(wire)
            if (
                not parsed["id"]
                or str(parsed["id"]) != str(record["id"])
                or str(parsed["generation"]) != str(record["generation"])
            ):
                raise ValueError("inconsistent HR3 identity")
            generation = str(record["generation"])
            rec_id = int(parsed["id"])
            key = generation + "/" + str(rec_id)
            content = wire
        else:
            key = "stats/" + hashlib.sha256(raw).hexdigest()
            content = raw
    elif raw[:3] == b"HR3":
        parsed = decode(raw)
        if not parsed["id"]:
            raise ValueError("invalid HR3 id")
        generation = str(parsed["generation"])
        rec_id = int(parsed["id"])
        key = generation + "/" + str(rec_id)
        content = raw
    else:
        raise ValueError("unsupported payload")

    durable_through = 0
    with _DB_LOCK:
        db = sqlite3.connect(path)
        try:
            with db:
                _init_db(db)
                db.execute("INSERT OR IGNORE INTO archive VALUES (?,?)", (key, content))
                if db.execute("SELECT data FROM archive WHERE k=?", (key,)).fetchone()[0] != content:
                    raise ValueError("identity conflict")
                if generation is not None and rec_id is not None:
                    db.execute(
                        "INSERT OR IGNORE INTO records(device, generation, rec_id, data) VALUES(?,?,?,?)",
                        (device, generation, rec_id, content),
                    )
                    existing = db.execute(
                        "SELECT data FROM records WHERE device=? AND generation=? AND rec_id=?",
                        (device, generation, rec_id),
                    ).fetchone()[0]
                    if existing != content:
                        raise ValueError("record identity conflict")
                    durable_through = _advance_contiguous_prefix(db, device, generation, client)
        finally:
            db.close()

    result = {"stored": key}
    if generation is not None and durable_through > 0:
        result["ack"] = {
            "generation": generation,
            "client": client,
            "through": str(durable_through),
            "confirm": "DURABLE PREFIX",
        }
    return result


def store(path, raw):
    """Backward-compatible helper returning the stored key string."""
    return ingest(path, raw)["stored"]


def query_progress(path):
    with _DB_LOCK:
        db = sqlite3.connect(path)
        try:
            _init_db(db)
            rows = db.execute(
                "SELECT device, generation, client, durable_through FROM progress "
                "ORDER BY device, generation, client"
            ).fetchall()
            total = db.execute("SELECT COUNT(*) FROM archive").fetchone()[0]
        finally:
            db.close()
    return {
        "total": total,
        "progress": [
            {
                "device": r[0],
                "generation": r[1],
                "client": r[2],
                "through": str(r[3]),
            }
            for r in rows
        ],
    }


class Post(BaseHTTPRequestHandler):
    def _authorized(self):
        tok = getattr(self.server, "token", "")
        if not tok:
            return True
        hdr = self.headers.get("Authorization", "")
        return hdr.startswith("Bearer ") and hmac.compare_digest(hdr[7:], tok)

    def do_HEAD(self):
        self.send_response(200)
        self.end_headers()

    def do_GET(self):
        if not self._authorized():
            return self.send_error(401)
        if self.path in ("/status", "/progress"):
            answer = json.dumps(query_progress(self.server.path)).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(answer)))
            self.end_headers()
            self.wfile.write(answer)
            return
        self.send_error(404)

    def do_POST(self):
        self.connection.settimeout(5)
        if not self._authorized():
            return self.send_error(401)
        try:
            n = int(self.headers["Content-Length"])
            if not 0 < n <= 16384:
                raise ValueError("invalid length")
            device = self.headers.get("X-Probe-Device", "default")[:64]
            client = int(self.headers.get("X-Probe-Client", "0"))
            raw = self.rfile.read(n)
            res = ingest(self.server.path, raw, device=device, client=client)
            answer = json.dumps(res).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(answer)))
            self.end_headers()
            self.wfile.write(answer)
        except (KeyError, ValueError, TypeError, OSError):
            self.send_error(400)

    def log_message(self, fmt, *args):
        if getattr(self.server, "verbose", False):
            super().log_message(fmt, *args)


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
    parser.add_argument("--token", default="")
    parser.add_argument("--tls-cert", default="")
    parser.add_argument("--tls-key", default="")
    parser.add_argument("--verbose", action="store_true")
    a = parser.parse_args()
    addr = (a.bind, a.port)
    with ThreadingHTTPServer(addr, Post) as http, UDPServer(addr, Datagram) as udp:
        http.path = udp.path = a.db
        http.token = a.token
        http.verbose = a.verbose
        if a.tls_cert and a.tls_key:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(a.tls_cert, a.tls_key)
            http.socket = ctx.wrap_socket(http.socket, server_side=True)
        Thread(target=udp.serve_forever, daemon=True).start()
        http.serve_forever()
