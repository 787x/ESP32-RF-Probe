"""Decode a binary HR3 stream, or a PR3/PR9 test log with --log. Standard library only.

Supports all HR3 v1 codecs:
  0: RAW (legacy fixed-width)
  1: Zero RLE (legacy)
  2: CFE v2 (Compact Field Encoding)
  3: CFE v2 + LZ4 block
  4: CFE v2 + Raw DEFLATE (RFC 1951)
  5: RAW + Raw DEFLATE (RFC 1951)

rssi is signed dBm for Wi-Fi, AP, CSI, BLE and 802.15.4, or None if invalid.
Use payload.dbm for ED and the payload distributions for statistics. Legacy
snapshots have untrusted provenance. Never infer validity from rssi != 0."""
import argparse
import json
import math
import re
import struct
import zlib


def _lz4_decompress(src: bytes, expected_len: int) -> bytes:
    out = bytearray()
    ip = 0
    n = len(src)
    while ip < n:
        tok = src[ip]
        ip += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                if ip >= n:
                    raise ValueError("truncated LZ4 literal len")
                b = src[ip]
                ip += 1
                lit += b
                if len(out) + lit > expected_len:
                    raise ValueError("LZ4 literal overflow")
                if b != 255:
                    break
        if ip + lit > n or len(out) + lit > expected_len:
            raise ValueError("LZ4 literal out of bounds")
        out.extend(src[ip:ip + lit])
        ip += lit
        if ip == n:
            break
        if ip + 2 > n:
            raise ValueError("truncated LZ4 offset")
        off = src[ip] | (src[ip + 1] << 8)
        ip += 2
        if off == 0 or off > len(out):
            raise ValueError("invalid LZ4 offset")
        mlen = (tok & 15) + 4
        if (tok & 15) == 15:
            while True:
                if ip >= n:
                    raise ValueError("truncated LZ4 match len")
                b = src[ip]
                ip += 1
                mlen += b
                if len(out) + mlen > expected_len:
                    raise ValueError("LZ4 match overflow")
                if b != 255:
                    break
        if len(out) + mlen > expected_len:
            raise ValueError("LZ4 match out of bounds")
        ref = len(out) - off
        for _ in range(mlen):
            out.append(out[ref])
            ref += 1
    if len(out) != expected_len:
        raise ValueError("LZ4 length mismatch")
    return bytes(out)


def _raw_inflate(src: bytes, expected_len: int) -> bytes:
    d = zlib.decompressobj(-15)
    out = d.decompress(src, expected_len + 1)
    if not d.eof or d.unused_data or len(out) != expected_len:
        raise ValueError("DEFLATE length or framing mismatch")
    return out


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


