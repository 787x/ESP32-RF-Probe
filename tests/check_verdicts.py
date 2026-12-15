"""Negative controls for check_monitor.py. Never modify the input capture."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

checker = Path(__file__).with_name("check_monitor.py")
capture = Path(sys.argv[1]).read_bytes()


def check(path, success, *options):
    proc = subprocess.run([sys.executable, checker, path, *options], capture_output=True)
    if (proc.returncode == 0) != success:
        raise RuntimeError((options, proc.stdout, proc.stderr))
    return proc.stdout


with tempfile.TemporaryDirectory() as folder:
    path = Path(folder) / "negative-control.log"
    path.write_bytes(capture)
    check(path, True, "--expect", "beacon24", "--expect", "beacon5", "--expect", "ble", "--expect", "csi")
    for key in ["beacon24", "beacon5", "ble", "ext", "published", "mac"]:
        missing = "csi" if key == "published" else key
        path.write_bytes(re.sub(rb"\b" + key.encode() + rb"=\d+", key.encode() + b"=0", capture))
        assert f"{missing}: BLOCKED".encode() in check(path, True)
        check(path, False, "--expect", missing)
    for old, new in [(b"stats_lost=0", b"stats_lost=1"), (b"measured id=4 ch=25", b"missing"),
                     (b"stop=0 timeout=0", b"stop=1 timeout=0"), (b"ALL PASS", b"TEST FAIL")]:
        assert old in capture
        path.write_bytes(capture.replace(old, new))
        check(path, False)
print("PASS negative controls: 6 unavailable sources and 4 broken capture cases")
