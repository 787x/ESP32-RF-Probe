"""Core logic for the ESP32-C5 RF Probe USB installer and setup wizard.

All business logic is kept free of tkinter so it can be unit-tested on the host
and reused by both the desktop GUI (tools/flasher.py) and scripts.
"""
from __future__ import annotations

import asyncio
import base64
from dataclasses import asdict, dataclass, field
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any, Callable
from zipfile import BadZipFile, ZipFile

from flash_layout import verify_metadata

ROOT = Path(__file__).resolve().parents[1]
ESP_APP_DESC_MAGIC = 0xABCD5432
ESP_IMAGE_MAGIC = 0xE9
PARTITION_MAGIC = b"\xaa\x50"

REQUIRED_IMAGES = {
    "0x2000": "bootloader/bootloader.bin",
    "0x8000": "partition_table/partition-table.bin",
    "0x1d000": "ota_data_initial.bin",
    "0x20000": "rf_probe.bin",
}

SECRET_CONFIG_KEYS = ("net.key", "net.key2", "net.apkey")
SECRET_PROFILE_FIELDS = ("ap_password", "sta_password", "backup_password")

LogFn = Callable[[str], None]
ProgressFn = Callable[[float, str], None]

_HEX32_RE = re.compile(r"\b[0-9a-f]{32}\b")
_KV_SECRET_RE = re.compile(
    r"((?:net\.key2|net\.key|net\.apkey|ap_password|sta_password|backup_password|PROBE_KEY)\s*[=:]\s*)([^\r\n,\"'}]+)",
    re.IGNORECASE,
)


@dataclass
class PortInfo:
    device: str
    description: str
    hwid: str = ""
    recommended: bool = False

    def label(self) -> str:
        prefix = "★ " if self.recommended else ""
        return f"{prefix}{self.device} — {self.description}" if self.description else f"{prefix}{self.device}"


@dataclass
class ChipInfo:
    chip: str
    mac: str
    flash_size: str
    raw_output: str = ""


@dataclass
class FirmwareInfo:
    path: Path
    kind: str  # "merged_bin" | "release_zip" | "app_bin"
    version: str
    project_name: str
    size: int
    sha256: str
    can_full_install: bool
    flash_pairs: list[tuple[str, str]] = field(default_factory=list)
    app_only_pairs: list[tuple[str, str]] = field(default_factory=list)
    note: str = ""
    sibling_hashes: tuple[str, ...] = ()
    zip_member_app: str = "rf_probe.bin"

    def kind_label(self) -> str:
        if self.kind == "merged_bin":
            return "单文件合并全量固件"
        if self.kind == "release_zip":
            return "正式发布包 (.zip，已校验 SHA-256)"
        if self.can_full_install:
            return "应用镜像（已检测到同目录引导与分区表）"
        return "仅应用镜像（不可直接刷入空白芯片）"


@dataclass
class SetupProfile:
    # Master switch
    enabled: bool = True

    # Tab 1: 基础与启动
    sync_time: bool = True
    device_name: str = ""
    region_country: str = "keep"  # "keep" or ISO-2 / "00"
    timezone: str = "keep"  # "keep" or POSIX TZ
    system_mode: str = "keep"  # "keep" or "0".."4"
    log_level: str = "keep"  # "keep" or "0".."4"

    # Tab 2: 工作模式与无线采集
    work_mode: str = "keep"  # "keep" | "interactive" | "silent_usb" | "silent_window"
    offline_s: int = 300
    window_s: int = 60
    rf_preset: str = "keep"  # "keep" or "0".."5"
    wifi_enabled: str = "keep"  # "keep" | "on" | "off"
    wifi_band24: str = "keep"
    wifi_band5: str = "keep"
    wifi_dfs: str = "keep"
    wifi_csi: str = "keep"
    ble_enabled: str = "keep"
    ieee_enabled: str = "keep"
    ieee_rx: str = "keep"
    ieee_energy: str = "keep"

    # Tab 3: 网络、Wi-Fi 与安全
    preset_baseline: dict[str, str] = field(default_factory=dict)
    network_snapshot: dict[str, str] = field(default_factory=dict)
    net_mode: str = "keep"  # "keep" or "0".."3"
    ap_ssid: str = ""
    ap_password: str = ""
    ap_channel: str = "keep"  # "keep" or "1".."11"
    sta_ssid: str = ""
    sta_password: str = ""
    backup_ssid: str = ""
    backup_password: str = ""
    ap_bootstrap: str = "keep"  # "keep" or "0".."2"
    privacy_address: str = "keep"  # "keep" or "0".."2"
    privacy_ssid: str = "keep"  # "keep" | "on" | "off"
    privacy_name: str = "keep"  # "keep" | "on" | "off"

    # Tab 4: 离线存储与压缩
    storage_preset: str = "keep"  # "keep" or "6".."11"
    storage_enabled: str = "keep"  # "keep" | "on" | "off"
    storage_mode: str = "keep"  # "keep" or "0".."2"
    storage_compression: str = "keep"  # "keep" or "0".."4"
    storage_block_bytes: str = "keep"  # "keep" or decimal integer string
    format_history: bool = False

    # Tab 5: 高级与批量部署
    settings_bundle_path: str = ""
    extra_kv_text: str = ""
    tls_cert_path: str = ""
    tls_key_path: str = ""


@dataclass
class ProvisionResult:
    status: dict[str, Any]
    key: str
    rebooted: bool
    applied_keys: list[str]
    time_synced: bool = False
    bundle_restored: bool = False
    tls_installed: bool = False
    history_formatted: bool = False
    bootstrap_mode: int | None = None
    active_port: str = ""


def esptool_cmd(*args: str) -> list[str]:
    """Return the argv prefix to invoke esptool in source or frozen mode."""
    if getattr(sys, "frozen", False):
        return [sys.executable, "--esptool-worker", *args]
    return [sys.executable, "-m", "esptool", *args]


def run_esptool_worker(argv: list[str]) -> int:
    """In-process esptool entrypoint used by the PyInstaller frozen binary."""
    import esptool

    try:
        esptool.main(argv)
        return 0
    except SystemExit as exc:
        code = exc.code
        if code is None:
            return 0
        if isinstance(code, int):
            return code
        print(code, file=sys.stderr)
        return 1
    except Exception as exc:
        print(f"esptool error: {exc}", file=sys.stderr)
        return 1


def resolve_offline_ui() -> Path | None:
    """Locate bundled index.html in PyInstaller _MEIPASS or source tree."""
    if getattr(sys, "frozen", False):
        meipass = Path(getattr(sys, "_MEIPASS", Path(sys.executable).parent))
        candidate = meipass / "index.html"
        if candidate.is_file():
            return candidate
    candidate = ROOT / "components" / "probe" / "index.html"
    if candidate.is_file():
        return candidate
    return None


def redact_kv_text(text: str) -> str:
    """Redact secret values in key=value configuration text for safe logging."""
    out_lines: list[str] = []
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k.strip() in SECRET_CONFIG_KEYS and v:
                out_lines.append(f"{k}=***")
                continue
        out_lines.append(line)
    return "\n".join(out_lines)


