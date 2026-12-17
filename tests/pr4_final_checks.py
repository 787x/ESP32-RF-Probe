"""Real-hardware targeted regression tests for PR4 final fixes:
1. Live deployment region change while Wi-Fi AP is online (driverCountry sync).
2. Primary target reliable MQTTS early rejection + slot 0 targets.set parity + redaction.
3. Job scheduling missPolicy/graceMin/maxRetries/retryS/priority/conflict=2 + jobs.cancel.
4. Timed RF_HOME scan stops on deadline while a slow 12s HTTP I/O lease is active.
"""
import asyncio
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def wait_ap(port, timeout=20.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            async with Client(port) as c:
                st = await c.call("status")
                if not st["error"] and st.get("apReady"):
                    return st
        except Exception:
            pass
        await asyncio.sleep(0.5)
    raise TimeoutError("AP did not become ready")


async def run(port):
    await wait_ap(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        st = await ok("status")
        orig_cfg = (await ok("config"))["text"]

        # 1. Live region change while AP is online
        assert st["effectiveCountry"] == "00" and st["driverCountry"] == "01"
        assert st["regionPending"] == 0
        r = await ok("patch", rev=st["rev"], text="region.country=US\n")
        for _ in range(16):
            st = await ok("status")
            if st.get("driverCountry") == "US" and st.get("regionPending") == 0 and st.get("apReady"):
                break
            await asyncio.sleep(0.5)
        assert st.get("effectiveCountry") == "US" and st.get("driverCountry") == "US"
        assert st.get("regionPending") == 0
        print("PASS 1: Live region change while AP online updated driverCountry 01 -> US")
        r = await ok("patch", rev=st["rev"], text="region.country=00\n")
        for _ in range(16):
            st = await ok("status")
            if st.get("driverCountry") == "01" and st.get("regionPending") == 0 and st.get("apReady"):
                break
            await asyncio.sleep(0.5)
        assert st.get("driverCountry") == "01" and st.get("regionPending") == 0

        # 2. Primary target reliable MQTTS early rejection + slot 0 parity
        bad = await c.call(
            "patch",
            rev=st["rev"],
            text="reporting.push=1\nreporting.history=1\nreporting.ack_mode=1\n"
                 "target.url=mqtts://192.168.4.99:8883\n",
        )
        assert bad["error"] == 262, ("expected ESP_ERR_NOT_SUPPORTED", bad)
        r = await ok("targets.set", rev=st["rev"], id=0, ackTopic="probe/ack", token="secret-slot0-tok")
        t0 = [t for t in (await ok("targets.list"))["targets"] if t["id"] == 0][0]
        assert t0["ackTopic"] == "probe/ack" and t0["hasToken"] == 1
        assert "secret-slot0-tok" not in (await ok("config"))["text"]
        r = await ok(
            "patch",
            rev=r["rev"],
            text="reporting.push=1\nreporting.history=1\nreporting.ack_mode=1\n"
                 "target.url=mqtts://192.168.4.99:8883\n",
        )
        assert r["error"] == 0
        print("PASS 2: Primary MQTTS rejected without ackTopic, accepted after slot 0 targets.set, redacted")
        # Wait for any immediate auto-report attempt triggered by push=1 to finish
        for _ in range(30):
            s = await ok("status")
            if not s["ioBusy"]:
                break
            await asyncio.sleep(0.5)
        r = await ok("patch", rev=s["rev"], text="reporting.push=0\nreporting.history=0\ntarget.url=\n")
        r = await ok("targets.set", rev=r["rev"], id=0, ackTopic="", token="")

        # 3. Job scheduling extensions + jobs.cancel
        r = await ok(
            "jobs.set", rev=r["rev"], id=2, name="cal-retry", enabled=True,
            trigger=2, days=127, minute=60, missPolicy=1, graceMin=20,
            maxRetries=4, retryS=15, priority=3, conflict=2,
        )
        j2 = [j for j in (await ok("jobs.list"))["jobs"] if j["id"] == 2][0]
        assert (j2["missPolicy"], j2["graceMin"], j2["maxRetries"], j2["retryS"],
                j2["priority"], j2["conflict"]) == (1, 20, 4, 15, 3, 2)
        await ok("jobs.cancel", id=2)
        j2 = [j for j in (await ok("jobs.list"))["jobs"] if j["id"] == 2][0]
        assert j2["cancelled"] == 1
        r = await ok("jobs.delete", rev=r["rev"], id=2)
        print("PASS 3: Job retry/missPolicy/priority/queue fields and jobs.cancel persisted")

        # 4. Timed RF_HOME scan stops on deadline DURING a slow 12s HTTP I/O lease
        r = await ok("targets.set", rev=r["rev"], id=1, name="slow-io", enabled=False,
                     url="http://192.168.4.99:9010/", source=0, timeoutMs=12000)
        r = await ok("patch", rev=r["rev"],
                     text="net.policy=0\ntransport.ble=0\nble_monitor.enabled=0\nieee802154.enabled=0\n")
        await ok("reboot")

    # Wait for reboot into NETWORK_FIRST (policy=0) with AP ready
    await asyncio.sleep(5)
    await wait_ap(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        st = await ok("status")
        assert st["policy"] == 0 and st["apReady"] == 1
        # Start a 4-second timed Wi-Fi scan in RF_HOME
        await ok("start", mask=1, duration=4)
        st_scan = await ok("status")
        assert st_scan["phase"] in (2, 3) and st_scan["grant"] == 2, st_scan
        # Immediately fire slow 12s HTTP report to hold the I/O lease across the 4s deadline
        t_fire = time.monotonic()
        raw = await c.exchange("slowrep4", '{"cmd":"report","target":1}')
        assert raw.get("state") in ("accepted", "running"), raw
        await asyncio.sleep(0.5)
        st_during = await ok("status")
        assert st_during["ioBusy"] == 1, st_during
        # Poll until monitor stops; MUST stop well before the 12s HTTP timeout!
        stopped_while_busy = False
        dt_stop = None
        for _ in range(24):
            s = await ok("status")
            if s["phase"] == 0:
                dt_stop = time.monotonic() - t_fire
                stopped_while_busy = bool(s["ioBusy"])
                break
            await asyncio.sleep(0.4)
        assert dt_stop is not None and dt_stop < 8.0, (dt_stop, stopped_while_busy)
        print(f"PASS 4: 4s timed RF_HOME scan stopped in {dt_stop:.2f}s while slow 12s HTTP I/O lease was active (ioBusy={int(stopped_while_busy)})")
        # Wait for slow I/O lease to finish, then restore original config and clean up target 1
        for _ in range(35):
            s = await ok("status")
            if not s["ioBusy"]:
                break
            await asyncio.sleep(0.5)
        assert not s["ioBusy"]
        r = await ok("targets.delete", rev=s["rev"], id=1)
        r = await ok("import", rev=r["rev"], text=orig_cfg, keepSecrets=True)
        await ok("reboot")

    await asyncio.sleep(5)
    await wait_ap(port)
    print("ALL TARGETED PR4 FINAL CHECKS PASSED")


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1]))
