"""Run on an isolated, preconfigured test board. Writes raw status JSONL."""
import asyncio
import json
import sys
import time
import argparse
import base64
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def run(args):
    end = time.monotonic() + args.seconds
    cursor = {}
    seq = 0
    after = None
    async with Client(args.port) as c:
        st = await c.call("status")
        print(json.dumps(st), flush=True)
        if st["phase"] == 0:
            result = await c.call("start", mask=7, duration=0)
            print(json.dumps(result), flush=True)
            if result["error"]:
                raise RuntimeError(result)
    while time.monotonic() < end:
        await asyncio.sleep(5)
        async with Client(args.port) as c:
            info = await c.call("status")
            if int(info["uptime"]) < int(st["uptime"]) or info["phase"] == 0:
                print(json.dumps(info), flush=True)
                raise RuntimeError("unexpected restart or stop")
            st = info
            live = await c.call("live", types=480, **({"after": after} if after else {}))
            after = live.get("after")
            info["live"] = [live.get(k) for k in ("error", "missing", "drops", "after")]
            record = await c.call("history", format=0, **cursor)
            code = record.get("code")
            info["read"] = [code, record.get("after"), len(base64.b64decode(record.get("data", "")))]
            if code in (0, 1, 5):
                cursor = {k: record[k] for k in ("generation", "limit", "epoch", "hash", "after")}
            elif code == 2:
                cursor = {k: record[k] for k in ("generation", "after")}
            if seq % 40 == 15:
                result = await c.call("patch", rev=info["rev"], text=f"reporting.period_s={61 + seq // 40 % 2}")
                info["patch"] = result
            print(json.dumps(info), flush=True)
            seq += 1
    async with Client(args.port) as c:
        for cmd in ("stop", "flush", "status"):
            print(json.dumps(await c.call(cmd)), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("port")
    parser.add_argument("--seconds", type=int, default=1810)
    asyncio.run(run(parser.parse_args()))
