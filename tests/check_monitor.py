"""Validate a PR2 USB capture without conflating missing transmitters with success."""
from argparse import ArgumentParser
from pathlib import Path
import re
import subprocess
import sys

parser = ArgumentParser()
parser.add_argument("capture", type=Path)
parser.add_argument("--soak", action="store_true")
parser.add_argument("--review3", action="store_true", help="require third-review regression evidence")
parser.add_argument("--require-mac", action="store_true", help="require a separate 802.15.4 transmitter")
parser.add_argument("--expect", action="append", default=[],
                    choices=("beacon24", "beacon5", "ble", "ext", "csi", "mac", "dfs", "csi-filter"),
                    help="repeat for each controlled source, missing observation fails the run")
parser.add_argument("--peer", type=Path, help="additional controlled S3 receiver capture")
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
if args.review3:
    require("PASS detached load/save exclusion, selector, revision and duplicate completion" in log,
            "missing asynchronous load regression")
    require("PASS ED quarantine, BLE progress, late success/failure (no RF)" in log,
            "missing ED quarantine regression")
    require("PASS reordered FIFO, loss attribution, filtered activity and 1200000 us split" in log,
            "missing capture and quality regression")
    quality = re.search(r"channel reports=(\d+) uncertain=(\d+)", log)
    require(quality and 0 <= int(quality[2]) <= int(quality[1]) and int(quality[1]) > 0,
            "missing or inconsistent channel quality counts")
    print(f"PASS review 3: {quality[1]} channel reports, {quality[2]} uncertain")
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
print(f"PASS exclusive scheduling: {duration} s, slow reader drops={end[2]}")
expected = set(args.expect)
if args.require_mac:
    expected.add("mac")
seen = {k: last[k] for k in ("beacon24", "beacon5", "ble", "ext", "csi", "mac")}
seen["dfs"] = sum(map(int, re.findall(r"DFS ch=\d+ state=5 err=0 tuned=[1-9]\d* frames=(\d+)", log)))
filtered = re.search(r"fixed ch=\d+ CSI filtered=(\d+)", log)
seen["csi-filter"] = int(filtered[1]) if filtered else 0
if ("schema=5 " in log or "schema=6 " in log or "schema=7 " in log):
    bound = re.search(r"schema maximum (\d+) bytes", log)
    blob = re.search(r"blob roundtrip (\d+)", log)
    require(bound and blob and 4000 < int(blob[1]) <= int(bound[1]) <= 8192,
            "missing large NVS snapshot roundtrip or invalid schema bound")
    if seen["beacon24"] or seen["beacon5"]:
        require(re.search(r"AP slot samples=[1-9]\d*", log), "missing AP cache verification")
if "schema=4 " in log or ("schema=5 " in log or "schema=6 " in log or "schema=7 " in log):
    require("PASS scheduler faults, timeout, cancellation, late completion and rollback" in log,
            "missing isolated failure tests")
    require("PASS survey intervals, rates, IE suites" in log, "missing deterministic statistics tests")
    require("PASS synthetic queue overflow" in log, "missing pipeline tests")
    mem = [dict((k, int(v)) for k, v in re.findall(r"(\w+)=(\d+)", line))
           for line in log.splitlines() if "pr2: mem min=" in line]
    require(len(mem) == len(rows), "missing memory samples")
    for k in ("min", "largest", "psmin", "pslargest", "parser", "radio"):
        values = [r[k] for r in mem]
        require(min(values) > 0, f"invalid resource measurements: {k}")
        print(f"{k}: min={min(values)} last={values[-1]}")
    seen["csi"] = mem[-1]["published"]
    require(seen["csi"] <= last["csi"], "CSI published exceeds valid reports")
    measured = {(int(i), int(ch)) for i, ch in re.findall(
        r"measured id=(\d+) ch=(\d+) listen=[1-9]\d* observations=", log)}
    required = {(1, ch) for ch in (1, 6, 11, 36, 40, 44, 48)} | {(2, 0)}
    required |= {(i, ch) for i in (3, 4) for ch in (11, 15, 20, 25)}
    require(required <= measured, f"missing measured intervals: {required - measured}")
    require("stats_lost=0 channel_lost=0" in log, "fast consumer lost statistics")
    print("PASS measured intervals and deterministic survey checks")
if args.peer:
    peer = args.peer.read_bytes().decode(errors="replace")
    require("peer: PASS passive / active / UUID / manufacturer / passive" in peer
            and "abort()" not in peer and "Guru Meditation" not in peer, "incomplete S3 test")
    groups = re.findall(r"active=(\d) uuid=(\w+) manufacturer=(\w+) adv=(\d+) rsp=(\d+) bad=(\d+) filtered=(\d+)", peer)
    require(len(groups) == 5, "missing peer groups")
    for index, (active, uuid, company, adv, rsp, bad, count) in enumerate(groups):
        positive = index in (0, 1, 4)
        require(int(active) == (index in (1, 2, 3)) and (uuid, company) ==
                ("FFF1" if index == 2 else "FFF0", "FFFE" if index == 3 else "FFFF"), "peer identity")
        require(int(bad) == 0 and (int(adv) >= 2 if positive else not int(adv) and int(count) > 0)
                and (int(rsp) >= 2 if index == 1 else not int(rsp)), "BLE response or filter mismatch")
    print("PASS controlled S3 passive, active and negative filter groups")
    ext = re.search(r"ext complete=(\d+) fragments=(\d+) losses=(\d+)", peer)
    if ext:
        require(int(ext[1]) >= 2, "missing complete extended reports")
        print(f"PASS controlled extended payload, complete={ext[1]}, fragments={ext[2]}, losses={ext[3]}")
        seen["ext"] += int(ext[1])
for key, count in seen.items():
    missing = "NOT RUN (CSI disabled)" if key.startswith("csi") and "PASS CSI CAP_NO_BUILD" in log else "BLOCKED (no observation)"
    print(f"{key}: {str(count) + ' observed' if count else missing}")
require(all(seen[k] for k in expected), f"missing required observations: {sorted(k for k in expected if not seen[k])}")
