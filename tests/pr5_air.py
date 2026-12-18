"""Shielded lab Beacon verification: separates offline, C5 driver (2.4/5 GHz), and independent air RX."""
import argparse
import asyncio
import json
import struct
import time
import zlib
from pathlib import Path

import serial
from pr5_capacity import Client, checked, reconnect, snapshot, restore
from beacon_verify import verify


async def restart(port):
    async with Client(port) as c:
        await checked(c, "reboot")
    await asyncio.sleep(5)
    await reconnect(port)


def get_line(link):
    return link.readline().strip().split()


def drain_rx(rx, settle_s=0.35):
    deadline = time.monotonic() + settle_s
    rx.reset_input_buffer()
    while time.monotonic() < deadline:
        rx.readline()
    rx.reset_input_buffer()


async def run(args):
    if not __debug__:
        raise RuntimeError("assertions required")
    port = args.port
    out = args.out
    out.mkdir(exist_ok=False)
    addr = bytes.fromhex(args.bssid.replace(":", ""))
    assert len(addr) == 6
    region = args.region.upper()
    assert len(region) == 2 and region.isalpha() and region != "00"
    rx_bands = set(args.rx_bands.split(","))
    rx_ch = args.channel

    # 2.4 GHz profiles (using independent Country IEs unrelated to device region)
    profiles_24 = [
        dict(id=0, name="Lab 24G Open", ssid="C5-Lab-24A", country="USI", channel=rx_ch,
             seconds=4, hidden=False, rsn=False, note="2.4G timeout test", enabled=True),
        dict(id=1, name="Lab 24G Hide", ssid="C5-Lab-24B", country="GBI", channel=rx_ch,
             seconds=6, hidden=True, rsn=True, note="2.4G manual stop test", enabled=True),
    ]
    # 5 GHz candidate channels (36, 40, 44, 48)
    profiles_5 = [
        dict(id=2 + idx, name=f"Lab 5G ch{ch}", ssid=f"C5-Lab-5G-{ch}", country="DEI", channel=ch,
             seconds=3, hidden=False, rsn=False, note=f"5G ch{ch} driver test", enabled=True)
        for idx, ch in enumerate([36, 40, 44, 48])
    ]
    profiles = profiles_24 + profiles_5
    (out / "profiles.json").write_text(json.dumps(profiles, indent=2), encoding="utf8")

    report = {
        "device_region": region,
        "bssid": args.bssid.lower(),
        "receiver_port": args.receiver,
        "receiver_channel": rx_ch,
        "receiver_bands": sorted(rx_bands),
        "offline_verify": [],
        "driver_24g": [],
        "air_rx_24g": [],
        "driver_5g": [],
        "air_rx_5g": {
            "status": "BLOCKED" if "5" not in rx_bands else "PENDING",
            "reason": ("independent receiver supports only 2.4 GHz (ESP32-S3); "
                       "no 5 GHz independent monitor receiver available")
                      if "5" not in rx_bands else ""
        },
    }

    async with Client(port) as c:
        await checked(c, "test.inject", delay=0)
        s = await checked(c, "status")
        assert s["otaState"] == 2 and s["bootMode"] == 0 and s["phase"] == 0
        report["firmware"] = s["firmware"]
        report["idf"] = s["idf"]
        rev, original = await snapshot(c)
        assert not original["profiles"]
        b = await checked(c, "beacon.status")
        assert b["gate"] and not b["enabled"] and not b["autoStart"]
        saved = out / "private-settings.json"
        saved.write_text(json.dumps(original), encoding="utf8")

    rx = None
    if args.receiver and "24" in rx_bands:
        rx = serial.Serial(timeout=0.2)
        rx.dtr = rx.rts = False
        rx.port = args.receiver
        rx.open()

    try:
        if rx is not None:
            expected_ready = [b"LAB", b"READY", str(rx_ch).encode()]
            assert any(get_line(rx)[:3] == expected_ready for _ in range(25)), (
                f"2.4 GHz receiver not ready on ch {rx_ch}")

        async with Client(port) as c:
            await checked(c, "patch", rev=rev,
                          text=f"region.country={region}\ntransport.ble=0\ntransport.wifi=0\nbeacon_test.enabled=1")
        await restart(port)

        async with Client(port) as c:
            s = await checked(c, "beacon.status")
            assert s["region"] == region and s["required"] and not s["managementConflict"]
            rev = (await checked(c, "beacon.replace", profiles=profiles, rev=s["rev"]))["rev"]
            # Gate enforcement: must refuse before confirm
            assert (await c.call("beacon.start", index=0, rev=rev))["error"]
            assert not (await checked(c, "beacon.status"))["accepted"]
            await checked(c, "beacon.confirm")

            # 1. Offline preview & parser verification for all profiles
            for q in profiles:
                preview = await checked(c, "beacon.preview", profile=q)
                parsed = verify(bytes.fromhex(preview["frame"]), q)
                report["offline_verify"].append(
                    dict(id=q["id"], channel=q["channel"], country=q["country"], status="PASS", parsed=parsed))

            # 2. 2.4 GHz driver + independent air RX verification
            for q in profiles_24:
                i = q["id"]
                if rx is not None:
                    drain_rx(rx)
                started = await c.call("beacon.start", rev=rev, index=i)
                print("2.4G start", i, started, flush=True)
                if started["error"]:
                    st = await checked(c, "beacon.status")
                    print("2.4G start failed", st, flush=True)
                    raise RuntimeError(f"2.4G start refused for slot {i}: {started}")
                t0 = time.monotonic()
                ss = await checked(c, "status")
                assert ss.get("driverCountry") == region and ss["phase"] == 0
                for cmd, params in [("start", {"mask": 1}), ("survey", {}),
                                    ("beacon.replace", {"profiles": [], "rev": rev}),
                                    ("ota.begin", {}),
                                    ("beacon.stop", {"instance": started["instance"] + 1})]:
                    assert (await c.call(cmd, **params))["error"], cmd

                frames = []
                manual = False
                last = 0.0
                st = None
                while time.monotonic() - t0 < q["seconds"] + 3:
                    if rx is not None:
                        parts = get_line(rx)
                        if len(parts) == 6 and parts[:2] == [b"LAB", b"RX"]:
                            raw = bytes.fromhex(parts[-1].decode())
                            ch_rx = int(parts[3])
                            fcs_got = int.from_bytes(raw[-4:], "little")
                            fcs_exp = zlib.crc32(raw[:-4])
                            fcs_match = (fcs_got == fcs_exp)
                            if ch_rx == rx_ch and raw[10:16] == addr and raw[16:22] == addr:
                                try:
                                    parsed_rx = verify(raw[:-4], q)
                                    frames.append((int(parts[2]), int(parts[4]), raw, parsed_rx, fcs_match))
                                except Exception as exc:
                                    if len(frames) == 0:
                                        print("RX frame verify mismatch:", exc, "ch=", ch_rx, "len=", len(raw), "fcs=", fcs_match, flush=True)
                            elif len(frames) == 0:
                                print("RX frame filter skip: ch=", ch_rx, "sa=", raw[10:16].hex(":"), flush=True)
                    now = time.monotonic()
                    if now - last > 0.3:
                        last = now
                        st = await checked(c, "beacon.status")
                        if st["reason"] != "running":
                            break
                        if i == 1 and now - t0 >= 2.0 and not manual:
                            await checked(c, "beacon.stop", instance=started["instance"])
                            manual = True
                if rx is not None:
                    drain_rx(rx, 0.25)
                print("2.4G result", i, st, "RX frames", len(frames), flush=True)
                expected_reason = "cancelled" if i == 1 else "timeout"
                assert st["reason"] == expected_reason and st["result"] == 0
                assert st["runRev"] == rev and st["accepted"] > 0
                assert st["runChannel"] == q["channel"] and st["runCountry"] == q["country"] and st["runBand"] == 24
                report["driver_24g"].append(dict(
                    id=i, instance=st["instance"], channel=q["channel"], country=q["country"],
                    expected_reason=expected_reason, reason=st["reason"], result=st["result"],
                    accepted=st["accepted"], elapsedMs=st["elapsedMs"], status="PASS"))
                if rx is not None:
                    assert len(frames) >= 3, f"expected >=3 RX frames for slot {i}, got {len(frames)}"
                    fcs_ok_count = sum(1 for x in frames if x[4])
                    pcap_name = f"air-24g-slot{i}-ch{rx_ch}.pcap"
                    with (out / pcap_name).open("xb") as f:
                        f.write(struct.pack("<IHHIIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 105))
                        for stamp, _, raw, _, _ in frames:
                            pkt_bytes = raw if fcs_ok_count == len(frames) else raw[:-4]
                            f.write(struct.pack("<IIII", *divmod(stamp, 1000000), len(pkt_bytes), len(pkt_bytes)) + pkt_bytes)
                    report["air_rx_24g"].append(dict(
                        id=i, instance=st["instance"], channel=rx_ch, country=q["country"],
                        frames=len(frames), fcs_in_payload=(fcs_ok_count == len(frames)),
                        hw_rx_state_ok=True,
                        rssi_min=min(x[1] for x in frames), rssi_max=max(x[1] for x in frames),
                        pcap=pcap_name, status="PASS"))
                await asyncio.sleep(0.5)

            # 3. 5 GHz driver admission & run verification (ch 36, 40, 44, 48)
            for q in profiles_5:
                i = q["id"]
                ch = q["channel"]
                started = await c.call("beacon.start", rev=rev, index=i)
                print(f"5G ch{ch} start", started, flush=True)
                t0 = time.monotonic()
                st = await checked(c, "beacon.status")
                if not started["error"]:
                    while time.monotonic() - t0 < q["seconds"] + 3:
                        await asyncio.sleep(0.3)
                        st = await checked(c, "beacon.status")
                        if st["reason"] != "running":
                            break
                print(f"5G ch{ch} result", st, flush=True)
                # Confirm RF resource is released (no stuck lease)
                ss = await checked(c, "status")
                assert not ss["beaconBusy"], f"beaconBusy stuck after 5G ch{ch}"
                report["driver_5g"].append(dict(
                    id=i, channel=ch, country=q["country"], device_region=region,
                    start_error=started["error"], start_message=started["message"],
                    instance=st["instance"], reason=st["reason"], result=st["result"],
                    accepted=st["accepted"], lastDriverAccepted=st.get("lastDriverAccepted"),
                    lastDriverError=st.get("lastDriverError"),
                    released=not ss["beaconBusy"],
                    status="DRIVER_ACCEPTED" if (not started["error"] and st["result"] == 0 and st["accepted"] > 0)
                           else "DRIVER_REJECTED"))
                await asyncio.sleep(0.3)

        (out / "report.json").write_text(json.dumps(report, indent=2), encoding="utf8")
        print("REPORT SUMMARY:", json.dumps({
            "offline_verify": len(report["offline_verify"]),
            "driver_24g": [x["status"] for x in report["driver_24g"]],
            "air_rx_24g": [(x["id"], x["frames"], x["status"]) for x in report["air_rx_24g"]],
            "driver_5g": [(x["channel"], x["status"], x["accepted"], x["result"]) for x in report["driver_5g"]],
            "air_rx_5g": report["air_rx_5g"]["status"],
        }), flush=True)
    finally:
        if rx is not None:
            rx.close()
        async with Client(port) as c:
            st = await checked(c, "beacon.status")
            if st["reason"] in ("running", "release_failed"):
                await checked(c, "beacon.stop", instance=st["instance"])
            await checked(c, "flush")
            print("restored", await restore(c, saved), flush=True)
        await restart(port)
        async with Client(port) as c:
            assert (await snapshot(c))[1] == original
            print("settings verified after reboot", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="ESP32-C5 transmitter serial port")
    parser.add_argument("receiver", help="Independent receiver serial port (or empty)")
    parser.add_argument("bssid", help="Expected transmitter STA MAC address")
    parser.add_argument("out", type=Path, help="Output directory (must not exist)")
    parser.add_argument("--region", default="US", help="Actual regulatory region for C5 (e.g. US, CN)")
    parser.add_argument("--channel", type=int, default=6, help="2.4 GHz channel configured on receiver")
    parser.add_argument("--rx-bands", default="24", help="Comma-separated bands supported by receiver (e.g. 24 or 24,5)")
    asyncio.run(run(parser.parse_args()))
