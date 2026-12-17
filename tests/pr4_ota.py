"""Destructive only to inactive slot. Requires isolated board and rollback-aware bootloader."""
import asyncio
import base64
import hashlib
import sys
from pathlib import Path
import json

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from probe import Client


async def test(port, path, fail):
    image = Path(path).read_bytes()
    sha = hashlib.sha256(image).hexdigest()
    print("upload", path, sha, "rollback expected", fail, flush=True)
    async with Client(port) as c:
        async def check(cmd, **kw):
            r = await c.call(cmd, **kw)
            if r["error"]:
                raise RuntimeError((cmd, r))
            return r
        before = await check("status")
        print(json.dumps(before), flush=True)
        config = (await check("config"))["text"]
        assert before["phase"] == 0
        opts = dict(size=len(image), sha256=sha, confirm="INSTALL")
        assert (await c.call("ota.begin", **(opts | {"size": 4194305})))["error"]
        sess = (await check("ota.begin", **opts))["otaSession"]
        await check("ota.cancel", otaSession=sess)
        for byte in (0, 12):
            sess = (await check("ota.begin", **opts))["otaSession"]
            bad = bytearray(image[:4096])
            bad[byte] ^= 1
            assert (await c.call("ota.write", otaSession=sess, data=base64.b64encode(bad).decode(), offset=0))["error"]
        print("oversize, cancellation, header and chip rejection PASS", flush=True)
        sess = (await check("ota.begin", **opts))["otaSession"]
        for offset in range(0, len(image), 4096):
            chunk = image[offset:offset+4096]
            r = await check("ota.write", otaSession=sess, data=base64.b64encode(chunk).decode(), offset=offset)
            assert r["offset"] == offset + len(chunk)
            if offset % 262144 == 0:
                print(offset, flush=True)
        await check("ota.end", otaSession=sess)
        assert (await check("status"))["selected"]
        await check("reboot")
    await asyncio.sleep(7)
    async with Client(port) as c:
        first = await c.call("status")
        print(json.dumps(first), flush=True)
        assert before["slot"] != first["slot"] and first["otaState"] == 1
    await asyncio.sleep(13)
    async with Client(port) as c:
        after = await c.call("status")
        print(json.dumps(after), flush=True)
        assert (after["slot"] == before["slot"]) == fail
        assert after["otaState"] == 2
        assert after["generation"] == before["generation"]
        assert int(after["high"]) >= int(before["high"])
        assert config == (await c.call("config"))["text"]
        print("configuration, generation, high ID and boot state PASS")


if __name__ == "__main__":
    asyncio.run(test(sys.argv[1], sys.argv[2], "--rollback" in sys.argv))
