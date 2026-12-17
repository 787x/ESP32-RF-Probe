"""RP1 HTTP/HTTPS and UDP receiver with idempotent HR3 archival and durable prefix ACK."""
import argparse
import os
import hashlib
import hmac
import json
import sqlite3
import ssl
import re
import struct
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from socketserver import DatagramRequestHandler, UDPServer
from threading import Lock, Thread

from history_decode import decode

_DB_LOCK = Lock()


def _init_db(db):
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA synchronous=FULL")
    db.execute("CREATE TABLE IF NOT EXISTS archive (k TEXT PRIMARY KEY, data BLOB)")
    # Never promote legacy display-name rows to authenticated device identities.
    db.execute("CREATE TABLE IF NOT EXISTS records_v2 (device TEXT, generation TEXT, "
               "client INTEGER, rec_id TEXT, data BLOB NOT NULL, PRIMARY KEY(device,generation,client,rec_id))")
    db.execute("CREATE TABLE IF NOT EXISTS progress_v2 (device TEXT, generation TEXT, "
               "client INTEGER, durable_through TEXT, PRIMARY KEY(device,generation,client))")


def _advance_contiguous_prefix(db, device, generation, client):
    identity = (device, generation, client)
    row = db.execute("SELECT durable_through FROM progress_v2 WHERE device=? AND generation=? "
                     "AND client=?", identity).fetchone()
    cur = int(row[0]) if row else 0
    while db.execute("SELECT 1 FROM records_v2 WHERE device=? AND generation=? AND client=? "
                     "AND rec_id=?", (*identity, str(cur + 1))).fetchone():
        cur += 1
    db.execute("INSERT OR REPLACE INTO progress_v2 VALUES(?,?,?,?)", (*identity, str(cur)))
    return cur


def ingest(path, raw, device="default", client=0, *, tx=None, expected_generation=None):
    if not 0 < len(raw) <= 16384 or not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", device):
        raise ValueError("invalid packet or device")
    if tx is not None and (not re.fullmatch("[0-9a-f]{32}", tx)
                           or not re.fullmatch("[0-9a-f]{12}", device) or not expected_generation):
        raise ValueError("invalid transaction")
    client = int(client)
    if not 0 <= client <= 3:
        raise ValueError("invalid client")
    generation = rec_id = None
    identity = None
    content = raw
    if raw.startswith(b"{"):
        record = json.loads(raw)
        if not isinstance(record, dict) or record.get("gap"):
            raise ValueError("invalid object or history gap")
        if "hr3" in record:
            content = bytes.fromhex(record["hr3"])
            identity = str(record["generation"]), str(record["id"])
    elif raw.startswith(b"\x85\x01\xf4") and len(raw) >= 8:
        if (raw[3] not in (244,245) or raw[4] not in (244,245) or raw[5] != 89
                or int.from_bytes(raw[6:8],"big") != len(raw)-8):
            raise ValueError("invalid CBOR")
        content = raw[8:]
    elif raw.startswith(b"1,0,"):
        fields = raw.decode("ascii").strip().split(",")
        if len(fields) != 38:
            raise ValueError("invalid CSV")
        identity = fields[2], fields[3]
        content = bytes.fromhex(fields[-1])
    elif not raw.startswith(b"HR3"):
        raise ValueError("unsupported payload")
    if content.startswith(b"HR3"):
        parsed = decode(content)
        generation, rec_id = str(parsed["generation"]), int(parsed["id"])
        if (not rec_id or not int(generation) or parsed["token"] or parsed["pending"] or (identity and identity != (generation, str(rec_id)))
                or (expected_generation is not None and str(expected_generation) != generation)):
            raise ValueError("inconsistent HR3 identity")
        key = f"{device}/{client}/{generation}/{rec_id}"
    elif tx or identity or expected_generation or not raw.startswith(b"{"):
        raise ValueError("missing HR3")
    else:
        key = device + "/stats/" + hashlib.sha256(raw).hexdigest()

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
                        "INSERT OR IGNORE INTO records_v2(device, generation, client, rec_id, data) VALUES(?,?,?,?,?)",
                        (device, generation, client, str(rec_id), content),
                    )
                    existing = db.execute(
                        "SELECT data FROM records_v2 WHERE device=? AND generation=? AND client=? AND rec_id=?",
                        (device, generation, client, str(rec_id)),
                    ).fetchone()[0]
                    if existing != content:
                        raise ValueError("record identity conflict")
                    durable_through = _advance_contiguous_prefix(db, device, generation, client)
        finally:
            db.close()

    result = {"stored": key}
    if generation is not None and durable_through < rec_id:
        result["missingFrom"] = str(durable_through + 1)
    if generation is not None and durable_through >= rec_id:
        result["ack"] = {
            "generation": generation,
            "client": client,
            "through": str(rec_id),
            "device": device,
            "tx": tx,
            "confirm": "DURABLE PREFIX",
        }
    return result


