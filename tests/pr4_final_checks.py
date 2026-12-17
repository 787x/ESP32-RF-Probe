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
        r = await ok("jobs.set", rev=r["rev"], id=4, name="queued-b", enabled=False,
                     trigger=1, periodS=2, mask=1, durationS=6, conflict=2, priority=2)
        r = await ok("patch", rev=r["rev"],
                     text="system.mode=3\nsystem.timezone=UTC0\njob.trigger=0\nwifi_monitor.scan_s=1\nwifi_monitor.dwell24_ms=700\nnet.policy=0\ntransport.ble=0\nble_monitor.enabled=0\nieee802154.enabled=0\n")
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
        async def job(i):
            return next(j for j in (await ok("jobs.list"))["jobs"] if j["id"] == i)

        async def wait_queue(i):
            for _ in range(20):
                state = await ok("status")
                if state["queuedJob"] == i:
                    assert state["queuedInstance"]
                    return state
                await asyncio.sleep(.05)
            raise AssertionError(("not queued", i))

        # Adopt a periodic plan while a separate scan owns the radio.
        primary = await job(0)
        r = await ok("jobs.set", id=0, rev=st["rev"], conflict=2)
        await ok("start", mask=1, duration=30)
        r = await ok("patch", rev=r["rev"], text="job.trigger=1\njob.period_s=2\njob.mask=1")
        old = await wait_queue(0)
        r = await ok("patch", rev=r["rev"], text="job.trigger=0\njob.duration_s=11")
        new = await ok("status")
        assert new["queuedJob"] == -1 and new["activeRun"] == old["activeRun"]
        assert (await job(0))["planGen"] != old["queuedGen"]
        print("PASS primary adoption invalidated queued instance", old["queuedInstance"])

        # Set the isolated clock to noon to avoid calendar-day boundary races.
        await ok("time", utc=str(int(time.time()) // 86400 * 86400 + 43200))
        r = await ok("jobs.set", rev=r["rev"], id=4, enabled=True, trigger=2,
                     minute=720, days=127, missPolicy=1, graceMin=15, retryS=5, maxRetries=2)
        q = await wait_queue(4)
        identity = q["queuedGen"], q["queuedInstance"]
        before = await job(4)
        assert before["planGen"] == identity[0] and before["runs"] == 0
        for _ in range(5):
            await asyncio.sleep(.08)
            s = await ok("status")
            assert (s["queuedGen"], s["queuedInstance"]) == identity and s["activeRun"] == old["activeRun"]
            j = await job(4)
            assert j["failures"] == j["retryCount"] == j["runs"] == 0 and j["nextAt"] == "0"
        await ok("jobs.cancel", id=4)
        assert (await job(4))["queueState"] == 5
        print("PASS calendar wait, no retries or failures, cancelled instance", identity)
        await ok("stop")
        r = await ok("jobs.set", id=0, rev=r["rev"], conflict=primary["conflict"])
        r = await ok("jobs.set", id=4, rev=r["rev"], minute=730)
        before = await job(4)
        assert before["runs"] == 0
        await ok("jobs.run", id=3)
        a = await ok("status")
        assert a["phase"] == 3 and a["grant"] == 2 and a["activeJob"] == 3
        start = int(a["stopAt"]) - 4000  # firmware START completion, milliseconds
        assert 0 < start <= int(a["uptime"]) // 1000
        await ok("time", utc=str(int(time.time()) // 86400 * 86400 + 43800))
        q = await wait_queue(4)
        identity = q["queuedGen"], q["queuedInstance"]
        assert before["planGen"] == identity[0] and q["activeRun"] == a["activeRun"]
        print("A start, B queued ms", start, int(q["uptime"]) // 1000, identity, flush=True)
        raw = await c.exchange("slowrep4", '{"cmd":"report","target":1}')
        assert raw.get("state") in ("accepted", "running"), raw
        busy = release = stop = None
        deadline = time.monotonic() + 21
        while time.monotonic() < deadline:
            s = await ok("status")
            now = int(s["uptime"]) // 1000
            if s["ioBusy"]:
                assert release is None and s["queuedJob"] == 4
                assert (s["queuedGen"], s["queuedInstance"]) == identity
                if busy is None:
                    assert s["activeRun"] == a["activeRun"] and s["activeJob"] == 3
                    assert s["session"] == a["session"] and s["phase"] in (1, 2, 3, 4), (now,s["phase"])
                    busy = now
                    print("A running under lease", start, busy, s["phase"], identity, flush=True)
                if s["phase"] == 0 and not s["activeRun"]:
                    assert s["activeJob"] == -1
                    stop = int(s["lastStoppedAt"])
                    assert start <= busy < stop <= now and 4000 <= stop - start <= 4500, (start,busy,stop,now)
            elif busy is not None:
                assert stop is not None
                release = release or now
                if s["phase"] == 3:
                    assert s["activeJob"] == 4 and s["activeFromQueue"] == identity[1]
                    assert s["queuedJob"] == -1 and not s["queuedInstance"]
                    assert s["activeRun"] and s["activeRun"] != a["activeRun"] and s["session"] != a["session"]
                    b_start = int(s["stopAt"]) - 6000
                    assert stop < b_start <= now
                    break
            await asyncio.sleep(.1)
        else:
            raise AssertionError("no matching queued launch after lease release")
        for _ in range(4):
            j = await job(4)
            assert j["planGen"] == identity[0] and j["runs"] == 1 and not j["failures"]
            check = await ok("status")
            assert check["activeRun"] == s["activeRun"] and check["queuedJob"] == -1
            await asyncio.sleep(.15)
        print(f"PASS device ms A={start} busyObserved={busy} stop={stop} duration={stop-start} "
              f"freeObserved={release} B={b_start} queuedGen/instance={identity} "
              f"runs={a['activeRun']}->{s['activeRun']} sessions={a['session']}->{s['session']}")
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