def redact_message(msg: str) -> str:
    """Scrub likely passwords and 32-hex device keys from arbitrary log text."""
    scrubbed = _KV_SECRET_RE.sub(r"\1***", msg)
    scrubbed = _HEX32_RE.sub(lambda m: f"{m.group(0)[:4]}...{m.group(0)[-4:]}(redacted)", scrubbed)
    return scrubbed


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def list_usb_ports() -> list[PortInfo]:
    """Enumerate serial ports, placing Espressif native USB Serial/JTAG first."""
    from serial.tools import list_ports

    scored: list[tuple[int, PortInfo]] = []
    for p in list_ports.comports():
        vid = getattr(p, "vid", None)
        pid = getattr(p, "pid", None)
        desc = (p.description or "").strip()
        hwid = (p.hwid or "").strip()
        desc_l = desc.lower()
        score = 0
        recommended = False
        if vid == 0x303A and pid == 0x1001:
            score = 100
            recommended = True
        elif vid == 0x303A:
            score = 90
            recommended = True
        elif "usb jtag" in desc_l or "esp32" in desc_l:
            score = 80
            recommended = True
        elif vid in (0x10C4, 0x1A86, 0x0403):
            score = 50
        elif "usb" in desc_l or "serial" in desc_l:
            score = 20
        info = PortInfo(device=p.device, description=desc, hwid=hwid, recommended=recommended)
        scored.append((score, info))
    scored.sort(key=lambda item: (-item[0], item[1].device))
    return [item[1] for item in scored]


def _parse_app_desc(data: bytes, offset: int) -> tuple[str, str]:
    """Extract (project_name, version) from esp_app_desc_t at image_offset + 32."""
    desc_off = offset + 32
    if len(data) < desc_off + 80:
        raise ValueError("固件镜像长度不足，无法读取应用头信息。")
    magic = struct.unpack_from("<I", data, desc_off)[0]
    if magic != ESP_APP_DESC_MAGIC:
        raise ValueError("未找到有效的 ESP-IDF 应用描述头（magic 不匹配）。")
    version = data[desc_off + 16 : desc_off + 48].split(b"\x00", 1)[0].decode("utf8", errors="replace").strip()
    project = data[desc_off + 48 : desc_off + 80].split(b"\x00", 1)[0].decode("utf8", errors="replace").strip()
    return project, version


