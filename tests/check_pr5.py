"""Compile the real lifecycle with host doubles and independently inspect generated packets."""
from pathlib import Path
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
probe = root / "components/probe"
sys.path.insert(0, str(root / "tools"))
from beacon_verify import verify, packets

cjson = Path(os.environ["IDF_PATH"]) / "components/json/cJSON"
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
msvc = Path(cc).stem.lower() == "cl"


def source(file, start, stop=None):
    data = (probe/file).read_text("utf8")
    return data[data.index(start):data.index(stop) if stop else None]


def reject(frame, profile):
    try:
        verify(frame, profile)
    except (ValueError, struct.error):
        return
    raise AssertionError("accepted invalid sample")


with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    code = (source("management.h", "#define CHECK_RPC", "extern probe_config_t")
            + source("plans.h", "#ifdef PROBE_MANAGEMENT_TEST")
            + source("beacon.c", "#define LAB_MAGIC"))
    if msvc:
        code = (code.replace('return cJSON_GetStringValue(ITEM(o, k)) ?: "";',
                             'const char *s=cJSON_GetStringValue(ITEM(o,k)); return s?s:"";')
                .replace("e ?: (r ?: ESP_ERR_INVALID_RESPONSE)", "e ? e : (r ? r : ESP_ERR_INVALID_RESPONSE)")
                .replace("e ?: error", "e ? e : error")
                .replace("run.reason ?:", "run.reason ? run.reason :")
                .replace("run.end ?:", "run.end ? run.end :"))
    (work/"lab.inc").write_text(code, encoding="utf8")
    flags = (["/nologo","/std:clatest","/Zi","/fsanitize=address","/D_CRT_SECURE_NO_WARNINGS",
              "/Dstrncasecmp=_strnicmp","/Fe:lab.exe"] if msvc else
             ["-std=gnu17","-g","-fsanitize=address,undefined","-o","lab.exe"])
    subprocess.run([cc,*flags,*(f"-I{d}" for d in [work,cjson,root/"tests/host",probe,probe/"include"]),
                    root/"tests/pr5_host.c",cjson/"cJSON.c",
                    *(probe/(name+".c") for name in ["config","posix_tz","history_policy","filters","beacon_frame"])],
                   cwd=work,check=True)
    results = subprocess.check_output([work/"lab.exe"], cwd=work, text=True).splitlines()
    print(results[0])
    assert len(results) == 9
    for i, raw in enumerate(results[1:]):
        f = bytes.fromhex(raw)
        q = dict(ssid="lab", hidden=bool(i&1), channel=6 if i<4 else 36+4*(i-4), country="DEI", rsn=bool(i&2))
        verify(f,q)
        for k in range(len(f)):
            reject(f[:k],q)
        for k in (0,4,16,32,34,37,len(f)-1):
            reject(f[:k]+bytes([f[k]^1])+f[k+1:],q)
        reject(f,q|dict(country="US "))
        reject(f+b"\x00\x00",q)
        for link, prefix in [(105,b""),(127,struct.pack("<BBHI",0,0,8,0))]:
            n = len(prefix)+len(f)
            capture = struct.pack("<IHHIIIIIIII",0xa1b2c3d4,2,4,0,0,65535,link,0,0,n,n)+prefix+f
            assert list(packets(io.BytesIO(capture))) == [f]
    print("PASS 8 dual-band combinations, truncations, malformed IEs, negative expectations, synthetic pcap")
if len(sys.argv)>1:
    samples = Path(sys.argv[1]).read_text("utf8").splitlines()
    for i in range(6):
        raw = next(line.split()[1] for line in samples if line.startswith(str(i)+" "))
        verify(bytes.fromhex(raw),dict(ssid="x"*32,hidden=bool(i%2),rsn=bool(i%3),
                                       country=["CN ","DEI","USO"][i%3],channel=i+1))
    print("PASS 6 USB previews (offline samples only)")
