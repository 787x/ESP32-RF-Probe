"""Real-hardware Flash reclamation and STOP_MONITOR verification on ESP32-C5."""
import asyncio
import base64
import json
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def wait_ready(port, timeout=20.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            async with Client(port) as c:
                st = await c.call("status")
                if not st["error"] and st.get("index") == 3 and st.get("verified") == 1:
                    return st
        except Exception:
            pass
        await asyncio.sleep(0.5)
    raise TimeoutError("Device did not become ready with H_INDEX_COMPLETE")


async def run(port):
    await wait_ready(port)
    need_ble_reboot = False
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        st0 = await ok("status")
        orig_cfg = (await ok("config"))["text"]
        if st0.get("bleAdv") or st0["internal"] < 45000:
            # Free NimBLE internal heap so storage.* cache reallocation during reclamation
            # and post-STOP_MONITOR config restoration stay well within internal heap budget.
            await ok("patch", rev=st0["rev"], text="transport.ble=0\n")
            await ok("reboot")
            need_ble_reboot = True
    if need_ble_reboot:
        await asyncio.sleep(6)
        await wait_ready(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        st0 = await ok("status")
        print(
            f"Initial: index={st0['index']} used={st0['used']} high={st0['high']} "
            f"erased={st0['erased']} protected={st0['protected']} "
            f"internal={st0['internal']} largest={st0['internalLargest']}"
        )
        gen = st0["generation"]
        prot_from = str(max(1, int(st0["newest"]) - 3))
        prot_to = str(st0["newest"])

        # Protect a small recent range and capture exact record payloads before reclamation.
        await ok("protect", generation=gen, **{"from": prot_from, "to": prot_to})
        st_prot = await ok("status")
        assert st_prot["protected"] > 0, st_prot
        q_before = await ok("history", generation=gen, **{"from": prot_from, "to": prot_to}, format=2, count=8)
        assert q_before["code"] == 0 and q_before.get("data"), q_before
        prot_rows_before = [
            json.loads(line)
            for line in base64.b64decode(q_before["data"]).decode().splitlines()
            if line.strip()
        ]
        assert len(prot_rows_before) >= 1 and prot_rows_before[0]["id"] == prot_from
        print(
            f"Protected {prot_from}..{prot_to} ({len(prot_rows_before)} rows), "
            f"protected_bytes={st_prot['protected']}"
        )

        # Tight quota: 4 KiB-aligned, 16 KiB BELOW current used bytes so the next write
        # immediately triggers real physical Flash sector reclamation.
        quota = max(65536, ((st_prot["used"] - 16384) // 4096) * 4096)
        patch = (
            f"storage.quota_bytes={quota}\n"
            "storage.overflow=0\n"
            "storage.cleanup=1\n"
            "storage.batch_s=2\n"
            "storage.order=5\n"
            "storage.ack_mask=1\n"
        )
        r = await ok("patch", rev=st_prot["rev"], text=patch)
        oldest_before = int(st_prot["oldest"])
        erased_before = int(st_prot["erased"])
        high_before = int(st_prot["high"])

        # Phase 1: Scan until real physical Flash reclamation (erased > erased_before) occurs.
        await ok("start", mask=7)
        reclaimed = None
        for _ in range(30):
            await asyncio.sleep(2)
            await c.call("flush")
            s = await ok("status")
            if int(s["erased"]) > erased_before:
                reclaimed = s
                break
        await ok("stop")
        await ok("flush")
        st1 = await ok("status")
        assert reclaimed is not None, ("Flash reclamation did not trigger", st1)
        assert int(st1["erased"]) > erased_before, st1
        assert int(st1["high"]) > high_before, st1
        assert st1["writeErrors"] == 0, st1
        assert st1["protected"] == st_prot["protected"], ("protected bytes changed", st1["protected"], st_prot["protected"])
        print(
            f"PASS 1: Real Flash reclamation erased={st1['erased']} B, "
            f"used {st_prot['used']} -> {st1['used']} B, high {high_before} -> {st1['high']}, "
            f"protected={st1['protected']} B intact, writeErrors=0"
        )

        # Verify protected records retain exact identity & payload after reclamation.
        q_prot = await ok("history", generation=gen, **{"from": prot_from, "to": prot_to}, format=2, count=8)
        assert q_prot["code"] == 0 and q_prot.get("data"), q_prot
        prot_rows_after = [
            json.loads(line)
            for line in base64.b64decode(q_prot["data"]).decode().splitlines()
            if line.strip()
        ]
        assert prot_rows_after == prot_rows_before, ("protected payload mismatch", prot_rows_after, prot_rows_before)
        assert prot_rows_after[0]["protected"] == 1
        # Walk from oldest_before-1 to verify H_GAP (code==1 per history_result_t) is reported.
        after = str(max(0, oldest_before - 1))
        gaps = 0
        gap_info = None
        for _ in range(120):
            q = await ok("history", generation=gen, after=after, format=2)
            if q["code"] == 1:
                gaps += 1
                gap_info = base64.b64decode(q["data"]).decode().strip() if q.get("data") else q.get("after")
                break
            if q.get("done") or q.get("after") == after:
                break
            after = q["after"]
        assert gaps > 0, f"Expected H_GAP (code=1) after Flash reclamation (walked to after={after})"
        print(
            f"PASS 2: Post-reclamation protected records ({len(prot_rows_after)} rows, id={prot_rows_after[0]['id']}) "
            f"content-identical, H_GAP detected={gaps} ({gap_info})"
        )

        # Reboot for clean internal heap before patching Phase 2 (STOP_MONITOR)
        await ok("reboot")

    await asyncio.sleep(6)
    st_mid = await wait_ready(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        # Phase 2: STOP_MONITOR (storage.overflow=2) when quota is below current live usage.
        # Use mask=1 (Wi-Fi) so internal heap stays above storage.internal_kib (32 KiB) for post-stop config restore.
        quota_stop = max(65536, ((st_mid["used"] - 4096) // 4096) * 4096)
        r = await ok("patch", rev=st_mid["rev"], text=f"storage.quota_bytes={quota_stop}\nstorage.overflow=2\n")
        await ok("start", mask=1)
        stopped_by_storage = None
        for _ in range(30):
            await asyncio.sleep(2)
            await c.call("flush")
            s = await ok("status")
            if s["phase"] == 0:
                stopped_by_storage = s
                break
        if stopped_by_storage is None:
            await ok("stop")
        assert stopped_by_storage is not None and stopped_by_storage["phase"] == 0, stopped_by_storage
        print(f"PASS 3: storage.overflow=2 (STOP_MONITOR) halted monitor cleanly (phase=0, stopState={stopped_by_storage['stopState']})")

        # Restore original config before reboot so history_flush() succeeds cleanly
        await ok("import", rev=stopped_by_storage["rev"], text=orig_cfg, keepSecrets=True)
        await ok("reboot")

    await asyncio.sleep(6)
    st_after = await wait_ready(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        assert st_after["index"] == 3 and st_after["generation"] == gen
        assert st_after["protected"] == st_prot["protected"]
        q_prot2 = await ok("history", generation=gen, **{"from": prot_from, "to": prot_to}, format=2, count=8)
        assert q_prot2["code"] == 0 and q_prot2.get("data"), q_prot2
        prot_rows_reboot = [
            json.loads(line)
            for line in base64.b64decode(q_prot2["data"]).decode().splitlines()
            if line.strip()
        ]
        assert prot_rows_reboot == prot_rows_before, ("post-reboot protected mismatch", prot_rows_reboot, prot_rows_before)
        print(
            f"PASS 4: Post-reboot index=3 consistent, oldest={st_after['oldest']}, high={st_after['high']}, "
            f"protected ({len(prot_rows_reboot)} rows) content-identical"
        )

        # Cleanup: unprotect test range and verify protected bytes return to initial value
        await ok("unprotect", generation=gen, **{"from": prot_from, "to": prot_to})
        st_clean = await ok("status")
        assert st_clean["protected"] == st0["protected"], (st_clean["protected"], st0["protected"])
        print(f"PASS 5: Config restored & cleanup succeeded, protected={st_clean['protected']} B, writeErrors={st_clean['writeErrors']}")

    print("ALL REAL FLASH RECLAMATION & STOP_MONITOR CHECKS PASSED")


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1]))
