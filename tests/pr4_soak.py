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
    start_high = int(st.get("high", 0))
    start_listen = sum(int(r.get("listen", 0)) for r in st.get("radio", []))
    min_internal = int(st.get("internal", 0))
    min_largest = int(st.get("internalLargest", 999999))
    min_rpc_stack = int(st.get("rpcStack", 999999))
    try:
        while time.monotonic() < end:
            await asyncio.sleep(5)
            async with Client(args.port) as c:
                info = await c.call("status")
                if int(info["uptime"]) < int(st["uptime"]) or info["phase"] == 0:
                    print(json.dumps(info), flush=True)
                    raise RuntimeError("unexpected restart or stop")
                if int(info.get("writeErrors", 0)) > 0:
                    raise RuntimeError(f"flash writeErrors={info['writeErrors']}")
                min_internal = min(min_internal, int(info.get("internal", 0)))
                if "internalLargest" in info:
                    min_largest = min(min_largest, int(info["internalLargest"]))
                if "rpcStack" in info:
                    min_rpc_stack = min(min_rpc_stack, int(info["rpcStack"]))
                st = info
                live = await c.call("live", types=480, **({"after": after, "streamGen": live["streamGen"]} if after else {}))
                if live.get("error"):
                    raise RuntimeError(("live error", live))
                after = live.get("after")
                info["channels"] = sorted({v["ch"] for v in live.get("events", []) if v.get("ch")})
                info["live"] = [live.get(k) for k in ("error", "missing", "drops", "after")]
                record = await c.call("history", format=0, **cursor)
                if record.get("error"):
                    raise RuntimeError(("history error", record))
                code = record.get("code")
                info["read"] = [code, record.get("after"), len(base64.b64decode(record.get("data", "")))]
                if code in (0, 1, 5):
                    cursor = {k: record[k] for k in ("generation", "limit", "epoch", "hash", "after")}
                elif code == 2:
                    cursor = {k: record[k] for k in ("generation", "after")}
                if seq % 40 == 15:
                    result = await c.call("patch", rev=info["rev"], text=f"reporting.period_s={61 + seq // 40 % 2}")
                    if result.get("error"):
                        raise RuntimeError(("patch error", result))
                    info["patch"] = result
                print(json.dumps(info), flush=True)
                seq += 1
    except BaseException:
        try:
            async with Client(args.port) as c:
                await c.call("stop")
                await c.call("flush")
        except Exception:
            pass
        raise
    async with Client(args.port) as c:
        for cmd in ("stop", "flush", "status"):
            res = await c.call(cmd)
            print(json.dumps(res), flush=True)
            if res.get("error"):
                raise RuntimeError((cmd, res))
        final = res
        end_listen = sum(int(r.get("listen", 0)) for r in final.get("radio", []))
        if end_listen <= start_listen:
            raise RuntimeError("no effective radio listen time accumulated during soak")
        if final.get("phase") != 0:
            raise RuntimeError(f"final phase not idle: {final.get('phase')}")
        summary = dict(
            soak_pass=True,
            samples=seq,
            listen_delta_us=end_listen - start_listen,
            high_delta=int(final.get("high", 0)) - start_high,
            min_internal=min_internal,
            min_largest=min_largest,
            min_rpc_stack=min_rpc_stack,
            write_errors=final.get("writeErrors", 0),
        )
        print(json.dumps(summary), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("port")
    parser.add_argument("--seconds", type=int, default=1810)
    asyncio.run(run(parser.parse_args()))
