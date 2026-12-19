"""Run portable PR3 C tests, then independently decode and compare all exports."""
from pathlib import Path
import csv
import json
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
sys.dont_write_bytecode = True
from history_decode import records, decode

probe = root / "components/probe"
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
msvc = Path(cc).stem.lower() == "cl"


def run(directory, name, sources):
    exe = directory / (name + (".exe" if os.name == "nt" else ""))
    if msvc:
        flags = ["/nologo", "/std:clatest", "/O1", "/Zi", "/fsanitize=address",
                 "/Dstrncasecmp=_strnicmp", "/D_CRT_SECURE_NO_WARNINGS", "/wd4114", f"/Fe:{exe}"]
    else:
        flags = ["-std=gnu17", "-O1", "-g", "-fsanitize=address,undefined",
                 "-fno-omit-frame-pointer", "-o", exe]
    includes = [root / "tests/host", probe, probe / "include"]
    cmd = [cc, *flags, "-DCONFIG_ESP_WIFI_CSI_ENABLED", "-DCONFIG_BT_NIMBLE_EXT_SCAN",
           *(f"-I{x}" for x in includes), root / f"tests/{name}.c",
           *(probe / f"{s}.c" for s in sources)]
    subprocess.run(cmd, cwd=directory, check=True)
    subprocess.run([exe], cwd=directory, check=True)


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    run(work, "history_config", ["config", "history_policy", "filters", "posix_tz"])
    run(work, "history_host", ["config", "filters", "posix_tz"] + ["history_" + name for name in
                               ("cache", "codec", "compress", "export", "merge", "policy", "block", "store")])
    with (work / "export0").open("rb") as stream:
        reference = list(records(stream))
    require([r["type"] for r in reference] == list(range(12)) + [2, 2, 2, 2, 1], "incorrect type order")
    # Independent physical expectations, including zero and the unavailable sentinel.
    signals = [-77, None, -77, -77, -77] + [None] * 7 + [-49, -49, 0, None, -49]
    def check_signal(rows):
        require([row["rssi"] for row in rows] == signals, "signal values")
        require([bool(row["rssi_valid"]) for row in rows] ==
                [x is not None for x in signals], "signal validity")
    check_signal(reference)
    require(reference[1]["snapshot"] and not reference[1]["source_valid"] and
            reference[1]["rssi"] is None, "legacy AP must be unverified")
    require(reference[3]["snapshot_us"] == 4500000 and reference[3]["rssi"] == -77,
            "BLE snapshot")
    require(reference[5]["payload"]["dbm"] == -55, "lost ED")
    require(reference[8]["payload"]["airtime_fraction"] is None, "lost null")
    with (work / "export1").open("rb") as cbor:
        for ref in reference:
            header = cbor.read(8)
            require(header[:6] == bytes.fromhex("8501f4f4f459"), "invalid CBOR array")
            n = int.from_bytes(header[6:], "big")
            require(decode(cbor.read(n)) == ref, "CBOR mismatch")
        require(not cbor.read(1), "trailing CBOR")
    with (work / "export2").open() as stream:
        rows = [json.loads(line) for line in stream]
        check_signal(rows)
        require(rows[1]["rssi"] is None and not rows[1]["source_valid"] and
                rows[3]["rssi"] == -77 and rows[3]["snapshot"], "JSON snapshot validity")
        require([decode(bytes.fromhex(row["hr3"])) for row in rows] == reference, "JSON mismatch")
    with (work / "export3").open(newline="") as stream:
        rows = list(csv.reader(stream))
        require([int(row[33]) if row[33] else None for row in rows] == signals and
                [int(row[32]) for row in rows] == [x is not None for x in signals], "CSV signal")
        require(rows[1][33] == "" and rows[3][33] == "-77", "CSV RSSI")
        require(all(len(r) == 38 for r in rows), "CSV columns")
        require([decode(bytes.fromhex(row[-1])) for row in rows] == reference, "CSV mismatch")
    print("PASS independent HR3 v1 / CBOR / JSONL / CSV cross-check")
    from pr4_archive import exercise
    exercise(work)

    # Fail for each semantic reason before checking the archive hash.
    check = root / "tests/check_history_device.py"
    original = (root / "docs/evidence/pr3/close/soak.log").read_bytes()
    bad = work / "bad.log"
    for old, new, reason in (
        (b"PR3 STATS_ONLY", b"missing", "missing PR3 STATS_ONLY"),
        (b"commits=309", b"commits=0", "STATS_ONLY coverage"),
        (b"ap=616", b"ap=0", "missing device sample"),
        (b"ble=491", b"ble=0", "missing device sample"),
        (b"ticket=18", b"ticket=0", "STOP did not complete"),
        (b"STOP PASS", b"STOP BUSY", "missing PR3 STOP PASS"),
        (b"control=527644", b"control=527643", "wear totals"),
        (b"erases=111/2025", b"erases=110/2025", "wear totals"),
        (b"purged=2", b"purged=0", "configuration evidence"),
    ):
        require(old in original, "missing fixture")
        bad.write_bytes(original.replace(old, new))
        result = subprocess.run([sys.executable, check, bad, "--closeout"],
                                capture_output=True, text=True)
        require(result.returncode and reason in result.stderr, (old, result.stderr))
    print("PASS nine negative closeout cases")
