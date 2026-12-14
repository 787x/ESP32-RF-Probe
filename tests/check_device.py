"""Check a complete USB serial capture from the PR1 test firmware."""
from pathlib import Path
import re
import sys

if len(sys.argv) != 2:
    sys.exit("Usage: python tests/check_device.py capture.log")
try:
    log = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
except OSError as exc:
    sys.exit(f"FAIL device: {exc}")
for line in log.splitlines():
    if "TEST FAIL" in line or "test: FAIL" in line or "Guru Meditation" in line:
        sys.exit(f"FAIL device: {line}")
stages = re.findall(r"test: (PASS mode \d+|ALL PASS)", log)
if stages != ["PASS mode 0", "PASS mode 2", "PASS mode 4", "ALL PASS"]:
    sys.exit(f"FAIL device: incomplete or unexpected sequence {stages}")
if "test: extended DST boundaries verified" not in log:
    sys.exit("FAIL device: missing extended DST checks")
cases = re.findall(r"test: NVS case (\d+) confirmed=(\d) disk=snapshot-([AB]) recovered", log)
expected = [(str(i), confirmed, disk) for confirmed in "01" for i, disk in enumerate("AABBA")]
if cases != expected:
    sys.exit(f"FAIL device: unexpected NVS recovery sequence {cases}")
print("PASS device: standby, manual, unavailable, extended DST, NVS recovery and RF Gate")
