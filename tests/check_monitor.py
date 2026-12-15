"""Validate a PR2 USB capture without conflating missing transmitters with success."""
from argparse import ArgumentParser
from pathlib import Path
import re
import subprocess
import sys

parser = ArgumentParser()
parser.add_argument("capture", type=Path)
parser.add_argument("--soak", action="store_true")
parser.add_argument("--require-mac", action="store_true", help="require a separate 802.15.4 transmitter")
args = parser.parse_args()
log = args.capture.read_bytes().decode(errors="replace")


def require(condition, message):
    if not condition:
        sys.exit(f"FAIL monitor: {message}")


subprocess.run([sys.executable, str(Path(__file__).with_name("check_device.py")),
                str(args.capture)], check=True)
require("PASS parsing, configuration and 10000 arbiter transitions" in log, "missing unit tests")
require("mode=1 state=5" in log, "automatic boot did not reach MONITOR_READY")
require("abort() was called" not in log and "watchdog got triggered" not in log, "reset or watchdog")
rows = [dict((k, int(v)) for k, v in re.findall(r"(\w+)=(-?\d+)", line))
        for line in log.splitlines() if "pr2: t=" in line]
require(len(rows) >= 2, "missing samples")
end = re.search(r"windows pass duration=(\d+) slow_drops=(\d+)", log)
require(end and int(end[2]) > 0, "missing controlled subscriber overflow")
duration = int(end[1])
require(duration >= (1800 if args.soak else 10), "run too short")
require(rows[0]["t"] == 0 and duration - 11 <= rows[-1]["t"] <= duration, "incomplete run")
for prev, row in zip(rows, rows[1:]):
    require(0 < row["t"] - prev["t"] <= 11, "gap or reboot")
    for key in ("ed", "stats", "csi", "ble", "beacon24", "beacon5", "mac"):
        require(row[key] >= prev[key], f"counter decreased: {key}")
for radio in range(1, 5):
    matches = re.findall(rf"pr2: id={radio} switches=(\d+) err=(-?\d+) start=(\d+) "
                         r"stop=(\d+) timeout=(\d+) actual=(\d+) rx=(\d+)", log)
    require(len(matches) == len(rows), f"missing radio samples for {radio}")
    require(all(all(int(v) == 0 for v in m[1:5]) for m in matches), f"driver fault on {radio}")
    require(int(matches[-1][0]) > 1 and int(matches[-1][5]) > 0, f"radio {radio} inactive")
    print(f"radio {radio}: switches={matches[-1][0]} actual_us={matches[-1][5]} rx={matches[-1][6]}")
for key in ("heap", "psram"):
    values = [row[key] for row in rows]
    print(f"{key}: first={values[0]} min={min(values)} last={values[-1]}")
last = rows[-1]
require(last["stats"] and last["ed"], "no statistics or energy samples")
for key in ("beacon24", "beacon5", "ble", "ext", "csi", "mac"):
    print(f"{key}: {last[key] or 'NOT OBSERVED'}")
if args.require_mac:
    require(last["mac"], "external 802.15.4 frame missing")
print(f"PASS scheduler and pipeline: {duration} s, slow reader drops={end[2]}")
