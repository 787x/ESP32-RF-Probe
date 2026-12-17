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

        # 2. Primary target reliable MQTTS early rejection + slot 0 ownership & redaction
        bad = await c.call(
            "patch",
            rev=st["rev"],
            text="reporting.push=1\nreporting.history=1\nreporting.ack_mode=1\n"
                 "target.url=mqtts://192.168.4.99:8883\n",
        )
        assert bad["error"] == 262, ("expected ESP_ERR_NOT_SUPPORTED", bad)
        # Slot 0 MUST reject writes to global-owned fields (e.g. url, periodS, ackMode).
        bad_own = await c.call("targets.set", rev=st["rev"], id=0, url="https://overwrite.test/")
        assert bad_own["error"] == 262, ("expected ESP_ERR_NOT_SUPPORTED for slot 0 url", bad_own)
        r = await ok(
            "targets.set", rev=st["rev"], id=0, name="pri-ext", ackTopic="probe/ack",
            token="secret-slot0-tok", types=0, protocol=0, band=0, channel=0,
        )
        t0 = [t for t in (await ok("targets.list"))["targets"] if t["id"] == 0][0]
        assert t0["name"] == "pri-ext" and t0["ackTopic"] == "probe/ack" and t0["hasToken"] == 1
        assert t0["primaryManaged"] == 1
        assert "secret-slot0-tok" not in (await ok("config"))["text"]
        r = await ok(
            "patch",
            rev=r["rev"],
            text="reporting.push=1\nreporting.history=1\nreporting.ack_mode=1\n"
                 "target.url=mqtts://192.168.4.99:8883\n",
        )
        assert r["error"] == 0
        print("PASS 2: Primary MQTTS rejected without ackTopic, slot 0 ownership enforced, extended fields saved and redacted")
        # Wait for any immediate auto-report attempt triggered by push=1 to finish
        for _ in range(30):
            s = await ok("status")
            if not s["ioBusy"]:
                break
            await asyncio.sleep(0.5)
        r = await ok("patch", rev=s["rev"], text="reporting.push=0\nreporting.history=0\ntarget.url=\n")
        r = await ok("targets.set", rev=r["rev"], id=0, name="primary", ackTopic="", token="")

        # 3. Job scheduling extensions, slot 0 retry config, maxRetries=0, runtime jobs.cancel
        bad_j0 = await c.call("jobs.set", rev=r["rev"], id=0, enabled=True)
        assert bad_j0["error"] == 262, ("expected ESP_ERR_NOT_SUPPORTED for slot 0 enabled", bad_j0)
        r = await ok("jobs.set", rev=r["rev"], id=0, maxRetries=0, retryS=10)
        j0 = [j for j in (await ok("jobs.list"))["jobs"] if j["id"] == 0][0]
        assert j0["maxRetries"] == 0 and j0["retryS"] == 10 and j0["primaryManaged"] == 1
        r = await ok("jobs.set", rev=r["rev"], id=0, maxRetries=3, retryS=15)
        r = await ok(
            "jobs.set", rev=r["rev"], id=2, name="cal-retry", enabled=True,
            trigger=2, days=127, minute=60, missPolicy=1, graceMin=20,
            maxRetries=0, retryS=15, priority=3, conflict=2,
        )
        j2 = [j for j in (await ok("jobs.list"))["jobs"] if j["id"] == 2][0]
        assert (j2["missPolicy"], j2["graceMin"], j2["maxRetries"], j2["retryS"],
                j2["priority"], j2["conflict"]) == (1, 20, 0, 15, 3, 2)
        cr = await ok("jobs.cancel", id=2)
        assert cr["cancelled"] == 1 and cr["persistent"] == 0
        j2 = [j for j in (await ok("jobs.list"))["jobs"] if j["id"] == 2][0]
        assert j2["cancelled"] == 1
        r = await ok("jobs.delete", rev=r["rev"], id=2)
        print("PASS 3: Slot 0 retry config, maxRetries=0 preserved, runtime-only jobs.cancel verified")

        # 4. Timed RF_HOME scan stops on deadline DURING slow 12s HTTP I/O lease, AND queued job B waits for lease release!
        r = await ok("targets.set", rev=r["rev"], id=1, name="slow-io", enabled=False,
                     url="http://192.168.4.99:9010/", source=0, timeoutMs=12000)
        r = await ok("jobs.set", rev=r["rev"], id=3, name="timed-a", enabled=False,
                     trigger=0, mask=1, durationS=4, conflict=0, priority=1)
        r = await ok("jobs.set", rev=r["rev"], id=4, name="queued-b", enabled=True,
                     trigger=1, periodS=2, mask=1, durationS=6, conflict=2, priority=2)
        r = await ok("patch", rev=r["rev"],
                     text="system.mode=3\nnet.policy=0\ntransport.ble=0\nble_monitor.enabled=0\nieee802154.enabled=0\n")
        await ok("reboot")

    # Wait for reboot into SCHEDULED + NETWORK_FIRST (policy=0) with AP ready
    await asyncio.sleep(5)
    await wait_ap(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        # Ensure clean idle before starting timed Job A
        st = await ok("status")
        if st["phase"] != 0:
            await ok("stop")
            st = await ok("status")
        assert st["policy"] == 0 and st["apReady"] == 1
        # Run 4-second timed Job A in RF_HOME; Job B (periodic 2s, conflict=2) will queue behind it!
        await ok("jobs.run", id=3)
        st_scan = await ok("status")
        assert st_scan["phase"] in (2, 3) and st_scan["grant"] == 2 and st_scan["activeJob"] == 3, st_scan
        # Wait briefly for Job B to enqueue while Job A is active
        for _ in range(12):
            s = await ok("status")
            if s.get("queuedJob") == 4:
                break
            await asyncio.sleep(0.25)
        assert s.get("queuedJob") == 4, ("expected job 4 queued behind job 3", s)
        # Fire slow 12s HTTP report to hold the I/O lease across Job A's 4s deadline
        t_fire = time.monotonic()
        raw = await c.exchange("slowrep4", '{"cmd":"report","target":1}')
        assert raw.get("state") in ("accepted", "running"), raw
        await asyncio.sleep(0.4)
        st_during = await ok("status")
        assert st_during["ioBusy"] == 1, st_during
        # Poll until Job A stops; MUST stop while ioBusy==1 AND Job B MUST wait for lease release!
        stopped_while_busy = False
        b_waited_during_lease = False
        dt_stop = None
        for _ in range(28):
            s = await ok("status")
            if s["phase"] == 0:
                dt_stop = time.monotonic() - t_fire
                stopped_while_busy = bool(s["ioBusy"])
                b_waited_during_lease = (s.get("queuedJob") == 4 and s.get("activeJob") == -1)
                break
            await asyncio.sleep(0.35)
        assert dt_stop is not None and dt_stop < 8.0 and stopped_while_busy, (dt_stop, stopped_while_busy)
        assert b_waited_during_lease, ("queued job B bypassed active I/O lease!", s)
        print(
            f"PASS 4a: 4s timed Job A stopped in {dt_stop:.2f}s while slow HTTP I/O lease active "
            f"(ioBusy=1), queued Job B waited (queuedJob=4, phase=0)"
        )
        # Wait for slow I/O lease to finish, then confirm Job B launches!
        b_started = False
        for _ in range(40):
            s = await ok("status")
            if not s["ioBusy"] and (s.get("activeJob") == 4 or s["phase"] in (2, 3)):
                b_started = True
                break
            await asyncio.sleep(0.4)
        assert b_started, ("queued job B did not launch after I/O lease release", s)
        print("PASS 4b: Queued Job B launched cleanly after I/O lease released")
        await ok("stop")
        s = await ok("status")
        r = await ok("jobs.delete", rev=s["rev"], id=3)
        r = await ok("jobs.delete", rev=r["rev"], id=4)
        r = await ok("targets.delete", rev=r["rev"], id=1)
        r = await ok("import", rev=r["rev"], text=orig_cfg, keepSecrets=True)
        await ok("reboot")

    await asyncio.sleep(5)
    await wait_ap(port)
    print("ALL TARGETED PR4 FINAL CHECKS PASSED")


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1]))
