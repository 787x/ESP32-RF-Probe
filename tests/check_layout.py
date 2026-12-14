"""Check the generated IDF partition table and actual application image."""
from pathlib import Path
import struct
import sys

build = Path(sys.argv[1] if len(sys.argv) > 1 else "build")
table = (build / "partition_table/partition-table.bin").read_bytes()
size = (build / "rf_probe.bin").stat().st_size
end = 0x9000
parts = {}
for offset in range(0, len(table), 32):
    magic, kind, sub, addr, length, name, flags = struct.unpack_from("<HBBII16sI", table, offset)
    if magic != 0x50AA:
        break
    name = name.rstrip(b"\0").decode()
    assert name not in parts and addr >= end and length > 0
    assert addr % (65536 if kind == 0 else 4096) == length % 4096 == 0
    end = addr + length
    assert end <= 16 * 1024**2
    parts[name] = (kind, sub, length)
    if kind == 0:
        assert 0 < size <= length
    print(f"{name:10} {addr:#010x}..{end:#010x} ({length} bytes)")
assert parts["ota_0"] == (0, 16, 4194304)
assert parts["ota_1"] == (0, 17, 4194304)
assert parts["otadata"] == (1, 0, 8192)
assert parts["nvs"] == (1, 2, 81920)
assert parts["phy_init"] == (1, 1, 4096)
assert parts["history"] == (1, 64, 8257536)
print(f"PASS app={size} bytes, free per OTA slot={4194304-size} bytes")
