"""Replay a noisy RP1 stream through the actual loopback HTTP bridge."""
import json
from pathlib import Path
import sys
from threading import Thread
from urllib.request import Request, urlopen
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from local_ui import create, frame


class Device:
    timeout = 3

    def write(self, data):
        self.sent = data

    def read_until(self, delimiter, size):
        return self.lines.pop(0) if self.lines else b""


device = Device()
with create(0, device) as server:
    Thread(target=server.serve_forever, daemon=True).start()
    request = Request(server.origin+"/rpc", data=f'RP1 test {server.key} {{"cmd":"status"}}'.encode(),
                      headers={"Content-Type":"application/octet-stream","Origin":server.origin})
    device.lines = [b"monitor log\n"]*24 + [frame(b'{"id":"other"}'),frame(b'{"id":"test"}')]
    assert json.load(urlopen(request)) == {"id":"test"}
    assert device.timeout == 3
    try:
        urlopen(request)
        raise AssertionError("missing frame was accepted")
    except HTTPError as err:
        assert err.code == 504
    assert device.timeout == 3
    server.shutdown()
print("PASS delayed matching frame, missing frame, timeout restored")
