"""Compile and run PR9 C compression host tests under ASan, then cross-check with Python decoder."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
sys.dont_write_bytecode = True
from history_decode import records  # noqa: E402

probe = root / "components/probe"
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
msvc = Path(cc).stem.lower() == "cl"

with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    exe = work / ("pr9_compression_host" + (".exe" if os.name == "nt" else ""))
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
           *(f"-I{x}" for x in includes), root / "tests/pr9_compression_host.c",
           *(probe / f"{s}.c" for s in sources)]
    subprocess.run(cmd, cwd=work, check=True)
    import struct
    import zlib
    from history_bench import gen_dataset, serialize_raw, encode_cfe_v2
    from history_decode import decode
    sample = gen_dataset(scale=2)[0]
    cfe = encode_cfe_v2(sample)
    header = struct.pack("<4sQQHHBBH", b"HR3\1", 777, 1, len(cfe), 1, sample["type"], 2, 0)
    try:
        decode(header + struct.pack("<I", zlib.crc32(header + bytes(4) + cfe)) + cfe)
    except ValueError as exc:
        assert "raw length mismatch" in str(exc)
    else:
        raise AssertionError("accepted incorrect raw length")
    with (work / "workload.bin").open("wb") as stream:
        for i, r in enumerate(gen_dataset(scale=2), 1):
            body = serialize_raw(r)
            head = struct.pack("<4sQQHHBBH", b"HR3\1", 777, i, len(body), len(body), r["type"], 0, 0)
            stream.write(head + struct.pack("<I", zlib.crc32(head + bytes(4) + body)) + body)
    subprocess.run([exe], cwd=work, check=True)

    # Independent Python cross-validation: compare every mode's decoded record against RAW (mode 0)
    with (work / "pr9_cross.bin").open("rb") as f:
        decoded = list(records(f))
    assert len(decoded) == 182
    raw, compressed = decoded[-2:]
    assert raw.pop("codec") == 0 and compressed.pop("codec") == 5
    raw.pop("bytes")
    compressed.pop("bytes")
    assert raw == compressed
    print("PASS RAW_DEFLATE independent round-trip")
    decoded = decoded[:-2]
    codecs_seen = set()
    for base in range(0, len(decoded), 5):
        ref = dict(decoded[base])
        ref_codec = ref.pop("codec")
        ref.pop("bytes")
        assert ref_codec == 0
        for m in range(1, 5):
            cur = dict(decoded[base + m])
            codecs_seen.add(cur.pop("codec"))
            cur.pop("bytes")
            assert cur == ref, f"Python cross-check mismatch at group {base//5} mode {m}:\n{cur}\nvs\n{ref}"
    print(f"PASS Python independent cross-check of 180 C-encoded records (codecs seen: {sorted(codecs_seen)})")
