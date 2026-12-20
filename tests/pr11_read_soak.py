"""Read-only RP1 test. Run against COM6, ble:ADDRESS or an authenticated web URL."""
import argparse
import asyncio
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def run(address, seconds):
    async with Client(address) as client:
        async def call(cmd, **params):
            reply = await client.call(cmd, **params)
            if reply.get("error"):
                raise RuntimeError(cmd, reply["error"])
            return reply

        async def status():
            st = await call("status")
            assert not st["historyError"] and st["index"] == 3
            return {k: st[k] for k in ("mask", "high", "written", "erased", "pending",
                                        "writeErrors", "eraseErrors", "recoveryErrors", "usbTxErrors", "usbRxErrors")}

        before = await status()
        print(json.dumps(before), flush=True)
        start = time.monotonic()
        turn = 0
        while time.monotonic() - start < seconds:
            full = turn % 3 == 0
            params = dict(group="type") if full else dict(group="channel", types=256)
            r = await call("history.summary", **params)
            seen = records = 0
            latencies = []
            while True:
                if r["state"] == "stale":
                    break
                if r["state"] == "ready":
                    for row in r["rows"]:
                        if row.get("windows"):
                            assert row["valid"] + row["unknownWindows"] <= row["windows"]
                            assert 0 <= row["scopes"] <= 255
                    records += sum(row["records"] for row in r["rows"])
                    seen += len(r["rows"])
                    assert seen == r["next"] <= r["total"]
                    if seen == r["total"]:
                        if full:
                            assert not r["overflow"] and not r["skipped"]
                            assert records + int(r["gaps"]) == int(r["high"])
                        break
                else:
                    assert r["state"] == "running"
                tick = time.monotonic()
                await status()
                mid = time.monotonic()
                await call("history", reverse=True, format=0)
                latencies.append([round((mid-tick)*1000), round((time.monotonic()-mid)*1000)])
                await asyncio.sleep(.25)
                r = await call("history.summary", job=r["job"], offset=seen)
            print(json.dumps(dict(group=params["group"], state=r["state"], high=r["high"],
                                  ms=r["ms"], rows=seen, records=records, gaps=r.get("gaps"),
                                  copies=r.get("copiedPages"), usb_recoveries=client.usb_recoveries,
                                  status_export_ms=latencies,
                                  status=await status())), flush=True)
            turn += 1
            await asyncio.sleep(.5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--seconds", type=int, default=180)
    args = parser.parse_args()
    asyncio.run(run(args.address, args.seconds))
