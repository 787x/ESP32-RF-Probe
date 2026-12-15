"""Capture a native USB power cycle, tolerating Windows re-enumeration."""
from argparse import ArgumentParser
from pathlib import Path
import re
import time

import serial
from serial.tools import list_ports

parser = ArgumentParser()
parser.add_argument("port")
parser.add_argument("before", type=Path)
parser.add_argument("after", type=Path)
parser.add_argument("--timeout", type=int, default=300)
args = parser.parse_args()
ids = re.findall(rb"POWER_CYCLE_REQUIRED RUN_ID=([0-9a-f]{16})", args.before.read_bytes())
if len(ids) != 1:
    raise SystemExit("expected one checkpoint")
target = next(p for p in list_ports.comports() if p.device == args.port)
if not target.serial_number:
    raise SystemExit("native USB serial number required")


def present():
    return any(p.device == args.port and p.serial_number == target.serial_number
               for p in list_ports.comports())


deadline = time.monotonic() + args.timeout
print("ready", ids[0].decode(), flush=True)
while present():
    if time.monotonic() >= deadline:
        raise SystemExit("no disconnect")
    time.sleep(.05)
print("disconnected", flush=True)
data = bytearray()
with args.after.open("xb", buffering=0) as log:
    while time.monotonic() < deadline:
        if not present():
            time.sleep(.05)
            continue
        try:
            with serial.Serial(None, 115200, timeout=.1) as port:
                port.dtr = port.rts = False
                port.port = args.port
                port.open()
                print("opened", flush=True)
                while time.monotonic() < deadline:
                    chunk = port.read(256)
                    log.write(chunk)
                    data.extend(chunk)
                    if b"TEST FAIL" in data or b"Guru Meditation" in data:
                        raise SystemExit("failure during boot")
                    if b"POWER_CYCLE_PASS RUN_ID=" + ids[0] in data:
                        print("matched", ids[0].decode())
                        raise SystemExit(0)
                    if len(data) > 1024:
                        del data[:-512]
        except (OSError, serial.SerialException):
            time.sleep(.05)
raise SystemExit("missing matching power-on checkpoint")
