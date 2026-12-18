"""Extend the PR4 acceptance checks with PR5 counters and a privacy-limited trace."""
import json
from pathlib import Path
import sys
from pr4_summary import summarize

path = Path(sys.argv[1])
report = summarize(path)
rows = [json.loads(line) for line in path.read_text("utf8").splitlines()]
start, end = rows[0], rows[-2]
samples = [r for r in rows if "live" in r]
assert start["firmware"] == end["firmware"] == "0.5.0-rc2"
assert not any(s["beaconBusy"] for s in samples)
assert all(s["writeErrors"] == s["eraseErrors"] == 0 for s in samples)
assert any(1 <= ch <= 14 for ch in report["observedChannels"])
assert any(ch > 14 for ch in report["observedChannels"])
report["peaks"] = {k:max(r[k] for r in samples) for k in samples[0] if k.endswith("Peak")}
report["delta"] = {k:int(end[k])-int(start[k]) for k in (
    "eraseErrors","recoveryErrors","driverAllocFailures","releaseErrors","partialBatches",
    "missingBatches","usbBytesRx","usbBytesTx")}
report["minimumInternalAtEnd"] = end["minInternal"]
report["stackAndMemoryMin"]["minInternal"] = min(end["minInternal"],report["stackAndMemoryMin"]["minInternal"])
report["stackAndMemoryMin"]["minPsram"] = min(end["minPsram"],report["stackAndMemoryMin"]["minPsram"])
report["counterReset"] = any(int(b["uptime"]) <= int(a["uptime"])
                             for a,b in zip([start]+samples,samples+[end]))
assert not report["counterReset"]
print(json.dumps(report,indent=2))
if len(sys.argv)>2:
    keys = ("uptime phase mask managementWindow high internal minInternal internalLargest minPsram "
            "rpcStack usbStack ioStack radioStack parserStack historyStack writeErrors eraseErrors "
            "drops accepted live channels bleConnected usbDrops gattDrops").split()
    with Path(sys.argv[2]).open("w",encoding="utf8") as out:
        for r in [start]+samples+[end]:
            print(json.dumps({k:r[k] for k in keys if k in r},separators=(",",":")),file=out)
