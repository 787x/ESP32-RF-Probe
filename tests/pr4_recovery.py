"""Real APPLY failure, reload and conflicting manual job test. Isolated build only."""
import asyncio
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tools"))
from probe import Client


async def test(port):
    async with Client(port) as c:
        async def ok(cmd,**kw):
            r = await c.call(cmd,**kw)
            assert not r["error"],(cmd,r["message"])
            return r
        status=await ok("status")
        assert status["phase"]==0 and status["radioStack"]
        original=await ok("config")
        previous=next(v for v in original["text"].splitlines() if v.startswith("scheduler.scan_s="))
        change = "scheduler.scan_s=8" if previous.endswith("=7") else "scheduler.scan_s=7"
        await ok("test.inject",command=1)
        assert (await c.call("patch",rev=status["rev"],text=change))["error"]
        st=await ok("status")
        assert st["savePhase"]==8 and not st["persistent"] and st["degradedConfig"]
        assert st["rev"]==status["rev"]
        for cmd in ("start","live","report","jobs.run","net.test","protect","ota.begin"):
            assert (await c.call(cmd))["error"]==259,cmd
        fixed=await ok("reload",rev=st["rev"])
        assert fixed["rev"]==st["rev"]+1
        assert change+"\n" in (await ok("config"))["text"]
        st=await ok("patch",rev=fixed["rev"],text=previous)
        assert (await ok("config"))["text"]==original["text"]
        print("PASS SAVE_DIVERGED blocks execution, explicit reload, revision and restoration",flush=True)
        assert not any(j["id"] in (5,6) for j in (await ok("jobs.list"))["jobs"])
        for i in (5,6):
            st=await ok("jobs.set",rev=st["rev"],id=i,enabled=False,mask=7,priority=i-4,
                        durationS=45,conflict=1)
        await ok("jobs.run",id=5)
        a=await ok("status")
        assert a["activeJob"]==5 and a["activeRun"]
        assert (await c.call("jobs.delete",rev=st["rev"],id=5))["error"]
        await ok("jobs.run",id=6)
        b=await ok("status")
        assert b["activeJob"]==6 and b["activeRun"]!=a["activeRun"]
        assert (await c.call("cancel",ticket=a["ticket"]))["error"]
        assert (await ok("status"))["activeRun"]==b["activeRun"]
        await ok("stop")
        for i in (5,6):
            st=await ok("jobs.delete",rev=st["rev"],id=i)
        print("PASS two-job preemption, active plan exclusion, stale ticket rejection")


if __name__=="__main__":
    asyncio.run(test(sys.argv[1]))
