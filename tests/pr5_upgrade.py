"""Only for a backed-up, isolated C5. Overwrites both app slots via RP1 OTA.
Arguments: PORT PR4_TEST_BIN PR5_FORCE_BIN PR5_TEST_BIN LOCAL_LOG_DIR
"""
import asyncio
import contextlib
import hashlib
import json
from pathlib import Path
import sys

from pr4_ota import test, Client
from pr4_schedule_window import run as schedule
from pr4_final_checks import wait_ap
from probe_settings import checked, snapshot


async def identity(port):
    async with Client(port) as c:
        st = await checked(c,"status")
        await checked(c,"test.inject",delay=0)
        assert st["phase"] == st["bootMode"] == 0 and st["tlsSHA256"]
        assert not st["selected"] and st["otaState"] == 2
        cfg = (await checked(c,"config"))["text"]
        assert "beacon_test.enabled=0\n" in cfg and "job.trigger=0\n" in cfg
        assert "reporting.push=0\n" in cfg
        page = await checked(c,"history",format=0)
        assert page["code"] in (0,1) and page["data"]
        return (cfg, (await checked(c,"key"))["key"], st["tlsSHA256"],
                st["generation"], [st[f"ack{i}"] for i in range(4)], page["data"],
                (await checked(c,"jobs.list"))["jobs"][0]["name"],
                (await checked(c,"targets.list"))["targets"][0]["name"])


async def timed(port, folder, label):
    path = folder/(label+"-schedule.jsonl")
    with path.open("x",encoding="utf8") as f, contextlib.redirect_stdout(f):
        await schedule(port)
    await asyncio.sleep(5)
    await wait_ap(port)
    lines = path.read_text("utf8").splitlines()
    series = [json.loads(line) for line in lines if line.startswith("{")]
    print(label, lines[-1],flush=True)
    print(json.dumps({k:min(r[k] for r in series) for k in
                      ("minInternal","internalLargest","minPsram","rpcStack","radioStack","parserStack")}),
          flush=True)
    print("radio rx", [r["rx"] for r in series[-1]["radio"]],flush=True)


async def run(port, old, fail, new, dest):
    if not __debug__:
        raise RuntimeError("assertions required")
    folder=Path(dest)
    folder.mkdir(exist_ok=False)
    assert hashlib.sha256(Path(old).read_bytes()).hexdigest() == (
        "0dbad0bb94cf866b1462023de62c79841b688485b390eda3f2c35562a7973a5e")
    for path, force in [(fail,"ON"),(new,"OFF")]:
        cache=Path(path).with_name("CMakeCache.txt").read_text("utf8")
        assert "PROBE_MANAGEMENT_TEST:UNINITIALIZED=ON" in cache
        assert "PROBE_FORCE_ROLLBACK:UNINITIALIZED="+force in cache
        assert Path(path).read_bytes()[48:58] == b"0.5.0-rc1\0"
    await identity(port)
    async with Client(port) as c:
        _, initial = await snapshot(c)
    for label, image, rollback in [("baseline",old,False),("rollback",fail,True),("upgrade",new,False)]:
        before = await identity(port)
        path = folder/(label+".txt")
        with path.open("x",encoding="utf8") as f, contextlib.redirect_stdout(f):
            await test(port,image,rollback)
        a,b,d = [json.loads(line) for line in path.read_text("utf8").splitlines() if line.startswith("{")]
        assert b["firmware"] == ("0.4.0" if label=="baseline" else "0.5.0-rc1")
        assert d["firmware"] == ("0.5.0-rc1" if label=="upgrade" else "0.4.0")
        after = await identity(port)
        assert all(x==y for x,y in zip(before,after)), "post-OTA persistence mismatch"
        print(label,hashlib.sha256(Path(image).read_bytes()).hexdigest(),
              [(r["firmware"],r["slot"],r["otaState"],r["high"]) for r in (a,b,d)],
              "PASS config, key, TLS, generation, ACK, history sample and primary names",flush=True)
        if not rollback:
            await timed(port,folder,label)
    async with Client(port) as c:
        _, final = await snapshot(c)
        assert final==initial
        print("PASS exact settings readback",flush=True)


if __name__ == "__main__":
    asyncio.run(run(*sys.argv[1:]))
