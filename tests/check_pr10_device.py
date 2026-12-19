"""Validate and extract aggregate counters from PR10 USB captures, without radio payloads."""
import argparse
import json
import re
from pathlib import Path


def fields(line):
    result = {}
    for k, v in re.findall(r"(\w+)=([\d.,]+)", line):
        if "," in v:
            result[k] = list(map(int, v.split(",")))
        else:
            result[k] = float(v) if "." in v else int(v)
    return result


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def parse(files):
    # Keep a completed run together even when another repeat was interrupted.
    results = {}
    active = None
    bench = []
    ota = []
    full = None
    for file in files:
        for line in file.read_bytes().decode("ascii", "ignore").splitlines():
            check(not re.search(r"PR(?:9|10) FAIL|Guru Meditation|abort\(\)", line), line[:100])
            m = re.search(r"PR9 SOAK_START label=(HR[34]_(?:MAX|BAL)) ", line)
            if m:
                active = dict(label=m[1], samples=[])
            if active:
                key = active["label"]
                if f"PR9 SOAK_{key} t=" in line:
                    active["samples"].append(fields(line))
                elif f"PR9 SOAK_DONE_{key} " in line:
                    active["done"] = fields(line)
                elif "HR4 metrics " in line and "done" in active:
                    active["metrics"] = fields(line)
                elif f"PR10 REBOOT {key} PASS" in line and "metrics" in active:
                    active["reboot"] = fields(line)
                    results[key] = active
                    active = None
            if "PR10 BENCH " in line:
                row = fields(line)
                row["hash"] = re.search(r"hash=([0-9a-f]{8})", line)[1]
                bench.append(row)
            if "PR10 FULL " in line:
                full = fields(line)
            if "PR10 " in line and "PASS" in line and "REBOOT" not in line:
                ota.append(line[line.index("PR10 "):])
    for label in ("HR3_MAX", "HR3_BAL", "HR4_MAX", "HR4_BAL"):
        run = results[label]
        end, metrics = run["done"], run["metrics"]
        check(end["sec"] >= 1800 and not end["err"] and end["exp"] and end["stack"], label)
        check(run["reboot"]["high"] == end["high"] and run["reboot"]["read"], label)
        check(end["written"] == metrics["data"] + metrics["ctrl"], label)
        check(end["erased"] == 4096 * (metrics["data_erases"] + metrics["ctrl_erases"]), label)
        check(bool(metrics["blocks"]) == label.startswith("HR4"), label)
        samples = run["samples"]
        check(samples and all(not s["err"] for s in samples), label)
        check(all(a["high"] < b["high"] for a, b in zip(samples, samples[1:])), label)
        run["missing_seconds"] = sorted(set(range(60, 1801, 60)) - {s["t"] for s in samples})
    if bench or full:
        check(full and full["pages"] == 1999 and full["high"] > 65535, "full mount")
        for profile in range(4):
            group = [r for r in bench if r["profile"] == profile]
            check(len(group) == 4 and len({(r["hash"], r["raw"]) for r in group}) == 1,
                  "input mismatch")
            check({(r["mode"], r["target"]) for r in group} ==
                  {(4, 0), (3, 0), (4, 8192), (3, 4096)}, "missing benchmark")
        for step in ("PENDING", "ROLLBACK", "CONFIRMED", "DOWNGRADE", "UPGRADE", "MIGRATION", "DEVICE"):
            check(any(f"PR10 {step}" in row for row in ota), step)
    return dict(soaks=results, benchmarks=bench, ota=ota, full=full)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", nargs="+", type=Path)
    parser.add_argument("--save", type=Path)
    args = parser.parse_args()
    data = parse(args.captures)
    if args.save:
        args.save.write_text(json.dumps(data, indent=2) + "\n", encoding="utf8")
    print("PASS", list(data["soaks"]), len(data["benchmarks"]), "benchmark rows")
