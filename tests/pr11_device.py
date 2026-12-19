"""RP1 exercise for the isolated dense PR11 fixture. Stops active collection."""
import asyncio
import json
import sys
import time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def main():
    async with Client(sys.argv[1]) as client:
        for _ in range(40):
            try:
                st = await client.call("status")
                break
            except (TimeoutError, RuntimeError):
                await asyncio.sleep(1)
        else:
            raise TimeoutError("no status")
        print(json.dumps({k: st.get(k) for k in ("index","storageState","historyError","used","recording","mask")}), flush=True)
        if st.get("mask"):
            await client.call("stop")
            await client.call("flush")
            await asyncio.sleep(2)
        for name, params in [("cancel", {}), ("timeout", {"timeout": 1}), ("full", {}),
                             ("hot", {}), ("ed", {"types": 32}), ("absent", {"boot": "314159265358979323"})]:
            begin = time.monotonic()
            r = await client.call("history.summary", group="type", **params)
            hit = r.get("cached", 0)
            rows = []
            latencies = []
            print(json.dumps(dict(begin=name)),flush=True)
            while r["state"] == "running" or (r["state"] == "ready" and len(rows) < r["total"]):
                if name == "cancel":
                    r = await client.call("history.summary", job=r["job"], cancel=True)
                    await asyncio.sleep(.5)
                    break
                rows.extend(r.get("rows", []))
                if len(rows) == r.get("total"):
                    break
                if r["state"] == "running":
                    if len(latencies)%10==0: print(json.dumps(dict(progress=r.get("progress"),ms=r.get("ms"))),flush=True)
                    await asyncio.sleep(1.5)
                    tick = time.monotonic()
                    await client.call("status")
                    latencies.append(round(1000*(time.monotonic()-tick)))
                r = await client.call("history.summary", job=r["job"], offset=len(rows))
            print(json.dumps(dict(test=name, state=r["state"], cached=hit, ms=r.get("ms"),stack=r.get("stackFree"),
                                  gaps=r.get("gaps"), elapsed=round(1000*(time.monotonic()-begin)), high=r["high"],
                                  records=sum(row["records"] for row in rows), status_ms=latencies)), flush=True)
            if name == "cancel":
                assert r["state"] == "cancelled"
            elif name == "timeout":
                assert r["state"] == "timeout"
            else:
                assert r["state"] == "ready" and not r["overflow"]
                if name in ("full", "hot"):
                    assert sum(row["records"] for row in rows) + int(r["gaps"]) == int(r["high"])
                    assert int(r["high"]) >= 79638
                if name == "hot":
                    assert hit
                if name == "absent":
                    assert not rows


asyncio.run(main())