class CfeReader:
    """Independent decoder for Compact Field Encoding v2 (matches history_codec.c)."""
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0

    def byte(self) -> int:
        if self.pos >= len(self.data):
            raise ValueError("CFE truncated")
        b = self.data[self.pos]
        self.pos += 1
        return b

    def sbyte(self) -> int:
        b = self.byte()
        return b - 256 if b >= 128 else b

    def take(self, n: int) -> list[int]:
        if self.pos + n > len(self.data):
            raise ValueError("CFE truncated bytes")
        out = list(self.data[self.pos:self.pos + n])
        self.pos += n
        return out

    def fixed(self, code: str):
        sz = struct.calcsize("<" + code)
        if self.pos + sz > len(self.data):
            raise ValueError("CFE truncated fixed")
        val, = struct.unpack_from("<" + code, self.data, self.pos)
        self.pos += sz
        return val

    def uvar(self) -> int:
        v = 0
        shift = 0
        for i in range(10):
            b = self.byte()
            if i == 9 and b > 1:
                raise ValueError("uvar overflow")
            v |= (b & 0x7F) << shift
            if not (b & 0x80):
                return v
            shift += 7
        raise ValueError("uvar too long")

    def svar(self) -> int:
        u = self.uvar()
        return -(u >> 1) - 1 if (u & 1) else (u >> 1)

    @staticmethod
    def _i64(v: int) -> int:
        v &= 0xFFFFFFFFFFFFFFFF
        return v - (1 << 64) if v >= (1 << 63) else v

    @staticmethod
    def _u64(v: int) -> int:
        return v & 0xFFFFFFFFFFFFFFFF

    def suite(self) -> int:
        tag = self.byte()
        if tag & 0x80:
            return 0x000FAC00 | (tag & 0x7F)
        if tag == 0:
            return 0
        if tag == 1:
            return self.fixed("I")
        raise ValueError("bad suite tag")

    def sparse_u32(self, n: int) -> list[int]:
        arr = [0] * n
        nz = self.uvar()
        if nz > n:
            raise ValueError("bad sparse count")
        idx = 0
        for _ in range(nz):
            b = self.byte()
            if not (b & 0x80):
                d = b >> 4
                v = (b & 0x0F) + 1
            elif b != 0xFF:
                d = b & 0x7F
                v = self.uvar() + 1
            else:
                d = self.uvar()
                v = self.uvar() + 1
            if idx + d >= n or v > 0xFFFFFFFF:
                raise ValueError("bad sparse entry")
            idx += d
            arr[idx] = v
            idx += 1
        return arr

    def energy(self) -> dict:
        s = self.uvar()
        mn = self.svar()
        sp = self.svar()
        res = self.svar()
        mx = mn + sp
        if s > 0xFFFFFFFF or not (-32768 <= mn <= 32767) or not (-32768 <= mx <= 32767):
            raise ValueError("bad energy")
        mid = int((mn + mx) / 2)  # C trunc-toward-zero division
        pred = self._i64(s * mid)
        return dict(samples=s, sum=self._i64(pred + res), min=mn, max=mx)

    def float_metric(self, code: int):
        if code == 0:
            return None
        if code == 1:
            return 0.0
        if code == 2:
            return 1.0
        v = self.fixed("f")
        if not math.isfinite(v):
            raise ValueError("invalid metric")
        return v

    def decode_record(self, gen: int, ident: int, size: int, raw: int, t: int, codec: int, *, keep_rssi=False, predictor=None) -> dict:
        f = self.uvar()
        if f >> 26:
            raise ValueError("unknown CFE flags")
        detail = f & 3
        partial = (f >> 2) & 1
        uncertain = (f >> 3) & 1
        wall_valid = (f >> 4) & 1
        rolled = (f >> 5) & 1
        pending = (f >> 6) & 1
        bmode = (f >> 7) & 3
        wmode = (f >> 20) & 3
        if bmode > 2 or wmode > 2:
            raise ValueError("bad CFE modes")

        ts = self.svar()
        utc_us = self.fixed("q") if wall_valid else None
        boot_id = self.uvar() if bmode == 1 else (self.fixed("Q") if bmode == 2 else 0)
        session = self.uvar() if (f & (1 << 9)) else 0
        revision = self.uvar() if (f & (1 << 10)) else 0
        sequence = self.uvar() if (f & (1 << 11)) else 0
        window_id = self.uvar() if (f & (1 << 12)) else 0
        if predictor is not None:
            if bmode:
                raise ValueError("unexpected HR4 boot ID")
            boot_id, prev, dt, seq, win = predictor
            ts = self._i64(prev + dt + ts)
            sequence = self._u64(sequence + seq) if f & (1 << 11) else 0
            window_id = self._u64(window_id + win) if f & (1 << 12) else 0
            predictor[:] = boot_id, ts, self._i64(ts - prev), sequence, window_id
        capture_id = self.uvar() if (f & (1 << 13)) else 0
        delivery_window = self.uvar() if (f & (1 << 14)) else 0
        dumped = copied = payload_bytes = batch_index = batch_count = generated = 0
        if f & (1 << 15):
            bm = self.byte()
            if bm & ~0x3F:
                raise ValueError("bad batch mask")
            if bm & 1: dumped = self.uvar()
            if bm & 2: copied = self.uvar()
            if bm & 4: payload_bytes = self.uvar()
            if bm & 8: batch_index = self.uvar()
            if bm & 16: batch_count = self.uvar()
            if bm & 32: generated = self.uvar()
        length = self.uvar() if (f & (1 << 16)) else 0
        channel = self.byte() if (f & (1 << 17)) else 0
        rssi = self.sbyte() if (f & (1 << 18)) else 127
        reader = self.uvar() if (f & (1 << 19)) else 0
        windows = 0 if wmode == 0 else (1 if wmode == 1 else self.uvar())
        delivery_missing = storage_missing = 0
        if f & (1 << 22):
            delivery_missing = self.uvar()
            storage_missing = self.uvar()
        first_window = self._u64(window_id + self.svar()) if (f & (1 << 23)) else window_id
        first_sequence = self._u64(sequence + self.svar()) if (f & (1 << 24)) else sequence
        token = self.uvar() if (f & (1 << 25)) else 0
        if channel > 177:
            raise ValueError("bad channel")

        out = dict(
            version=1, generation=gen, id=ident, type=t, codec=codec, bytes=size, raw=raw,
            schema=3 if t < 9 else 1, boot_id=boot_id, session=session, revision=revision,
            timestamp_us=ts, utc_us=utc_us, sequence=sequence, window_id=window_id,
            capture_id=capture_id, delivery_window=delivery_window, dumped=dumped, copied=copied,
            payload_bytes=payload_bytes, batch_index=batch_index, batch_count=batch_count,
            generated=generated, detail=detail, partial=partial, attribution_uncertain=uncertain,
            length=length, channel=channel, rssi=rssi, reader=reader, windows=windows,
            delivery_missing=delivery_missing, storage_missing=storage_missing, rolled=rolled,
            first_window=first_window, first_sequence=first_sequence, token=token,
        )
        snap = t in (1, 3) and not reader and not sequence
        out["snapshot"] = snap
        out["snapshot_us"] = first_window if snap else None
        out["source_valid"] = bool(boot_id and (not snap or out["snapshot_us"]))
        out["rssi_valid"] = t in (0, 1, 2, 3, 4) and out["source_valid"] and rssi != 127
        if not keep_rssi and not out["rssi_valid"]:
            out["rssi"] = None
        out["provisional"] = bool(token)
        out["pending"] = pending

        if t >= 9 or rolled:
            sm = self.byte()
            if sm & ~0x0F:
                raise ValueError("bad sys mask")
            out["reason"] = self.uvar() if (sm & 1) else 0
            out["subject"] = self.uvar() if (sm & 2) else 0
            out["value"] = self.uvar() if (sm & 4) else 0
            out["end"] = self.uvar() if (sm & 8) else 0

        if not detail:
            if 6 <= t <= 8 or self.pos != len(self.data):
                raise ValueError("bad CFE body")
            return out

        out["payload"] = self._payload(t, ts, channel)
        if self.pos != len(self.data):
            raise ValueError("trailing CFE bytes")
        return out

    def _payload(self, t: int, ts: int, channel: int) -> dict:
        if t in (0, 1):
            bf = self.uvar()
            pm = self.uvar()
            if (bf >> 31) or (pm >> 27):
                raise ValueError("bad wifi flags")
            bnames = (
                "retry", "truncated", "has_load", "ht", "vht", "he", "ht_op", "vht_op", "he_op",
                "cap40", "cap80", "cap160", "wpa", "sae", "owe", "pmf", "pmf_required",
                "suites_clipped", "has_src", "has_dst", "has_bssid", "has_ssid", "hidden", "rsn",
                "privacy",
            )
            p = {k: (bf >> i) & 1 for i, k in enumerate(bnames)}
            src_eq_bssid = bool((bf >> 25) & 1)
            dst_is_bcast = bool((bf >> 26) & 1)
            bi_100 = bool((bf >> 27) & 1)
            pw_eq_c0 = bool((bf >> 28) & 1)
            gc_eq_pw = bool((bf >> 29) & 1)
            akm_eq_a0 = bool((bf >> 30) & 1)
            if p["has_src"]:
                p["src"] = self.take(6)
            if p["has_dst"]:
                p["dst"] = [255] * 6 if dst_is_bcast else self.take(6)
            if p["has_bssid"]:
                p["bssid"] = list(p["src"]) if src_eq_bssid else self.take(6)
            p["utilization"] = self.uvar() if (pm & (1 << 0)) else 0
            p["primary"] = self.uvar() if (pm & (1 << 1)) else 0
            p["center0"] = self.uvar() if (pm & (1 << 2)) else 0
            p["center1"] = self.uvar() if (pm & (1 << 3)) else 0
            p["width_mhz"] = self.uvar() if (pm & (1 << 4)) else 0
            p["multiple_bssid"] = self.uvar() if (pm & (1 << 5)) else 0
            p["stations"] = self.uvar() if (pm & (1 << 6)) else 0
            p["admission"] = self.uvar() if (pm & (1 << 7)) else 0
            p["noise"] = self.svar() if (pm & (1 << 8)) else 0
            p["secondary"] = self.uvar() if (pm & (1 << 9)) else 0
            p["signal1"] = self.uvar() if (pm & (1 << 10)) else 0
            p["signal2"] = self.uvar() if (pm & (1 << 11)) else 0
            p["type"] = self.uvar() if (pm & (1 << 12)) else 0
            p["subtype"] = self.uvar() if (pm & (1 << 13)) else 0
            p["phy"] = self.uvar() if (pm & (1 << 14)) else 0
            p["rate"] = self.uvar() if (pm & (1 << 15)) else 0
            p["beacon_interval"] = self.uvar() if (pm & (1 << 16)) else (100 if bi_100 else 0)
            p["capabilities"] = self.uvar() if (pm & (1 << 17)) else 0
            p["group_cipher"] = self.suite() if (pm & (1 << 18)) else 0
            p["pairwise"] = self.suite() if (pm & (1 << 19)) else 0
            p["akm"] = self.suite() if (pm & (1 << 20)) else 0
            if pm & (1 << 21):
                n = self.uvar()
                if n > 8:
                    raise ValueError("bad pair_count")
                p["pair_count"] = n
                p["ciphers"] = [self.suite() for _ in range(n)]
            else:
                p["pair_count"] = 0
                p["ciphers"] = []
            if pm & (1 << 22):
                n = self.uvar()
                if n > 8:
                    raise ValueError("bad akm_count")
                p["akm_count"] = n
                p["akms"] = [self.suite() for _ in range(n)]
            else:
                p["akm_count"] = 0
                p["akms"] = []
            if pw_eq_c0:
                if not p["ciphers"]:
                    raise ValueError("missing cipher0")
                p["pairwise"] = p["ciphers"][0]
            if gc_eq_pw:
                p["group_cipher"] = p["pairwise"]
            if akm_eq_a0:
                if not p["akms"]:
                    raise ValueError("missing akm0")
                p["akm"] = p["akms"][0]
            if pm & (1 << 23):
                n = self.uvar()
                if n > 32:
                    raise ValueError("bad ssid_len")
                p["ssid"] = self.take(n)
            else:
                p["ssid"] = []
            if pm & (1 << 24):
                n = self.uvar()
                if n > 32:
                    raise ValueError("bad rates_len")
                p["rates"] = self.take(n)
            else:
                p["rates"] = []
            p["country"] = self.take(3) if (pm & (1 << 25)) else [0, 0, 0]
            if pm & (1 << 26):
                n = self.uvar()
                if n > 16:
                    raise ValueError("bad vendor_len")
                p["vendor"] = self.take(n)
            else:
                p["vendor"] = []
            return p

        if t == 2:
            src = self.take(6)
            bf = self.byte()
            p = dict(
                src=src,
                phy=self.byte() if (bf & 8) else 0,
                rate=self.byte() if (bf & 16) else 0,
                first_word_invalid=bf & 1,
                raw=(bf >> 1) & 1,
                summary=(bf >> 2) & 1,
                sum_squares=self.uvar() if (bf & 32) else 0,
                iq=[],
            )
            if bf & 64:
                sz = self.uvar()
                if sz > 1024 or sz % 2 or (sz and not p["raw"]):
                    raise ValueError("invalid IQ")
                if bf & 128:
                    half = sz // 2
                    di = self.take(half)
                    dq = self.take(half)
                    iq = [0] * sz
                    pi = pq = 0
                    for k in range(half):
                        pi = (pi + di[k]) & 0xFF
                        pq = (pq + dq[k]) & 0xFF
                        iq[2 * k] = pi - 256 if pi >= 128 else pi
                        iq[2 * k + 1] = pq - 256 if pq >= 128 else pq
                    p["iq"] = iq
                else:
                    p["iq"] = [self.sbyte() for _ in range(sz)]
            return p

        if t == 3:
            addr = self.take(6)
            bf = self.uvar()
            pm = self.uvar()
            if (bf >> 10) or (pm >> 21):
                raise ValueError("bad BLE flags")
            bnames = ("extended", "response", "complete_name", "has_flags", "has_tx",
                      "has_company", "truncated", "changed")
            p = dict(addr=addr, **{k: (bf >> i) & 1 for i, k in enumerate(bnames)})
            last_eq_ts = bool((bf >> 8) & 1)
            sid_ff = bool((bf >> 9) & 1)
            p["addr_type"] = self.uvar() if (pm & (1 << 0)) else 0
            p["props"] = self.uvar() if (pm & (1 << 1)) else 0
            p["sid"] = self.uvar() if (pm & (1 << 2)) else (255 if sid_ff else 0)
            p["status"] = self.uvar() if (pm & (1 << 3)) else 0
            p["adv_type"] = self.uvar() if (pm & (1 << 4)) else 0
            p["flags"] = self.uvar() if (pm & (1 << 5)) else 0
            p["tx"] = self.svar() if (pm & (1 << 6)) else 0
            p["company"] = self.uvar() if (pm & (1 << 7)) else 0
            p["primary_phy"] = self.uvar() if (pm & (1 << 8)) else 0
            p["secondary_phy"] = self.uvar() if (pm & (1 << 9)) else 0
            p["appearances"] = self.uvar() if (pm & (1 << 10)) else 0
            p["min"] = self.svar() if (pm & (1 << 11)) else 0
            p["max"] = self.svar() if (pm & (1 << 12)) else 0
            p["first_us"] = self._i64(ts - self.svar()) if (pm & (1 << 13)) else 0
            p["last_us"] = (self._i64(ts - self.svar()) if (pm & (1 << 14))
                            else (ts if last_eq_ts else 0))
            if pm & (1 << 15):
                mid = int((p["min"] + p["max"]) / 2)
                pred = self._i64(p["appearances"] * mid)
                p["rssi_sum"] = self._i64(pred + self.svar())
            else:
                p["rssi_sum"] = 0
            for bit, key in ((16, "name"), (17, "manufacturer"), (18, "service")):
                if pm & (1 << bit):
                    n = self.uvar()
                    if n > 64:
                        raise ValueError("bad BLE len")
                    p[key] = self.take(n)
                else:
                    p[key] = []
            if pm & (1 << 19):
                cnt = self.uvar()
                if cnt > 8:
                    raise ValueError("bad uuid_count")
                uuids = []
                for _ in range(cnt):
                    n = self.uvar()
                    if n > 16:
                        raise ValueError("bad uuid_size")
                    uuids.append(self.take(n))
                p["uuid"] = uuids
            else:
                p["uuid"] = []
            if pm & (1 << 20):
                cnt = self.uvar()
                if cnt > 4:
                    raise ValueError("bad service_count")
                svs = []
                for _ in range(cnt):
                    n = self.uvar()
                    if n > 64:
                        raise ValueError("bad service_size")
                    svs.append(self.take(n))
                p["services"] = svs
            else:
                p["services"] = []
            return p

        if t == 4:
            bf = self.byte()
            pm = self.uvar()
            if (bf >> 6) or (pm >> 11):
                raise ValueError("bad 154 flags")
            bnames = ("has_seq", "has_src_pan", "has_dst_pan", "security", "ack", "compressed")
            p = {k: (bf >> i) & 1 for i, k in enumerate(bnames)}
            for i, k in enumerate(("type", "version", "seq", "src_mode", "dst_mode", "lqi",
                                   "security_control", "src_pan", "dst_pan")):
                p[k] = self.uvar() if (pm & (1 << i)) else 0
            for bit, key in ((9, "src"), (10, "dst")):
                arr = [0] * 8
                if pm & (1 << bit):
                    n = self.byte()
                    if n > 8:
                        raise ValueError("bad 154 addr")
                    arr[:n] = self.take(n)
                p[key] = arr
            return p

        if t == 5:
            return dict(dbm=self.sbyte())

        if t == 6:
            hm = self.uvar()
            if hm >> 9:
                raise ValueError("bad stats flags")
            to_eq_ts = bool((hm >> 8) & 1)
            to_us = ts if to_eq_ts else self._i64(ts - self.svar())
            from_us = self._i64(to_us - self.svar())
            p = dict(
                from_us=from_us, to_us=to_us, incomplete=hm & 1,
                mask=self.byte() if (hm & 2) else 0,
                phase=self.byte() if (hm & 4) else 0,
                unassigned=self.uvar() if (hm & 8) else 0,
                stale_callbacks=self.uvar() if (hm & 16) else 0,
                unique_bssid=self.uvar() if (hm & 32) else None,
                unique_ssid=self.uvar() if (hm & 64) else None,
                overflow=self.uvar() if (hm & 128) else 0,
            )
            rm = self.byte()
            if rm & ~0x1F:
                raise ValueError("bad radio mask")
            p["radio"] = []
            for i in range(5):
                rad = dict(listening_us=0, fragments=0, received=0, parsed=0, invalid=0,
                           filtered=0, duplicates=0, dropped=0, allocation_failures=0,
                           accepted=0, last_us=0, sum=0, min=0, max=0)
                if rm & (1 << i):
                    fm = self.uvar()
                    if fm >> 16:
                        raise ValueError("bad radio fields")
                    if fm & (1 << 0): rad["listening_us"] = self.uvar()
                    if fm & (1 << 1): rad["fragments"] = self.uvar()
                    if fm & (1 << 2): rad["received"] = self.uvar()
                    if fm & (1 << 3): rad["parsed"] = self.uvar()
                    elif fm & (1 << 14): rad["parsed"] = rad["received"]
                    if fm & (1 << 4): rad["invalid"] = self.uvar()
                    if fm & (1 << 5): rad["filtered"] = self.uvar()
                    if fm & (1 << 6): rad["duplicates"] = self.uvar()
                    if fm & (1 << 7): rad["dropped"] = self.uvar()
                    if fm & (1 << 8): rad["allocation_failures"] = self.uvar()
                    if fm & (1 << 9): rad["accepted"] = self.uvar()
                    elif fm & (1 << 15): rad["accepted"] = rad["parsed"]
                    if fm & (1 << 10): rad["last_us"] = self._i64(to_us - self.svar())
                    sum_res = self.svar() if (fm & (1 << 11)) else 0
                    if fm & (1 << 12): rad["min"] = self.sbyte()
                    if fm & (1 << 13): rad["max"] = self.sbyte()
                    if fm & (1 << 11):
                        mid = int((rad["min"] + rad["max"]) / 2)
                        pred = self._i64(rad["received"] * mid)
                        rad["sum"] = self._i64(pred + sum_res)
                p["radio"].append(rad)
            tm = self.byte()
            if tm & ~7:
                raise ValueError("bad wifi_type mask")
            p["wifi_type"] = [self.uvar() if (tm & (1 << i)) else 0 for i in range(3)]
            p["wifi_channel"] = self.sparse_u32(178)
            em = self.uvar()
            if em >> 16:
                raise ValueError("bad ed mask")
            p["ed"] = [self.energy() if (em & (1 << i))
                       else dict(samples=0, sum=0, min=0, max=0) for i in range(16)]
            return p

        if t == 7:
            return dict(phase=self.byte(), owner=self.byte(), error=self.svar())

        if t == 8:
            bf = self.uvar()
            if bf >> 12:
                raise ValueError("bad channel flags")
            proto = bf & 7
            state = (bf >> 3) & 7
            if state > 5 or proto >= 5:
                raise ValueError("bad channel enum")
            to_eq_ts = bool((bf >> 8) & 1)
            est_eq_b = bool((bf >> 9) & 1)
            est_eq_f = bool((bf >> 10) & 1)
            suc_eq_v = bool((bf >> 11) & 1)
            to_us = ts if to_eq_ts else self._i64(ts - self.svar())
            from_us = self._i64(to_us - self.svar())
            pm = self.uvar()
            if pm >> 24:
                raise ValueError("bad channel mask")
            p = dict(
                from_us=from_us, to_us=to_us,
                band=self.byte() if (pm & (1 << 0)) else 0,
                scope=self.byte() if (pm & (1 << 1)) else 0,
                histogram_db=self.byte() if (pm & (1 << 2)) else 0,
                last_success_us=self._i64(to_us - self.svar()) if (pm & (1 << 3)) else 0,
                unique_bssid=self.uvar() if (pm & (1 << 4)) else None,
                estimated_bytes=self.uvar() if (pm & (1 << 5)) else 0,
                unknown_bytes=self.uvar() if (pm & (1 << 6)) else 0,
                uncertain_us=self.uvar() if (pm & (1 << 7)) else 0,
                planned_us=self.uvar() if (pm & (1 << 8)) else 0,
                listen_us=self.uvar() if (pm & (1 << 9)) else 0,
                wait_us=self.uvar() if (pm & (1 << 10)) else 0,
                bytes=self.uvar() if (pm & (1 << 11)) else 0,
                airtime_us=self.uvar() if (pm & (1 << 12)) else 0,
                protocol=proto, state=state, channel=channel,
                visits=self.uvar() if (pm & (1 << 13)) else 0,
                successes=self.uvar() if (pm & (1 << 14)) else 0,
                failures=self.uvar() if (pm & (1 << 15)) else 0,
                frames=self.uvar() if (pm & (1 << 16)) else 0,
                invalid=self.uvar() if (pm & (1 << 17)) else 0,
                filtered=self.uvar() if (pm & (1 << 18)) else 0,
                duplicates=self.uvar() if (pm & (1 << 19)) else 0,
                dropped=self.uvar() if (pm & (1 << 20)) else 0,
                retries=self.uvar() if (pm & (1 << 21)) else 0,
                estimated=self.uvar() if (pm & (1 << 22)) else 0,
                unknown=self.uvar() if (pm & (1 << 23)) else 0,
                incomplete=(bf >> 6) & 1, unavailable=(bf >> 7) & 1,
            )
            if est_eq_b: p["estimated_bytes"] = p["bytes"]
            if suc_eq_v: p["successes"] = p["visits"]
            if est_eq_f: p["estimated"] = p["frames"]
            flat = self.sparse_u32(120)
            p["types"] = flat[0:8]
            p["subtypes"] = [flat[8:24], flat[24:40], flat[40:56]]
            p["histogram"] = flat[56:72]
            p["phy"] = flat[72:88]
            p["rates"] = flat[88:120]
            em = self.uvar()
            if em >> 16:
                raise ValueError("bad channel energy/metric mask")
            for i, k in enumerate(("rssi", "noise", "bss_load", "bss_by_ap", "lqi", "ed")):
                p[k] = self.energy() if (em & (1 << i)) else dict(samples=0, sum=0, min=0, max=0)
            for i, k in enumerate(("coverage", "frames_s", "bytes_s", "airtime_fraction",
                                   "estimate_coverage")):
                p[k] = self.float_metric((em >> (6 + 2 * i)) & 3)
            return p

        raise ValueError("unknown payload")