def _parse_sha256sums(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            raise ValueError(f"SHA256SUMS 格式无效：{line!r}")
        digest, name = parts[0].lower(), parts[1].strip().lstrip("*")
        if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise ValueError(f"SHA256SUMS 摘要无效：{digest!r}")
        if name in out:
            raise ValueError("重复校验项")
        out[name] = digest
    return out


def _parse_flash_args(text: str) -> list[tuple[str, str]]:
    pairs: list[tuple[str, str]] = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("-"):
            continue
        parts = line.split()
        if len(parts) == 2 and parts[0].startswith("0x"):
            pairs.append((parts[0].lower(), parts[1]))
    return pairs


def _verify_image(data: bytes, *, padded=False) -> None:
    from esptool.bin_image import LoadFirmwareImage

    try:
        image = LoadFirmwareImage("esp32c5", data)
        valid = (image.chip_id == 23 and image.append_digest and image.segments
                 and image.checksum == image.calculate_checksum()
                 and image.stored_digest == image.calc_digest)
        if valid:
            payload_end = 24 + sum(8 + len(seg.data) for seg in image.segments)
            end = (payload_end // 16 + 1) * 16 + 32
            if end == len(data) or (padded and not data[end:].strip(b"\xff")):
                return
    except Exception as exc:
        raise ValueError("ESP32-C5 镜像无效或截断") from exc
    raise ValueError("ESP32-C5 镜像校验和、摘要或长度不匹配")


def inspect_firmware(path: str | Path) -> FirmwareInfo:
    """Identify and validate a merged .bin, release .zip, or app .bin file."""
    p = Path(path).resolve()
    if not p.is_file():
        raise ValueError(f"固件文件不存在：{p}")
    size = p.stat().st_size
    if size < 128:
        raise ValueError("固件文件过小，不是有效的 ESP32-C5 镜像。")

    if p.suffix.lower() == ".zip":
        try:
            with ZipFile(p, "r") as zf:
                names = set(zf.namelist())
                required_meta = {"flash_args", "SHA256SUMS"}
                missing = sorted((required_meta | set(REQUIRED_IMAGES.values())) - names)
                if missing:
                    raise ValueError(f"发布包缺少必要文件：{', '.join(missing)}")
                sums = _parse_sha256sums(zf.read("SHA256SUMS").decode("utf8"))
                if len(names) != len(zf.namelist()) or not (names - {"SHA256SUMS"}) <= sums.keys():
                    raise ValueError("发布包存在重复文件或 SHA256SUMS 不完整")
                for name, expected in sums.items():
                    if name not in names:
                        raise ValueError(f"发布包缺少 SHA256SUMS 声明的文件：{name}")
                    actual = sha256_bytes(zf.read(name))
                    if actual != expected:
                        raise ValueError(f"发布包文件 SHA-256 校验失败：{name}")
                pairs = _parse_flash_args(zf.read("flash_args").decode("utf8"))
                expected_pairs = sorted((k.lower(), v) for k, v in REQUIRED_IMAGES.items())
                if sorted(pairs) != expected_pairs:
                    raise ValueError("发布包 flash_args 分区映射与 ESP32-C5 16MB 规范不符。")
                verify_metadata(zf.read("partition_table/partition-table.bin"), zf.read("ota_data_initial.bin"))
                _verify_image(zf.read("bootloader/bootloader.bin"))
                app_data = zf.read("rf_probe.bin")
        except BadZipFile as exc:
            raise ValueError("无效或已损坏的 ZIP 发布包。") from exc
        if not app_data or app_data[0] != ESP_IMAGE_MAGIC:
            raise ValueError("发布包内 rf_probe.bin 镜像头无效。")
        _verify_image(app_data)
        project, version = _parse_app_desc(app_data, 0)
        if project != "rf_probe":
            raise ValueError(f"发布包项目名不匹配：预期 rf_probe，实际 {project!r}")
        return FirmwareInfo(
            path=p,
            kind="release_zip",
            version=version,
            project_name=project,
            size=size,
            sha256=sha256_file(p),
            can_full_install=True,
            flash_pairs=[(addr, rel) for addr, rel in pairs],
            app_only_pairs=[("0x20000", "rf_probe.bin")],
            note="包含完整引导程序、分区表、OTA 初始数据与应用镜像，SHA-256 校验通过。",
        )

    data = p.read_bytes()
    if len(data) > 0x20080 and data[0x2000] == ESP_IMAGE_MAGIC and data[0x8000:0x8002] == PARTITION_MAGIC and data[0x20000] == ESP_IMAGE_MAGIC:
        verify_metadata(data[0x8000:0x9000], data[0x1d000:0x1f000], merged=True)
        _verify_image(data[0x2000:0x8000], padded=True)
        _verify_image(data[0x20000:])
        project, version = _parse_app_desc(data, 0x20000)
        if project != "rf_probe":
            raise ValueError(f"合并固件项目名不匹配：预期 rf_probe，实际 {project!r}")
        return FirmwareInfo(
            path=p,
            kind="merged_bin",
            version=version,
            project_name=project,
            size=size,
            sha256=sha256_bytes(data),
            can_full_install=True,
            flash_pairs=[("0x0", str(p))],
            app_only_pairs=[],
            note="单文件全量合并固件，可直接从 0x0 烧录至全新 ESP32-C5 16MB 芯片。",
        )

    if data[0] == ESP_IMAGE_MAGIC:
        _verify_image(data)
        project, version = _parse_app_desc(data, 0)
        if project != "rf_probe":
            raise ValueError(f"应用固件项目名不匹配：预期 rf_probe，实际 {project!r}")
        parent = p.parent
        sibling_bl = parent / "bootloader" / "bootloader.bin"
        sibling_pt = parent / "partition_table" / "partition-table.bin"
        sibling_ota = parent / "ota_data_initial.bin"
        if sibling_bl.is_file() and sibling_pt.is_file() and sibling_ota.is_file():
            verify_metadata(sibling_pt.read_bytes(), sibling_ota.read_bytes())
            _verify_image(sibling_bl.read_bytes())
            return FirmwareInfo(
                path=p,
                kind="app_bin",
                version=version,
                project_name=project,
                size=size,
                sha256=sha256_bytes(data),
                can_full_install=True,
                sibling_hashes=tuple(map(sha256_file, (sibling_bl, sibling_pt, sibling_ota))),
                flash_pairs=[
                    ("0x2000", str(sibling_bl)),
                    ("0x8000", str(sibling_pt)),
                    ("0x1d000", str(sibling_ota)),
                    ("0x20000", str(p)),
                ],
                app_only_pairs=[("0x20000", str(p))],
                note="已自动发现同目录的引导程序、分区表和 OTA 初始数据，可全新安装或仅更新应用。",
            )
        return FirmwareInfo(
            path=p,
            kind="app_bin",
            version=version,
            project_name=project,
            size=size,
            sha256=sha256_bytes(data),
            can_full_install=False,
            flash_pairs=[],
            app_only_pairs=[("0x20000", str(p))],
            note="此文件为单独的应用镜像，缺少引导程序和分区表，仅适用于已安装本系统的设备升级（0x20000 或 USB OTA）。",
        )

    raise ValueError("无法识别的固件文件：请提供合并全量 .bin、正式发布包 .zip 或 rf_probe.bin。")


def parse_flash_id_output(text: str) -> ChipInfo:
    """Parse esptool flash-id output and enforce ESP32-C5 + 16MB Flash."""
    chip_m = re.search(r"Chip(?:\s+type|\s+is)[:\s]+([^\r\n]+)", text, re.IGNORECASE)
    chip = chip_m.group(1).strip() if chip_m else ""
    mac_m = re.search(r"MAC[:\s]+([0-9a-fA-F:]{17})", text)
    mac = mac_m.group(1).lower() if mac_m else ""
    size_m = re.search(r"Detected flash size[:\s]+([0-9A-Za-z]+)", text, re.IGNORECASE)
    flash_size = size_m.group(1).strip().upper() if size_m else ""

    if not chip:
        raise ValueError("未能从 esptool 输出中识别芯片型号，请检查 USB 连接和驱动。")
    if "ESP32-C5" not in chip.upper():
        raise ValueError(f"目标芯片不是 ESP32-C5（检测到：{chip}），已拒绝继续烧录。")
    if flash_size != "16MB":
        raise ValueError(f"Flash 容量不匹配：本固件要求 16MB（检测到：{flash_size or '未知'}），已拒绝继续烧录。")
    return ChipInfo(chip=chip, mac=mac, flash_size=flash_size, raw_output=text)


def parse_esptool_progress(line: str) -> float | None:
    """Parse percentage progress (0..100) from a line of esptool output."""
    m = re.search(r"\((\d{1,3})\s*%\)", line)
    if not m:
        m = re.search(r"\b(\d{1,3})(?:\.\d+)?\s*%", line)
    if not m:
        return None
    val = int(m.group(1))
    if 0 <= val <= 100:
        return float(val)
    return None


def _run_subprocess(
    cmd: list[str],
    log_cb: LogFn | None = None,
    progress_cb: Callable[[float], None] | None = None,
    cancel_event: threading.Event | None = None,
) -> tuple[int, str]:
    creationflags = 0
    if sys.platform == "win32":
        creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf8",
        errors="replace",
        bufsize=1,
        creationflags=creationflags,
    )
    lines: list[str] = []
    assert proc.stdout is not None
    try:
        for raw_line in proc.stdout:
            if cancel_event and cancel_event.is_set():
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                raise RuntimeError("用户已中止操作。")
            line = raw_line.rstrip("\r\n")
            if line:
                lines.append(line)
                if log_cb:
                    log_cb(redact_message(line))
                if progress_cb:
                    pct = parse_esptool_progress(line)
                    if pct is not None:
                        progress_cb(pct)
        code = proc.wait()
    finally:
        if proc.poll() is None:
            proc.terminate()
    return code, "\n".join(lines)


def probe_chip(
    port: str,
    log_cb: LogFn | None = None,
    cancel_event: threading.Event | None = None,
) -> ChipInfo:
    """Run esptool flash-id and validate ESP32-C5 + 16MB."""
    cmd = esptool_cmd("--chip", "esp32c5", "-p", port, "flash-id")
    if log_cb:
        log_cb(f"正在检测芯片：{port} ...")
    code, out = _run_subprocess(cmd, log_cb=log_cb, cancel_event=cancel_event)
    if code != 0:
        raise RuntimeError(f"芯片检测失败（esptool 退出码 {code}）。")
    return parse_flash_id_output(out)


def check_cancel(event):
    if event and event.is_set():
        raise RuntimeError("用户已中止操作。")


def usb_identity(port):
    return next((p.hwid for p in list_usb_ports() if p.device == port and "SER=" in p.hwid), "")


def resolve_port(port, identity):
    if not identity:
        return port
    matches = [p.device for p in list_usb_ports() if p.hwid == identity]
    if len(matches) != 1:
        raise RuntimeError("等待原 USB 设备重新枚举")
    return matches[0]


def flash_firmware(port: str, fw: FirmwareInfo, mode: str = "full", erase_nvs: bool = False,
                   progress_cb: ProgressFn | None = None, log_cb: LogFn | None = None,
                   cancel_event: threading.Event | None = None) -> str:
    """Return the current USB port only after the expected image has booted."""
    check_cancel(cancel_event)
    identity = usb_identity(port)
    slot = "ota_0"
    if mode in ("app_flash", "app_ota"):
        current = wait_for_device(port, cancel_event=cancel_event, identity=identity)
        if current.get("slot") not in ("ota_0", "ota_1"):
            raise RuntimeError("无法确定当前 OTA 槽位")
        if mode == "app_flash" and current["slot"] != "ota_0":
            raise RuntimeError("当前运行 ota_1，请使用 USB OTA 更新")
        if mode == "app_ota":
            slot = "ota_1" if current["slot"] == "ota_0" else "ota_0"
            if current.get("phase"):
                raise RuntimeError("请先停止采集再执行 USB OTA")
    if mode != "app_ota":
        probe_chip(port, log_cb, cancel_event)
        time.sleep(1)
    deadline = time.monotonic() + 20
    while True:
        check_cancel(cancel_event)
        try:
            port = resolve_port(port, identity)
            break
        except RuntimeError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.3)
    _write_image(port, fw, mode, erase_nvs,
                 progress_cb, log_cb, cancel_event)
    if log_cb:
        log_cb("等待重启，核对固件版本、启动槽位及自检结果")
    time.sleep(3)
    wait_for_device(port, timeout_s=75 if mode == "app_ota" else 20,
                    identity=identity, expected_slot=slot, expected_version=fw.version,
                    require_verified=mode == "app_ota", cancel_event=cancel_event)
    return resolve_port(port, identity)


