"""Check a complete USB serial capture from the PR1 test firmware."""
from pathlib import Path
import hashlib
import re
import sys

if len(sys.argv) not in (2, 3):
    sys.exit("Usage: python tests/check_device.py capture.log [after.log]")
try:
    raw = Path(sys.argv[1]).read_bytes()
    log = raw.decode(errors="replace")
    resumed = Path(sys.argv[2]).read_bytes() if len(sys.argv) == 3 else b""
    after = resumed.decode(errors="replace")
except OSError as exc:
    sys.exit(f"FAIL device: {exc}")
for line in (log+"\n"+after).splitlines():
    if "TEST FAIL" in line or "test: FAIL" in line or "Guru Meditation" in line:
        sys.exit(f"FAIL device: {line}")
markers = r"test: (FIRST_WRITE_PASS|PASS mode \d+|TYPE_PASS|LENGTH_PASS|ALL PASS|POWER_CYCLE_REQUIRED|POWER_CYCLE_PASS)"
stages = re.findall(markers, log)
if stages != ["FIRST_WRITE_PASS", "PASS mode 0", "PASS mode 2", "PASS mode 4",
              "TYPE_PASS", "LENGTH_PASS", "ALL PASS", "POWER_CYCLE_REQUIRED"]:
    sys.exit(f"FAIL device: incomplete or unexpected sequence {stages}")
if "test: extended DST boundaries verified" not in log:
    sys.exit("FAIL device: missing extended DST checks")
cases = re.findall(r"test: NVS case (\d+) confirmed=(\d) disk=snapshot-([AB]) recovered", log)
expected = [(str(i), confirmed, disk) for confirmed in "01" for i, disk in enumerate("AABBA")]
if cases != expected:
    sys.exit(f"FAIL device: unexpected NVS recovery sequence {cases}")
# Only the archived, byte-identical 68c1bf9 captures predate RUN_ID.
legacy = hashlib.sha256(raw).hexdigest() == "7bb61ea174f93fb71c28075ac30bc2d8fd84bcc4029593b796fe3cab6f40d9f2"
ids = re.findall(r"test: POWER_CYCLE_REQUIRED RUN_ID=([0-9a-f]{16})\b", log)
if not legacy and len(ids) != 1:
    sys.exit("FAIL device: missing or invalid RUN_ID")
if len(sys.argv) == 3:
    if legacy:
        if hashlib.sha256(resumed).hexdigest() != "e56cd23611e0ed9697b5fbeaf815df173260a1a5bcba7368801eba7599b4d0af":
            sys.exit("FAIL device: unrecognized legacy pair")
    elif re.findall(r"test: POWER_CYCLE_PASS RUN_ID=([0-9a-f]{16})\b", after) != ids:
        sys.exit("FAIL device: missing or mismatched RUN_ID")
    if re.findall(markers, after) != ["POWER_CYCLE_PASS"]:
        sys.exit("FAIL device: missing or mixed power recovery stage")
    print("PASS checkpoint logs; physical disconnect requires operator confirmation")
print("PASS device: standby, manual, unavailable, extended DST, NVS recovery and RF Gate")
