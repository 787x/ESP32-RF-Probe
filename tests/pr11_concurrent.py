"""Run on an isolated test device with monitoring and history enabled."""
import asyncio
import json
import sys
import time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def run():
    async with Client(sys.argv[1]) as c:
        async def call(cmd, **args):
            r = await c.call(cmd, **args)
            if r.get("error"):
                raise RuntimeError((cmd,r["error"]))
            return r

        st = await call("status")
        if st["mask"]:
            await call("stop")
        await call("start", mask=7, duration=180)
        try:
            start = time.monotonic()
            status, exports, states = [], [], []
            current = st
            while time.monotonic() - start < 120:
                r = await call("history.summary", group="channel", types=256, bucket=3600)
                if not states and r["state"] == "running":
                    other = await c.call("history.summary", group="all")
                    assert other.get("error") == 259, "second worker admitted"
                while r["state"] == "running":
                    tick = time.monotonic()
                    current = await call("status")
                    status.append(round((time.monotonic()-tick)*1000))
                    assert not current["historyError"]
                    tick = time.monotonic()
                    await call("history", reverse=True, format=0)
                    exports.append(round((time.monotonic()-tick)*1000))
                    await asyncio.sleep(.45)
                    r = await call("history.summary", job=r["job"])
                states.append([r["state"],r["ms"],r["high"]])
                assert r["state"] in ("ready","stale")
                print(json.dumps(dict(state=states[-1], mask=current["mask"], pending=current["pending"],
                                      erased=current["erased"], written=current["written"],
                                      writeErrors=current["writeErrors"])),flush=True)
                await asyncio.sleep(.5)
        finally:
            tick = time.monotonic()
            await call("stop")
            print(json.dumps(dict(stop_ms=round(1000*(time.monotonic()-tick)), status_ms=status,
                                  export_ms=exports, states=states)),flush=True)


asyncio.run(run())