def _pack_energy(e: dict) -> bytes:
    return struct.pack("<Iqhh", e["samples"], e["sum"], e["min"], e["max"])


def serialize_raw(rec: dict) -> bytes:
    """Serialize normalized record dict into exact HR3 v1 raw body bytes."""
    t = rec["type"]
    out = bytearray()
    out += struct.pack("<HQIIqB",
                       rec["schema"], rec["boot_id"], rec["session"], rec["revision"],
                       rec["timestamp_us"], 1 if rec["utc_us"] is not None else 0)
    if rec["utc_us"] is not None:
        out += struct.pack("<q", rec["utc_us"])
    out += struct.pack(
        "<QQIIHHHHHHBBBHBBIIIIBQQQB",
        rec["sequence"], rec["window_id"], rec["capture_id"], rec["delivery_window"],
        rec["dumped"], rec["copied"], rec["payload_bytes"], rec["batch_index"],
        rec["batch_count"], rec["generated"],
        rec["detail"], rec["partial"], rec["attribution_uncertain"],
        rec["length"], rec["channel"], rec["rssi_raw"],
        rec["reader"], rec["windows"], rec["delivery_missing"], rec["storage_missing"],
        rec["rolled"], rec["first_window"], rec["first_sequence"], rec["token"], rec["pending"],
    )
    if t >= 9 or rec["rolled"]:
        out += struct.pack("<IIQQ", rec["reason"], rec["subject"], rec["value"], rec["end"])
    if not rec["detail"]:
        return bytes(out)
    p = rec["payload"]
    if t in (0, 1):
        for k in (
            "retry", "truncated", "has_load", "ht", "vht", "he", "ht_op", "vht_op", "he_op",
            "cap40", "cap80", "cap160", "wpa", "sae", "owe", "pmf", "pmf_required",
            "suites_clipped", "utilization", "primary", "center0", "center1", "width_mhz",
            "multiple_bssid", "pair_count", "akm_count",
        ):
            out.append(p[k])
        out += struct.pack("<HH", p["stations"], p["admission"])
        for v in p["ciphers"]:
            out += struct.pack("<I", v)
        for v in p["akms"]:
            out += struct.pack("<I", v)
        out += struct.pack("<bBIH", p["noise"], p["secondary"], p["signal1"], p["signal2"])
        for k in ("type", "subtype", "phy", "rate", "has_src", "has_dst", "has_bssid",
                  "has_ssid", "hidden", "rsn", "privacy"):
            out.append(p[k])
        if p["has_src"]:
            out += bytes(p["src"])
        if p["has_dst"]:
            out += bytes(p["dst"])
        if p["has_bssid"]:
            out += bytes(p["bssid"])
        out.append(len(p["ssid"]))
        out += bytes(p["ssid"])
        out += struct.pack("<HH", p["beacon_interval"], p["capabilities"])
        out.append(len(p["rates"]))
        out += bytes(p["rates"])
        out += bytes(p["country"])
        out.append(len(p["vendor"]))
        out += bytes(p["vendor"])
        out += struct.pack("<III", p["group_cipher"], p["pairwise"], p["akm"])
    elif t == 2:
        out += bytes(p["src"])
        out += struct.pack("<BBBBBIH", p["phy"], p["rate"], p["first_word_invalid"],
                           p["raw"], p["summary"], p["sum_squares"], len(p["iq"]))
        out += struct.pack(f"<{len(p['iq'])}b", *p["iq"])
    elif t == 3:
        out += bytes(p["addr"])
        for k in ("addr_type", "props", "sid", "status", "adv_type", "flags", "extended",
                  "response", "complete_name", "has_flags", "has_tx", "has_company",
                  "truncated", "changed"):
            out.append(p[k])
        out += struct.pack("<bH", p["tx"], p["company"])
        for k in ("name", "manufacturer", "service"):
            out.append(len(p[k]))
            out += bytes(p[k])
        out.append(len(p["uuid"]))
        for u in p["uuid"]:
            out.append(len(u))
            out += bytes(u)
        out += struct.pack("<qBB", p["first_us"], p["primary_phy"], p["secondary_phy"])
        out.append(len(p["services"]))
        for sv in p["services"]:
            out.append(len(sv))
            out += bytes(sv)
        out += struct.pack("<Iqqbb", p["appearances"], p["rssi_sum"], p["last_us"],
                           p["min"], p["max"])
    elif t == 4:
        for k in ("type", "version", "seq", "src_mode", "dst_mode", "lqi", "security_control",
                  "has_seq", "has_src_pan", "has_dst_pan", "security", "ack", "compressed"):
            out.append(p[k])
        out += bytes(p["src"]) + bytes(p["dst"])
        out += struct.pack("<HH", p["src_pan"], p["dst_pan"])
    elif t == 5:
        out += struct.pack("<b", p["dbm"])
    elif t == 6:
        out += struct.pack("<qqBBBII", p["from_us"], p["to_us"], p["incomplete"],
                           p["mask"], p["phase"], p["unassigned"], p["stale_callbacks"])
        for rad in p["radio"]:
            out += struct.pack("<Q", rad["listening_us"])
            out += struct.pack(
                "<IIIIIIIIIqqbb",
                rad["fragments"], rad["received"], rad["parsed"], rad["invalid"],
                rad["filtered"], rad["duplicates"], rad["dropped"], rad["allocation_failures"],
                rad["accepted"], rad["last_us"], rad["sum"], rad["min"], rad["max"],
            )
        out += struct.pack("<3I", *p["wifi_type"])
        out += struct.pack("<178I", *p["wifi_channel"])
        out += struct.pack("<III",
                           0xffffffff if p["unique_bssid"] is None else p["unique_bssid"],
                           0xffffffff if p["unique_ssid"] is None else p["unique_ssid"],
                           p["overflow"])
        for ed in p["ed"]:
            out += _pack_energy(ed)
    elif t == 7:
        out += struct.pack("<BBi", p["phase"], p["owner"], p["error"])
    elif t == 8:
        out += struct.pack(
            "<qqqQQQQQQQQBBBBBBIIIIIIIIIIII",
            p["from_us"], p["to_us"], p["last_success_us"],
            p["estimated_bytes"], p["unknown_bytes"], p["uncertain_us"], p["planned_us"],
            p["listen_us"], p["wait_us"], p["bytes"], p["airtime_us"],
            p["protocol"], p["state"], p["band"], p["channel"], p["scope"], p["histogram_db"],
            p["visits"], p["successes"], p["failures"], p["frames"], p["invalid"],
            p["filtered"], p["duplicates"], p["dropped"], p["retries"],
            0xffffffff if p["unique_bssid"] is None else p["unique_bssid"],
            p["estimated"], p["unknown"],
        )
        out += struct.pack("<8I", *p["types"])
        for sub in p["subtypes"]:
            out += struct.pack("<16I", *sub)
        out += struct.pack("<16I", *p["histogram"])
        out += struct.pack("<16I", *p["phy"])
        out += struct.pack("<32I", *p["rates"])
        for k in ("rssi", "noise", "bss_load", "bss_by_ap", "lqi", "ed"):
            out += _pack_energy(p[k])
        out += struct.pack("<BB", p["incomplete"], p["unavailable"])
        for k in ("coverage", "frames_s", "bytes_s", "airtime_fraction", "estimate_coverage"):
            v = p[k]
            if v is None:
                out.append(0)
            else:
                out.append(1)
                out += struct.pack("<f", v)
    return bytes(out)


