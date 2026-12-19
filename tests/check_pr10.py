"""Compile and run HR4 storage host tests under ASan, then cross-check with Python decoder."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
sys.dont_write_bytecode = True
from history_decode import data_pages, partition_records, records  # noqa: E402

probe = root / "components/probe"
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
msvc = Path(cc).stem.lower() == "cl"


with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    exe = work / ("pr10_host" + (".exe" if os.name == "nt" else ""))
    if msvc:
        flags = ["/nologo", "/std:clatest", "/O1", "/Zi", "/fsanitize=address",
                 "/Dstrncasecmp=_strnicmp", "/D_CRT_SECURE_NO_WARNINGS", "/wd4114", f"/Fe:{exe}"]
    else:
        flags = ["-std=gnu17", "-O1", "-g", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", "-o", exe]
    includes = [root / "tests/host", probe, probe / "include"]
    sources = ["config", "filters", "posix_tz", "history_cache", "history_codec",
               "history_compress", "history_merge", "history_policy", "history_block", "history_store"]
    cmd = [cc, *flags, "-DCONFIG_ESP_WIFI_CSI_ENABLED", "-DCONFIG_BT_NIMBLE_EXT_SCAN",
           *(f"-I{x}" for x in includes), root / "tests/pr10_host.c",
           *(probe / f"{s}.c" for s in sources)]
    subprocess.run(cmd, cwd=work, check=True)
    import struct
    import zlib
    from history_bench import gen_dataset, serialize_raw
    with (work / "workload.bin").open("wb") as stream:
        for i, r in enumerate(gen_dataset(scale=2), 1):
            body = serialize_raw(r)
            head = struct.pack("<4sQQHHBBH", b"HR3\1", 777, i, len(body), len(body), r["type"], 0, 0)
            stream.write(head + struct.pack("<I", zlib.crc32(head + bytes(4) + body)) + body)
    out = subprocess.run([exe], cwd=work, check=False, stdout=subprocess.PIPE, text=True)
    print(out.stdout, flush=True)
    out.check_returncode()
    with (work / "raw.bin").open("rb") as src:
        raw = list(records(src))
    with (work / "data.bin").open("rb") as src:
        decoded = sorted(data_pages(src), key=lambda x: x["id"])
    assert len(raw) == len(decoded)
    for a, b in zip(raw, decoded):
        for r in (a, b):
            r.pop("codec")
            r.pop("bytes")
        assert a == b, (a, b)
    print(f"PASS Python recovered {len(raw)} HR4 rows")
    with (work / "partition.bin").open("rb") as src:
        visible = list(partition_records(src))
    assert [r["id"] for r in visible] == [i for i in range(1, 65) if i != 3]
    assert [r["id"] for r in visible if r["protected"]] == [2]
    assert visible[0]["acked_by"] == [0, 1] and visible[-1]["acked_by"] == []
    print("PASS Python partition tombstone, protection and ACK")
    if "--save" in sys.argv:
        dst = root / "docs/evidence/pr10"
        dst.mkdir(parents=True, exist_ok=True)
        keys = ("profile mode target rounds appended retained raw encoded span pages occupied "
                "blocks block_rows data_program control_program data_erases control_erases "
                "index_bytes cache_bytes append_ticks mount_ticks read_ticks").split()
        rows = [dict(zip(keys, map(int, line[6:].split(",")), strict=True))
                for line in out.stdout.splitlines() if line.startswith("BENCH ")]
        result = dict(seed=20261218, scale=2, compiler=cc, input_sha256=hashlib.sha256(
            (work / "workload.bin").read_bytes()).hexdigest(), results=rows)
        (dst / "host.json").write_text(json.dumps(result, indent=2) + "\n")
