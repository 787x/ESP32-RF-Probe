"""Independent integer reference for the mixed HR3/HR4 corpus, GCC/Clang."""
from pathlib import Path
import hashlib
import os
import subprocess
import tempfile
import sys
import struct
import zlib

root = Path(__file__).resolve().parents[1]
probe = root / "components/probe"
sources = ["config", "filters", "posix_tz", "history_cache", "history_codec",
           "history_compress", "history_merge", "history_policy", "history_block",
           "history_store", "history_summary"]

sys.path.insert(0, str(root / "tools"))
from history_bench import gen_dataset, serialize_raw

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "test"
    subprocess.run([os.getenv("CC", "gcc"), "-std=gnu17", "-O1", "-g",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-DCONFIG_ESP_WIFI_CSI_ENABLED", "-DCONFIG_BT_NIMBLE_EXT_SCAN",
                    *(f"-I{x}" for x in (root/"tests/host", probe, probe/"include")),
                    root/"tests/pr11_host.c", *(probe/(s+".c") for s in sources),
                    "-o", exe], check=True)
    corpus = gen_dataset(scale=2)
    path = Path(tmp)/"normalized.bin"
    expected_groups = {}
    with path.open("wb") as out:
        for i, row in enumerate(corpus, 1):
            body = serialize_raw(row)
            typ, boot = row["type"], row["boot_id"]
            head = struct.pack("<4sQQHHBBH", b"HR3\1", 777, i, len(body), len(body), typ, 0, 0)
            out.write(head + struct.pack("<I", zlib.crc32(head+bytes(4)+body)) + body)
            stamp = row["timestamp_us"]
            group = expected_groups.setdefault((typ,boot),[0,stamp,stamp,0,0])
            group[0]+=1
            group[1]=min(group[1],stamp)
            group[2]=max(group[2],stamp)
            if typ<5 and boot and row["rssi_raw"]!=127 and (typ not in (1,3) or row["sequence"] or row["reader"]):
                group[3]+=1
                group[4]+=(row["rssi_raw"]+128)%256-128
    print("normalized input", hashlib.sha256(path.read_bytes()).hexdigest(),flush=True)
    result = subprocess.check_output([exe], text=True, cwd=tmp)

lines = iter(result.splitlines())
for _ in range(len(expected_groups)):
    typ, boot, *values = map(int, next(lines).split()[1:])
    expected = expected_groups.pop((typ,boot))
    assert values[:3] == expected[:3]
    if typ < 5:
        assert values[3:] == expected[3:], (typ,values,expected)
assert not expected_groups
print("PASS 654 normalized records, all 12 types")
for start, end in [(0, 81920), (6000, 12000), (0, 0)]:
    expected = {}
    if end == 81920:
        expected[(8, 0)] = [4, 0, 0, 600000, 33, 6, -248, 1]
    for i in range(start, end):
        if i == 1:
            continue
        group = expected.setdefault((5, i//6000*60000000), [0]*8)
        group[0] += 1
        group[1] += 1
        group[2] += -90+i%50
    scan = next(lines)
    print(scan)
    _, n, reads, groups = scan.split()
    assert int(n) == sum(r[0] for r in expected.values())
    assert int(groups) == len(expected)
    assert int(reads) <= (2564 if end == 81920 else 300)
    for _ in range(int(groups)):
        typ, bucket, *values = map(int, next(lines).split()[1:])
        assert expected.pop((typ, bucket)) == values, (typ, bucket, values)
    assert not expected
assert next(lines, None) is None
print("PASS mixed summary SHA256", hashlib.sha256(result.encode()).hexdigest())
