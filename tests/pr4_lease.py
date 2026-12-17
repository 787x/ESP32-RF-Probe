"""Exercise in-flight exclusion with an unassociated SoftAP and isolated management board."""
import asyncio
import base64
import json
import secrets
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client
from tls_identity import generate


async def test(port):
    async with Client(port) as c:
        async def ok(cmd, **params):
            r = await c.call(cmd, **params)
            assert not r["error"], (cmd,r["message"])
            return r

        async def send(cmd, **params):
            key = secrets.token_hex(10)
            assert (await c.exchange(key,json.dumps(dict(cmd=cmd,**params))))["state"]=="accepted"
            return key

        s = await ok("status")
        assert s["phase"]==0 and s["apIP"]=="192.168.4.1"
        assert "net.mode=2\n" in (await ok("config"))["text"]
        for cmd in ["protect","unprotect"]:
            args={"generation":s["generation"],"from":"1","to":"1"}
            for name in ["types","channel","since","protocol","boot","after","typo"]:
                assert (await c.call(cmd,**args,**{name:"1"}))["error"]==258
        assert (await c.call("clear", typo=3, generation=s["generation"],confirm="DELETE RANGE"))["error"]==258
        print("strict destructive parameter scope PASS",flush=True)

        assert not any(t["id"]==3 for t in (await ok("targets.list"))["targets"])
        # No STA uplink. Use an unassigned address on the test AP to hold the TCP open.
        url = "http://192.168.4.249:9010/"
        created = await ok("targets.set",id=3,rev=s["rev"],url=url,timeoutMs=3500,enabled=False)
        rev=created["rev"]
        request = await send("report",target=3)
        for _ in range(10):
            if (await ok("status"))["ioBusy"]:
                break
        else:
            raise AssertionError("worker never busy")
        for cmd,kw in [
                ("targets.set",dict(id=3,rev=rev,url="https://example.invalid/",client=1,token="test",types=3)),
                ("targets.delete",dict(id=3,rev=rev)), ("patch",dict(rev=rev,text="privacy.address=2")),
                ("survey",{}),("ota.begin",{})]:
            assert (await c.call(cmd,**kw))["error"]==259,cmd
        assert (await ok("status"))["rev"]==rev
        assert (await c.call("",resume_id=request))["error"]
        assert (await ok("targets.list"))["targets"][-1]["failures"]==1
        rev=(await ok("targets.delete",id=3,rev=rev))["rev"]
        rev=(await ok("targets.set",id=3,rev=rev,url=url,enabled=False))["rev"]
        assert (await ok("targets.list"))["targets"][-1]["failures"]==0
        await ok("targets.delete",id=3,rev=rev)
        print("manual disabled target, in-flight exclusion, progress reset on reuse PASS",flush=True)

        request = await send("ota.url",url=url,sha256="0"*64,size=65536,confirm="INSTALL")
        for _ in range(10):
            st=await ok("status")
            if st["otaUrl"]:
                break
        assert st["uploading"] and st["ioBusy"]
        sid=st["otaSession"]
        assert (await c.call("ota.write",otaSession=sid,data=base64.b64encode(b"x"*512).decode(),offset=0))["error"]
        assert (await c.call("ota.end",otaSession=sid))["error"]
        assert (await c.call("ota.cancel",otaSession=sid ^ 1))["error"]
        assert (await c.call("ota.cancel",otaSession=sid))["error"]==268
        assert (await c.call("",resume_id=request))["error"]
        st=await ok("status")
        assert st["otaPhase"]==6 and not st["uploading"] and not st["selected"]
        print("URL ownership, cooperative abort during TCP open, resource release PASS",flush=True)
        cert,key=generate("probe.test")
        bad=generate("probe.test")[1]
        assert (await c.call("tls.install",cert=cert,key=bad,confirm="REPLACE TLS"))["error"]
        assert (await ok("status"))["tlsSHA256"]==s["tlsSHA256"]
        if sys.argv[2:] != ["--replace-tls"]:
            print("TLS mismatched key rejected. Certificate replacement NOT RUN (requires --replace-tls)")
            return
        r=await ok("tls.install",cert=cert,key=key,confirm="REPLACE TLS")
        assert s["tlsSHA256"]!=r["nextSHA256"]
        for cmd in ("config","status","targets.list","task"):
            assert "PRIVATE KEY" not in json.dumps(await ok(cmd))
        print("TLS pair rejection, replacement and redaction PASS",r["nextSHA256"])


if __name__=="__main__":
    asyncio.run(test(sys.argv[1]))