def _checked_cfe(cfe, gen, ident, size, raw, t, codec):
    record = CfeReader(cfe).decode_record(gen, ident, size, raw, t, codec)
    try:
        canonical = serialize_raw(dict(record, rssi_raw=(record["rssi"] or 0) & 255))
    except (OverflowError, struct.error) as exc:
        raise ValueError("CFE field out of range") from exc
    if len(canonical) != raw:
        raise ValueError("CFE raw length mismatch")
    return record


def decode(data):
    magic, gen, ident, size, raw, t, codec, reserved, crc = struct.unpack_from("<4sQQHHBBHI", data)
    if (magic != b"HR3\x01" or reserved or size + 32 != len(data) or len(data) > 2048
            or raw == 0 or raw > 2016 or t >= 12 or codec >= 6):
        raise ValueError("unsupported header")
    if zlib.crc32(data[:28] + bytes(4) + data[32:]) != crc:
        raise ValueError("CRC mismatch")

    body = data[32:]
    if codec == 2:
        return _checked_cfe(body, gen, ident, size, raw, t, codec)
    if codec in (3, 4):
        hr = CfeReader(body)
        cfe_len = hr.uvar()
        if cfe_len == 0 or cfe_len > 2016 or hr.pos >= len(body):
            raise ValueError("bad CFE compressed header")
        comp = body[hr.pos:]
        cfe = _lz4_decompress(comp, cfe_len) if codec == 3 else _raw_inflate(comp, cfe_len)
        return _checked_cfe(cfe, gen, ident, size, raw, t, codec)

    if codec == 5:
        payload = _raw_inflate(body, raw)
    else:
        payload = bytearray()
        source = iter(body)
        for byte in source:
            if byte == 0 and codec == 1:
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


