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
args = parser.parse_args()
raw = args.capture.read_bytes()
log = raw.decode(errors="replace")
require(not re.search("Guru Meditation|PR3 FAIL|abort\\(|watchdog got triggered", log), "device failure")
samples = re.findall(r"PR3 SAMPLE ([a-f0-9]+)", log)
require(samples, "no HR3 sample")
sample = decode(bytes.fromhex(samples[0]))
boots = re.findall(r"PR3 start state=(\d+) schema=6 high=(\d+) generation=(\d+) scanning=0", log)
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
