"""Summarize completed pr4_soak JSONL without counting boot/preflight work."""
import json
import sys
from pathlib import Path


def summarize(path):
    rows = [json.loads(line) for line in Path(path).read_text(encoding="utf8").splitlines()]
    assert rows[-1]["soak_pass"]
    start, last = rows[0], rows[-2]
    series = [r for r in rows if "live" in r]
    assert all(not r["error"] and r["phase"] and r["activeRun"]==series[0]["activeRun"] for r in series)
    duration = (int(last["uptime"])-int(start["uptime"]))/1e6
    assert duration>=1810 and last["phase"]==0 and last["high"]!=start["high"]
    assert all(r["generation"]==start["generation"] and r["writeErrors"]==0 for r in series)
    assert all(int(b["uptime"])>int(a["uptime"]) for a,b in zip(series,series[1:]))
    assert all(last[f"ack{i}"]==start[f"ack{i}"] for i in range(4))
    def delta(field):
        return int(last[field])-int(start[field])
    radio = []
    for i,mode in enumerate(["WiFi","BLE","154","ED"]):
        counts={field:int(last["radio"][i][field])-int(start["radio"][i][field])
                for field in ("listen","wait","rx","lost","rounds")}
        assert counts["listen"]>0
        counts["errors"]=sorted({r["radio"][i]["error"] for r in series})
        radio.append(dict(mode=mode,**counts))
    windows = sum(b["managementWindow"] and not a["managementWindow"] for a,b in zip(series,series[1:]))
    assert windows>1 and any(r["web"] and r["bleAdv"] for r in series)
    assert any(r["read"][0]==0 and r["read"][2]>0 for r in series)
    assert any("patch" in r and not r["patch"]["error"] for r in series)
    return dict(deviceSeconds=duration,samples=len(series),windows=windows,pausedMs=delta("pausedMs"),
                radio=radio,observedChannels=sorted({ch for r in series for ch in r["channels"]}),
                highDelta=delta("high"),written=delta("written"),erased=delta("erased"),
                writeErrors=last["writeErrors"],patches=sum("patch" in r for r in series),
                reads=sum(r["read"][0]==0 for r in series),
                missed=sum(int(r["live"][1] or 0) for r in series),
                subscriberDrops=delta("drops"),ackUnchanged=True,
                stackAndMemoryMin={k:min(r[k] for r in series) for k in series[0]
                                   if k.endswith("Stack") or k in ("minInternal","internalLargest","minPsram","psram")},
                transportLoss={k:delta(k) for k in ("usbDrops","usbRxErrors","usbTxErrors","gattDrops")})


if __name__=="__main__":
    print(json.dumps(summarize(sys.argv[1]),indent=2))
