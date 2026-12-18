"""Gate persistence on an isolated board. Both automatic and manual TX stay disabled."""
import asyncio
import sys

from pr5_capacity import reconnect, Client, checked, snapshot


async def run(port):
    async with Client(port) as c:
        await checked(c,"test.inject",delay=0)
        rev, initial = await snapshot(c)
        s = await checked(c,"beacon.status")
        if s["enabled"] or s["autoStart"] or not s["gate"] or initial["profiles"]:
            raise RuntimeError("requires disabled, empty isolated configuration with gate on")
        assert (await checked(c,"status"))["bootMode"] == 0
        await checked(c,"beacon.confirm")
        assert not (await checked(c,"beacon.status"))["required"]
        print("RAM confirmation PASS",flush=True)
    for value in (1,0,1):
        async with Client(port) as c:
            gate = await checked(c,"beacon.status")
            assert not gate["enabled"] and not gate["autoStart"]
            if gate["gate"] != value:
                await checked(c,"patch",rev=gate["rev"],text=f"beacon_test.rf_gate={value}")
            await checked(c,"reboot")
        await asyncio.sleep(5)
        await reconnect(port)
        async with Client(port) as c:
            s = await checked(c,"beacon.status")
            assert s["gate"] == s["required"] == value
            assert not s["enabled"] and not s["accepted"] and not s["instance"]
            print("PASS reboot gate",value,"no TX",flush=True)
    async with Client(port) as c:
        assert (await snapshot(c))[1] == initial
        print("PASS exact settings restored",flush=True)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("assertions required")
    asyncio.run(run(sys.argv[1]))
