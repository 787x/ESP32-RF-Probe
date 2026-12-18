"""Authorized shielded US fixture only. Requires isolated C5 firmware and passive S3 on ch 6."""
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
        await checked(c,"reboot")
    await asyncio.sleep(5)
    await reconnect(port)


def get_line(link):
    return link.readline().strip().split()


async def run(args):
    if not __debug__:
        raise RuntimeError("assertions required")
    port = args.port
    out = args.out
    out.mkdir(exist_ok=False)
    addr = bytes.fromhex(args.bssid.replace(":",""))
    assert len(addr)==6
    profiles = [dict(id=i,name=f"RF Lab {i}",ssid=f"C5-Lab-{i}",country=country,channel=ch,
                     seconds=seconds,hidden=hidden,rsn=hidden,note="",enabled=True)
                for i,(country,ch,seconds,hidden) in enumerate([
                    ("USI",6,4,False),("GBI",6,6,True),("USI",36,6,False)])]
    (out/"profiles.json").write_text(json.dumps(profiles,indent=2),encoding="utf8")
    async with Client(port) as c:
        await checked(c,"test.inject",delay=0)
        s=await checked(c,"status")
        assert s["firmware"]=="0.5.0-rc2" and s["otaState"]==2 and s["bootMode"]==0 and s["phase"]==0
        rev,original=await snapshot(c)
        assert not original["profiles"]
        b=await checked(c,"beacon.status")
        assert b["gate"] and not b["enabled"] and not b["autoStart"]
        saved=out/"private-settings.json"
        saved.write_text(json.dumps(original),encoding="utf8")
    rx=serial.Serial(timeout=.2)
    rx.dtr=rx.rts=False
    rx.port=args.receiver
    rx.open()
    try:
        assert any(get_line(rx)==[b"LAB",b"READY",b"6"] for _ in range(20)), "S3 receiver not ready"
        async with Client(port) as c:
            await checked(c,"patch",rev=rev,text="region.country=US\ntransport.ble=0\ntransport.wifi=0\nbeacon_test.enabled=1")
        await restart(port)
        async with Client(port) as c:
            s=await checked(c,"beacon.status")
            assert s["region"]=="US" and s["required"] and not s["managementConflict"]
            rev=(await checked(c,"beacon.replace",profiles=profiles,rev=s["rev"]))["rev"]
            assert (await c.call("beacon.start",index=0,rev=rev))["error"]
            assert not (await checked(c,"beacon.status"))["accepted"]
            await checked(c,"beacon.confirm")
            for q in profiles:
                i=q["id"]
                preview=await checked(c,"beacon.preview",profile=q)
                verify(bytes.fromhex(preview["frame"]),q)
                rx.reset_input_buffer()
                started=await c.call("beacon.start",rev=rev,index=i)
                print("start",i,started,flush=True)
                if started["error"]:
                    print("failed",await checked(c,"beacon.status"),flush=True)
                    raise RuntimeError("start refused")
                start=time.monotonic()
                ss=await checked(c,"status")
                assert ss.get("driverCountry")=="US" and ss["phase"]==0
                for cmd,params in [("start",{"mask":1}),("survey",{}),("beacon.replace",{"profiles":[],"rev":rev}),
                                   ("ota.begin",{}),("beacon.stop",{"instance":started["instance"]+1})]:
                    assert (await c.call(cmd,**params))["error"],cmd
                frames=[]
                manual=False
                last=0
                while time.monotonic()-start<q["seconds"]+3:
                    parts=get_line(rx)
                    if len(parts)==6 and parts[:2]==[b"LAB",b"RX"]:
                        raw=bytes.fromhex(parts[-1].decode())
                        assert int(parts[3])==6 and raw[10:16]==addr and raw[16:22]==addr
                        assert int.from_bytes(raw[-4:],"little")==zlib.crc32(raw[:-4]), "RX FCS mismatch"
                        verify(raw[:-4],q)
                        frames.append((int(parts[2]),int(parts[4]),raw))
                    now=time.monotonic()
                    if now-last>.3:
                        last=now
                        st=await checked(c,"beacon.status")
                        if st["reason"]!="running":
                            break
                        if i==1 and now-start>=2 and not manual:
                            await checked(c,"beacon.stop",instance=started["instance"])
                            manual=True
                print("result",i,st,"S3 frames",len(frames),flush=True)
                assert st["reason"]==("cancelled" if i==1 else "timeout") and st["result"]==0
                assert st["runRev"]==rev and st["accepted"] and st["runChannel"]==q["channel"]
                assert st["runCountry"]==q["country"] and st["runBand"]==(24 if i<2 else 5)
                if i<2:
                    assert len(frames)>=3
                    # Keep FCS in raw linktype 105 packets. Timestamps are receiver clock microseconds.
                    with (out/f"air-{i}.pcap").open("xb") as f:
                        f.write(struct.pack("<IHHIIII",0xa1b2c3d4,2,4,0,0,65535,105))
                        for stamp,_,raw in frames:
                            f.write(struct.pack("<IIII",*divmod(stamp,1000000),len(raw),len(raw))+raw)
                    print("FCS PASS",i,"RSSI",min(x[1] for x in frames),max(x[1] for x in frames),flush=True)
                await asyncio.sleep(.5)
    finally:
        rx.close()
        async with Client(port) as c:
            st=await checked(c,"beacon.status")
            if st["reason"] in ("running","release_failed"):
                await checked(c,"beacon.stop",instance=st["instance"])
            await checked(c,"flush")
            print("restored",await restore(c,saved),flush=True)
        await restart(port)
        async with Client(port) as c:
            assert (await snapshot(c))[1]==original
            print("settings verified after reboot",flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    parser.add_argument("receiver")
    parser.add_argument("bssid")
    parser.add_argument("out",type=Path)
    asyncio.run(run(parser.parse_args()))
