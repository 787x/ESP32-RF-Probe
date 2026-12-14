"""Check a complete USB serial capture from the PR1 test firmware."""
from pathlib import Path
import re
import sys

if len(sys.argv) not in (2, 3):
    sys.exit("Usage: python tests/check_device.py capture.log [after.log]")
try:
    log = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
    after = Path(sys.argv[2]).read_text(encoding="utf-8", errors="replace") if len(sys.argv) == 3 else ""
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
if len(sys.argv) == 3:
    if re.findall(markers, after) != ["POWER_CYCLE_PASS"]:
        sys.exit("FAIL device: missing or mixed power recovery stage")
    print("PASS checkpoint logs; physical disconnect requires operator confirmation")
print("PASS device: standby, manual, unavailable, extended DST, NVS recovery and RF Gate")
