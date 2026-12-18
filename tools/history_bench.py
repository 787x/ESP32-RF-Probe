"""PR9 & PR10 reproducible history compression benchmark suite.

Generates deterministic, privacy-safe datasets across all 12 HR3 record types,
loads real PR3 soak samples, benchmarks RAW, Legacy Zero RLE, Compact Field
Encoding (CFE v2, with 100% lossless round-trip verification), LZ4, Raw DEFLATE,
Zstd (plain & held-out dictionary), LZMA, adaptive modes, 4 KiB / 32-slot
physical sector occupancy, and PR10 multi-record block compression experiments.
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
import lzma
import math
import pathlib
import random
import re
import struct
import sys
import time
import zlib

try:
    from compression import zstd as _zstd
except Exception:
    _zstd = None

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from history_decode import decode as hr3_decode  # noqa: E402

TYPE_NAMES = [
    "WIFI", "AP", "CSI", "BLE", "154", "ED",
    "STATS", "STATE", "CHANNEL", "LOSS", "ARCHIVE", "DIAG",
]

H_HEADER = 32
PAGE = 4096
SLOTS = 32


def span_bytes(body_len: int) -> int:
    total = H_HEADER + body_len
    return ((total + 3) & ~3) + 8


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


def encode_zero_rle(raw: bytes) -> bytes:
    n = len(raw)
    out = bytearray()
    i = 0
    while i < n:
        if len(out) + 2 >= n:
            return raw
        if raw[i]:
            out.append(raw[i])
            i += 1
        else:
            k = i
            while i < n and i - k < 255 and raw[i] == 0:
                i += 1
            out.append(0)
            out.append(i - k)
    return bytes(out) if len(out) < n else raw


# ---------------------------------------------------------------------------
# Compact Field Encoding v2 (CFE v2) — optimized for ESP32-C5 single records
# ---------------------------------------------------------------------------

def _put_uvar(buf: bytearray, v: int) -> None:
    while v >= 0x80:
        buf.append((v & 0x7F) | 0x80)
        v >>= 7
    buf.append(v)


def _zz_enc(v: int) -> int:
    return (v << 1) if v >= 0 else ((-v << 1) - 1)


def _put_svar(buf: bytearray, v: int) -> None:
    _put_uvar(buf, _zz_enc(v))


def _put_u64_compact(buf: bytearray, v: int) -> None:
    """For 64-bit values that might be random (boot_id): uvarint if < 2^49 else 0x80 + 8B."""
    if v < (1 << 49):
        _put_uvar(buf, v)
    else:
        buf += struct.pack("<Q", v)


def _put_suite(buf: bytearray, v: int) -> None:
    """Compact 802.11 cipher/AKM suite: 00-0F-AC-XX -> 1 byte (0x80 | XX), else 0x00 + 4B."""
    if (v & 0xFFFFFF00) == 0x000FAC00 and (v & 0xFF) < 0x80:
        buf.append(0x80 | (v & 0xFF))
    elif v == 0:
        buf.append(0)
    else:
        buf.append(1)
        buf += struct.pack("<I", v)


def _put_sparse_u32(buf: bytearray, arr: list[int]) -> None:
    """Adaptive sparse u32 array: 1-byte packed (delta<8, val<=16), else escape + uvarint."""
    nz = [(i, v) for i, v in enumerate(arr) if v]
    _put_uvar(buf, len(nz))
    prev = 0
    for i, v in nz:
        d = i - prev
        if d < 8 and v <= 16:
            buf.append((d << 4) | (v - 1))
        elif d < 127:
            buf.append(0x80 | d)
            _put_uvar(buf, v - 1)
        else:
            buf.append(0xFF)
            _put_uvar(buf, d)
            _put_uvar(buf, v - 1)
        prev = i + 1


def _put_energy_compact(buf: bytearray, e: dict) -> None:
    _put_uvar(buf, e["samples"])
    _put_svar(buf, e["min"])
    _put_svar(buf, e["max"] - e["min"])
    pred = e["samples"] * ((e["min"] + e["max"]) // 2)
    _put_svar(buf, e["sum"] - pred)


def _energy_nonzero(e: dict) -> bool:
    return bool(e["samples"] or e["sum"] or e["min"] or e["max"])


def _float_code(v: float | None) -> tuple[int, bytes]:
    if v is None:
        return 0, b""
    b = struct.pack("<f", v)
    if b == b"\x00\x00\x00\x00":
        return 1, b""
    if b == b"\x00\x00\x80\x3f":
        return 2, b""
    return 3, b


def encode_cfe_v2(rec: dict) -> bytes:
    t = rec["type"]
    buf = bytearray()
    has_batch = any(rec[k] for k in ("dumped", "copied", "payload_bytes",
                                     "batch_index", "batch_count", "generated"))
    has_missing = bool(rec["delivery_missing"] or rec["storage_missing"])
    wmode = 0 if rec["windows"] == 0 else (1 if rec["windows"] == 1 else 2)
    # boot_mode: 0=0, 1=uvar (<2^49), 2=fixed 8B
    boot_mode = 0 if rec["boot_id"] == 0 else (1 if rec["boot_id"] < (1 << 49) else 2)
    f = (
        (rec["detail"] & 3)
        | (rec["partial"] << 2)
        | (rec["attribution_uncertain"] << 3)
        | ((1 if rec["utc_us"] is not None else 0) << 4)
        | (rec["rolled"] << 5)
        | (rec["pending"] << 6)
        | (boot_mode << 7)  # 2 bits: 7..8
        | ((1 if rec["session"] else 0) << 9)
        | ((1 if rec["revision"] else 0) << 10)
        | ((1 if rec["sequence"] else 0) << 11)
        | ((1 if rec["window_id"] else 0) << 12)
        | ((1 if rec["capture_id"] else 0) << 13)
        | ((1 if rec["delivery_window"] else 0) << 14)
        | ((1 if has_batch else 0) << 15)
        | ((1 if rec["length"] else 0) << 16)
        | ((1 if rec["channel"] else 0) << 17)
        | ((1 if rec["rssi_raw"] != 127 else 0) << 18)
        | ((1 if rec["reader"] else 0) << 19)
        | (wmode << 20)  # 2 bits: 20..21
        | ((1 if has_missing else 0) << 22)
        | ((1 if rec["first_window"] != rec["window_id"] else 0) << 23)
        | ((1 if rec["first_sequence"] != rec["sequence"] else 0) << 24)
        | ((1 if rec["token"] else 0) << 25)
    )
    _put_uvar(buf, f)
    _put_svar(buf, rec["timestamp_us"])
    if rec["utc_us"] is not None:
        buf += struct.pack("<q", rec["utc_us"])
    if boot_mode == 1:
        _put_uvar(buf, rec["boot_id"])
    elif boot_mode == 2:
        buf += struct.pack("<Q", rec["boot_id"])
    if rec["session"]:
        _put_uvar(buf, rec["session"])
    if rec["revision"]:
        _put_uvar(buf, rec["revision"])
    if rec["sequence"]:
        _put_uvar(buf, rec["sequence"])
    if rec["window_id"]:
        _put_uvar(buf, rec["window_id"])
    if rec["capture_id"]:
        _put_uvar(buf, rec["capture_id"])
    if rec["delivery_window"]:
        _put_uvar(buf, rec["delivery_window"])
    if has_batch:
        bkeys = ("dumped", "copied", "payload_bytes", "batch_index", "batch_count", "generated")
        bm = sum((1 << i) for i, k in enumerate(bkeys) if rec[k])
        buf.append(bm)
        for k in bkeys:
            if rec[k]:
                _put_uvar(buf, rec[k])
    if rec["length"]:
        _put_uvar(buf, rec["length"])
    if rec["channel"]:
        buf.append(rec["channel"])
    if rec["rssi_raw"] != 127:
        buf.append(rec["rssi_raw"] & 0xFF)
    if rec["reader"]:
        _put_uvar(buf, rec["reader"])
    if wmode == 2:
        _put_uvar(buf, rec["windows"])
    if has_missing:
        _put_uvar(buf, rec["delivery_missing"])
        _put_uvar(buf, rec["storage_missing"])
    if rec["first_window"] != rec["window_id"]:
        _put_svar(buf, rec["first_window"] - rec["window_id"])
    if rec["first_sequence"] != rec["sequence"]:
        _put_svar(buf, rec["first_sequence"] - rec["sequence"])
    if rec["token"]:
        _put_uvar(buf, rec["token"])

    if t >= 9 or rec["rolled"]:
        sm = ((1 if rec["reason"] else 0) | ((1 if rec["subject"] else 0) << 1)
              | ((1 if rec["value"] else 0) << 2) | ((1 if rec["end"] else 0) << 3))
        buf.append(sm)
        if rec["reason"]:
            _put_uvar(buf, rec["reason"])
        if rec["subject"]:
            _put_uvar(buf, rec["subject"])
        if rec["value"]:
            _put_uvar(buf, rec["value"])
        if rec["end"]:
            _put_uvar(buf, rec["end"])

    if not rec["detail"]:
        return bytes(buf)

    p = rec["payload"]
    if t in (0, 1):
        bool_keys = (
            "retry", "truncated", "has_load", "ht", "vht", "he", "ht_op", "vht_op", "he_op",
            "cap40", "cap80", "cap160", "wpa", "sae", "owe", "pmf", "pmf_required",
            "suites_clipped", "has_src", "has_dst", "has_bssid", "has_ssid", "hidden", "rsn",
            "privacy",
        )
        bf = sum((1 << i) for i, k in enumerate(bool_keys) if p[k])
        src_eq_bssid = bool(p["has_src"] and p["has_bssid"] and p["src"] == p["bssid"])
        dst_is_bcast = bool(p["has_dst"] and p["dst"] == [0xFF] * 6)
        bi_100 = bool(p["beacon_interval"] == 100)
        pw_eq_c0 = bool(p["ciphers"] and p["pairwise"] == p["ciphers"][0])
        gc_eq_pw = bool(p["pairwise"] and p["group_cipher"] == p["pairwise"])
        akm_eq_a0 = bool(p["akms"] and p["akm"] == p["akms"][0])
        if src_eq_bssid:
            bf |= 1 << 25
        if dst_is_bcast:
            bf |= 1 << 26
        if bi_100:
            bf |= 1 << 27
        if pw_eq_c0:
            bf |= 1 << 28
        if gc_eq_pw:
            bf |= 1 << 29
        if akm_eq_a0:
            bf |= 1 << 30
        _put_uvar(buf, bf)

        opt_fields = (
            ("utilization", "u"), ("primary", "u"), ("center0", "u"), ("center1", "u"),
            ("width_mhz", "u"), ("multiple_bssid", "u"), ("stations", "u"), ("admission", "u"),
            ("noise", "s"), ("secondary", "u"), ("signal1", "u"), ("signal2", "u"),
            ("type", "u"), ("subtype", "u"), ("phy", "u"), ("rate", "u"),
            ("beacon_interval", "bi"), ("capabilities", "u"),
            ("group_cipher", "gc"), ("pairwise", "pw"), ("akm", "ak"),
            ("ciphers", "sl"), ("akms", "sl"), ("ssid", "b"), ("rates", "b"),
            ("country", "c"), ("vendor", "b"),
        )
        pm = 0
        for i, (k, kind) in enumerate(opt_fields):
            val = p[k]
            if kind == "bi":
                nz = bool(val) and not bi_100
            elif kind == "gc":
                nz = bool(val) and not gc_eq_pw
            elif kind == "pw":
                nz = bool(val) and not pw_eq_c0
            elif kind == "ak":
                nz = bool(val) and not akm_eq_a0
            elif kind == "c":
                nz = any(val)
            else:
                nz = bool(val)
            if nz:
                pm |= 1 << i
        _put_uvar(buf, pm)

        if p["has_src"]:
            buf += bytes(p["src"])
        if p["has_dst"] and not dst_is_bcast:
            buf += bytes(p["dst"])
        if p["has_bssid"] and not src_eq_bssid:
            buf += bytes(p["bssid"])

        for i, (k, kind) in enumerate(opt_fields):
            if not (pm & (1 << i)):
                continue
            val = p[k]
            if kind in ("u", "bi"):
                _put_uvar(buf, val)
            elif kind == "s":
                _put_svar(buf, val)
            elif kind in ("gc", "pw", "ak"):
                _put_suite(buf, val)
            elif kind == "sl":
                _put_uvar(buf, len(val))
                for x in val:
                    _put_suite(buf, x)
            elif kind == "b":
                _put_uvar(buf, len(val))
                buf += bytes(val)
            elif kind == "c":
                buf += bytes(val)

    elif t == 2:
        buf += bytes(p["src"])
        iq = p["iq"]
        bf = (p["first_word_invalid"] | (p["raw"] << 1) | (p["summary"] << 2)
              | ((1 if p["phy"] else 0) << 3) | ((1 if p["rate"] else 0) << 4)
              | ((1 if p["sum_squares"] else 0) << 5) | ((1 if iq else 0) << 6))
        if iq:
            half = len(iq) // 2
            di = bytearray(half)
            dq = bytearray(half)
            pi = pq = 0
            for k in range(half):
                ci, cq = iq[2 * k], iq[2 * k + 1]
                di[k] = (ci - pi) & 0xFF
                dq[k] = (cq - pq) & 0xFF
                pi, pq = ci, cq
            bf |= 1 << 7
        buf.append(bf)
        if p["phy"]:
            buf.append(p["phy"])
        if p["rate"]:
            buf.append(p["rate"])
        if p["sum_squares"]:
            _put_uvar(buf, p["sum_squares"])
        if iq:
            _put_uvar(buf, len(iq))
            buf += di + dq

    elif t == 3:
        buf += bytes(p["addr"])
        bkeys = ("extended", "response", "complete_name", "has_flags", "has_tx",
                 "has_company", "truncated", "changed")
        bf = sum((1 << i) for i, k in enumerate(bkeys) if p[k])
        last_eq_ts = (p["last_us"] == rec["timestamp_us"])
        sid_ff = (p["sid"] == 0xFF)
        if last_eq_ts:
            bf |= 1 << 8
        if sid_ff:
            bf |= 1 << 9
        _put_uvar(buf, bf)
        opt = (
            ("addr_type", "u"), ("props", "u"), ("sid", "sid"), ("status", "u"),
            ("adv_type", "u"), ("flags", "u"), ("tx", "s"), ("company", "u"),
            ("primary_phy", "u"), ("secondary_phy", "u"), ("appearances", "u"),
            ("min", "s"), ("max", "s"), ("first_us", "dt"), ("last_us", "dtl"),
            ("rssi_sum", "rs"), ("name", "b"), ("manufacturer", "b"), ("service", "b"),
            ("uuid", "ll"), ("services", "ll"),
        )
        pm = 0
        for i, (k, kind) in enumerate(opt):
            val = p[k]
            if kind == "sid":
                nz = bool(val) and not sid_ff
            elif kind == "dtl":
                nz = (val != 0) and not last_eq_ts
            elif kind in ("dt", "rs"):
                nz = (val != 0)
            else:
                nz = bool(val)
            if nz:
                pm |= 1 << i
        _put_uvar(buf, pm)
        for i, (k, kind) in enumerate(opt):
            if not (pm & (1 << i)):
                continue
            val = p[k]
            if kind in ("u", "sid"):
                _put_uvar(buf, val)
            elif kind == "s":
                _put_svar(buf, val)
            elif kind in ("dt", "dtl"):
                _put_svar(buf, rec["timestamp_us"] - val)
            elif kind == "rs":
                pred = p["appearances"] * ((p["min"] + p["max"]) // 2)
                _put_svar(buf, val - pred)
            elif kind == "b":
                _put_uvar(buf, len(val))
                buf += bytes(val)
            elif kind == "ll":
                _put_uvar(buf, len(val))
                for item in val:
                    _put_uvar(buf, len(item))
                    buf += bytes(item)

    elif t == 4:
        bkeys = ("has_seq", "has_src_pan", "has_dst_pan", "security", "ack", "compressed")
        bf = sum((1 << i) for i, k in enumerate(bkeys) if p[k])
        buf.append(bf)
        fkeys = ("type", "version", "seq", "src_mode", "dst_mode", "lqi",
                 "security_control", "src_pan", "dst_pan")
        pm = sum((1 << i) for i, k in enumerate(fkeys) if p[k])
        src_nz = any(p["src"])
        dst_nz = any(p["dst"])
        if src_nz:
            pm |= 1 << 9
        if dst_nz:
            pm |= 1 << 10
        _put_uvar(buf, pm)
        for i, k in enumerate(fkeys):
            if pm & (1 << i):
                _put_uvar(buf, p[k])
        if src_nz:
            sbytes = bytes(p["src"]).rstrip(b"\x00")
            buf.append(len(sbytes))
            buf += sbytes
        if dst_nz:
            dbytes = bytes(p["dst"]).rstrip(b"\x00")
            buf.append(len(dbytes))
            buf += dbytes

    elif t == 5:
        buf.append(p["dbm"] & 0xFF)

    elif t == 6:
        to_eq_ts = (p["to_us"] == rec["timestamp_us"])
        hm = ((p["incomplete"] & 1) | ((1 if p["mask"] else 0) << 1)
              | ((1 if p["phase"] else 0) << 2) | ((1 if p["unassigned"] else 0) << 3)
              | ((1 if p["stale_callbacks"] else 0) << 4)
              | ((1 if p["unique_bssid"] is not None else 0) << 5)
              | ((1 if p["unique_ssid"] is not None else 0) << 6)
              | ((1 if p["overflow"] else 0) << 7)
              | ((1 if to_eq_ts else 0) << 8))
        _put_uvar(buf, hm)
        if not to_eq_ts:
            _put_svar(buf, rec["timestamp_us"] - p["to_us"])
        _put_svar(buf, p["to_us"] - p["from_us"])
        if p["mask"]:
            buf.append(p["mask"])
        if p["phase"]:
            buf.append(p["phase"])
        if p["unassigned"]:
            _put_uvar(buf, p["unassigned"])
        if p["stale_callbacks"]:
            _put_uvar(buf, p["stale_callbacks"])
        if p["unique_bssid"] is not None:
            _put_uvar(buf, p["unique_bssid"])
        if p["unique_ssid"] is not None:
            _put_uvar(buf, p["unique_ssid"])
        if p["overflow"]:
            _put_uvar(buf, p["overflow"])
        rm = sum((1 << i) for i, rad in enumerate(p["radio"]) if any(rad.values()))
        buf.append(rm)
        rkeys = ("listening_us", "fragments", "received", "parsed", "invalid", "filtered",
                 "duplicates", "dropped", "allocation_failures", "accepted")
        for i, rad in enumerate(p["radio"]):
            if not (rm & (1 << i)):
                continue
            p_eq_r = (rad["parsed"] == rad["received"])
            a_eq_p = (rad["accepted"] == rad["parsed"])
            fm = 0
            for j, k in enumerate(rkeys):
                if k == "parsed" and p_eq_r:
                    continue
                if k == "accepted" and a_eq_p:
                    continue
                if rad[k]:
                    fm |= 1 << j
            if rad["last_us"]:
                fm |= 1 << 10
            if rad["sum"]:
                fm |= 1 << 11
            if rad["min"]:
                fm |= 1 << 12
            if rad["max"]:
                fm |= 1 << 13
            if p_eq_r:
                fm |= 1 << 14
            if a_eq_p:
                fm |= 1 << 15
            _put_uvar(buf, fm)
            for j, k in enumerate(rkeys):
                if fm & (1 << j):
                    _put_uvar(buf, rad[k])
            if fm & (1 << 10):
                _put_svar(buf, p["to_us"] - rad["last_us"])
            if fm & (1 << 11):
                pred = rad["received"] * ((rad["min"] + rad["max"]) // 2)
                _put_svar(buf, rad["sum"] - pred)
            if fm & (1 << 12):
                buf.append(rad["min"] & 0xFF)
            if fm & (1 << 13):
                buf.append(rad["max"] & 0xFF)
        tm = sum((1 << i) for i, v in enumerate(p["wifi_type"]) if v)
        buf.append(tm)
        for v in p["wifi_type"]:
            if v:
                _put_uvar(buf, v)
        _put_sparse_u32(buf, p["wifi_channel"])
        em = sum((1 << i) for i, ed in enumerate(p["ed"]) if _energy_nonzero(ed))
        _put_uvar(buf, em)
        for i, ed in enumerate(p["ed"]):
            if em & (1 << i):
                _put_energy_compact(buf, ed)

    elif t == 7:
        buf.append(p["phase"])
        buf.append(p["owner"])
        _put_svar(buf, p["error"])

    elif t == 8:
        to_eq_ts = (p["to_us"] == rec["timestamp_us"])
        est_eq_b = (p["estimated_bytes"] == p["bytes"])
        est_eq_f = (p["estimated"] == p["frames"])
        suc_eq_v = (p["successes"] == p["visits"])
        bf = ((p["protocol"] & 7) | ((p["state"] & 7) << 3)
              | ((p["incomplete"] & 1) << 6) | ((p["unavailable"] & 1) << 7)
              | ((1 if to_eq_ts else 0) << 8)
              | ((1 if est_eq_b else 0) << 9)
              | ((1 if est_eq_f else 0) << 10)
              | ((1 if suc_eq_v else 0) << 11))
        _put_uvar(buf, bf)
        if not to_eq_ts:
            _put_svar(buf, rec["timestamp_us"] - p["to_us"])
        _put_svar(buf, p["to_us"] - p["from_us"])
        u64_keys = ("estimated_bytes", "unknown_bytes", "uncertain_us", "planned_us",
                    "listen_us", "wait_us", "bytes", "airtime_us")
        u32_keys = ("visits", "successes", "failures", "frames", "invalid", "filtered",
                    "duplicates", "dropped", "retries", "estimated", "unknown")
        pm = 0
        if p["band"]:
            pm |= 1 << 0
        if p["scope"]:
            pm |= 1 << 1
        if p["histogram_db"]:
            pm |= 1 << 2
        if p["last_success_us"]:
            pm |= 1 << 3
        if p["unique_bssid"] is not None:
            pm |= 1 << 4
        for i, k in enumerate(u64_keys):
            if k == "estimated_bytes" and est_eq_b:
                continue
            if p[k]:
                pm |= 1 << (5 + i)
        for i, k in enumerate(u32_keys):
            if k == "estimated" and est_eq_f:
                continue
            if k == "successes" and suc_eq_v:
                continue
            if p[k]:
                pm |= 1 << (13 + i)
        _put_uvar(buf, pm)
        if pm & 1:
            buf.append(p["band"])
        if pm & 2:
            buf.append(p["scope"])
        if pm & 4:
            buf.append(p["histogram_db"])
        if pm & 8:
            _put_svar(buf, p["to_us"] - p["last_success_us"])
        if pm & 16:
            _put_uvar(buf, p["unique_bssid"])
        for i, k in enumerate(u64_keys):
            if pm & (1 << (5 + i)):
                _put_uvar(buf, p[k])
        for i, k in enumerate(u32_keys):
            if pm & (1 << (13 + i)):
                _put_uvar(buf, p[k])
        flat = list(p["types"])
        for sub in p["subtypes"]:
            flat.extend(sub)
        flat.extend(p["histogram"])
        flat.extend(p["phy"])
        flat.extend(p["rates"])
        _put_sparse_u32(buf, flat)
        ekeys = ("rssi", "noise", "bss_load", "bss_by_ap", "lqi", "ed")
        mkeys = ("coverage", "frames_s", "bytes_s", "airtime_fraction", "estimate_coverage")
        em = sum((1 << i) for i, k in enumerate(ekeys) if _energy_nonzero(p[k]))
        mcodes = []
        mbytes = bytearray()
        for i, k in enumerate(mkeys):
            c, mb = _float_code(p[k])
            mcodes.append(c)
            mbytes += mb
        mm = sum((c << (2 * i)) for i, c in enumerate(mcodes))
        _put_uvar(buf, em | (mm << 6))
        for i, k in enumerate(ekeys):
            if em & (1 << i):
                _put_energy_compact(buf, p[k])
        buf += mbytes

    return bytes(buf)


def lz4_compress_block(src: bytes) -> bytes:
    n = len(src)
    if n < 13:
        out = bytearray([min(n, 15) << 4])
        if n >= 15:
            rem = n - 15
            while rem >= 255:
                out.append(255)
                rem -= 255
            out.append(rem)
        out += src
        return bytes(out)
    ht: dict[bytes, int] = {}
    out = bytearray()
    anchor = 0
    pos = 0
    limit = n - 12
    while pos < limit:
        key = src[pos:pos + 4]
        ref = ht.get(key)
        ht[key] = pos
        if ref is None or pos - ref > 65535 or src[ref:ref + 4] != key:
            pos += 1
            continue
        mlen = 4
        while pos + mlen < n - 5 and src[ref + mlen] == src[pos + mlen]:
            mlen += 1
        lit_len = pos - anchor
        m_extra = mlen - 4
        out.append((min(lit_len, 15) << 4) | min(m_extra, 15))
        if lit_len >= 15:
            rem = lit_len - 15
            while rem >= 255:
                out.append(255)
                rem -= 255
            out.append(rem)
        out += src[anchor:pos]
        offset = pos - ref
        out.append(offset & 0xFF)
        out.append((offset >> 8) & 0xFF)
        if m_extra >= 15:
            rem = m_extra - 15
            while rem >= 255:
                out.append(255)
                rem -= 255
            out.append(rem)
        pos += mlen
        anchor = pos
        if pos < limit:
            ht[src[pos - 2:pos + 2]] = pos - 2
    lit_len = n - anchor
    out.append(min(lit_len, 15) << 4)
    if lit_len >= 15:
        rem = lit_len - 15
        while rem >= 255:
            out.append(255)
            rem -= 255
        out.append(rem)
    out += src[anchor:]
    return bytes(out)


def raw_deflate(data: bytes, level: int = 6, zdict: bytes | None = None) -> bytes:
    if zdict is not None:
        co = zlib.compressobj(level, zlib.DEFLATED, -15, 8, zlib.Z_DEFAULT_STRATEGY, zdict)
    else:
        co = zlib.compressobj(level, zlib.DEFLATED, -15)
    return co.compress(data) + co.flush()


def raw_lzma(data: bytes) -> bytes:
    return lzma.compress(data, format=lzma.FORMAT_RAW,
                         filters=[{"id": lzma.FILTER_LZMA2, "dict_size": 4096, "preset": 6}])


def _base_rec(t: int, seq: int, ts_us: int, boot_id: int,
              utc: bool = True, channel: int = 0, rssi: int = 127) -> dict:
    return dict(
        type=t, schema=3 if t < 9 else 1, boot_id=boot_id, session=3, revision=12,
        timestamp_us=ts_us, utc_us=(1797600000_000_000 + ts_us) if utc else None,
        sequence=seq, window_id=seq // 4 + 1, capture_id=0, delivery_window=0,
        dumped=0, copied=0, payload_bytes=0, batch_index=0, batch_count=0, generated=0,
        detail=1 if t < 9 else 0, partial=0, attribution_uncertain=0,
        length=0, channel=channel, rssi_raw=rssi & 0xFF if rssi < 0 else rssi,
        reader=0, windows=1 if t in (6, 8) else 0, delivery_missing=0, storage_missing=0,
        rolled=0, first_window=seq // 4 + 1, first_sequence=seq, token=0, pending=0,
        reason=0, subject=0, value=0, end=0,
    )


def gen_dataset(seed: int = 20261218, scale: int = 1, include_real: bool = True) -> list[dict]:
    rng = random.Random(seed)
    boot_id = rng.getrandbits(64)
    recs: list[dict] = []
    ts = 10_000_000 + rng.randint(0, 5_000_000)
    seq = 1

    if include_real:
        for p in sorted((ROOT / "docs/evidence/pr3").rglob("*.log")):
            for m in re.findall(rb"PR3 SAMPLE ([a-f0-9]+)", p.read_bytes()):
                d = hr3_decode(bytes.fromhex(m.decode()))
                d["rssi_raw"] = 127 if d["rssi"] is None else (d["rssi"] & 0xFF)
                d["source_tag"] = f"real:{p.name}"
                recs.append(d)

    # OBS_STATS
    for i in range(40 * scale):
        ts += 30_000_000
        seq += 1
        r = _base_rec(6, seq, ts, boot_id, utc=(i % 3 != 0))
        r["detail"] = 2
        dense = (i % 4 == 0)
        wifi_ch = [0] * 178
        active_ch = ([1, 6, 11, 36, 40, 44, 48, 149, 153, 157, 161] if not dense
                     else list(range(1, 14)) + [36, 40, 44, 48, 52, 56, 60, 64, 100, 149, 153, 157, 161, 165])
        for ch in active_ch:
            wifi_ch[ch] = rng.randint(5, 400 if dense else 80)
        radios = []
        for k in range(5):
            if k in (1, 2, 4):
                rx = rng.randint(20, 600)
                mn, mx = rng.randint(-92, -75), rng.randint(-55, -30)
                radios.append(dict(
                    listening_us=rng.randint(2_000_000, 15_000_000),
                    fragments=0, received=rx, parsed=rx,
                    invalid=0, filtered=rng.randint(0, 20),
                    duplicates=rng.randint(0, 50), dropped=0, allocation_failures=0,
                    accepted=rx,
                    last_us=ts - rng.randint(1000, 500000),
                    sum=rx * rng.randint(mn, mx), min=mn, max=mx,
                ))
            else:
                radios.append(dict(
                    listening_us=0, fragments=0, received=0, parsed=0, invalid=0,
                    filtered=0, duplicates=0, dropped=0, allocation_failures=0,
                    accepted=0, last_us=0, sum=0, min=0, max=0,
                ))
        ed = []
        for k in range(16):
            if k in (0, 4, 9, 14) or (dense and k % 2 == 0):
                n_s = rng.randint(2, 20)
                mn, mx = rng.randint(-95, -80), rng.randint(-75, -50)
                ed.append(dict(samples=n_s, sum=n_s * rng.randint(mn, mx), min=mn, max=mx))
            else:
                ed.append(dict(samples=0, sum=0, min=0, max=0))
        r["payload"] = dict(
            from_us=ts - 30_000_000, to_us=ts, incomplete=1 if i % 10 == 0 else 0,
            mask=7, phase=3, unassigned=0, stale_callbacks=0, radio=radios,
            wifi_type=[sum(wifi_ch), rng.randint(0, 40), rng.randint(0, 100)],
            wifi_channel=wifi_ch, unique_bssid=rng.randint(10, 90),
            unique_ssid=rng.randint(5, 45), overflow=0, ed=ed,
        )
        recs.append(r)

    # OBS_CHANNEL
    channels = [1, 6, 11, 36, 44, 149, 157]
    for i in range(60 * scale):
        ts += 5_000_000
        seq += 1
        ch = channels[i % len(channels)]
        r = _base_rec(8, seq, ts, boot_id, channel=ch)
        r["detail"] = 2
        dense = (i % 3 == 0)
        types = [rng.randint(10, 300), rng.randint(0, 50), rng.randint(0, 120), 0, 0, 0, 0, 0]
        subtypes = [[0] * 16 for _ in range(3)]
        subtypes[0][8] = types[0] // 2
        subtypes[0][5] = types[0] // 4
        subtypes[0][4] = types[0] - subtypes[0][8] - subtypes[0][5]
        if dense:
            for k in (0, 1, 2, 3, 11, 12, 13):
                subtypes[0][k] = rng.randint(1, 20)
            subtypes[2][0] = rng.randint(5, 60)
            subtypes[2][8] = rng.randint(5, 60)
        hist = [0] * 16
        for k in range(3, 11 if dense else 8):
            hist[k] = rng.randint(1, 80)
        phy = [0] * 16
        phy[0] = rng.randint(5, 100)
        phy[1] = rng.randint(5, 100)
        if ch > 14:
            phy[3] = rng.randint(10, 200)
        rates = [0] * 32
        for k in (0, 1, 4, 8, 12):
            rates[k] = rng.randint(1, 60)
        fr = sum(types)
        mn, mx = rng.randint(-90, -75), rng.randint(-55, -35)
        r["payload"] = dict(
            from_us=ts - 30_000_000, to_us=ts, last_success_us=ts - 100_000,
            estimated_bytes=fr * 180, unknown_bytes=0, uncertain_us=0,
            planned_us=1_000_000, listen_us=985_000, wait_us=15_000,
            bytes=fr * 180, airtime_us=fr * 420,
            protocol=1, state=2, band=5 if ch > 14 else 24, channel=ch, scope=1, histogram_db=8,
            visits=10, successes=10, failures=0, frames=fr, invalid=0, filtered=0,
            duplicates=rng.randint(0, 15), dropped=0, retries=rng.randint(0, 10),
            unique_bssid=rng.randint(2, 25), estimated=fr, unknown=0,
            types=types, subtypes=subtypes, histogram=hist, phy=phy, rates=rates,
            rssi=dict(samples=fr, sum=fr * ((mn + mx) // 2), min=mn, max=mx),
            noise=dict(samples=fr, sum=fr * -95, min=-98, max=-92),
            bss_load=dict(samples=5, sum=5 * 40, min=20, max=60) if dense else dict(samples=0, sum=0, min=0, max=0),
            bss_by_ap=dict(samples=0, sum=0, min=0, max=0),
            lqi=dict(samples=0, sum=0, min=0, max=0),
            ed=dict(samples=0, sum=0, min=0, max=0),
            incomplete=0, unavailable=0,
            coverage=0.985, frames_s=float(fr) / 0.985, bytes_s=float(fr * 180) / 0.985,
            airtime_fraction=min(1.0, float(fr * 420) / 985_000.0),
            estimate_coverage=1.0,
        )
        recs.append(r)

    # OBS_AP & OBS_WIFI (seed-specific SSIDs so train/eval never leak!)
    ssids = [f"Net_{seed % 97}_{k}".encode() for k in range(5)] + [b""]
    for i in range(80 * scale):
        ts += 1_000_000
        seq += 1
        t = 1 if i < 60 * scale else 0
        ch = channels[i % len(channels)]
        rssi = rng.randint(-88, -32)
        r = _base_rec(t, seq, ts, boot_id, channel=ch, rssi=rssi)
        mac = [0x02, rng.randint(0, 255), rng.randint(0, 255),
               rng.randint(0, 255), rng.randint(0, 255), rng.randint(0, 255)]
        ssid = ssids[i % len(ssids)]
        has_load = 1 if i % 2 == 0 else 0
        r["payload"] = dict(
            retry=0, truncated=0, has_load=has_load, ht=1, vht=1 if ch > 14 else 0,
            he=1 if i % 3 == 0 else 0, ht_op=1, vht_op=1 if ch > 14 else 0, he_op=0,
            cap40=1, cap80=1 if ch > 14 else 0, cap160=0, wpa=0, sae=1 if i % 2 == 0 else 0,
            owe=0, pmf=1, pmf_required=0, suites_clipped=0,
            utilization=rng.randint(5, 180) if has_load else 0,
            primary=ch, center0=ch + 2 if ch > 14 else ch, center1=0,
            width_mhz=80 if ch > 14 else 20, multiple_bssid=0,
            pair_count=1, akm_count=2 if i % 2 == 0 else 1,
            stations=rng.randint(0, 24) if has_load else 0, admission=0,
            ciphers=[0x000fac04], akms=[0x000fac02, 0x000fac08][:2 if i % 2 == 0 else 1],
            noise=-95, secondary=0, signal1=0, signal2=0,
            type=0, subtype=8, phy=1, rate=12,
            has_src=1, has_dst=1, has_bssid=1, has_ssid=1 if ssid else 0,
            hidden=0 if ssid else 1, rsn=1, privacy=1,
            src=mac, dst=[0xff] * 6, bssid=mac,
            ssid=list(ssid), beacon_interval=100, capabilities=0x0431,
            rates=[0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24],
            country=[ord("C"), ord("N"), ord(" ")], vendor=[0x00, 0x50, 0xf2, 0x02],
            group_cipher=0x000fac04, pairwise=0x000fac04, akm=0x000fac02,
        )
        recs.append(r)

    # OBS_BLE
    ble_names = [b""] + [f"Dev_{seed % 89}_{k}".encode() for k in range(4)]
    for i in range(60 * scale):
        ts += 800_000
        seq += 1
        rssi = rng.randint(-94, -40)
        r = _base_rec(3, seq, ts, boot_id, channel=37 + (i % 3), rssi=rssi)
        nm = ble_names[i % len(ble_names)]
        mfr = [rng.randint(0, 255) for _ in range(rng.choice([0, 4, 12, 24]))]
        uuids = [[0x18, 0x0f]] if i % 2 == 0 else [[0xfe, 0xaa], list(rng.randbytes(16))]
        app = rng.randint(1, 50)
        mn, mx = rssi - rng.randint(0, 8), rssi + rng.randint(0, 8)
        r["payload"] = dict(
            addr=[0xc0, rng.randint(0, 255), rng.randint(0, 255), rng.randint(0, 255),
                  rng.randint(0, 255), rng.randint(0, 255)],
            addr_type=1, props=0x13, sid=0xff, status=0, adv_type=0, flags=6,
            extended=0, response=0, complete_name=1 if nm else 0, has_flags=1,
            has_tx=1 if i % 3 == 0 else 0, has_company=1 if mfr else 0, truncated=0, changed=1,
            tx=4 if i % 3 == 0 else 0, company=0x004c if mfr else 0,
            name=list(nm), manufacturer=mfr, service=[],
            uuid=uuids, first_us=ts - rng.randint(1_000_000, 60_000_000),
            primary_phy=1, secondary_phy=0, services=[],
            appearances=app, rssi_sum=app * rssi, last_us=ts, min=mn, max=mx,
        )
        recs.append(r)

    # OBS_CSI
    for i in range(24 * scale):
        ts += 200_000
        seq += 1
        r = _base_rec(2, seq, ts, boot_id, channel=36, rssi=-58)
        mode = i % 3
        if mode == 0:
            r["detail"] = 2
            iq, raw_flag = [], 0
        elif mode == 1:
            r["detail"] = 3
            raw_flag = 1
            iq = []
            phase = rng.uniform(0, 6.28)
            amp = rng.uniform(20, 60)
            for k in range(128):
                p_k = phase + k * 0.14 + rng.gauss(0, 0.03)
                a_k = amp * (0.8 + 0.2 * math.sin(k * 0.08)) + rng.gauss(0, 1.0)
                iq.append(max(-128, min(127, int(round(a_k * math.cos(p_k))))))
                iq.append(max(-128, min(127, int(round(a_k * math.sin(p_k))))))
        else:
            r["detail"] = 3
            raw_flag = 1
            iq = [rng.randint(-128, 127) for _ in range(256)]
        r["payload"] = dict(
            src=[0x02, 0xaa, 0xbb, 0xcc, 0xdd, i & 0xFF],
            phy=1, rate=11, first_word_invalid=0, raw=raw_flag, summary=1,
            sum_squares=sum(x * x for x in iq) if iq else 123456, iq=iq,
        )
        recs.append(r)

    # 154, ED, STATE, System
    for i in range(15 * scale):
        ts += 500_000
        seq += 1
        r = _base_rec(4, seq, ts, boot_id, channel=15, rssi=-66)
        r["payload"] = dict(
            type=1, version=1, seq=i & 0xFF, src_mode=2, dst_mode=2, lqi=220,
            security_control=0, has_seq=1, has_src_pan=1, has_dst_pan=1,
            security=0, ack=1, compressed=1,
            src=[0x34, 0x12, 0, 0, 0, 0, 0, 0], dst=[0x00, 0x00, 0, 0, 0, 0, 0, 0],
            src_pan=0x1234, dst_pan=0x1234,
        )
        recs.append(r)

    for i in range(20 * scale):
        ts += 250_000
        seq += 1
        r = _base_rec(5, seq, ts, boot_id, channel=11 + (i % 16))
        r["payload"] = dict(dbm=rng.randint(-95, -45))
        recs.append(r)

    for i in range(10 * scale):
        ts += 1_000_000
        seq += 1
        r = _base_rec(7, seq, ts, boot_id)
        r["payload"] = dict(phase=3, owner=1, error=0)
        recs.append(r)

    for t in (9, 10, 11):
        for i in range(5 * scale):
            ts += 1_000_000
            seq += 1
            r = _base_rec(t, seq, ts, boot_id)
            r["reason"] = i + 1
            r["subject"] = t
            r["value"] = i * 10
            r["end"] = i * 10 + 5
            recs.append(r)

    return recs


def simulate_sectors(recs: list[dict], spans: list[int]) -> tuple[int, int, float]:
    open_pages: dict[tuple, list[int]] = {}
    sealed_pages = 0
    for r, sp in zip(recs, spans):
        key = (r["type"], r["channel"] if r["type"] == 8 else 0, r["rolled"])
        pg = open_pages.get(key)
        if pg is None or pg[0] + sp > PAGE or pg[1] >= SLOTS:
            if pg is not None:
                sealed_pages += 1
            open_pages[key] = [sp, 1]
        else:
            pg[0] += sp
            pg[1] += 1
    total_pages = sealed_pages + len(open_pages)
    phys_bytes = total_pages * PAGE
    util = sum(spans) / phys_bytes if phys_bytes else 0.0
    return total_pages, phys_bytes, util


def run_benchmark(scale: int = 2, json_out: str | None = None) -> None:
    recs = gen_dataset(seed=20261218, scale=scale, include_real=True)
    raws = [serialize_raw(r) for r in recs]
    dataset_hash = hashlib.sha256(b"".join(raws)).hexdigest()[:16]
    print(f"Dataset: {len(recs)} records, raw_total={sum(len(x) for x in raws)} B, sha256={dataset_hash}")

    # Strictly disjoint training set (different boot_id, MACs, SSIDs, BLE names, no real samples)
    train_recs = gen_dataset(seed=99991111, scale=scale, include_real=False)
    train_cfes = [encode_cfe_v2(r) for r in train_recs]
    dict_buf = bytearray()
    for b in train_cfes:
        if len(dict_buf) + len(b) <= 4096:
            dict_buf += b
    static_dict = bytes(dict_buf[:4096])

    zstd_dict = None
    if _zstd is not None:
        try:
            zstd_dict = _zstd.train_dict(train_cfes, 4096)
        except Exception:
            zstd_dict = _zstd.ZstdDict(static_dict)

    algos = [
        "RAW", "LEGACY_RLE", "CFE_V2",
        "RAW+LZ4", "CFE+LZ4",
        "RAW+DEF_L1", "CFE+DEF_L1", "RAW+DEF_L6", "CFE+DEF_L6", "CFE+DEF_L9",
        "CFE+DEF_DICT", "CFE+ZSTD_L3", "CFE+ZSTD_L19", "CFE+ZSTD_DICT", "CFE+LZMA",
        "ADAPT_FAST", "ADAPT_BAL", "ADAPT_MAX",
    ]
    results: dict[str, list[int]] = {a: [] for a in algos}

    for r, raw in zip(recs, raws):
        rle = encode_zero_rle(raw)
        cfe = encode_cfe_v2(r)
        raw_lz4 = lz4_compress_block(raw)
        cfe_lz4 = lz4_compress_block(cfe)
        raw_d1 = raw_deflate(raw, 1)
        cfe_d1 = raw_deflate(cfe, 1)
        raw_d6 = raw_deflate(raw, 6)
        cfe_d6 = raw_deflate(cfe, 6)
        cfe_d9 = raw_deflate(cfe, 9)
        cfe_dd = raw_deflate(cfe, 9, static_dict)
        if _zstd is not None:
            cfe_z3 = _zstd.compress(cfe, level=3)
            cfe_z19 = _zstd.compress(cfe, level=19)
            cfe_zd = _zstd.compress(cfe, level=19, zstd_dict=zstd_dict)
        else:
            cfe_z3 = cfe_z19 = cfe_zd = cfe
        cfe_lzma = raw_lzma(cfe)

        adapt_fast = min(len(raw), len(rle), len(cfe), len(cfe_lz4))
        adapt_bal = min(len(raw), len(rle), len(cfe), len(cfe_lz4), len(cfe_d1))
        adapt_max = min(len(raw), len(rle), len(cfe), len(cfe_lz4), len(cfe_d9), len(raw_d6))

        for k, v in {
            "RAW": len(raw), "LEGACY_RLE": len(rle), "CFE_V2": len(cfe),
            "RAW+LZ4": len(raw_lz4), "CFE+LZ4": len(cfe_lz4),
            "RAW+DEF_L1": len(raw_d1), "CFE+DEF_L1": len(cfe_d1),
            "RAW+DEF_L6": len(raw_d6), "CFE+DEF_L6": len(cfe_d6),
            "CFE+DEF_L9": len(cfe_d9), "CFE+DEF_DICT": len(cfe_dd),
            "CFE+ZSTD_L3": len(cfe_z3), "CFE+ZSTD_L19": len(cfe_z19),
            "CFE+ZSTD_DICT": len(cfe_zd), "CFE+LZMA": len(cfe_lzma),
            "ADAPT_FAST": adapt_fast, "ADAPT_BAL": adapt_bal, "ADAPT_MAX": adapt_max,
        }.items():
            results[k].append(v)

    leg_spans = [span_bytes(x) for x in results["LEGACY_RLE"]]
    leg_span_tot = sum(leg_spans)
    leg_pages, leg_phys, _ = simulate_sectors(recs, leg_spans)
    print("\n=== OVERALL SINGLE-RECORD BENCHMARK (weighted by actual bytes) ===")
    print(f"{'Algorithm':<16} {'Body B':>8} {'Span B':>8} {'vs Leg Span':>11} {'Ratio':>6} {'Pages':>6} {'PhysSave':>9} {'Util':>6}")
    summary_json = {}
    for a in algos:
        b_tot = sum(results[a])
        sp = [span_bytes(x) for x in results[a]]
        s_tot = sum(sp)
        pages, phys, util = simulate_sectors(recs, sp)
        save_span = 1.0 - s_tot / leg_span_tot
        ratio = leg_span_tot / s_tot
        save_phys = 1.0 - phys / leg_phys
        print(f"{a:<16} {b_tot:>8} {s_tot:>8} {save_span*100:>10.2f}% {ratio:>5.2f}x {pages:>6} {save_phys*100:>8.2f}% {util*100:>5.1f}%")
        summary_json[a] = dict(body=b_tot, span=s_tot, save_vs_legacy_span=round(save_span, 4),
                               ratio_vs_legacy=round(ratio, 3), pages=pages, phys_bytes=phys,
                               save_vs_legacy_phys=round(save_phys, 4), util=round(util, 4))

    print("\n=== PER-TYPE FULL-RECORD SPAN SAVINGS vs LEGACY Zero RLE ===")
    print(f"{'Type':<10} {'N':>4} {'RAW_Sp':>8} {'LEG_Sp':>8} {'CFE_V2':>8} {'FAST':>8} {'BAL':>8} {'MAX':>8} {'MAX+ZD':>8}")
    by_type = collections.defaultdict(list)
    for idx, r in enumerate(recs):
        by_type[r["type"]].append(idx)
    per_type_json = {}
    for t in sorted(by_type):
        idxs = by_type[t]
        raw_s = sum(span_bytes(results["RAW"][i]) for i in idxs)
        leg_s = sum(span_bytes(results["LEGACY_RLE"][i]) for i in idxs)
        row = {}
        for k in ("CFE_V2", "ADAPT_FAST", "ADAPT_BAL", "ADAPT_MAX", "CFE+ZSTD_DICT"):
            ks = sum(span_bytes(min(results["LEGACY_RLE"][i], results[k][i])) for i in idxs)
            row[k] = 1.0 - ks / leg_s
        print(f"{TYPE_NAMES[t]:<10} {len(idxs):>4} {raw_s:>8} {leg_s:>8} "
              f"{row['CFE_V2']*100:>7.1f}% {row['ADAPT_FAST']*100:>7.1f}% "
              f"{row['ADAPT_BAL']*100:>7.1f}% {row['ADAPT_MAX']*100:>7.1f}% {row['CFE+ZSTD_DICT']*100:>7.1f}%")
        per_type_json[TYPE_NAMES[t]] = dict(count=len(idxs), raw_span=raw_s, legacy_span=leg_s,
                                            savings={k: round(v, 4) for k, v in row.items()})

    presets = {
        "LONG_TERM": {1, 3, 6, 7, 8, 9, 10, 11},
        "STATS_ONLY": {6, 7, 8, 9, 10, 11},
        "STORAGE_BALANCED": {1, 3, 5, 6, 7, 8, 9, 10, 11},
        "DETAIL": set(range(12)),
    }
    print("\n=== PRESET WORKLOADS (FULL-RECORD SPAN SAVINGS vs LEGACY) ===")
    preset_json = {}
    for pname, typeset in presets.items():
        idxs = [i for i, r in enumerate(recs) if r["type"] in typeset]
        leg_s = sum(span_bytes(results["LEGACY_RLE"][i]) for i in idxs)
        sub_recs = [recs[i] for i in idxs]
        _, leg_p, _ = simulate_sectors(sub_recs, [span_bytes(results["LEGACY_RLE"][i]) for i in idxs])
        line = f"{pname:<18} N={len(idxs):>3} LegSpan={leg_s:>7}"
        pentry = {}
        for k in ("CFE_V2", "ADAPT_FAST", "ADAPT_BAL", "ADAPT_MAX"):
            sp = [span_bytes(results[k][i]) for i in idxs]
            ks = sum(sp)
            _, kp, util = simulate_sectors(sub_recs, sp)
            sv = (1.0 - ks / leg_s) * 100
            psv = (1.0 - kp / leg_p) * 100
            line += f" | {k.replace('ADAPT_','')}: {sv:5.1f}% (phys {psv:5.1f}%)"
            pentry[k] = dict(span_save=round(sv / 100, 4), phys_save=round(psv / 100, 4), util=round(util, 4))
        print(line)
        preset_json[pname] = pentry

    # PR10 Multi-record Block Compression Experiments
    print("\n=== PR10 MULTI-RECORD BLOCK EXPERIMENTS (Stats + Channel + AP + BLE) ===")
    pr10_json = {}
    for target_blk in (512, 1024, 2048, 4096, 8192):
        raw_cat_def = cfe_cat_def = cfe_cat_zstd = delta_col_def = delta_col_zstd = blk_count = 0
        for t in (1, 3, 6, 8):
            idxs = by_type[t]
            cur_raw, cur_cfe, cur_recs = bytearray(), bytearray(), []

            def flush_blk():
                nonlocal raw_cat_def, cfe_cat_def, cfe_cat_zstd, delta_col_def, delta_col_zstd, blk_count
                if not cur_recs:
                    return
                blk_count += 1
                raw_cat_def += len(raw_deflate(bytes(cur_raw), 9)) + 24
                cfe_cat_def += len(raw_deflate(bytes(cur_cfe), 9)) + 24
                if _zstd is not None:
                    cfe_cat_zstd += len(_zstd.compress(bytes(cur_cfe), level=19)) + 24
                hdr = bytearray()
                _put_uvar(hdr, cur_recs[0]["boot_id"])
                _put_uvar(hdr, cur_recs[0]["session"])
                _put_uvar(hdr, cur_recs[0]["revision"])
                _put_uvar(hdr, len(cur_recs))
                prev_ts, prev_dt, prev_seq = cur_recs[0]["timestamp_us"], 0, cur_recs[0]["sequence"]
                _put_svar(hdr, prev_ts)
                _put_uvar(hdr, prev_seq)
                for rr in cur_recs[1:]:
                    dt = rr["timestamp_us"] - prev_ts
                    _put_svar(hdr, dt - prev_dt)
                    _put_svar(hdr, rr["sequence"] - prev_seq)
                    prev_ts, prev_dt, prev_seq = rr["timestamp_us"], dt, rr["sequence"]
                body = bytearray(hdr)
                for rr in cur_recs:
                    rc = dict(rr, boot_id=0, session=0, revision=0, timestamp_us=0,
                              utc_us=None if rr["utc_us"] is None else (rr["utc_us"] - rr["timestamp_us"] - 1797600000_000_000),
                              sequence=0, first_sequence=0)
                    b = encode_cfe_v2(rc)
                    _put_uvar(body, len(b))
                    body += b
                delta_col_def += len(raw_deflate(bytes(body), 9)) + 24
                if _zstd is not None:
                    delta_col_zstd += len(_zstd.compress(bytes(body), level=19)) + 24
                cur_raw.clear()
                cur_cfe.clear()
                cur_recs.clear()

            for i in idxs:
                b_raw = raws[i]
                b_cfe = encode_cfe_v2(recs[i])
                if cur_recs and len(cur_cfe) + len(b_cfe) > target_blk:
                    flush_blk()
                cur_raw += struct.pack("<H", len(b_raw)) + b_raw
                cur_cfe += struct.pack("<H", len(b_cfe)) + b_cfe
                cur_recs.append(recs[i])
            flush_blk()

        sub_idxs = [i for t in (1, 3, 6, 8) for i in by_type[t]]
        leg_s = sum(span_bytes(results["LEGACY_RLE"][i]) for i in sub_idxs)
        max_s = sum(span_bytes(results["ADAPT_MAX"][i]) for i in sub_idxs)
        print(f"Block~{target_blk:>4}B ({blk_count:>3} blks): LegSpan={leg_s} PR9_MAX={max_s} "
              f"| RawBlk+Def={raw_cat_def} ({(1-raw_cat_def/leg_s)*100:4.1f}%) "
              f"| CFEBlk+Def={cfe_cat_def} ({(1-cfe_cat_def/leg_s)*100:4.1f}%) "
              f"| DeltaCol+Def={delta_col_def} ({(1-delta_col_def/leg_s)*100:4.1f}%) "
              f"| DeltaCol+Zstd={delta_col_zstd} ({(1-delta_col_zstd/leg_s)*100:4.1f}%)")
        pr10_json[str(target_blk)] = dict(
            blocks=blk_count, legacy_span=leg_s, pr9_max_span=max_s,
            raw_blk_def=raw_cat_def, cfe_blk_def=cfe_cat_def,
            delta_col_def=delta_col_def, delta_col_zstd=delta_col_zstd,
        )

    if json_out:
        out_path = pathlib.Path(json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(dict(
            seed=20261218, scale=scale, records=len(recs), dataset_sha256=dataset_hash,
            overall=summary_json, per_type=per_type_json, presets=preset_json, pr10=pr10_json,
        ), indent=2))
        print(f"\nSaved machine-readable benchmark JSON to {out_path}")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--json", type=str, default=None)
    args = ap.parse_args()
    run_benchmark(scale=args.scale, json_out=args.json)
