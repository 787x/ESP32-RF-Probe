"""COM6 isolated PR4 test configuration with hybrid history and all radios enabled."""
import asyncio
import json
import sys
import time

from pr4_final_checks import Client, wait_ap


async def run(port):
    await wait_ap(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r["message"])
            return r

        await ok("test.inject", delay=0)  # require isolated firmware
        cfg = await ok("config")
        assert "job.trigger=0\n" in cfg["text"] and "storage.enabled=1\n" in cfg["text"]
        await ok("patch", rev=cfg["rev"], text="system.mode=3\nnet.policy=2\nnet.offline_s=30\nnet.window_s=10")
        await ok("reboot")
    await asyncio.sleep(5)
    await wait_ap(port)
    async with Client(port) as c:
        s = await ok("status")
        assert s["bootMode"] == 3 and not s["phase"]
        high = int(s["high"])
        await ok("patch", rev=s["rev"], text="job.period_s=300\njob.mask=7\njob.duration_s=105\njob.trigger=1")
        end = time.monotonic() + 125
        identity = None
        windows = resumes = 0
        paused = False
        keys = ("uptime phase session activeRun activeJob stopAt lastStoppedAt managementWindow "
                "apReady pauseReason high minInternal internalLargest minPsram rpcStack radioStack "
                "parserStack writeErrors radio").split()
        while time.monotonic() < end:
            s = await ok("status")
            print(json.dumps({k: s[k] for k in keys}), flush=True)
            assert not s["writeErrors"]
            if not s["activeRun"]:
                if identity:
                    break
            else:
                current = s["activeRun"], s["session"], int(s["stopAt"])
                identity = identity or current
                assert current == identity and s["activeJob"] == 0
                if s["managementWindow"] and not paused:
                    windows += 1
                    paused = True
                    if windows == 1:
                        await ok("patch", rev=s["rev"], text="job.trigger=0\njob.duration_s=12")
                elif paused and not s["managementWindow"] and s["phase"] in (1, 2, 3):
                    resumes += 1
                    paused = False
            await asyncio.sleep(2)
        else:
            raise TimeoutError("no timed stop")
        await ok("flush")
        s = await ok("status")
        elapsed = int(s["lastStoppedAt"]) - identity[2] + 105000
        growth = int(s["high"]) - high
        assert windows >= 2 and resumes >= 2 and 105000 <= elapsed <= 106000
        assert growth > 0 and not s["writeErrors"] and s["phase"] == 0
        assert all(int(r["listen"]) > 0 for r in s["radio"])
        await ok("import", rev=s["rev"], text=cfg["text"], keepSecrets=True)
        await ok("reboot")
        print("PASS duration_ms", elapsed, "windows", windows, "resumes", resumes, "high_delta", growth)


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1]))
