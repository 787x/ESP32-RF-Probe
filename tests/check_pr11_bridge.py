"""Replay a noisy RP1 stream through the actual loopback HTTP bridge."""
import asyncio
import json
from pathlib import Path
import sys
from threading import Thread
from urllib.request import Request, urlopen
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create, frame
from probe import Client


class Device:
    timeout = .1

    def write(self, data):
        self.sent = data

    @property
    def in_waiting(self):
        return max(1, len(self.lines[0])) if self.lines else 0

    def read(self, size):
        return self.lines.pop(0) if self.lines else b""


device = Device()
with create(0, device) as server:
    Thread(target=server.serve_forever, daemon=True).start()
    request = Request(server.origin+"/rpc", data=f'RP1 test {server.key} {{"cmd":"status"}}'.encode(),
                      headers={"Content-Type":"application/octet-stream","Origin":server.origin})
    device.lines = [b"monitor log\n"]*24 + [frame(b'{"id":"other"}'),frame(b'{"id":"test"}')]
    assert json.load(urlopen(request)) == {"id":"test"}
    assert device.timeout == .1
    data = frame(b'{"id":"test","state":"done"}')
    device.lines = [b"log\n" + data[:12], data[12:]]
    assert json.load(urlopen(request))["state"] == "done"
    device.lines = [b"", frame(b'{"id":"test","state":"done"}')]
    assert json.load(urlopen(request))["state"] == "done"
    assert device.sent == frame(b"RP1 test - ?")
    try:
        urlopen(request)
        raise AssertionError("missing frame was accepted")
    except HTTPError as err:
        assert err.code == 504
    assert device.timeout == .1
    server.shutdown()
print("PASS delayed matching frame, missing frame, timeout restored")


async def lost_reply():
    client = Client("fake")
    client.port = Device()
    writes = []
    client.port.write = writes.append
    client.port.lines = [b"", frame(b'{"id":"fixed","state":"done","result":{"error":0}}')]
    from unittest.mock import patch
    with patch("probe.secrets.token_hex", return_value="fixed"):
        assert await client.call("status") == {"error": 0}
    assert len(writes) == 2 and writes[1] == frame(b"RP1 fixed - ?")
    assert client.usb_recoveries == 1


asyncio.run(lost_reply())
print("PASS lost USB reply recovered from original RP1 slot")
