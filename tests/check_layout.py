"""Verify the exact PR1 flash map and both application slots, even under python -O."""
from pathlib import Path
import struct
import sys

# type, subtype, start, length
EXPECTED = {
    "nvs": (1, 2, 0x9000, 0x14000),
    "otadata": (1, 0, 0x1D000, 0x2000),
    "phy_init": (1, 1, 0x1F000, 0x1000),
    "ota_0": (0, 16, 0x20000, 0x400000),
    "ota_1": (0, 17, 0x420000, 0x400000),
    "history": (1, 64, 0x820000, 0x7E0000),
}


def check(build):
    table = (build / "partition_table/partition-table.bin").read_bytes()
    size = (build / "rf_probe.bin").stat().st_size
    remaining = EXPECTED.copy()
    entry = struct.Struct("<HBBII16sI")
    for offset in range(0, len(table), entry.size):
        magic, kind, sub, addr, length, name, _ = entry.unpack_from(table, offset)
        if magic != 0x50AA:
            break
        name = name.rstrip(b"\0").decode()
        expected = remaining.pop(name, None)
        actual = (kind, sub, addr, length)
        if actual != expected:
            raise ValueError(f"{name}: expected {expected}, got {actual} at {addr:#x}")
        if kind == 0 and not 0 < size <= length:
            raise ValueError(f"{name}: invalid application size {size}")
        print(f"{name:10} {addr:#010x}..{addr+length:#010x} ({length} bytes)")
    if remaining:
        raise ValueError(f"missing partitions: {', '.join(remaining)}")
    print(f"PASS app={size} bytes, free per OTA slot={EXPECTED['ota_0'][3]-size} bytes")


if __name__ == "__main__":
    try:
        check(Path(sys.argv[1] if len(sys.argv) > 1 else "build"))
    except (OSError, ValueError, struct.error) as exc:
        sys.exit(f"FAIL layout: {exc}")
