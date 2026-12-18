"""Only for a backed-up, isolated C5. Overwrites both app slots via RP1 OTA.
Arguments: PORT PR4_TEST_BIN PR5_FORCE_BIN PR5_TEST_BIN LOCAL_LOG_DIR [--expected-old-sha256 SHA]
"""
import argparse
import asyncio
import contextlib
import hashlib
import json
from pathlib import Path

from pr4_ota import test, Client
from pr4_schedule_window import run as schedule
from pr4_final_checks import wait_ap
from probe_settings import checked, snapshot


def image_version(path: Path) -> str:
    return path.read_bytes()[48:80].split(b"\0", 1)[0].decode("ascii")


async def identity(port):
    async with Client(port) as c:
        st = await checked(c, "status")
        await checked(c, "test.inject", delay=0)
        assert st["phase"] == st["bootMode"] == 0 and st["tlsSHA256"]
        assert not st["selected"] and st["otaState"] == 2
        cfg = (await checked(c, "config"))["text"]
        assert "beacon_test.enabled=0\n" in cfg and "job.trigger=0\n" in cfg
        assert "reporting.push=0\n" in cfg
        page = await checked(c, "history", format=0)
        assert page["code"] in (0, 1) and page["data"]
        return (cfg, (await checked(c, "key"))["key"], st["tlsSHA256"],
                st["generation"], [st[f"ack{i}"] for i in range(4)], page["data"],
                (await checked(c, "jobs.list"))["jobs"][0]["name"],
                (await checked(c, "targets.list"))["targets"][0]["name"])


async def timed(port, folder, label):
    path = folder / (label + "-schedule.jsonl")
    with path.open("x", encoding="utf8") as f, contextlib.redirect_stdout(f):
        await schedule(port)
    await asyncio.sleep(5)
    await wait_ap(port)
    lines = path.read_text("utf8").splitlines()
    series = [json.loads(line) for line in lines if line.startswith("{")]
    print(label, lines[-1], flush=True)
    print(json.dumps({k: min(r[k] for r in series) for k in
                      ("minInternal", "internalLargest", "minPsram", "rpcStack", "radioStack", "parserStack")}),
          flush=True)
    print("radio rx", [r["rx"] for r in series[-1]["radio"]], flush=True)


async def run(args):
    if not __debug__:
        raise RuntimeError("assertions required")
    port = args.port
    old, fail, new = Path(args.old), Path(args.fail), Path(args.new)
    folder = Path(args.dest)
    folder.mkdir(exist_ok=False)

    old_sha = hashlib.sha256(old.read_bytes()).hexdigest()
    if args.expected_old_sha256:
        assert old_sha == args.expected_old_sha256.lower(), f"old image sha256 mismatch: {old_sha}"
    old_ver = image_version(old)
    fail_ver = image_version(fail)
    new_ver = image_version(new)
    assert fail_ver == new_ver, f"force-rollback version {fail_ver} != new version {new_ver}"

    for path, force in [(fail, "ON"), (new, "OFF")]:
        cache = path.with_name("CMakeCache.txt").read_text("utf8")
        assert "PROBE_MANAGEMENT_TEST:UNINITIALIZED=ON" in cache
        assert "PROBE_FORCE_ROLLBACK:UNINITIALIZED=" + force in cache

    await identity(port)
    async with Client(port) as c:
        _, initial = await snapshot(c)
    for label, image, rollback in [("baseline", old, False), ("rollback", fail, True), ("upgrade", new, False)]:
        before = await identity(port)
        path = folder / (label + ".txt")
        with path.open("x", encoding="utf8") as f, contextlib.redirect_stdout(f):
            await test(port, str(image), rollback)
        a, b, d = [json.loads(line) for line in path.read_text("utf8").splitlines() if line.startswith("{")]
        assert b["firmware"] == (old_ver if label == "baseline" else new_ver)
        assert d["firmware"] == (new_ver if label == "upgrade" else old_ver)
        after = await identity(port)
        assert all(x == y for x, y in zip(before, after)), "post-OTA persistence mismatch"
        print(label, hashlib.sha256(image.read_bytes()).hexdigest(),
              [(r["firmware"], r["slot"], r["otaState"], r["high"]) for r in (a, b, d)],
              "PASS config, key, TLS, generation, ACK, history sample and primary names", flush=True)
        if not rollback:
            await timed(port, folder, label)
    async with Client(port) as c:
        _, final = await snapshot(c)
        assert final == initial
        print("PASS exact settings readback", flush=True)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("port")
    p.add_argument("old")
    p.add_argument("fail")
    p.add_argument("new")
    p.add_argument("dest")
    p.add_argument("--expected-old-sha256", default="")
    asyncio.run(run(p.parse_args()))
