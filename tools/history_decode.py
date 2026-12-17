"""Decode a binary HR3 stream, or a PR3 test log with --log. Standard library only.

rssi is signed dBm for Wi-Fi, AP, CSI, BLE and 802.15.4, or None if invalid.
Use payload.dbm for ED and the payload distributions for statistics. Legacy
snapshots have untrusted provenance. Never infer validity from rssi != 0."""
import argparse
import json
import math
import re
import struct
import zlib


class Reader:
    def __init__(self, data):
        self.data = data
        self.pos = 0

    def number(self, code="B"):
        value, = struct.unpack_from("<" + code, self.data, self.pos)
        self.pos += struct.calcsize("<" + code)
        return value

    def group(self, code, names):
        return {name: self.number(code) for name in names.split()}

    def vector(self, limit, n=None, code="B"):
        if n is None:
            n = self.number()
        if n > limit:
            raise ValueError("bad vector size")
        return [self.number(code) for _ in range(n)]

    def energy(self):
        return dict(samples=self.number("I"), sum=self.number("q"), **self.group("h", "min max"))

    def payload(self, t):
        if t in (0, 1):
            p = self.group("B", "retry truncated has_load ht vht he ht_op vht_op he_op cap40 "
                           "cap80 cap160 wpa sae owe pmf pmf_required suites_clipped utilization "
                           "primary center0 center1 width_mhz multiple_bssid pair_count akm_count")
            p.update(self.group("H", "stations admission"))
            p["ciphers"] = self.vector(8, p["pair_count"], "I")
            p["akms"] = self.vector(8, p["akm_count"], "I")
            p.update(noise=self.number("b"), secondary=self.number(), signal1=self.number("I"),
                     signal2=self.number("H"))
            p.update(self.group("B", "type subtype phy rate has_src has_dst has_bssid has_ssid "
                                "hidden rsn privacy"))
            for name in ("src", "dst", "bssid"):
                if p["has_" + name]:
                    p[name] = self.vector(6, 6)
            p["ssid"] = self.vector(32)
            p.update(self.group("H", "beacon_interval capabilities"))
            p.update(rates=self.vector(32), country=self.vector(3, 3), vendor=self.vector(16))
            p.update(self.group("I", "group_cipher pairwise akm"))
        elif t == 2:
            p = dict(src=self.vector(6, 6))
            p.update(self.group("B", "phy rate first_word_invalid raw summary"))
            p.update(sum_squares=self.number("I"), iq=self.vector(1024, self.number("H"), "b"))
            if len(p["iq"]) % 2 or (p["iq"] and not p["raw"]):
                raise ValueError("invalid IQ")
        elif t == 3:
            p = dict(addr=self.vector(6, 6))
            p.update(self.group("B", "addr_type props sid status adv_type flags extended response "
                                "complete_name has_flags has_tx has_company truncated changed"))
            p.update(tx=self.number("b"), company=self.number("H"), name=self.vector(64),
                     manufacturer=self.vector(64), service=self.vector(64))
            p["uuid"] = [self.vector(16) for _ in range(self.number())]
            p.update(first_us=self.number("q"), primary_phy=self.number(), secondary_phy=self.number())
            p["services"] = [self.vector(64) for _ in range(self.number())]
            if len(p["uuid"]) > 8 or len(p["services"]) > 4:
                raise ValueError("invalid BLE counts")
            p.update(appearances=self.number("I"), rssi_sum=self.number("q"), last_us=self.number("q"))
            p.update(self.group("b", "min max"))
        elif t == 4:
            p = self.group("B", "type version seq src_mode dst_mode lqi security_control "
                           "has_seq has_src_pan has_dst_pan security ack compressed")
            p.update(src=self.vector(8, 8), dst=self.vector(8, 8), **self.group("H", "src_pan dst_pan"))
        elif t == 5:
            p = dict(dbm=self.number("b"))
        elif t == 6:
            p = self.group("q", "from_us to_us")
            p.update(self.group("B", "incomplete mask phase"))
            p.update(self.group("I", "unassigned stale_callbacks"))
            p["radio"] = []
            for _ in range(5):
                radio = dict(listening_us=self.number("Q"))
                radio.update(self.group("I", "fragments received parsed invalid filtered duplicates "
                                        "dropped allocation_failures accepted"))
                radio.update(self.group("q", "last_us sum"))
                radio.update(self.group("b", "min max"))
                p["radio"].append(radio)
            p.update(wifi_type=self.vector(3, 3, "I"), wifi_channel=self.vector(178, 178, "I"))
            p.update(self.group("I", "unique_bssid unique_ssid overflow"))
            p["ed"] = [self.energy() for _ in range(16)]
        elif t == 7:
            p = self.group("B", "phase owner")
            p["error"] = self.number("i")
        elif t == 8:
            p = self.group("q", "from_us to_us last_success_us")
            p.update(self.group("Q", "estimated_bytes unknown_bytes uncertain_us planned_us listen_us "
                                "wait_us bytes airtime_us"))
            p.update(self.group("B", "protocol state band channel scope histogram_db"))
            p.update(self.group("I", "visits successes failures frames invalid filtered duplicates "
                                "dropped retries unique_bssid estimated unknown"))
            p["types"] = self.vector(8, 8, "I")
            p["subtypes"] = [self.vector(16, 16, "I") for _ in range(3)]
            for name, count in (("histogram", 16), ("phy", 16), ("rates", 32)):
                p[name] = self.vector(count, count, "I")
            for name in ("rssi", "noise", "bss_load", "bss_by_ap", "lqi", "ed"):
                p[name] = self.energy()
            p.update(self.group("B", "incomplete unavailable"))
            for name in ("coverage", "frames_s", "bytes_s", "airtime_fraction", "estimate_coverage"):
                valid = self.number()
                p[name] = self.number("f") if valid else None
                if valid and (valid != 1 or not math.isfinite(p[name])):
                    raise ValueError("invalid metric")
        else:
            raise ValueError("unknown payload")
        for name in ("unique_bssid", "unique_ssid"):
            if p.get(name) == 0xffffffff:
                p[name] = None
        return p


