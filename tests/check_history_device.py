"""Validate the isolated history stress log, including a CRC-checked HR3 sample."""
import argparse
from pathlib import Path
import hashlib
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
sys.dont_write_bytecode = True
from history_decode import decode


def require(value, reason):
    if not value:
        raise SystemExit(reason)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("capture", type=Path)
parser.add_argument("--progress", action="store_true")
parser.add_argument("--reliability", action="store_true",
                    help="also check loss samples, config reuse and post-reboot LONG_TERM run")
parser.add_argument("--closeout", action="store_true", help="require all soak tail checks")
parser.add_argument("--target", action="store_true", help="schema 7 targeted integration log")
parser.add_argument("--build", type=Path, help="image directory containing rf_probe.elf and .bin")
parser.add_argument("--source", help="tested Git revision for the build")
args = parser.parse_args()
require(not (args.closeout and args.progress), "closeout requires a complete capture")
if args.closeout:
    args.reliability = True
raw = args.capture.read_bytes()
log = raw.decode(errors="replace")
require(not re.search("Guru Meditation|PR3 FAIL|abort\\(|watchdog got triggered", log), "device failure")


def numbers(pattern):
    row = re.search(pattern, log)
    require(row, "missing " + pattern)
    return tuple(map(int, row.groups()))


def image_identity():
    prefixes = re.findall(r"ELF file SHA256:\s+([a-f0-9]+)", log)
    require(len(prefixes) >= 2 and len(set(prefixes)) == 1, "firmware changed or missing reboot")
    if args.build:
        require(args.source and re.fullmatch("[0-9a-f]{7,40}", args.source), "source revision")
        if prefixes[0] == "0a64a0f08":
            require(args.source.startswith("f6225e5"), "wrong target source")
        elf = hashlib.sha256((args.build / "rf_probe.elf").read_bytes()).digest()
        image = (args.build / "rf_probe.bin").read_bytes()
        require(elf.hex().startswith(prefixes[0]) and elf in image[:512], "ELF/image mismatch")
        print("source", args.source, "elf", elf.hex(), "image", hashlib.sha256(image).hexdigest())
    elif args.target:
        require(prefixes[0] == "0a64a0f08" and hashlib.sha256(raw).hexdigest() ==
                "64e854960bcde494b01ad784594d2c56b58b93d3139d997d345527433511deb6",
                "supply --build and --source for new target")
        print("archived source f6225e5 ELF 0a64a0f08")
    else:
        require(prefixes[0] == "8e0ea97b9" and
                hashlib.sha256(raw).hexdigest() ==
                "871e7e3b7b6df869024c3a7b3c7928118d44bc45ae6e5fa7de76f3fcfe0555ab",
                "supply --build and --source for new firmware")
        print("archived source 2d88f8f ELF 8e0ea97b9")


if args.target:
    require(not args.closeout and not args.progress and not args.reliability, "separate capture")
    rows = [dict(re.findall(r"(\w+)=([\d/]+)", line)) for line in log.splitlines()
            if "PR3 walks " in line]
    require(len(rows) >= 6 and len({r["generation"] for r in rows}) == 1, "walk evidence")
    for k in ("rounds", "saved"):
        pair = rows[-1][k].split("/")
        require(len(pair) == 2 and min(map(int, pair)) >= 3, k)
    require(all(int(r["durable"]) <= int(r["accepted"]) for r in rows), "retry totals")
    require(int(rows[-1]["durable"]) > 0, "BLOCKED no compensation observed")
    sample = re.search(r"PR3 CSI rssi=(-?\d+) hr3=([a-f0-9]+)", log)
    require(sample, "BLOCKED no CSI export")
    csi = decode(bytes.fromhex(sample[2]))
    require(csi["type"] == 2 and csi["rssi_valid"] and csi["rssi"] == int(sample[1])
            and csi["generation"] == int(rows[0]["generation"]), "CSI wire mismatch")
    free, total = numbers(r"snapshot switch PASS schema=7 NVS free=(\d+) total=(\d+)")
    require(0 < free < total, "NVS")
    require("snapshot switch PASS schema=7" in log and "PR3 DONE" in log, "configuration")
    attempts, ticket = numbers(r"Flash STOP expiry and retry PASS attempts=(\d+) ticket=(\d+)")
    require(attempts >= 3 and ticket, "stop retries")
    ack, gap, high = numbers(r"VERIFY PASS protected ACK=(\d+) gap=(\d+) high=(\d+)")
    require(ack == gap == high and ack, "ACK recovery")
    image_identity()
    print("PASS schema 7 walks, CSI dBm", csi["rssi"], rows[-1], hashlib.sha256(raw).hexdigest())
    sys.exit(0)

samples = re.findall(r"PR3 SAMPLE ([a-f0-9]+)", log)
require(samples, "no HR3 sample")
sample = decode(bytes.fromhex(samples[0]))
boots = re.findall(r"PR3 start state=(\d+) schema=[67] high=(\d+) generation=(\d+) scanning=0", log)
require(boots and sample["generation"] == int(boots[0][2]) and sample["type"] == 6,
        "unexpected source generation or type")
print("sample", sample["id"], "bytes", len(samples[0]) // 2, "raw body", sample["raw"],
      "Wi-Fi", sample["payload"]["radio"][1]["received"])