def _write_image(
    port: str,
    fw: FirmwareInfo,
    mode: str = "full",
    erase_nvs: bool = False,
    progress_cb: ProgressFn | None = None,
    log_cb: LogFn | None = None,
    cancel_event: threading.Event | None = None,
) -> None:
    """Flash firmware via esptool or USB OTA."""
    if mode not in ("full", "app_flash", "app_ota"):
        raise ValueError(f"未知安装模式：{mode}")
    if mode == "full" and not fw.can_full_install:
        raise ValueError(fw.note or "当前固件不支持全新安装。")
    if mode in ("app_flash", "app_ota") and fw.kind == "merged_bin":
        raise ValueError("单文件合并固件请使用「全新安装」模式。")

    check_cancel(cancel_event)
    if inspect_firmware(fw.path) != fw:
        raise ValueError("固件文件已变化，请重新选择")
    if mode == "app_ota":
        if fw.kind == "release_zip":
            with ZipFile(fw.path, "r") as zf:
                app_bytes = zf.read(fw.zip_member_app)
        else:
            app_bytes = fw.path.read_bytes()
        ota_update_usb(port, app_bytes, progress_cb=progress_cb, log_cb=log_cb, cancel_event=cancel_event)
        return

    with tempfile.TemporaryDirectory(prefix="rfprobe-flash-") as tmp:
        tmp_dir = Path(tmp)
        if fw.kind == "release_zip":
            with ZipFile(fw.path, "r") as zf:
                for name in REQUIRED_IMAGES.values():
                    zf.extract(name, tmp_dir)
            base_pairs = fw.flash_pairs if mode == "full" else fw.app_only_pairs
            resolved_pairs = [(addr, str(tmp_dir / rel)) for addr, rel in base_pairs]
        else:
            resolved_pairs = fw.flash_pairs if mode == "full" else fw.app_only_pairs

        if fw.kind == "merged_bin":
            # Never pass NVS padding to write-flash, which erases every covered sector.
            image = fw.path.read_bytes()
            resolved_pairs = []
            for start, end in ((0x2000, 0x8000), (0x8000, 0x9000), (0x1d000, 0x1f000), (0x20000, len(image))):
                part = tmp_dir / f"{start:x}.bin"
                part.write_bytes(image[start:end])
                resolved_pairs.append((hex(start), str(part)))

        check_cancel(cancel_event)
        limits = {0x2000: 0x8000, 0x8000: 0x9000, 0x1d000: 0x1f000, 0x20000: 0x420000}
        for address, filename in resolved_pairs:
            start = int(address, 16)
            if not 0 < Path(filename).stat().st_size <= limits[start] - start:
                raise ValueError(f"镜像超出分区范围：{address}")

        if mode == "full" and erase_nvs:
            if log_cb:
                log_cb("正在清除旧 NVS 配置区 (0x9000, 80 KiB)...")
            if progress_cb:
                progress_cb(5.0, "清除旧 NVS")
            erase_cmd = esptool_cmd(
                "--chip", "esp32c5", "-p", port, "erase-region", "0x9000", "0x14000"
            )
            code, _ = _run_subprocess(erase_cmd, log_cb=log_cb, cancel_event=cancel_event)
            if code != 0:
                raise RuntimeError(f"清除 NVS 失败（esptool 退出码 {code}）。")

        check_cancel(cancel_event)
        flat_pairs: list[str] = []
        for addr, fpath in resolved_pairs:
            flat_pairs.extend([addr, fpath])

        write_cmd = esptool_cmd(
            "--chip", "esp32c5", "-p", port,
            "--before", "default-reset", "--after", "hard-reset",
            "write-flash",
            "--flash-mode", "dio", "--flash-freq", "80m", "--flash-size", "16MB",
            *flat_pairs,
        )
        if log_cb:
            log_cb("正在写入固件至 ESP32-C5...")

        def _on_pct(pct: float) -> None:
            if progress_cb:
                progress_cb(10.0 + pct * 0.85, f"写入固件 {int(pct)}%")

        code, _ = _run_subprocess(write_cmd, log_cb=log_cb, progress_cb=_on_pct, cancel_event=cancel_event)
        if code != 0:
            raise RuntimeError(f"烧录失败（esptool 退出码 {code}）。")
        if progress_cb:
            progress_cb(100.0, "固件写入完成")


def ota_update_usb(
    port: str,
    app_bytes: bytes,
    progress_cb: ProgressFn | None = None,
    log_cb: LogFn | None = None,
    cancel_event: threading.Event | None = None,
    client_factory: Callable[[str], Any] | None = None,
) -> None:
    """Update application slot over RP1 USB OTA and trigger reboot."""
    from probe import Client

    factory = client_factory or (lambda p: Client(p))

    async def _run() -> None:
        digest = sha256_bytes(app_bytes)
        total = len(app_bytes)
        if log_cb:
            log_cb(f"正在通过 USB OTA 上传应用镜像（{total} 字节）...")
        async with factory(port) as c:
            check_cancel(cancel_event)
            res = await c.call("ota.begin", size=total, sha256=digest, confirm="INSTALL")
            if res.get("error"):
                raise RuntimeError(f"ota.begin 失败：{res.get('message', res)}")
            sess = res.get("otaSession")
            if not sess:
                raise RuntimeError("设备未返回有效的 otaSession。")
            chunk_size = 4096
            for pos in range(0, total, chunk_size):
                if cancel_event and cancel_event.is_set():
                    await c.call("ota.cancel", otaSession=sess)
                    raise RuntimeError("用户已中止 OTA 上传。")
                chunk = app_bytes[pos : pos + chunk_size]
                res = await c.call(
                    "ota.write",
                    otaSession=sess,
                    offset=pos,
                    data=base64.b64encode(chunk).decode("ascii"),
                )
                if res.get("error"):
                    raise RuntimeError(f"ota.write 失败（偏移 {pos}）：{res.get('message', res)}")
                if progress_cb:
                    pct = min(100.0, (pos + len(chunk)) * 100.0 / total)
                    progress_cb(pct, f"USB OTA 上传 {int(pct)}%")
            if cancel_event and cancel_event.is_set():
                await c.call("ota.cancel", otaSession=sess)
                check_cancel(cancel_event)
            res = await c.call("ota.end", otaSession=sess)
            if res.get("error"):
                raise RuntimeError(f"ota.end 失败：{res.get('message', res)}")
            if log_cb:
                log_cb("OTA 校验完成，正在重启设备切换槽位...")
            reboot = await c.call("reboot")
            if reboot.get("error"):
                raise RuntimeError("设备拒绝重启")

    asyncio.run(_run())


