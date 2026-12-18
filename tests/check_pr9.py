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
                 "-fno-omit-frame-pointer", "-o", exe]
    includes = [root / "tests/host", probe, probe / "include"]
    sources = ["config", "filters", "posix_tz", "history_cache", "history_codec",
               "history_compress", "history_merge", "history_policy", "history_store"]
    cmd = [cc, *flags, "-DCONFIG_ESP_WIFI_CSI_ENABLED", "-DCONFIG_BT_NIMBLE_EXT_SCAN",
           *(f"-I{x}" for x in includes), root / "tests/pr9_compression_host.c",
           *(probe / f"{s}.c" for s in sources)]
    subprocess.run(cmd, cwd=work, check=True)
    subprocess.run([exe], cwd=work, check=True)

    # Independent Python cross-validation: compare every mode's decoded record against RAW (mode 0)
    with (work / "pr9_cross.bin").open("rb") as f:
        decoded = list(records(f))
    assert len(decoded) == 12 * 3 * 5, f"expected 180 records, got {len(decoded)}"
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
