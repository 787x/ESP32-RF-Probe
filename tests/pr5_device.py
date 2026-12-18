"""Isolated PR5 management build only. No RF tests. Restores the original profile list."""
import asyncio
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def verify(port):
    async with Client(port) as c:
        async def ok(cmd, **kw):
            r = await c.call(cmd, **kw)
            assert not r["error"], (cmd, r["message"])
            return r

        if not __debug__:
            raise RuntimeError("assertions required")
        await ok("test.inject",plan=0)
        before = await ok("beacon.status")
        assert not before["enabled"] and before["reason"] == "idle"
        saved = await ok("beacon.list")
        profiles = [dict(id=i, name=str(i).zfill(16), ssid="x"*32, note="n"*32,
                         country=["CN ", "DEI", "USO"][i%3], hidden=bool(i%2),
                         rsn=bool(i%3), channel=i%11+1, seconds=120, enabled=False)
                    for i in range(32)]
        old = saved["rev"]
        rev = (await ok("beacon.replace", rev=old, profiles=profiles))["rev"]
        try:
            assert (await ok("beacon.list"))["profiles"] == profiles
            print("32 full profiles read back")
            assert (await c.call("beacon.replace", rev=old, profiles=[]))["error"] == 266
            for bad in [profiles+[profiles[0]], profiles[:1]*2]:
                assert (await c.call("beacon.replace", rev=rev, profiles=bad))["error"]
            for key, value in dict(country="ZZI", seconds=121, channel=52, ssid="x"*33,
                                   name="", hidden=1, password="invalid").items():
                bad = profiles[0] | {key:value}
                assert (await c.call("beacon.preview", profile=bad))["error"]
                assert (await c.call("beacon.replace", rev=rev, profiles=[bad]))["error"]
            for fault in (1, 2):
                await ok("test.inject", plan=fault)
                assert (await c.call("beacon.replace", rev=rev, profiles=[]))["error"]
                check = await ok("beacon.list")
                assert check["profiles"] == profiles and check["rev"] == rev
            print("conflict, overflow, duplicate, malformed fields and plan failure retained bank")
            for q in profiles[:6]:
                r = await ok("beacon.preview", profile=q)
                print(q["id"], r["frame"])
            assert (await c.call("beacon.start", rev=rev, index=0))["error"]
            await ok("beacon.stop")
            await ok("beacon.stop")
            after = await ok("beacon.status")
            assert not after["accepted"] and after["required"] == before["required"]
            print("disabled start rejected, repeated stop, gate unchanged")
        finally:
            await ok("beacon.replace", rev=rev, profiles=saved["profiles"])


if __name__ == "__main__":
    asyncio.run(verify(sys.argv[1]))