def decode_block(data):
    """Decode one physical HR4 unit, including padding, COM1 and live mask."""
    if len(data) < 64 or len(data) > 4096:
        raise ValueError("bad block span")
    magic, gen, first, size, length, t, method, count, version, crc = struct.unpack_from(
        "<4sQQHHBBBBI", data)
    end = 32 + size
    if (magic != b"HR4\1" or not gen or not first or first + count > 1 << 64 or
            t >= 12 or method > 2 or not 1 <= count <= 32 or version != 1 or
            not 8 <= length <= 16384 or len(data) != max(64, ((end + 3) & ~3) + 8) or
            data[-8:-4] != b"COM1" or zlib.crc32(data[:28] + bytes(4) + data[32:end]) != crc):
        raise ValueError("invalid HR4 header, CRC or commit")
    mask = int.from_bytes(data[-4:], "little")
    body = data[32:end]
    if method:
        body = (_lz4_decompress if method == 1 else _raw_inflate)(body, length)
    if len(body) != length:
        raise ValueError("HR4 length")
    predictor = [int.from_bytes(body[:8], "little"), 0, 0, 0, 0]
    pos, result = 8, []
    for i in range(count):
        n = int.from_bytes(body[pos:pos+2], "little")
        pos += 2
        if not 0 < n <= 2016 or pos + n > length:
            raise ValueError("HR4 row size")
        row = CfeReader(body[pos:pos+n]).decode_record(
            gen, first+i, size // count + (i < size % count), 0, t, method+2,
            predictor=predictor)
        if row["token"] or row["pending"] or row["rolled"]:
            raise ValueError("invalid HR4 flags")
        raw = len(serialize_raw(dict(row, rssi_raw=(row["rssi"] or 0) & 255)))
        if raw > 2016:
            raise ValueError("oversize HR4 row")
        row["raw"] = raw
        if mask & (1 << i):
            result.append(row)
        pos += n
    if pos != length:
        raise ValueError("trailing HR4 bytes")
    return result


