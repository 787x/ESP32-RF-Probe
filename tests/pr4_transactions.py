"""Isolated PROBE_MANAGEMENT_TEST only. Requires idle, configured test board."""
import asyncio
import json
import secrets
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def test(port):
    async with Client(port) as c:
        async def ok(cmd, **params):
            r = await c.call(cmd, **params)
            assert not r["error"], (cmd, r["message"])
            return r

        async def delayed(cmd, **params):
            await ok("test.inject", delay=1200)
            key = secrets.token_hex(10)
            assert (await c.exchange(key, json.dumps(dict(cmd=cmd, **params))))["state"] == "accepted"
            await asyncio.sleep(.15)
            st = await ok("status")
            assert st["pendingTicket"] and (await c.exchange(key, "?"))["state"] == "running"
            await asyncio.sleep(1.4)
            st = await ok("status")
            assert not st["pendingTicket"]
            result = await ok(cmd, resume_id=key)
            assert result["ticket"] and st["rev"] == result["rev"]
            print(cmd, result, flush=True)
            return st

        st = await ok("status")
        assert st["phase"] == 0
        for group, fields in [("jobs", dict(durationS=2,mask=1)), ("targets", dict(url="https://example.invalid/", client=3))]:
            initial = await ok(group+".list")
            assert not any(x["id"]==3 for x in initial[group])
            for plan in (1,2):
                await ok("test.inject", plan=plan)
                assert (await c.call(group+".set", id=3, rev=st["rev"], enabled=True, **fields))["error"]
                assert await ok(group+".list") == initial
            created = await ok(group+".set", id=3, rev=st["rev"], enabled=False, **fields)
            assert (await c.call(group+".delete", id=3, rev=st["rev"]))["error"]
            await ok("test.inject", plan=2)
            assert (await c.call(group+".delete", id=3, rev=created["rev"]))["error"]
            assert any(x["id"]==3 for x in (await ok(group+".list"))[group])
            st = await ok(group+".delete", id=3, rev=created["rev"])
            print(group, "allocation/write/delete failure and stale revision PASS")
        await ok("test.inject", command=1)
        assert (await c.call("start", mask=7))["error"]
        st = await delayed("start", mask=7, duration=14)
        run = st["activeRun"]
        assert run and int(st["stopAt"]) > int(st["uptime"]) // 1000
        assert (await delayed("pause"))["pauseReason"] == 1
        assert not (await delayed("resume"))["pauseReason"]
        await ok("test.inject", command=1)
        assert (await c.call("stop"))["error"]
        assert (await ok("status"))["activeRun"] == run
        config = await ok("config")
        v = "6" if "scheduler.scan_s=5\n" in config["text"] else "5"
        st = await delayed("patch", rev=config["rev"], text="scheduler.scan_s="+v)
        assert st["rev"]==config["rev"]+1 == (await ok("config"))["rev"]
        await asyncio.sleep(10)
        st = await ok("status")
        assert not st["activeRun"] and not st["phase"]
        print("late start/pause/resume, failed stop, APPLY once and automatic deadline PASS")


if __name__ == "__main__":
    asyncio.run(test(sys.argv[1]))
