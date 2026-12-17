"""Non-destructive RP1 tests. Run on isolated populated PR4 test board."""
import asyncio
import base64
import json
from pathlib import Path
import secrets
import sys
import tempfile
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client, frame, unpack
from history_decode import decode
from receiver import store


async def check(port):
    async with Client(port) as c:
        async def call(cmd, **p):
            if cmd in ("jobs.set","jobs.delete","targets.set","targets.delete"):
                p["rev"] = (await c.call("status"))["rev"]
            r = await c.call(cmd, **p)
            if r["error"]:
                raise RuntimeError((cmd, r["message"]))
            return r
        s = await call("status")
        print(json.dumps(s), flush=True)
        config = await call("config")
        assert all(x in config["text"] for x in ["net.key=\n", "net.key2=\n", "net.apkey=\n"])
        assert (await c.call("patch", rev=0, text="system.mode=3"))["error"]
        assert (await c.call("unknown"))["error"]
        assert (await c.call("format"))["error"]
        assert (await c.call("ack", cache=True, through="1", client=0, confirm="DURABLE PREFIX", generation=s["generation"]))["error"]
        # PR4 strict parameter validation: illegal band, reversed range, non-bool, filtered ACK
        assert (await c.call("history", band=12))["error"], "illegal band=12 must be rejected"
        assert (await c.call("history", **{"from": "10", "to": "5"}))["error"], "from > to must be rejected"
        assert (await c.call("history", cache="yes"))["error"], "non-bool cache must be rejected"
        assert (await c.call("ack", band=24, through="1", client=0, confirm="DURABLE PREFIX", generation=s["generation"]))["error"], "filtered ACK must be rejected"
        assert (await c.call("patch", rev=config["rev"], text="limits.live=257"))["error"], "limits.live > 256 must be rejected"
        assert all(k in s for k in ("pauseReason", "autoState", "autoAttempts", "otaPhase", "staConnecting", "attemptsExhausted", "wifiStarted", "internalLargest"))
        cap = await call("cap")
        assert cap["maxTargets"] == 4 and cap["maxJobs"] == 8 and cap["beacon"] == 0
        # Multi-target & multi-job CRUD
        await call("targets.set", id=1, name="t-test", enabled=False, url="http://127.0.0.1:9010/", source=2, client=1, periodS=60)
        tlist = (await call("targets.list"))["targets"]
        assert any(t["id"] == 1 and t["name"] == "t-test" for t in tlist)
        await call("targets.delete", id=1)
        await call("jobs.set", id=1, name="j-test", enabled=False, trigger=1, periodS=300, durationS=30, mask=7, action=0)
        jlist = (await call("jobs.list"))["jobs"]
        assert any(j["id"] == 1 and j["name"] == "j-test" for j in jlist)
        await call("jobs.delete", id=1)
        tasks = await call("task")
        assert "tasks" in tasks
        print("redaction, stale revision, strict filter/band, cap, multi-target/job CRUD PASS", flush=True)
        config = await call("config")
        ident = secrets.token_hex(10)
        request = "RP1 " + ident + " - " + json.dumps(dict(cmd="patch", rev=config["rev"], text="reporting.period_s=72"))
        packet = frame(request.encode())
        c.port.write(b"noise\n" + packet[:-3] + b"00\n" + packet[:9])
        time.sleep(.03)
        c.port.write(packet[9:] + packet)
        for _ in range(2):
            assert unpack(c.port.readline())["id"] == ident
        deadline = time.monotonic() + 3.0
        while True:
            result = await c.exchange(ident, "?")
            if result.get("state") == "done" or time.monotonic() >= deadline:
                break
            await asyncio.sleep(.05)
        assert result.get("state") == "done" and result["result"]["error"] == 0, result
        assert (await c.exchange(ident, request.split(" ", 3)[-1])) == result
        assert (await c.exchange(ident, "{}"))["state"] == "conflict"
        assert (await call("status"))["rev"] == config["rev"] + 1
        print("noise, bad CRC, split and joined frames, replay, ID conflict PASS", flush=True)
        await call("time", utc=str(int(time.time())))
        generation = s["generation"]
        if int(s["high"]):
            with tempfile.TemporaryDirectory() as tmp:
                for i in range(int(s["oldest"]), min(int(s["oldest"])+5, int(s["high"])+1)):
                    output = []
                    for fmt in range(4):
                        r = await call("history", generation=generation, format=fmt, **{"from":str(i), "to":str(i)})
                        assert r["code"] == 0, r["code"]
                        output.append(base64.b64decode(r["data"], validate=True))
                    rec = decode(output[0])
                    assert rec["id"] == i and str(rec["generation"]) == generation
                    assert output[1].endswith(output[0])
                    assert bytes.fromhex(json.loads(output[2])["hr3"]) == output[0]
                    assert bytes.fromhex(output[3].decode().strip().split(",")[-1]) == output[0]
                    for _ in range(2):
                        store(Path(tmp)/"capture.db", output[2])
                    print("4 formats, HR3 decode, receiver replay", i, f"{zlib.crc32(output[0]):08x}")
                assert (await call("status"))["ack0"] == s["ack0"]
        print("history read never ACKs PASS", flush=True)
        if s["phase"] == 0:
            await call("start", mask=7, duration=25)
            lv0 = await call("live")
            assert lv0["streamSchema"] == 1 and lv0["streamGen"] >= 1 and lv0["stale"] == 0
            assert (await call("live", priority=True, streamGen=lv0["streamGen"]))["stale"]
            stale_lv = await call("live", streamGen=(lv0["streamGen"] ^ 1) or 2)
            assert stale_lv["stale"] == 1 and stale_lv["events"] == []
            await asyncio.sleep(1)
            await call("pause")
            sp = await call("status")
            assert sp["phase"] == 5 and sp["pauseReason"] == 1
            # Modifying job config while paused must preserve pauseReason and allow clean resume
            await call("patch", rev=sp["rev"], text="job.period_s=120")
            sp2 = await call("status")
            assert sp2["phase"] == 5 and sp2["pauseReason"] == 1
            await asyncio.sleep(1)
            await call("resume")
            await asyncio.sleep(1)
            lv1 = await call("live", streamGen=lv0["streamGen"])
            assert lv1["stale"] == 0
            if lv1["events"]:
                ev0 = lv1["events"][0]
                assert all(k in ev0 for k in ("captureId", "deliveryWindow", "length", "detail"))
            print("live count", len(lv1["events"]), "streamGen", lv0["streamGen"])
            await call("stop")
            await call("flush")
            print("start, pause+job_patch, resume, streamGen/stale, stop, flush PASS", flush=True)
        print(json.dumps(await call("status")), flush=True)


if __name__ == "__main__":
    asyncio.run(check(sys.argv[1]))
