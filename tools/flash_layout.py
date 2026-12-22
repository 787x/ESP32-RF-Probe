"""Production ESP32-C5 flash layout shared by release checks and installer."""
import hashlib
import struct

EXPECTED = {
    "nvs": (1, 2, 0x9000, 0x14000),
    "otadata": (1, 0, 0x1D000, 0x2000),
    "phy_init": (1, 1, 0x1F000, 0x1000),
    "ota_0": (0, 16, 0x20000, 0x400000),
    "ota_1": (0, 17, 0x420000, 0x400000),
    "history": (1, 64, 0x820000, 0x7E0000),
}


def verify_metadata(table: bytes, ota: bytes, *, merged=False) -> None:
    # ESP-IDF emits a 3 KiB table; merge-bin pads it to the sector boundary.
    entries = b"".join(
        struct.pack("<HBBII16sI", 0x50AA, *fields, name.encode("ascii"), 0)
        for name, fields in EXPECTED.items()
    )
    # The IDF partition format mandates MD5 for corruption detection.
    trailer = bytes.fromhex("ebeb") + b"\xff" * 14 + hashlib.md5(entries, usedforsecurity=False).digest()
    if table != (entries + trailer).ljust(4096 if merged else 3072, b"\xff"):
        raise ValueError("分区布局、MD5 摘要或填充不符合项目规范")
    if ota != b"\xff" * EXPECTED["otadata"][3]:
        raise ValueError("OTA 初始数据长度或内容错误")
