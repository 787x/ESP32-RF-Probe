"""Destructive on the PR11 synthetic benchmark fixture only. Delete one ED row."""
import asyncio
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def run():
    if sys.argv[2:] != ["--delete-fixture-row"]:
        raise SystemExit("requires --delete-fixture-row")
    async with Client(sys.argv[1]) as c:
        st = await c.call("status")
        if st["mask"] or int(st["generation"]) != 0x1010a4a4 or int(st["high"]) < 79638:
            raise SystemExit("not a stopped isolated fixture")
        for invalid in [dict(bucket=-1), dict(capacity=1025), dict(group="bad"),
                        dict(cache=True, combined=True), dict(identity="ff")]:
            assert (await c.call("history.summary", **invalid))["error"]
        print("PASS invalid requests",flush=True)
        await c.call("flush")
        for source in [dict(cache=True), dict(combined=True)]:
            r = await c.call("history.summary", types=256, group="channel", **source)
            if r.get("error") == 257:
                print("worker allocation busy, retry after idle",flush=True)
                await asyncio.sleep(.5)
                r = await c.call("history.summary", types=256, group="channel", **source)
            assert not r.get("error"),r
            while r["state"]=="running":
                await asyncio.sleep(.2)
                r = await c.call("history.summary",job=r["job"])
                assert not r.get("error"),r
            assert r["state"]=="ready",r["state"]
            print("PASS",source,"groups",r["total"],flush=True)
        for token in range(10000,70001,5000):
            params = {"from":str(token),"to":str(token),"types":32,
                      "generation":st["generation"],"boot":str(0x1a2b3c4d5e6f7081)}
            if (await c.call("preview", **params))["count"] == 1:
                break
        else:
            raise AssertionError("missing ED fixture")
        await asyncio.sleep(.5)
        r = await c.call("history.summary", group="type")
        assert r["state"]=="running"
        assert (await c.call("clear", confirm="DELETE RANGE", **params))["count"]==1
        for _ in range(30):
            await asyncio.sleep(.15)
            r = await c.call("history.summary",job=r["job"])
            if r["state"]!="running":
                break
        assert r["state"]=="stale" and "rows" not in r
        print("PASS concurrent deletion invalidated snapshot", token,flush=True)


asyncio.run(run())