def verify_prefix(path, device, generation, client, tx, expected_through):
    if (not re.fullmatch("[0-9a-f]{12}", device) or not re.fullmatch("[0-9a-f]{32}", tx)
            or not generation):
        raise ValueError("invalid verify-prefix request")
    client = int(client)
    expected = int(expected_through)
    if not 0 <= client <= 3 or expected <= 0:
        raise ValueError("invalid client or watermark")
    with _DB_LOCK:
        db = sqlite3.connect(path)
        try:
            with db:
                _init_db(db)
                durable = _advance_contiguous_prefix(db, device, str(generation), client)
        finally:
            db.close()
    if durable < expected:
        raise ValueError(f"incomplete durable prefix: have {durable}, need {expected}")
    return {
        "ack": {
            "generation": str(generation),
            "client": client,
            "through": str(durable),
            "device": device,
            "tx": tx,
            "confirm": "MIGRATE PREFIX",
        }
    }


def store(path, raw):
    """Backward-compatible helper returning the stored key string."""
    return ingest(path, raw)["stored"]


def query_progress(path):
    with _DB_LOCK:
        db = sqlite3.connect(path)
        try:
            _init_db(db)
            rows = db.execute(
                "SELECT device, generation, client, durable_through FROM progress_v2 "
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
            device = self.headers.get("X-Probe-Device", "default")
            if getattr(self.server, "device", "") and self.server.device != device:
                raise ValueError("unexpected device")
            client = int(self.headers.get("X-Probe-Client", "0"))
            if self.headers.get("X-Probe-Action") == "verify-prefix":
                res = verify_prefix(
                    self.server.path,
                    device,
                    self.headers.get("X-Probe-Generation"),
                    client,
                    self.headers.get("X-Probe-Tx", ""),
                    self.headers.get("X-Probe-Expected-Through", "0"),
                )
            else:
                n = int(self.headers["Content-Length"])
                if not 0 < n <= 16384:
                    raise ValueError("invalid length")
                raw = self.rfile.read(n)
                if len(raw) != n:
                    raise ValueError("truncated request")
                res = ingest(self.server.path, raw, device=device, client=client,
                             tx=self.headers.get("X-Probe-Tx"),
                             expected_generation=self.headers.get("X-Probe-Generation"))
            answer = json.dumps(res).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(answer)))
            self.end_headers()
            self.wfile.write(answer)
        except (KeyError, ValueError, TypeError, OSError, struct.error, IndexError, sqlite3.Error):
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
    parser.add_argument("--token", default=os.getenv("PROBE_ARCHIVE_TOKEN",""))
    parser.add_argument("--device", help="restrict HTTP ingest to a device ID")
    parser.add_argument("--tls-cert", default="")
    parser.add_argument("--tls-key", default="")
    parser.add_argument("--verbose", action="store_true")
    a = parser.parse_args()
    if bool(a.tls_key) != bool(a.tls_cert):
        parser.error("both --tls-key and --tls-cert are required")
    addr = (a.bind, a.port)
    with ThreadingHTTPServer(addr, Post) as http, UDPServer(addr, Datagram) as udp:
        http.path = udp.path = a.db
        http.token = a.token
        http.device = a.device
        http.verbose = a.verbose
        if a.tls_cert and a.tls_key:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(a.tls_cert, a.tls_key)
            http.socket = ctx.wrap_socket(http.socket, server_side=True)
        Thread(target=udp.serve_forever, daemon=True).start()
        http.serve_forever()
