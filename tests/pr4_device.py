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
        print("redaction, stale revision, unknown, destructive scope and RAM ACK rejection PASS", flush=True)
        ident = secrets.token_hex(10)
        request = "RP1 " + ident + " - " + json.dumps(dict(cmd="patch", rev=config["rev"], text="reporting.period_s=72"))
        packet = frame(request.encode())
        c.port.write(b"noise\n" + packet[:-3] + b"00\n" + packet[:9])
        time.sleep(.03)
        c.port.write(packet[9:] + packet)
        for _ in range(2):
            assert unpack(c.port.readline())["id"] == ident
        await asyncio.sleep(.2)
        result = await c.exchange(ident, "?")
        assert result["result"]["error"] == 0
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
            await call("live")
            await asyncio.sleep(1)
            await call("pause")
            assert (await call("status"))["phase"] == 5
            await asyncio.sleep(1)
            await call("resume")
            await asyncio.sleep(1)
            print("live count", len((await call("live"))["events"]))
            await call("stop")
            await call("flush")
            print("start, pause, resume, stop, flush PASS", flush=True)
        print(json.dumps(await call("status")), flush=True)


if __name__ == "__main__":
    asyncio.run(check(sys.argv[1]))