def decode(data):
    magic, gen, ident, size, raw, t, codec, reserved, crc = struct.unpack_from("<4sQQHHBBHI", data)
    if (magic != b"HR3\x01" or reserved or size + 32 != len(data) or len(data) > 2048
            or raw > 2016 or t >= 12 or codec > 1):
        raise ValueError("unsupported header")
    if zlib.crc32(data[:28] + bytes(4) + data[32:]) != crc:
        raise ValueError("CRC mismatch")
    payload = bytearray()
    source = iter(data[32:])
    for byte in source:
        if byte == 0 and codec:
            count = next(source, 0)
            if count == 0:
                raise ValueError("empty run")
            payload.extend(bytes(count))
        else:
            payload.append(byte)
        if len(payload) > raw:
            raise ValueError("overflow")
    if len(payload) != raw:
        raise ValueError("bad length")
    r = Reader(payload)
    out = dict(version=1, generation=gen, id=ident, type=t, codec=codec, bytes=size, raw=raw,
               schema=r.number("H"), boot_id=r.number("Q"))
    if out["schema"] != (3 if t < 9 else 1):
        raise ValueError("unknown schema")
    out.update(r.group("I", "session revision"))
    out["timestamp_us"] = r.number("q")
    out["utc_us"] = r.number("q") if r.number() else None
    out.update(r.group("Q", "sequence window_id"))
    out.update(r.group("I", "capture_id delivery_window"))
    out.update(r.group("H", "dumped copied payload_bytes batch_index batch_count generated"))
    out.update(r.group("B", "detail partial attribution_uncertain"))
    out.update(length=r.number("H"), channel=r.number(), rssi=r.number("b"))
    out.update(r.group("I", "reader windows delivery_missing storage_missing"))
    out["rolled"] = r.number()
    out.update(r.group("Q", "first_window first_sequence token"))
    snap = t in (1, 3) and not out["reader"] and not out["sequence"]
    out["snapshot"] = snap
    out["snapshot_us"] = out["first_window"] if snap else None
    out["source_valid"] = bool(out["boot_id"] and (not snap or out["snapshot_us"]))
    out["rssi_valid"] = t in (0, 1, 2, 3, 4) and out["source_valid"] and out["rssi"] != 127
    if not out["rssi_valid"]:
        out["rssi"] = None
    out["provisional"] = bool(out["token"])
    out["pending"] = r.number()
    if t >= 9 or out["rolled"]:
        out.update(r.group("I", "reason subject"))
        out.update(r.group("Q", "value end"))
    if out["detail"]:
        out["payload"] = r.payload(t)
    if r.pos != raw or out["detail"] > 3 or (6 <= t <= 8 and not out["detail"]):
        raise ValueError("bad body")
    return out


def records(stream):
    while header := stream.read(32):
        n, = struct.unpack_from("<H", header, 20)
        if n > 2016:
            raise ValueError("bad length")
        yield decode(header + stream.read(n))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file")
    parser.add_argument("--log", action="store_true")
    args = parser.parse_args()
    with open(args.file, "rb") as stream:
        if args.log:
            rows = (decode(bytes.fromhex(m[1].decode())) for line in stream
                    if (m := re.search(rb"PR3 SAMPLE ([a-f0-9]+)", line)))
        else:
            rows = records(stream)
        for row in rows:
            print(json.dumps(row, allow_nan=False, separators=(",", ":")))
