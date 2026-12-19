"""Controlled size model. Production NOR measurements come from tests/check_pr10.py."""
import collections
import json
import struct
import zlib
from history_bench import (gen_dataset, encode_cfe_v2, span_bytes, raw_deflate,
                           _put_svar, _put_uvar)
from history_decode import CfeReader, serialize_raw


def delta_rows(group):
    prev = dt = seq = window = 0
    rows = []
    for record, cfe in group:
        reader = CfeReader(cfe)
        flags = reader.uvar()
        ts = reader.svar()
        out = bytearray()
        _put_uvar(out, flags & ~(3 << 7))
        _put_svar(out, CfeReader._i64(ts - prev - dt))
        dt, prev = ts - prev, ts
        if flags & 16:
            out.extend(reader.take(8))
        mode = (flags >> 7) & 3
        if mode == 1:
            reader.uvar()
        elif mode == 2:
            reader.take(8)
        for bit in (9, 10):
            if flags & (1 << bit):
                _put_uvar(out, reader.uvar())
        if flags & 2048:
            _put_uvar(out, CfeReader._u64(reader.uvar() - seq))
        if flags & 4096:
            _put_uvar(out, CfeReader._u64(reader.uvar() - window))
        seq, window = record["sequence"], record["window_id"]
        out.extend(cfe[reader.pos:])
        rows.append(out)
    return rows


def replay():
    data = gen_dataset(scale=2)
    groups = []
    sizes = collections.defaultdict(list)
    used = 0
    for record in data:
        cfe = encode_cfe_v2(record)
        key = record["type"], record["boot_id"]
        if not groups or groups[-1][0] != key or used + 2 + len(cfe) > 3800 or len(groups[-1][1]) == 32:
            groups.append((key, []))
            used = 0
        groups[-1][1].append((record, cfe))
        used += len(cfe) + 2
        sizes["single"].append((key, span_bytes(len(cfe))))

    for key, group in groups:
        plain = b"".join(struct.pack("<H", len(cfe)) + cfe for _, cfe in group)
        rows = delta_rows(group)
        boot = struct.pack("<Q", key[1])
        delta = boot + b"".join(struct.pack("<H", len(row)) + row for row in rows)
        lengths = b"".join(struct.pack("<H", len(row)) for row in rows)
        columns = bytes(row[i] for i in range(max(map(len, rows))) for row in rows if i < len(row))
        # Check the inverse permutation and independently decode the predictor.
        restored = [bytearray() for row in rows]
        it = iter(columns)
        for i in range(max(map(len, rows))):
            for j, row in enumerate(rows):
                if i < len(row):
                    restored[j].append(next(it))
        assert restored == rows
        predictor = [key[1], 0, 0, 0, 0]
        for (rec, _), row in zip(group, rows):
            decoded = CfeReader(row).decode_record(1, 1, len(row), 0, key[0], 2,
                                                    predictor=predictor, keep_rssi=True)
            assert serialize_raw(dict(decoded, rssi_raw=decoded["rssi"] & 255)) == serialize_raw(rec)
        for name, blob in (("shared", plain), ("joint", plain), ("delta", delta),
                           ("columns", boot + lengths + columns)):
            if name != "shared":
                blob = min(blob, raw_deflate(blob, 6), key=len)
            charge = max(64, span_bytes(len(blob)))
            assert charge <= 4096
            sizes[name].append((key, charge))

    def place(units, slots=None):
        pages = collections.defaultdict(list)
        for key, n in units:
            available = [p for p in pages[key] if p[0] + n <= 4096 and (not slots or p[1] < slots)]
            if available:
                p = max(available)
                p[0] += n
                p[1] += 1
            else:
                pages[key].append([n, 1])
        return dict(span=sum(n for _, n in units), sectors=sum(map(len, pages.values())))
    return dict(model_only=True, zlib=zlib.ZLIB_RUNTIME_VERSION, groups=len(groups), records=len(data),
                single32=place(sizes["single"], 32), **{k: place(v) for k, v in sizes.items()})


if __name__ == "__main__":
    print(json.dumps(replay(), indent=2))
