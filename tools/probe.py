"""RP1 USB / BLE / HTTP client. Use PROBE_KEY for remote links."""
import argparse
import asyncio
import base64
import hashlib
import json
import os
from pathlib import Path
import secrets
import ssl
import time
import urllib.request
import zlib

SERVICE = "50520001-42e2-4002-9f2b-769180e155aa"
PIPE = SERVICE.replace("0001-", "0002-")


def frame(data):
    return f"!{len(data):08x}:{zlib.crc32(data):08x}:".encode() + data + b"\n"


def unpack(line):
    head, crc, data = line.rstrip(b"\n").split(b":", 2)
    if not head.startswith(b"!") or len(data) != int(head[1:], 16) or zlib.crc32(data) != int(crc, 16):
        raise ValueError("bad frame")
    return json.loads(data)


def usb_reply(port, ident, seconds, *, allow_error=False):
    """Read one matching RP1 response within a single wall-clock budget."""
    deadline = time.monotonic() + seconds
    pending = bytearray()
    while time.monotonic() < deadline:
        # Avoid per-byte OS reads and changing Windows COM settings in flight.
        available = min(port.in_waiting, 4096)
        if not available:
            time.sleep(.002)
            continue
        chunk = port.read(available)
        if not chunk:
            break
        pending.extend(chunk)
        while (end := pending.find(b"\n")) >= 0:
            line = bytes(pending[:end + 1])
            del pending[:end + 1]
            if len(line) > 24600:
                continue
            try:
                result = unpack(line)
            except ValueError:
                continue
            if isinstance(result, dict) and (result.get("id") == ident or
                    (allow_error and "error" in result and "id" not in result)):
                return result
        if len(pending) > 24600:
            pending.clear()
    return None


class Client:
    def __init__(self, address, insecure=False, ca=None):
        self.address = address
        self.usb_recoveries = 0
        self.key = os.getenv("PROBE_KEY", "-")
        self.insecure = insecure
        self.ca = ca
        self.ble = self.port = None

    async def __aenter__(self):
        if self.address.startswith("ble:"):
            from bleak import BleakClient
            self.ble = BleakClient(self.address[4:], pair=True)
            await self.ble.connect()
            self.q = asyncio.Queue(2048)
            await self.ble.start_notify(PIPE, lambda _, data: self.q.put_nowait(data))
            if os.name=="nt":
                await self.ble.stop_notify(PIPE)
                await asyncio.sleep(.25)
                await self.ble.start_notify(PIPE, lambda _, data: self.q.put_nowait(data))
        elif not self.address.startswith(("http://", "https://")):
            import serial
            self.port = serial.Serial(timeout=2, write_timeout=4)
            self.port.port = self.address
            self.port.dtr = False
            self.port.rts = False
            self.port.open()
            self.port.reset_input_buffer()
        return self

    async def __aexit__(self, *args):
        if self.port:
            self.port.close()
        if self.ble:
            await self.ble.disconnect()

    async def exchange(self, ident, body):
        data = f"RP1 {ident} {self.key} {body}".encode()
        if len(data) > 12288:
            raise ValueError("message exceeds RP1 limit")
        if self.port:
            self.port.write(frame(data))
            result = usb_reply(self.port, ident, self.port.timeout or 2, allow_error=True)
            if result is None:
                raise TimeoutError(ident)
            return result
        if self.ble:
            data += b"\n"
            for i in range(0, len(data), 20):
                from bleak.exc import BleakError
                for trial in range(6):
                    try:
                        await self.ble.write_gatt_char(PIPE, data[i:i+20], response=True)
                        break
                    except BleakError as exc:
                        if getattr(exc, "code", None) not in (14,17) or trial == 5:
                            raise
                        await asyncio.sleep(.04 * (trial + 1))
            reply = bytearray()
            while not reply.endswith(b"\n"):
                reply.extend(await asyncio.wait_for(self.q.get(), 10))
                if len(reply) > 24576:
                    raise ValueError("oversize reply")
            result = json.loads(reply)
            while "event" in result:
                reply = bytearray()
                while not reply.endswith(b"\n"):
                    reply.extend(await asyncio.wait_for(self.q.get(), 10))
                    if len(reply) > 24576:
                        raise ValueError("oversize reply")
                result = json.loads(reply)
            return result
        req = urllib.request.Request(self.address.rstrip("/") + "/rpc", data,
                                     {"Content-Type": "application/octet-stream"})
        ctx = None
        if self.ca:
            if not self.address.startswith("https://") or self.insecure:
                raise ValueError("--ca requires verified HTTPS")
            ctx = ssl.create_default_context(cafile=self.ca)
        elif self.insecure and self.address.startswith("https://"):
            ctx = ssl._create_unverified_context()
        with urllib.request.urlopen(req, timeout=10, context=ctx) as response:
            return json.load(response)

    async def call(self, cmd, *, resume_id=None, **params):
        ident = resume_id or secrets.token_hex(10)
        self.last_id = ident
        body = json.dumps(dict(cmd=cmd, **params), ensure_ascii=False, separators=(",", ":"))
        deadline = time.monotonic() + 180
        polled_after_loss = 0
        while time.monotonic() < deadline:
            try:
                answer = await self.exchange(ident, "?" if resume_id else body)
            except (TimeoutError, OSError) as exc:
                if self.port and isinstance(exc, TimeoutError) and polled_after_loss < 2:
                    # Retrieve only the same slot. Never replay a command after an ambiguous write.
                    polled_after_loss += 1
                    self.usb_recoveries += 1
                    resume_id = ident
                    continue
                raise TimeoutError(f"result unknown, resume with --resume {ident}") from exc
            if polled_after_loss and answer.get("state") == "unknown":
                raise TimeoutError(f"result unknown, resume with --resume {ident}")
            if answer.get("id") != ident:
                raise RuntimeError(answer)
            if answer.get("state") == "done":
                return answer["result"]
            if answer["state"] not in ("running", "accepted"):
                raise RuntimeError(answer)
            body = "?"
            await asyncio.sleep(.025)
        raise TimeoutError(ident)