def parse_config_kv(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise ValueError(f"配置行格式错误（缺少 '='）：{line!r}")
        k, v = line.split("=", 1)
        k = k.strip()
        if not k:
            raise ValueError(f"配置键为空：{line!r}")
        if k == "version":
            raise ValueError("附加配置补丁中不允许包含 version 键。")
        if k in out:
            raise ValueError(f"附加配置存在重复键：{k}")
        out[k] = v
    return out


PUSH_TARGET = ("target.url", "target.port", "target.topic")


def _check_push_target(values: dict[str, str]) -> None:
    if values.get("reporting.push", "0") not in ("0", "1"):
        raise ValueError("reporting.push 必须为 0 或 1。")
    if values.get("reporting.push") != "1":
        return
    url = values.get("target.url", "")
    port = values.get("target.port", "")
    if (not re.fullmatch(r"(?:udp|https?|mqtts?)://[^\s@?#/]+(?:/[^\s@?#]*)?", url)
            or len(url.encode()) > 160 or not re.fullmatch(r"[0-9]{1,5}", port)
            or not 1 <= int(port) <= 65535):
        raise ValueError("启用主动上报须同时指定有效的 target.url 和 target.port，请重新回读设备或补全附加配置。")
    if url.startswith(("mqtt://", "mqtts://")) and not values.get("target.topic", "").strip():
        raise ValueError("MQTT 主动上报须同时指定 target.topic。")


def validate_profile(profile: SetupProfile) -> list[str]:
    """Validate SetupProfile locally and return a list of Chinese error messages."""
    errors: list[str] = []
    allowed = {"transport.ble": ("0", "1"), "reporting.summary": ("0", "1"), "reporting.push": ("0", "1"),
               "net.mode": ("0", "1", "2", "3"), "net.policy": ("0", "1", "2", "3", "4"),
               "transport.wifi": ("0", "1")}
    if not isinstance(profile.network_snapshot, dict) or any(
        (not isinstance(v, str) or "\n" in v or "\r" in v or "\0" in v
         or (k not in PUSH_TARGET and v not in allowed.get(k, ())))
        for k, v in profile.network_snapshot.items()
    ):
        errors.append("模板网络参数无效")
    if profile.device_name:
        nb = len(profile.device_name.encode("utf8"))
        if not 1 <= nb <= 32:
            errors.append("设备名称长度须在 1–32 UTF-8 字节之间。")
    if profile.region_country != "keep":
        cc = profile.region_country.strip().upper()
        if cc != "00" and not (len(cc) == 2 and cc.isascii() and cc.isalpha()):
            errors.append("监管区域须为 2 位大写国家码（如 CN/US/JP）或 00。")
    if profile.timezone != "keep":
        tz = profile.timezone.strip()
        if not 4 <= len(tz.encode("utf8")) <= 63:
            errors.append("时区（POSIX TZ）长度须在 4–63 字节之间。")
    if profile.ap_ssid and len(profile.ap_ssid.encode("utf8")) > 32:
        errors.append("SoftAP 热点名称不能超过 32 UTF-8 字节。")
    if profile.ap_password and len(profile.ap_password) < 8:
        errors.append("SoftAP 热点密码留空沿用原值，或至少输入 8 位字符。")
    if profile.sta_password and len(profile.sta_password) < 8:
        errors.append("主 Wi-Fi 密码至少需要 8 位字符。")
    if profile.backup_password and len(profile.backup_password) < 8:
        errors.append("备用 Wi-Fi 密码至少需要 8 位字符。")
    if profile.work_mode == "silent_window":
        if not 15 <= int(profile.offline_s) <= 86400:
            errors.append("静默采集时长须在 15–86400 秒之间。")
        if not 15 <= int(profile.window_s) <= 3600:
            errors.append("热点开窗时长须在 15–3600 秒之间。")
    if profile.storage_block_bytes != "keep":
        try:
            blk = int(profile.storage_block_bytes)
            if blk != 0 and not 512 <= blk <= 16384:
                errors.append("HR4 块大小须为 0（HR3）或 512–16384 字节。")
        except ValueError:
            errors.append("HR4 块大小必须是整数。")
    if errors:
        try:
            parse_config_kv(profile.extra_kv_text)
        except ValueError as exc:
            errors.append(str(exc))
    else:
        try:
            # Check the effective destination before flashing or restoring settings.
            build_patch_map(profile)
        except ValueError as exc:
            errors.append(str(exc))
    if profile.settings_bundle_path:
        bp = Path(profile.settings_bundle_path)
        if not bp.is_file():
            errors.append(f"配置包文件不存在：{bp}")
    has_cert = bool(profile.tls_cert_path.strip())
    has_key = bool(profile.tls_key_path.strip())
    if has_cert != has_key:
        errors.append("安装 TLS 证书时必须同时选择证书（cert.pem）和私钥（key.pem）。")
    if has_cert and has_key:
        cp, kp = Path(profile.tls_cert_path), Path(profile.tls_key_path)
        if not cp.is_file():
            errors.append(f"TLS 证书文件不存在：{cp}")
        elif cp.stat().st_size > 3071:
            errors.append("TLS 证书不能超过 3071 字节。")
        if not kp.is_file():
            errors.append(f"TLS 私钥文件不存在：{kp}")
        elif kp.stat().st_size > 2047:
            errors.append("TLS 私钥不能超过 2047 字节。")
    return errors


def _tristate_val(val: str) -> str | None:
    if val == "on":
        return "1"
    if val == "off":
        return "0"
    return None


def _parse_raw_config_dict(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v
    return out


def build_patch_map(
    profile: SetupProfile,
    preset_fetcher: Callable[[int], str] | None = None,
) -> dict[str, str]:
    """Assemble the exact RP1 key=value patch map for a SetupProfile."""
    patch: dict[str, str] = {}

    # 1. Quick work mode presets (mirroring components/probe/index.html)
    if profile.work_mode == "interactive":
        patch.update({
            "system.mode": "0",
            "transport.wifi": "1",
            "net.mode": "2",
            "net.policy": "2",
        })
    elif profile.work_mode in ("silent_usb", "silent_window"):
        if preset_fetcher:
            raw = _parse_raw_config_dict(preset_fetcher(7))
            for pk, pv in raw.items():
                grp = pk.split(".", 1)[0]
                if grp in ("wifi_monitor", "ble_monitor", "ieee802154", "scheduler", "storage"):
                    patch[pk] = pv
        patch.update({
            "system.mode": "1",
            "storage.enabled": "1",
            "storage.mode": "0",
            "reporting.push": "0",
        })
        if profile.work_mode == "silent_usb":
            patch.update({"net.policy": "4", "transport.ble": "0", "reporting.summary": "0"})
        else:
            patch.update({
                "transport.wifi": "1",
                "net.mode": "2",
                "net.policy": "2",
                "net.offline_s": str(max(15, min(86400, int(profile.offline_s)))),
                "net.window_s": str(max(15, min(3600, int(profile.window_s)))),
            })

    # 2. Optional RF / storage presets
    if profile.rf_preset != "keep" and preset_fetcher:
        raw = _parse_raw_config_dict(preset_fetcher(int(profile.rf_preset)))
        for pk, pv in raw.items():
            if pk.split(".", 1)[0] in ("wifi_monitor", "ble_monitor", "ieee802154", "scheduler"):
                patch[pk] = pv
    if profile.storage_preset != "keep" and preset_fetcher:
        raw = _parse_raw_config_dict(preset_fetcher(int(profile.storage_preset)))
        for pk, pv in raw.items():
            if pk.startswith("storage."):
                patch[pk] = pv

    preset_values = patch.copy()
    # 3. Tab 1 overrides
    if profile.device_name:
        patch["system.name"] = profile.device_name
    if profile.region_country != "keep":
        patch["region.country"] = profile.region_country.strip().upper()
    if profile.timezone != "keep":
        patch["system.timezone"] = profile.timezone.strip()
    if profile.system_mode != "keep":
        patch["system.mode"] = profile.system_mode
    if profile.log_level != "keep":
        patch["system.log_level"] = profile.log_level

    # 4. Tab 2 tri-state overrides
    for attr, key in (
        ("wifi_enabled", "wifi_monitor.enabled"),
        ("wifi_band24", "wifi_monitor.band24"),
        ("wifi_band5", "wifi_monitor.band5"),
        ("wifi_dfs", "wifi_monitor.dfs"),
        ("wifi_csi", "wifi_monitor.csi"),
        ("ble_enabled", "ble_monitor.enabled"),
        ("ieee_enabled", "ieee802154.enabled"),
        ("ieee_rx", "ieee802154.receive_enabled"),
        ("ieee_energy", "ieee802154.energy"),
    ):
        tv = _tristate_val(getattr(profile, attr))
        if tv is not None:
            patch[key] = tv

    # 5. Tab 3 network & privacy overrides
    for key in ("transport.ble", "reporting.summary", "reporting.push"):
        if key in profile.network_snapshot:
            patch.setdefault(key, profile.network_snapshot[key])
    if patch.get("reporting.push") == "1":
        patch.update({k: profile.network_snapshot[k] for k in PUSH_TARGET if k in profile.network_snapshot})
    if profile.work_mode == "keep":
        saved = profile.network_snapshot
        for key in ("net.policy", "transport.wifi"):
            if key in saved:
                patch[key] = saved[key]
        if saved:
            patch["net.offline_s"] = str(profile.offline_s)
            patch["net.window_s"] = str(profile.window_s)
    if profile.net_mode != "keep" and not (
        profile.work_mode in ("interactive", "silent_window")
        and profile.net_mode == profile.network_snapshot.get("net.mode")
    ):
        patch["net.mode"] = profile.net_mode
        if profile.net_mode == "0":
            patch["transport.wifi"] = "0"
        elif profile.net_mode != profile.network_snapshot.get("net.mode"):
            patch["transport.wifi"] = "1"
    if profile.ap_ssid:
        patch["net.ap"] = profile.ap_ssid
    if profile.ap_password:
        patch["net.apkey"] = profile.ap_password
    if profile.ap_channel != "keep":
        patch["net.channel"] = profile.ap_channel
    if profile.sta_ssid:
        patch["net.ssid"] = profile.sta_ssid
    if profile.sta_password:
        patch["net.key"] = profile.sta_password
    if profile.backup_ssid:
        patch["net.backup"] = profile.backup_ssid
    if profile.backup_password:
        patch["net.key2"] = profile.backup_password
    if profile.privacy_address != "keep":
        patch["privacy.address"] = profile.privacy_address
    for attr, key in (("privacy_ssid", "privacy.ssid"), ("privacy_name", "privacy.name")):
        tv = _tristate_val(getattr(profile, attr))
        if tv is not None:
            # Firmware flags mean retain, wizard switches mean redact.
            patch[key] = "0" if tv == "1" else "1"

    # 6. Tab 4 storage overrides
    tv = _tristate_val(profile.storage_enabled)
    if tv is not None:
        patch["storage.enabled"] = tv
    if profile.storage_mode != "keep":
        patch["storage.mode"] = profile.storage_mode
    if profile.storage_compression != "keep":
        patch["storage.compression"] = profile.storage_compression
    if profile.storage_block_bytes != "keep":
        patch["storage.block_bytes"] = str(int(profile.storage_block_bytes))

    # Unedited device values are defaults, not explicit overrides of a new preset.
    for key, value in preset_values.items():
        if key in profile.preset_baseline and patch.get(key) == profile.preset_baseline[key]:
            patch[key] = value

    # 7. Tab 5 custom key=value overrides
    if profile.extra_kv_text.strip():
        patch.update(parse_config_kv(profile.extra_kv_text))

    _check_push_target(patch)
    return patch


def save_template(profile: SetupProfile, path: str | Path, include_secrets: bool = False) -> None:
    """Save SetupProfile to a local JSON template (stripping passwords by default)."""
    data = asdict(profile)
    if not include_secrets:
        for secret_field in SECRET_PROFILE_FIELDS:
            data[secret_field] = ""
        data["extra_kv_text"] = "\n".join(
            line for line in profile.extra_kv_text.splitlines()
            if line.partition("=")[0].strip() not in SECRET_CONFIG_KEYS
        )
    payload = {
        "format": "rf-probe-flasher-template-1",
        "includesSecrets": bool(include_secrets),
        "profile": data,
    }
    Path(path).write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf8")


def load_template(path: str | Path) -> SetupProfile:
    """Load SetupProfile from a local JSON template."""
    raw = json.loads(Path(path).read_text(encoding="utf8"))
    if isinstance(raw, dict) and raw.get("format") == "rf-probe-flasher-template-1":
        fields = raw.get("profile", {})
    elif isinstance(raw, dict):
        fields = raw
    else:
        raise ValueError("模板文件格式无效。")
    valid_keys = set(SetupProfile.__dataclass_fields__.keys())
    filtered = {k: v for k, v in fields.items() if k in valid_keys}
    profile = SetupProfile(**filtered)
    if not isinstance(profile.preset_baseline, dict) or not isinstance(profile.network_snapshot, dict):
        raise ValueError("模板网络参数无效")
    if any(not k.startswith(("wifi_monitor.", "ble_monitor.", "ieee802154.", "storage.", "system.mode"))
           or not isinstance(v, str) or not v.isdecimal() for k, v in profile.preset_baseline.items()):
        raise ValueError("模板预设参数无效")
    return profile


def _needs_reboot(applied_keys: list[str], bundle_restored: bool, tls_installed: bool) -> bool:
    if bundle_restored or tls_installed:
        return True
    for k in applied_keys:
        if k.startswith(("system.", "net.", "transport.", "region.")):
            return True
    return False


def wait_for_device(
    port: str,
    timeout_s: float = 20.0,
    log_cb: LogFn | None = None,
    cancel_event: threading.Event | None = None,
    client_factory: Callable[[str], Any] | None = None,
    identity: str = "",
    expected_slot: str = "",
    expected_version: str = "",
    require_verified: bool = False,
) -> dict[str, Any]:
    """Poll USB port until RP1 status responds after reboot."""
    from probe import Client

    factory = client_factory or (lambda p: Client(p))
    deadline = time.monotonic() + timeout_s
    last_err: Exception | None = None
    if log_cb:
        log_cb(f"等待设备重启并恢复 USB 连接（{port}，最长 {int(timeout_s)} 秒）...")

    async def _probe_once() -> dict[str, Any]:
        async with factory(resolve_port(port, identity)) as c:
            res = await c.call("status")
            if res.get("error"):
                raise RuntimeError(res.get("message", "status error"))
            return res

    while time.monotonic() < deadline:
        if cancel_event and cancel_event.is_set():
            raise RuntimeError("用户已中止操作。")
        try:
            st = asyncio.run(_probe_once())
            if expected_slot and st.get("slot") != expected_slot:
                raise RuntimeError("启动槽位不符，可能已回滚")
            if expected_version and st.get("firmware") != expected_version:
                raise RuntimeError("运行固件版本不符")
            if require_verified and st.get("otaState") == 0xffffffff:
                raise ValueError("OTA 状态未定义，无法确认自检。请检查引导程序是否支持回滚。")
            if st.get("otaPhase") in (2, 3) or (require_verified and not st.get("verified")):
                raise RuntimeError("等待 OTA 自检确认")
            return st
        except ValueError:
            raise
        except Exception as exc:
            last_err = exc
            time.sleep(0.8)
    raise RuntimeError(f"等待设备恢复连接超时：{last_err}")


def provision_device(
    port: str,
    profile: SetupProfile,
    log_cb: LogFn | None = None,
    progress_cb: ProgressFn | None = None,
    cancel_event: threading.Event | None = None,
    client_factory: Callable[[str], Any] | None = None,
    wait_after_reboot: bool = True,
) -> ProvisionResult:
    """Apply SetupProfile over RP1 USB and return final status & management key."""
    from probe import Client
    import probe_settings

    errs = validate_profile(profile)
    if errs:
        raise ValueError("\n".join(errs))

    factory = client_factory or (lambda p: Client(p))

    identity = usb_identity(port) if not client_factory else ""

    def _log(msg: str) -> None:
        if log_cb:
            log_cb(redact_message(msg))

    def _prog(pct: float, label: str) -> None:
        if progress_cb:
            progress_cb(pct, label)

    check_cancel(cancel_event)

    async def _apply() -> tuple[dict[str, Any], str, bool, list[str], bool, bool, bool, bool, int | None]:
        time_synced = False
        bundle_restored = False
        tls_installed = False
        history_formatted = False
        applied_keys: list[str] = []
        bootstrap_mode: int | None = None

        async with factory(port) as c:
            _prog(10.0, "读取设备状态")
            status = await c.call("status")
            if status.get("error"):
                raise RuntimeError(f"读取设备状态失败：{status.get('message', status)}")
            cap = await c.call("cap")
            if cap.get("error") or "config" not in cap.get("commands", "").split():
                raise RuntimeError("无法确认设备配置能力")
            cfg = await c.call("config")
            if cfg.get("error"):
                raise RuntimeError(f"读取设备配置失败：{cfg.get('message', cfg)}")
            rev = cfg["rev"]
            _log(f"已连接设备：固件 {status.get('firmware', '?')}，当前修订号 rev={rev}")

            if profile.settings_bundle_path:
                _prog(25.0, "导入配置包")
                _log("正在导入 settings.json 配置包...")
                check_cancel(cancel_event)
                res = await probe_settings.restore(c, Path(profile.settings_bundle_path), before_commit=lambda: check_cancel(cancel_event))
                if res.get("error"):
                    raise RuntimeError(f"导入配置包失败：{res.get('message', res)}")
                bundle_restored = True
                rev = res["rev"]
                _log(f"配置包导入完成（共提交 {res.get('commits', 0)} 项）。")

            if profile.sync_time:
                _prog(35.0, "同步时间")
                utc_s = str(int(time.time()))
                check_cancel(cancel_event)
                res = await c.call("time", utc=utc_s)
                if res.get("error"):
                    raise RuntimeError(f"同步时间失败：{res.get('message', res)}")
                time_synced = True
                _log("已同步电脑当前时间至设备。")

            # Fetch any needed presets over RP1 before assembling final patch map.
            needed_presets: set[int] = set()
            if profile.work_mode in ("silent_usb", "silent_window"):
                needed_presets.add(7)
            if profile.rf_preset != "keep":
                needed_presets.add(int(profile.rf_preset))
            if profile.storage_preset != "keep":
                needed_presets.add(int(profile.storage_preset))
            preset_cache: dict[int, str] = {}
            for pid in sorted(needed_presets):
                pr = await c.call("preset", preset=pid)
                if pr.get("error"):
                    raise RuntimeError(f"读取预设 {pid} 失败：{pr.get('message', pr)}")
                preset_cache[pid] = pr["text"]

            restart_required = False
            patch = build_patch_map(profile, preset_fetcher=preset_cache.get)
            if patch:
                _prog(50.0, "校验并写入配置")
                patch_text = "\n".join(f"{k}={v}" for k, v in patch.items())
                _log(f"准备写入 {len(patch)} 项配置：\n{redact_kv_text(patch_text)}")
                vres = await c.call("validate", rev=rev, text=patch_text)
                if vres.get("error"):
                    raise RuntimeError(f"配置校验未通过：{vres.get('message', vres)}")
                check_cancel(cancel_event)
                pres = await c.call("patch", rev=rev, text=patch_text)
                if pres.get("error"):
                    raise RuntimeError(f"配置保存失败：{pres.get('message', pres)}")
                restart_required = bool(pres.get("restart"))
                rev = pres.get("rev", rev)
                applied_keys = sorted(patch.keys())
                _log("自定义配置已校验并保存至 NVS。")

            if profile.ap_bootstrap != "keep":
                _prog(65.0, "设置免密策略")
                mode_val = int(profile.ap_bootstrap)
                check_cancel(cancel_event)
                bres = await c.call("ap.bootstrap", mode=mode_val)
                if bres.get("error"):
                    raise RuntimeError(f"设置免密直连策略失败：{bres.get('message', bres)}")
                bootstrap_mode = mode_val
                _log(f"已更新网页免密直连策略：mode={mode_val}")

            if profile.tls_cert_path.strip() and profile.tls_key_path.strip():
                _prog(75.0, "安装 TLS 证书")
                cert_pem = Path(profile.tls_cert_path).read_text(encoding="utf8")
                key_pem = Path(profile.tls_key_path).read_text(encoding="utf8")
                check_cancel(cancel_event)
                tres = await c.call("tls.install", cert=cert_pem, key=key_pem, confirm="REPLACE TLS")
                if tres.get("error"):
                    raise RuntimeError(f"安装 TLS 证书失败：{tres.get('message', tres)}")
                tls_installed = True
                _log("已安装独立 TLS 证书与私钥（重启后生效）。")

            if profile.format_history:
                _prog(82.0, "格式化历史分区")
                _log("正在格式化历史分区...")
                check_cancel(cancel_event)
                fres = await c.call("format", confirm="ERASE HISTORY")
                if fres.get("error"):
                    raise RuntimeError(f"格式化历史分区失败：{fres.get('message', fres)}")
                history_formatted = True
                _log("历史分区已格式化。")

            need_reboot = restart_required or _needs_reboot(applied_keys, bundle_restored, tls_installed)
            key_val = ""
            if need_reboot:
                _prog(88.0, "重启设备使设置生效")
                _log("已修改系统或网络参数，正在重启设备使设置生效...")
                check_cancel(cancel_event)
                reboot = await c.call("reboot")
                if reboot.get("error"):
                    raise RuntimeError("设备拒绝重启")
            else:
                kres = await c.call("key")
                if not kres.get("error"):
                    key_val = str(kres.get("key", ""))
                status = await c.call("status")
                if status.get("error"):
                    raise RuntimeError("无法确认设备最终状态")

            return (
                status,
                key_val,
                need_reboot,
                applied_keys,
                time_synced,
                bundle_restored,
                tls_installed,
                history_formatted,
                bootstrap_mode,
            )

    (
        status,
        key_val,
        need_reboot,
        applied_keys,
        time_synced,
        bundle_restored,
        tls_installed,
        history_formatted,
        bootstrap_mode,
    ) = asyncio.run(_apply())

    if need_reboot and wait_after_reboot:
        time.sleep(2.8)
        status = wait_for_device(
            port,
            timeout_s=20.0,
            log_cb=_log,
            cancel_event=cancel_event,
            client_factory=factory, identity=identity,
        )

        # The device loses its trusted time anchor on every restart.
        if profile.sync_time:
            async def _resync():
                async with factory(resolve_port(port, identity)) as c:
                    check_cancel(cancel_event)
                    result = await c.call("time", utc=str(int(time.time())))
                    if result.get("error"):
                        raise RuntimeError("重启后校时失败")
                    return await c.call("status")

            status = asyncio.run(_resync())

        async def _read_key() -> str:
            async with factory(resolve_port(port, identity)) as c:
                kres = await c.call("key")
                return "" if kres.get("error") else str(kres.get("key", ""))

        try:
            key_val = asyncio.run(_read_key())
        except Exception:
            key_val = ""

    check_cancel(cancel_event)
    if status.get("pendingRestart") and (not need_reboot or wait_after_reboot):
        raise RuntimeError("设备仍报告需重启，配置未完全生效（pendingRestart）")
    if need_reboot and not wait_after_reboot:
        time_synced = False
    elif profile.sync_time and (status.get("error") or status.get("trusted") != 1):
        raise RuntimeError("设备未确认时间可信，请重新校时")
    _prog(100.0, "初始化设置完成")
    return ProvisionResult(
        active_port=resolve_port(port, identity),
        status=status,
        key=key_val,
        rebooted=need_reboot,
        applied_keys=applied_keys,
        time_synced=time_synced,
        bundle_restored=bundle_restored,
        tls_installed=tls_installed,
        history_formatted=history_formatted,
        bootstrap_mode=bootstrap_mode,
    )


def read_device_into_profile(
    port: str,
    client_factory: Callable[[str], Any] | None = None,
) -> tuple[dict[str, Any], SetupProfile]:
    """Read non-sensitive settings from a connected device into a SetupProfile."""
    from probe import Client

    factory = client_factory or (lambda p: Client(p))

    async def _fetch() -> tuple[dict[str, Any], dict[str, Any]]:
        async with factory(port) as c:
            st = await c.call("status")
            if st.get("error"):
                raise RuntimeError(f"读取 status 失败：{st.get('message', st)}")
            cfg = await c.call("config")
            if cfg.get("error"):
                raise RuntimeError(f"读取 config 失败：{cfg.get('message', cfg)}")
            return st, cfg

    st, cfg = asyncio.run(_fetch())
    kv = _parse_raw_config_dict(cfg.get("text", ""))

    def _tri(key: str) -> str:
        if key not in kv:
            return "keep"
        enabled = kv[key] == "1"
        if key in ("privacy.ssid", "privacy.name"):
            enabled = not enabled
        return "on" if enabled else "off"

    profile = SetupProfile(
        device_name=kv.get("system.name", ""),
        region_country=kv.get("region.country", "keep"),
        timezone=kv.get("system.timezone", "keep"),
        system_mode=kv.get("system.mode", "keep"),
        log_level=kv.get("system.log_level", "keep"),
        wifi_enabled=_tri("wifi_monitor.enabled"),
        wifi_band24=_tri("wifi_monitor.band24"),
        wifi_band5=_tri("wifi_monitor.band5"),
        wifi_dfs=_tri("wifi_monitor.dfs"),
        wifi_csi=_tri("wifi_monitor.csi"),
        ble_enabled=_tri("ble_monitor.enabled"),
        ieee_enabled=_tri("ieee802154.enabled"),
        ieee_rx=_tri("ieee802154.receive_enabled"),
        ieee_energy=_tri("ieee802154.energy"),
        network_snapshot={k: kv[k] for k in ("net.mode", "net.policy", "transport.wifi",
                                                       "transport.ble", "reporting.summary", "reporting.push") if k in kv},
        offline_s=int(kv.get("net.offline_s", "300")),
        window_s=int(kv.get("net.window_s", "60")),
        net_mode=kv.get("net.mode", "keep"),
        ap_ssid=kv.get("net.ap", ""),
        ap_channel=kv.get("net.channel", "keep"),
        sta_ssid=kv.get("net.ssid", ""),
        backup_ssid=kv.get("net.backup", ""),
        ap_bootstrap=str(st["apBootstrap"]) if "apBootstrap" in st else "keep",
        privacy_address=kv.get("privacy.address", "keep"),
        privacy_ssid=_tri("privacy.ssid"),
        privacy_name=_tri("privacy.name"),
        storage_enabled=_tri("storage.enabled"),
        storage_mode=kv.get("storage.mode", "keep"),
        storage_compression=kv.get("storage.compression", "keep"),
        storage_block_bytes=kv.get("storage.block_bytes", "keep"),
    )
    if kv.get("reporting.push") == "1":
        profile.network_snapshot.update({k: kv[k] for k in PUSH_TARGET if k in kv})
    profile.preset_baseline = {
        k: v for k, v in build_patch_map(profile).items()
        if k == "system.mode" or k.startswith(("wifi_monitor.", "ble_monitor.", "ieee802154.", "storage."))
    }
    return st, profile