def data_pages(stream):
    """Read clean data sectors in physical order, without the HM3 control area."""
    while page := stream.read(4096):
        if len(page) != 4096:
            raise ValueError("short sector")
        pos = 0
        while pos < 4096 and page[pos:] != b"\xff" * (4096 - pos):
            n = 32 + int.from_bytes(page[pos+20:pos+22], "little")
            span = ((n + 3) & ~3) + 8
            hr4 = page[pos:pos+4] == b"HR4\1"
            if hr4:
                span = max(64, span)
            block = page[pos:pos+span]
            if len(block) != span or block[-8:-4] != b"COM1":
                raise ValueError("missing commit")
            if hr4:
                yield from decode_block(block)
            elif block[-4:] != bytes(4):
                yield decode(block[:n])
            pos += span


def partition_records(stream):
    """Decode a clean, remounted partition. Refuse ambiguous recovery states."""
    stream.seek(0, 2)
    if stream.tell() != 0x7e0000:
        raise ValueError("expected the 0x7e0000 history partition")
    stream.seek(0)
    latest, generation, control = 0, None, None
    for _ in range(256):
        page = stream.read(256)
        if page == b"\xff" * 256:
            continue
        crc, word = struct.unpack_from("<II", page, 248)
        if (page[:4] not in (b"HM3\1", b"HM3\2") or zlib.crc32(page[:248]) != crc or
                (word | 0x42) not in (0x314d4f43, 0x314d4f42)):
            raise ValueError("control damage or interrupted write, remount in firmware first")
        gen, serial = struct.unpack_from("<QQ", page, 4)
        if not gen or not serial or generation not in (None, gen):
            raise ValueError("invalid generation")
        generation = gen
        if serial > latest:
            latest, control = serial, page
    if control is None:
        raise ValueError("no committed control snapshot")
    word, = struct.unpack_from("<I", control, 252)
    retiring = int.from_bytes(control[188:192], "little") if control[3] == 2 else 0
    if (word & 0x42) == 0x40 or (retiring and word & 1):
        raise ValueError("pending retirement or rotation, remount in firmware first")
    locks = [struct.unpack_from("<QQ", control, 60 + 16*i) for i in range(8)]
    ack = struct.unpack_from("<QQQQ", control, 28)
    for record in data_pages(stream):
        ident = record["id"]
        if not ident or record["generation"] != generation or record["pending"] or record["token"]:
            raise ValueError("invalid persistent identity")
        record["protected"] = any(lo <= ident <= hi for lo, hi in locks)
        record["acked_by"] = [i for i, through in enumerate(ack) if through >= ident]
        yield record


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
    parser.add_argument("--data-pages", action="store_true",
                        help="clean physical data sectors (skip the 64 KiB control area)")
    parser.add_argument("--partition", action="store_true", help="clean, remounted history partition")
    args = parser.parse_args()
    with open(args.file, "rb") as stream:
        if args.partition:
            rows = partition_records(stream)
        elif args.data_pages:
            rows = data_pages(stream)
        elif args.log:
            rows = (decode(bytes.fromhex(m[1].decode())) for line in stream
                    if (m := re.search(rb"PR3 SAMPLE ([a-f0-9]+)", line)))
        else:
            rows = records(stream)
        for row in rows:
            print(json.dumps(row, allow_nan=False, separators=(",", ":")))
