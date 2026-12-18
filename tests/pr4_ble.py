"""Compare the test board's USB and paired BLE RP1 endpoints without logging secrets."""
import asyncio
import sys
from pathlib import Path
from bleak import BleakScanner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client, SERVICE


async def main(port, address):
    async with Client(port) as usb:
        key = (await usb.call("key"))["key"]
        devices = await BleakScanner.discover(timeout=6, return_adv=True)
        matches = [d for d,a in devices.values() if SERVICE in a.service_uuids and d.address.lower()==address.lower()]
        assert len(matches) == 1, "Expected one matching management advertisement"
        async with Client("ble:" + matches[0].address) as ble:
            ble.key = key
            for cmd in ("status", "config", "schema", "history"):
                try:
                    result = await ble.call(cmd)
                except Exception:
                    status = await usb.call("status")
                    print(cmd, {k: v for k, v in status.items() if k.startswith(("att", "ble"))}, flush=True)
                    raise
                assert not result["error"]
                ref = await usb.call(cmd)
                assert result["rev"] == ref["rev"]
                if cmd != "status":
                    assert ref == result
                print(cmd, "BLE and USB PASS")
            if (await usb.call("cap")).get("beacon"):
                for cmd in ("beacon.list","beacon.status","beacon.preview"):
                    params = {}
                    if cmd == "beacon.preview":
                        params["profile"] = dict(name="test",ssid="lab",country="GBI",
                                                  seconds=10,channel=1,hidden=True,rsn=True)
                    actual = await ble.call(cmd,**params)
                    ref = await usb.call(cmd,**params)
                    assert not actual["error"] and actual == ref, cmd
                    print(cmd, "BLE and USB PASS", flush=True)
            change = await ble.call("patch", rev=result["rev"], text="reporting.period_s=79")
            assert not change["error"]
            assert "reporting.period_s=79\n" in (await usb.call("config"))["text"]
            print("BLE commit and USB readback PASS")


if __name__ == "__main__":
    asyncio.run(main(*sys.argv[1:]))
