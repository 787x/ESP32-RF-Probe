"""Build standalone Windows executable dist/RF-Probe-Flasher.exe with PyInstaller."""
from __future__ import annotations

import hashlib
import importlib.util
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    missing = [m for m in ("PyInstaller", "esptool", "serial") if importlib.util.find_spec(m) is None]
    if missing:
        print(f"Missing required packages: {', '.join(missing)}")
        print("Install them with: python -m pip install pyinstaller esptool pyserial")
        return 1

    index_html = ROOT / "components" / "probe" / "index.html"
    if not index_html.is_file():
        print(f"Missing embedded Web UI: {index_html}")
        return 1

    add_data = f"{index_html};." if sys.platform == "win32" else f"{index_html}:."
    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--windowed",
        "--name", "RF-Probe-Flasher",
        "--distpath", str(ROOT / "dist"),
        "--workpath", str(ROOT / "build-exe"),
        "--specpath", str(ROOT / "build-exe"),
        "--paths", str(ROOT / "tools"),
        "--collect-data", "esptool",
        "--hidden-import", "esptool",
        "--hidden-import", "serial.tools.list_ports",
        "--add-data", add_data,
        str(ROOT / "tools" / "flasher.py"),
    ]
    print("Running:", " ".join(cmd))
    subprocess.run(cmd, check=True, cwd=str(ROOT))

    exe = ROOT / "dist" / ("RF-Probe-Flasher.exe" if sys.platform == "win32" else "RF-Probe-Flasher")
    if not exe.is_file():
        print(f"Expected output not found: {exe}")
        return 1
    data = exe.read_bytes()
    print(f"\nBuilt: {exe}")
    print(f"Size : {len(data)} bytes ({len(data) / (1024 * 1024):.2f} MiB)")
    print(f"SHA256: {hashlib.sha256(data).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