async def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("address", help="COM6, ble:ADDRESS or http://192.168.4.1")
    parser.add_argument("cmd", nargs="?", default="status")
    parser.add_argument("params", nargs="?", default="{}", help="JSON object or @file")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--backup-settings", type=Path, help="export redacted settings, plans and profiles")
    action.add_argument("--restore-settings", type=Path, help="restore settings per object and verify")
    action.add_argument("--preview-profile", type=Path, help="JSON array of profiles for offline preview")
    parser.add_argument("--index", type=int, default=0)
    parser.add_argument("--frame", type=Path, help="save preview as a raw 802.11 frame without FCS")
    action.add_argument("--resume", help="poll an existing RP1 request ID")
    action.add_argument("--download", type=Path)
    action.add_argument("--install", type=Path)
    parser.add_argument("--ca", help="trusted certificate PEM for HTTPS")
    parser.add_argument("--insecure", action="store_true", help="skip TLS cert verify for local self-signed HTTPS")
    a = parser.parse_args()
    params = json.loads(Path(a.params[1:]).read_text(encoding="utf8") if a.params.startswith("@") else a.params)
    async with Client(a.address, insecure=a.insecure, ca=a.ca) as c:
        if a.resume:
            result = await c.call("", resume_id=a.resume)
        elif a.backup_settings or a.restore_settings:
            from probe_settings import backup, restore
            result = await (backup(c, a.backup_settings) if a.backup_settings else restore(c, a.restore_settings))
        elif a.preview_profile:
            profiles = json.loads(a.preview_profile.read_text("utf8"))
            selected = [p for p in profiles if p["id"] == a.index]
            if len(selected) != 1:
                parser.error("missing or duplicate profile ID")
            result = await c.call("beacon.preview", profile=selected[0])
            if not result["error"] and a.frame:
                with a.frame.open("xb") as f:
                    f.write(bytes.fromhex(result["frame"]))
        elif a.install:
            image = a.install.read_bytes()
            result = await c.call("ota.begin", size=len(image), sha256=hashlib.sha256(image).hexdigest(), confirm="INSTALL")
            sess = result.get("otaSession")
            for pos in range(0, len(image), 4096):
                if result["error"]:
                    break
                kw = dict(offset=pos, data=base64.b64encode(image[pos:pos+4096]).decode())
                if sess:
                    kw["otaSession"] = sess
                result = await c.call("ota.write", **kw)
            if not result["error"]:
                result = await c.call("ota.end", otaSession=sess)
        elif a.download:
            st = await c.call("status")
            dev_gen = st.get("generation", "")
            dev_id = f"{a.address}|{dev_gen}"
            fmt = params.get("format", 2)
            checkpoint = a.download.with_suffix(a.download.suffix + ".cursor")
            if checkpoint.exists():
                saved = json.loads(checkpoint.read_text())
                if saved["filter"] != params:
                    raise ValueError("filter changed")
                if saved.get("format", 2) != fmt:
                    raise ValueError("format changed")
                if saved.get("device") and saved["device"] != dev_id:
                    raise ValueError("device or history generation changed")
                if saved.get("generation") and dev_gen and saved["generation"] != dev_gen:
                    raise ValueError("device history generation changed")
            else:
                saved = dict(device=dev_id, format=fmt, filter=params, generation=dev_gen, cursor={}, size=0)
            with a.download.open("r+b" if checkpoint.exists() else "xb") as f:
                if os.fstat(f.fileno()).st_size < saved["size"]:
                    raise ValueError("truncated file")
                f.seek(saved["size"])
                f.truncate()
                while True:
                    result = await c.call("history", **(params | saved["cursor"]))
                    code = result.get("code")
                    if result["error"] or code not in (0, 1, 2, 5):
                        raise RuntimeError(result)
                    if code in (0, 1):
                        f.write(base64.b64decode(result.pop("data"), validate=True))
                        f.flush()
                        os.fsync(f.fileno())
                    saved.update(size=f.tell(), cursor={k: result[k] for k in ("generation", "epoch", "limit", "after", "hash")})
                    tmp = checkpoint.with_suffix(".cursor.tmp")
                    tmp.write_text(json.dumps(saved))
                    tmp.replace(checkpoint)
                    if code == 2 or result["done"]:
                        break
        else:
            result = await c.call(a.cmd, **params)
        print(json.dumps(result, ensure_ascii=False))
        if result.get("error"):
            raise SystemExit(1)


if __name__ == "__main__":
    asyncio.run(main())
