"""Package only production C5 artifacts. Preserve paths in IDF flash_args."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

root = Path(__file__).resolve().parents[1]
images = {"0x2000":"bootloader/bootloader.bin", "0x8000":"partition_table/partition-table.bin",
          "0x1d000":"ota_data_initial.bin", "0x20000":"rf_probe.bin"}


def build_merged_bin(build: Path, dest: Path) -> Path:
    cmd = [
        sys.executable, "-m", "esptool", "--chip", "esp32c5", "merge-bin",
        "-o", str(dest),
        "--flash-mode", "dio",
        "--flash-freq", "80m",
        "--flash-size", "16MB",
    ]
    for addr, rel in images.items():
        cmd.extend([addr, str(build / rel)])
    subprocess.run(cmd, check=True)
    return dest


def package(build):
    info = json.loads((build/"project_description.json").read_text("utf8"))
    if (info["project_name"],info["target"],info["git_revision"]) != ("rf_probe","esp32c5","v5.5.4"):
        raise ValueError("wrong project, target or IDF")
    config = Path(info["config_file"]).read_bytes()
    if b"CONFIG_ESP_WIFI_CSI_ENABLED=y" not in config or b"CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" not in config:
        raise ValueError("requires CSI and rollback")
    cache = (build/"CMakeCache.txt").read_text("utf8")
    if re.search(r"^PROBE_[A-Z_]+:[^=]+=(?!OFF$|0$|FALSE$).+",cache,re.M|re.I):
        raise ValueError("test build settings found")
    flags = (build/"flash_args").read_text("utf8").splitlines()
    if "--flash_size 16MB" not in flags[0] or sorted(s.split() for s in flags[1:] if s.strip()) != sorted([k,v] for k,v in images.items()):
        raise ValueError("unexpected flash map")
    subprocess.run([sys.executable,root/"tests/check_layout.py",build],check=True)
    files = {name:(build/name).read_bytes() for name in [*images.values(),"flash_args"]}
    app = files["rf_probe.bin"]
    version = info["project_version"]
    if app[48:80].split(b"\0")[0].decode() != version:
        raise ValueError("app version differs from build metadata")
    files["index.html"] = (root/"components/probe/index.html").read_bytes()
    if files["index.html"] not in app:
        raise ValueError("offline UI is out of sync with firmware")
    files["INSTALL.txt"] = (f"RF Probe {version} / ESP32-C5 / IDF v5.5.4\n"
        "Blank matching 16 MiB boards only. From this extracted directory:\n"
        'python -m esptool --chip esp32c5 -p COM6 write_flash "@flash_args"\n'
        "Replace COM6 with the correct port. Do not run this on deployed devices.\n"
        "Application OTA: use only rf_probe.bin. Back up configuration and history first.\n"
        "Country IE TX is experimental. No air verification. See docs/USER_GUIDE.md.\n").encode()
    checksums = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n" for name,data in files.items())
    files["SHA256SUMS"] = checksums.encode()
    dest = build/f"rf-probe-c5-{version}.zip"
    with ZipFile(dest,"w") as z:
        for name,data in files.items():
            z.writestr(ZipInfo(name),data,compress_type=ZIP_DEFLATED)
    with ZipFile(dest) as z:
        if any(z.read(name)!=content for name,content in files.items()):
            raise ValueError("archive integrity")
    for name,data in files.items():
        print(name,len(data),hashlib.sha256(data).hexdigest())
    print(dest.name,dest.stat().st_size,hashlib.sha256(dest.read_bytes()).hexdigest())
    merged = build/f"rf-probe-c5-{version}-merged.bin"
    build_merged_bin(build, merged)
    merged_bytes = merged.read_bytes()
    print(merged.name,len(merged_bytes),hashlib.sha256(merged_bytes).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("build",type=Path)
    package(parser.parse_args().build)
