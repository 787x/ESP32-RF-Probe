"""Isolated management firmware only. Exercises NVS and restores the saved settings.
Keep the backup in a private directory. No OTA slot writes or radio tests.
"""
import asyncio
import json
from pathlib import Path
import sys
import secrets
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client
from probe_settings import backup, checked, restore, snapshot


async def reconnect(port):
    deadline = time.monotonic()+35
    while time.monotonic() < deadline:
        await asyncio.sleep(1)
        try:
            async with Client(port) as c:
                status = await checked(c, "status")
                if status["phase"] == 0 and not status.get("degradedConfig"):
                    return
        except (OSError, TimeoutError):
            pass
    raise TimeoutError("board did not return after reboot")


async def exercise(port, path):
    if not __debug__:
        raise RuntimeError("assertions required")
    async with Client(port) as c:
        await checked(c,"test.inject",plan=0)
        before = await checked(c,"status")
        assert before["phase"] == 0 and before["bootMode"] == 0 and before["tlsSHA256"]
        assert not (await checked(c,"beacon.status"))["enabled"]
        await backup(c, path)
        original = json.loads(path.read_text("utf8"))
        assert len(original["jobs"]) == len(original["targets"]) == 1
        assert not original["profiles"] and not original["tokenSlots"]
        assert "reporting.push=0\n" in original["text"]
    try:
        async with Client(port) as c:
            rev, _ = await snapshot(c)
            async def save(cmd, **params):
                nonlocal rev
                rev = (await checked(c,cmd,rev=rev,**params))["rev"]

            for i in range(1,8):
                await save("jobs.set",id=i,name=str(i)*23,enabled=False,mask=7,trigger=0)
            for i in range(1,4):
                await save("targets.set",id=i,name=str(i)*23,enabled=False,
                           url="https://example.invalid/".ljust(160,"x"),
                           topic="t"*64,ackTopic="a"*64)
            profiles = [dict(id=i,name='"'*16,ssid='"'*32,note='"'*32,
                             country=["US ","DEI","CNO"][i%3],channel=1+i%11,
                             enabled=False,seconds=120,hidden=False,rsn=False) for i in range(32)]
            low = 2520
            for j in range(24):
                profiles[0]["channel"] = 1+j%11
                await save("beacon.replace",profiles=profiles)
                answer = await checked(c,"beacon.list")
                assert answer["profiles"] == profiles
                low = min(low,(await checked(c,"beacon.status"))["nvsFreeEntries"])
            print("24 full-bank commits, minimum reported free entries",low,flush=True)
            # Validate full-size network secrets without replacing the provisioned credentials.
            large = {"wifi_monitor.bssids":",".join(f"{i:012x}" for i in range(96)),
                     "wifi_monitor.ssids":"a"*32+","+"b"*32,
                     "wifi_monitor.csi_sources":",".join(f"{i:012x}" for i in range(4)),
                     "ble_monitor.addresses":",".join(f"{i:012x}" for i in range(4)),
                     "ble_monitor.uuids":"0"*32+","+"1"*32,
                     "ble_monitor.manufacturers":"abcd,1234,4567,7890"}
            network = {"net.ssid":"s"*32,"net.backup":"b"*32,"net.ap":"a"*32,"net.host":"a"*32,
                       "net.ip":"192.168.100.100","net.gateway":"192.168.100.101",
                       "net.mask":"255.255.255.128","net.dns":"192.168.100.102",
                       "target.url":"https://example.invalid/".ljust(160,"x"),"target.topic":"t"*64,
                       "clock.server":"time.example.invalid".ljust(64,"x")}
            for k in ("net.key","net.key2","net.apkey"):
                network[k]=secrets.token_hex(32)[:63]
            def patch(values):
                return "".join(f"{k}={v}\n" for k,v in values.items())
            await checked(c,"validate",rev=rev,text=patch(large|network))
            print("maximum network string fields validated",flush=True)
            for i in range(5):
                await save("patch",text=patch(large|{"system.name":str(i)*32}))
            rev, expected = await snapshot(c)
            assert [len(expected[k]) for k in ("jobs","targets","profiles")] == [8,4,32]
            print("two config slots cycled, exported text bytes",len(expected["text"].encode()),
                  "free entries",(await checked(c,"beacon.status"))["nvsFreeEntries"],flush=True)
            await checked(c,"reboot")
        await asyncio.sleep(4)
        await reconnect(port)
        async with Client(port) as c:
            _, actual = await snapshot(c)
            assert actual == expected
            s=await checked(c,"status")
            assert s["tlsSHA256"] == before["tlsSHA256"] and s["generation"] == before["generation"]
            assert all(s[f"ack{i}"]==before[f"ack{i}"] for i in range(4))
            print("PASS reboot, full slots, TLS fingerprint, generation and archive ACK",flush=True)
    finally:
        async with Client(port) as c:
            print("restored",await restore(c,path),flush=True)


if __name__ == "__main__":
    asyncio.run(exercise(sys.argv[1],Path(sys.argv[2])))
