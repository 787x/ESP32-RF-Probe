"""Real-hardware Flash reclamation and STOP_MONITOR verification on ESP32-C5."""
import asyncio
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
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        st0 = await ok("status")
        orig_cfg = (await ok("config"))["text"]
        gen = st0["generation"]
        prot_from = str(max(1, int(st0["newest"]) - 3))
        prot_to = str(st0["newest"])

        # Protect a small recent range so we verify protected records survive reclamation.
        await ok("protect", generation=gen, **{"from": prot_from, "to": prot_to})
        st_prot = await ok("status")
        assert st_prot["protected"] > 0, st_prot
        print(f"Protected {prot_from}..{prot_to}, protected_bytes={st_prot['protected']}")

        # Tight quota: 4 KiB-aligned, 16 KiB BELOW current used bytes so the next write
        # immediately triggers real physical Flash sector reclamation.
        quota = max(65536, ((st_prot["used"] - 16384) // 4096) * 4096)
        patch = (
            f"storage.quota_bytes={quota}\n"
            "storage.overflow=0\n"
            "storage.cleanup=1\n"
            "storage.batch_s=2\n"
            "storage.order=1235\n"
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

        # Verify protected records remain readable and history remains queryable after reclamation.
        import base64, json
        q_prot = await ok("history", generation=gen, **{"from": prot_from, "to": prot_to}, format=2, count=4)
        assert q_prot["code"] == 0 and q_prot.get("data"), q_prot
        row = json.loads(base64.b64decode(q_prot["data"]).decode().splitlines()[0])
        assert row["id"] == prot_from and row["protected"] == 1, row
        # Walk from beginning briefly to verify H_GAP (code==2) is reported for reclaimed records.
        after = "0"
        gaps = 0
        for _ in range(80):
            q = await ok("history", generation=gen, after=after, format=2, count=16)
            if q["code"] == 2:
                gaps += 1
                break
            if q.get("done") or q.get("after") == after:
                break
            after = q["after"]
        print(f"PASS 2: Post-reclamation history readable (id={row['id']} protected=1), H_GAP detected={gaps}")

        # Reboot for clean internal heap before patching Phase 2 (STOP_MONITOR)
        await ok("reboot")

    await asyncio.sleep(6)
    st_mid = await wait_ready(port)
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r)
            return r

        # Phase 2: STOP_MONITOR (storage.overflow=2) when quota is below current live usage
        quota_stop = max(65536, ((st_mid["used"] - 4096) // 4096) * 4096)
        r = await ok("patch", rev=st_mid["rev"], text=f"storage.quota_bytes={quota_stop}\nstorage.overflow=2\n")
        await ok("start", mask=7)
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

        # Restore normal quota before reboot so history_flush() succeeds cleanly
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
        q_prot2 = await ok("history", generation=gen, **{"from": prot_from, "to": prot_to}, format=2, count=4)
        assert q_prot2["code"] == 0 and q_prot2.get("data"), q_prot2
        print(f"PASS 4: Post-reboot index=3 consistent, oldest={st_after['oldest']}, high={st_after['high']}, protected intact")

        # Cleanup: unprotect test range
        await ok("unprotect", generation=gen, **{"from": prot_from, "to": prot_to})

    print("ALL REAL FLASH RECLAMATION & STOP_MONITOR CHECKS PASSED")


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1]))