rows = [dict(re.findall(r"(\w+)=([\d/]+)", line)) for line in log.splitlines()
        if "PR3 s=" in line and "export=" in line]
require(rows, "missing samples")
previous = int(boots[0][1])
for row in rows:
    require(row["state"] == "2" and int(row["high"]) > previous, f"progress {row}")
    require(0 < int(row["live"]) <= 262144, "quota")
    require(all(row[k] == "0/0" for k in ("delivery", "cache", "write")), "stats losses")
    previous = int(row["high"])
last = rows[-1]
secs = int(last["s"])
require([int(r["s"]) for r in rows] == list(range(5, secs + 1, 5)), "missing sample")
for key in ("heap", "ext", "stack"):
    print(key, [min(a) for a in zip(*(map(int, row[key].split("/")) for row in rows))])
print("elapsed", secs, "seconds", "commits", previous - int(boots[0][1]))
print("program B/s", int(last["written"])/secs, "generated B/s", int(last["generated"])/secs)
print("mean charged original bytes", int(last["generated"])/(previous-int(boots[0][1])-int(last["roll"])))
print("rollups", last["roll"], "erase count", int(last["erased"]) // 4096,
      "peak cache", last["peak"], "compared", last["cmp"], "exported bytes", last["export"])
print("sha256", hashlib.sha256(raw).hexdigest())
if not args.progress:
    require(secs >= 1800 and int(last["roll"]) and int(last["erased"]) > 8192, "stress")
    require(all(int(last[k]) for k in ("wifi", "ble", "ed", "cmp", "export")), "no observations")
    commit = re.search(r"PR3 SOAK PASS high=(\d+)", log)
    require(commit and len(boots) == 2 and boots[1][1] == commit[1]
            and boots[1][2] == boots[0][2], "recovery generation or high ID mismatch")
    require("PR3 RECOVERY PASS" in log and "PR3 DONE" in log, "recovery did not finish")
    print("PASS history stress and software reboot")

if args.reliability:
    quality = re.findall(r"PR3 quality windows=(\d+) incomplete=(\d+).*?ble_loss=(\d+,\d+,\d+)", log)
    require(quality and all(row[2] == "0,0,0" for row in quality), "BLE loss or missing quality")
    require(int(last["roll"]) > 1 and int(last["oldest"]) > int(boots[0][1]), "no turnover")
    require(int(last["written"]) > 0 and int(last["generated"]) > 0, "no persisted records")
    print("windows / incomplete", *quality[-1][:2])
    print("programmed / original charged", int(last["written"]) / int(last["generated"]))
    if not args.progress:
        require("PR3 reuse and allocation rollback PASS" in log and
                "PR3 privacy purge PASS" in log, "missing configuration checks")
        post = re.search(r"PR3 LONG_TERM PASS stats_s=30 seconds=(\d+) high=(\d+) commits=(\d+) "
                         r"generated=(\d+) written=(\d+) erased=(\d+)", log)
        require(post, "missing LONG_TERM run")
        seconds, high, commits, generated, written, erased = map(int, post.groups())
        require(seconds >= 90 and high == int(boots[1][1]) + commits and commits > 0
                and generated > 0 and written > 0, "post-restart accounting mismatch")
        print("LONG_TERM mean B", generated/commits, "generated B/s", generated/seconds,
              "program B/s", written/seconds, "erased B", erased,
              "7996 KiB estimate h", 7996*1024*seconds/generated/3600)

if args.closeout:
    seconds, count, generated, written = numbers(
        r"PR3 STATS_ONLY seconds=(\d+) commits=(\d+) generated=(\d+) written=(\d+)")
    require(seconds >= 240 and min(count, generated, written) > 0, "STATS_ONLY coverage")
    ap, ble = numbers(r"PR3 snapshots ap=(\d+) ble=(\d+)")
    require(ap and ble, "BLOCKED missing device sample")
    ticket, attempts = numbers(r"PR3 STOP PASS ticket=(\d+) attempts=(\d+)")
    require(ticket and 1 <= attempts <= 12, "STOP did not complete")
    control, data, retire, rotation, ce, de = numbers(
        r"PR3 wear control=(\d+) data=(\d+) retirement=(\d+) rotation=(\d+) erases=(\d+)/(\d+)")
    if "schema=6 high=" in log:
        # Only the pinned original is eligible. Its firmware asserted the
        # totals before printing wear and STOP PASS, without separate fields.
        require(not args.build, "use archived evidence mode for v6")
        total, erased = 5263304, 2136 * 4096
    else:
        total, erased = numbers(r"PR3 totals written=(\d+) erased=(\d+)")
        require(re.search(r"PR3 STOP PASS ticket=\d+ attempts=\d+ result=0 scanning=0", log),
                "STOP terminal state")
    require(control + data == total and (ce + de) * 4096 == erased and
            retire + rotation <= control and min(ce, de, control, data) > 0, "wear totals")
    require(re.search(r"PR3 privacy purge PASS purged=[1-9]\d*", log) and
            re.search(r"PR3 reuse and allocation rollback PASS epoch=[1-9]\d* pending=[1-9]\d*", log)
            and "PR3 empty migration rc=0 token=1" in log, "configuration evidence")
    image_identity()
    print("PASS closeout STATS_ONLY B/s", generated / seconds, "snapshots", ap, ble, "ticket", ticket)
