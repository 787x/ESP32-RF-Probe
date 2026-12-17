"""Exercise the archive with the C exporter output created by check_history.py."""
import json
import os
import subprocess
from contextlib import closing
import sqlite3
import struct
import zlib
import sys
from pathlib import Path
from threading import Thread
from urllib.request import Request, urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from receiver import ingest, query_progress, Post, ThreadingHTTPServer
from history_decode import decode
from mqtt_receiver import archive

DEVICE = "001122334455"
GEN = (1 << 64) - 1


def rewrite(wire, generation, ident):
    data = bytearray(wire)
    struct.pack_into("<QQ", data, 4, generation, ident)
    data[28:32] = bytes(4)
    struct.pack_into("<I", data, 28, zlib.crc32(data))
    return bytes(data)


def exercise(work):
    db = work / "integration.db"
    data = (work / "export0").read_bytes()
    wire = data[:32 + int.from_bytes(data[20:22], "little")]
    generation = str(decode(wire)["generation"])
    cbor = (work / "export1").read_bytes()[:8 + len(wire)]
    for i, packet in enumerate([wire, cbor, (work / "export2").read_bytes().splitlines()[0],
                                (work / "export3").read_bytes().splitlines()[0]]):
        r = ingest(db, packet, DEVICE, 0, tx=str(i)*32, expected_generation=generation)
        assert r["ack"]["tx"] == str(i)*32
    assert query_progress(db)["total"] == 1

    one = rewrite(wire, GEN, 1)
    two = rewrite(wire, GEN, 2)
    def put(raw, device=DEVICE, client=1, tx="a"*32):
        return ingest(db, raw, device, client, tx=tx, expected_generation=str(GEN))

    assert put(two)["missingFrom"] == "1"
    assert not put(rewrite(wire, GEN, GEN)).get("ack")
    assert put(one)["ack"]["through"] == "1"  # delayed ACK lost
    assert put(one, tx="b"*32)["ack"]["tx"] == "b"*32
    assert put(two)["ack"]["through"] == "2"
    assert not put(two, client=2).get("ack")
    assert not put(two, device="112233445566").get("ack")
    second = data[len(wire):]
    changed = second[:32 + int.from_bytes(second[20:22], "little")]
    for invalid in [rewrite(changed,GEN,1), one[:-1], rewrite(one,GEN-1,1)]:
        try:
            put(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("conflict or corruption accepted")
    assert put(rewrite(changed,GEN,1),device="112233445566")["ack"]["through"]=="1"
    # A simulated DB write failure must abort both rows and the ACK.
    with closing(sqlite3.connect(db)) as c, c:
        c.execute("CREATE TRIGGER fail BEFORE INSERT ON progress_v2 BEGIN SELECT RAISE(ABORT,'test'); END")
    try:
        put(rewrite(one,GEN,3))
    except sqlite3.IntegrityError:
        pass
    else:
        raise AssertionError("failed commit acknowledged")
    with closing(sqlite3.connect(db)) as c, c:
        assert not c.execute("SELECT 1 FROM records_v2 WHERE rec_id='3'").fetchone()
        c.execute("DROP TRIGGER fail")
    assert put(rewrite(one,GEN,3))["ack"]["through"]=="3"
    print("PASS SQLite rollback, uint64, idempotency, conflicts, gap and client isolation")

    with ThreadingHTTPServer(("127.0.0.1",0),Post) as server:
        server.path = db
        Thread(target=server.serve_forever,daemon=True).start()
        try:
            for tx in ["c"*32,"d"*32]:
                req = Request("http://127.0.0.1:%d/" % server.server_port, one, {
                    "X-Probe-Device": DEVICE, "X-Probe-Client": "1",
                    "X-Probe-Generation":str(GEN),"X-Probe-Tx":tx})
                with urlopen(req,timeout=4) as response:
                    ack = json.load(response)["ack"]
                    assert ack["tx"]==tx and ack["through"]=="1"
                msg = f"RP1 {DEVICE} {GEN} 1 {tx}\n".encode()+one
                assert json.loads(archive(db,msg,DEVICE,1))["ack"]==ack
            # Verify-prefix migration succeeds when contiguous prefix exists, fails when incomplete.
            vreq = Request("http://127.0.0.1:%d/" % server.server_port, b"", {
                "X-Probe-Action": "verify-prefix", "X-Probe-Device": DEVICE,
                "X-Probe-Client": "1", "X-Probe-Generation": str(GEN),
                "X-Probe-Tx": "e"*32, "X-Probe-Expected-Through": "3"})
            with urlopen(vreq, timeout=4) as response:
                mack = json.load(response)["ack"]
                assert mack["confirm"] == "MIGRATE PREFIX" and mack["through"] == "3" and mack["tx"] == "e"*32
            vmsg = f"RP1-VERIFY {DEVICE} {GEN} 1 {'f'*32} 3\n".encode()
            assert json.loads(archive(db, vmsg, DEVICE, 1))["ack"]["confirm"] == "MIGRATE PREFIX"
            try:
                archive(db, f"RP1-VERIFY {DEVICE} {GEN} 1 {'f'*32} 4\n".encode(), DEVICE, 1)
            except ValueError:
                pass
            else:
                raise AssertionError("incomplete prefix accepted for migration")
        finally:
            server.shutdown()
    print("PASS HTTP socket, MQTT envelope, verify-prefix migration and four C export formats")
    if os.environ.get("PR4_MQTT_PYTHON"):
        subprocess.run([os.environ["PR4_MQTT_PYTHON"], Path(__file__).with_name("pr4_broker.py"),
                        work / "export0"], check=True)
