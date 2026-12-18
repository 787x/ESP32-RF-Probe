"""Run alongside pr4_soak.py during a test board management window."""
import asyncio
from pathlib import Path
import sys
import time
from bleak import BleakScanner
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"tools"))
from probe import Client, SERVICE


async def window(port, addr, logfile):
    # The soak script closes USB for five seconds after each full sample.
    # Only acquire its key immediately after a new file write.
    path = Path(logfile)
    deadline = time.monotonic()+30
    size = path.stat().st_size
    key = None
    while time.monotonic()<deadline:
        await asyncio.sleep(.05)
        if path.stat().st_size == size:
            continue
        size = path.stat().st_size
        try:
            async with Client(port) as usb:
                key = (await usb.call("key"))["key"]
            break
        except OSError:
            continue
    assert key
    device = await BleakScanner.find_device_by_filter(
        lambda d,adv: d.address.lower()==addr.lower() and SERVICE in adv.service_uuids,
        timeout=110)
    assert device, "no matching advertisement"
    async with Client("ble:"+device.address) as ble:
        ble.key=key
        status=await ble.call("status")
        assert status.get("bleConnected") and not status["error"]
        print({k:status[k] for k in ("uptime","bleConnected","phase","managementWindow","internal","high","rev")},flush=True)
        assert status["managementWindow"]
        if status.get("firmware","").startswith("0.5."):
            st = await ble.call("beacon.status")
            assert not st["error"] and not st["driverActive"]
            q = dict(name="offline", ssid="lab", country="DEI", seconds=5, channel=1,
                     hidden=True, rsn=True, enabled=False)
            preview = await ble.call("beacon.preview", profile=q)
            from beacon_verify import verify
            verify(bytes.fromhex(preview["frame"]),q)
            print("PASS BLE Beacon status and offline preview",flush=True)
        print("PASS authenticated BLE GATT status in time slice",flush=True)


if __name__=="__main__":
    asyncio.run(window(*sys.argv[1:]))
