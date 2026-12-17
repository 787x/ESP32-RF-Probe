"""Capture only the migration fixture markers. Never print unrelated console data."""
import re
import sys
import time
import serial


def capture(port, mode):
    regex = re.compile(rb"MIGRATION schema=(\d+) slot=(ota_[01]) state=(\d+) health=(\d+) crc=([0-9a-f]+) generation=(\d+) high=(\d+) read=(\d+) ms=(\d+)")
    pending = None
    last_ms=0
    deadline = time.monotonic()+105
    with serial.Serial(port=None,timeout=.5) as handle:
        handle.dtr = handle.rts = False
        handle.port = port
        handle.open()
        while time.monotonic()<deadline:
            m = regex.search(handle.readline(1024))
            if not m:
                continue
            print(m.group().decode(),flush=True)
            schema,slot,state,health,crc,generation,high,read,ms = m.groups()
            assert health==b"77" and int(read)>0 and int(high)>=int(read)
            if mode=="before":
                if schema==b"7" and state==b"2":
                    return
            elif schema==b"9":
                assert state==b"1"
                pending = slot,crc,generation,high,read
                last_ms=int(ms)
            elif pending and schema==b"7":
                assert state==b"2" and slot!=pending[0]
                assert pending[1:]==(crc,generation,high,read)
                assert last_ms>=55000
                print("PASS pending migration, management failure timeout and bootloader rollback")
                return
    raise TimeoutError("missing test markers")


if __name__=="__main__":
    assert sys.argv[2] in ("before","rollback")
    capture(*sys.argv[1:])
