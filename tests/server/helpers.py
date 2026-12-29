"""Helpers to build canonical HR3 v1 binary records for server tests."""
from __future__ import annotations

import struct
import sys
import zlib
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent.parent / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from history_decode import decode, serialize_raw  # type: ignore  # noqa: E402


def pack_hr3(rec: dict) -> bytes:
    """Wrap a normalized record dict into a valid HR3 v1 binary packet (codec=0 RAW)."""
    body = serialize_raw(rec)
    t = rec["type"]
    gen = rec["generation"]
    ident = rec["id"]
    hdr0 = struct.pack("<4sQQHHBBHI", b"HR3\x01", gen, ident, len(body), len(body), t, 0, 0, 0)
    crc = zlib.crc32(hdr0[:28] + b"\x00\x00\x00\x00" + body)
    hdr = struct.pack("<4sQQHHBBHI", b"HR3\x01", gen, ident, len(body), len(body), t, 0, 0, crc)
    pkt = hdr + body
    # Self-check via canonical decoder
    decode(pkt)
    return pkt


def _base_rec(gen: int, rec_id: int, rec_type: int, *, channel: int = 1, rssi: int = -55, utc_us: int = 1700000000_000000) -> dict:
    return {
        "schema": 3 if rec_type < 9 else 1,
        "generation": gen,
        "id": rec_id,
        "type": rec_type,
        "boot_id": 1001,
        "session": 1,
        "revision": 1,
        "timestamp_us": rec_id * 1_000_000,
        "utc_us": utc_us,
        "sequence": rec_id,
        "window_id": rec_id,
        "capture_id": 1,
        "delivery_window": 1,
        "dumped": 0,
        "copied": 0,
        "payload_bytes": 0,
        "batch_index": 0,
        "batch_count": 0,
        "generated": 0,
        "detail": 1,
        "partial": 0,
        "attribution_uncertain": 0,
        "length": 64,
        "channel": channel,
        "rssi_raw": rssi & 0xFF,
        "reader": 1,
        "windows": 1,
        "delivery_missing": 0,
        "storage_missing": 0,
        "rolled": 0,
        "first_window": rec_id,
        "first_sequence": rec_id,
        "token": 0,
        "pending": 0,
    }


def make_ap_hr3(
    gen: int,
    rec_id: int,
    *,
    bssid: list[int],
    ssid: str = "TestAP",
    channel: int = 6,
    center0: int = 6,
    width_mhz: int = 20,
    rssi: int = -55,
    country: str = "CN ",
    utilization: int = 50,
    stations: int = 4,
    utc_us: int = 1700000000_000000,
) -> bytes:
    rec = _base_rec(gen, rec_id, 1, channel=channel, rssi=rssi, utc_us=utc_us)
    cc_bytes = list(country.encode("ascii")[:3].ljust(3, b" "))
    rec["payload"] = {
        "retry": 0, "truncated": 0, "has_load": 1, "ht": 1, "vht": 1, "he": 1,
        "ht_op": 1, "vht_op": 0, "he_op": 0, "cap40": 1, "cap80": 0, "cap160": 0,
        "wpa": 0, "sae": 1, "owe": 0, "pmf": 1, "pmf_required": 0, "suites_clipped": 0,
        "utilization": utilization, "primary": channel, "center0": center0, "center1": 0,
        "width_mhz": width_mhz, "multiple_bssid": 0, "pair_count": 0, "akm_count": 0,
        "stations": stations, "admission": 0, "ciphers": [], "akms": [],
        "noise": -92, "secondary": 0, "signal1": 0, "signal2": 0,
        "type": 0, "subtype": 8, "phy": 6, "rate": 12,
        "has_src": 1, "has_dst": 0, "has_bssid": 1, "has_ssid": 1,
        "hidden": 0, "rsn": 1, "privacy": 1,
        "src": bssid, "bssid": bssid, "ssid": list(ssid.encode("utf-8")),
        "beacon_interval": 100, "capabilities": 0x0411,
        "rates": [12, 24], "country": cc_bytes, "vendor": [],
        "group_cipher": 0, "pairwise": 0, "akm": 0,
    }
    return pack_hr3(rec)


def make_channel_hr3(
    gen: int,
    rec_id: int,
    *,
    channel: int = 6,
    band: int = 24,
    protocol: int = 1,
    listen_us: int = 500_000,
    planned_us: int = 500_000,
    frames: int = 80,
    airtime_us: int = 40_000,
    bss_load_val: int = 40,
    utc_us: int = 1700000000_000000,
) -> bytes:
    rec = _base_rec(gen, rec_id, 8, channel=channel, rssi=127, utc_us=utc_us)
    zero_e = {"samples": 0, "sum": 0, "min": 0, "max": 0}
    rec["payload"] = {
        "from_us": utc_us - listen_us, "to_us": utc_us, "last_success_us": utc_us,
        "estimated_bytes": 10000, "unknown_bytes": 0, "uncertain_us": 0,
        "planned_us": planned_us, "listen_us": listen_us, "wait_us": 0,
        "bytes": 10000, "airtime_us": airtime_us,
        "protocol": protocol, "state": 2, "band": band, "channel": channel,
        "scope": 1, "histogram_db": 5,
        "visits": 1, "successes": 1, "failures": 0, "frames": frames,
        "invalid": 0, "filtered": 0, "duplicates": 0, "dropped": 0,
        "retries": 0, "unique_bssid": 2, "estimated": frames, "unknown": 0,
        "types": [frames, 0, 0, 0, 0, 0, 0, 0],
        "subtypes": [[0] * 16, [0] * 16, [0] * 16],
        "histogram": [0] * 16, "phy": [0] * 16, "rates": [0] * 32,
        "rssi": {"samples": 1, "sum": -60, "min": -60, "max": -60},
        "noise": {"samples": 1, "sum": -92, "min": -92, "max": -92},
        "bss_load": {"samples": 1, "sum": bss_load_val, "min": bss_load_val, "max": bss_load_val},
        "bss_by_ap": zero_e, "lqi": zero_e, "ed": zero_e,
        "incomplete": 0, "unavailable": 0,
        "coverage": 1.0, "frames_s": frames * 1e6 / listen_us, "bytes_s": 20000.0,
        "airtime_fraction": airtime_us / listen_us, "estimate_coverage": 1.0,
    }
    return pack_hr3(rec)


def make_ble_hr3(gen: int, rec_id: int, *, addr: list[int], name: str = "SensorTag", rssi: int = -65, utc_us: int = 1700000000_000000) -> bytes:
    rec = _base_rec(gen, rec_id, 3, channel=37, rssi=rssi, utc_us=utc_us)
    rec["payload"] = {
        "addr": addr, "addr_type": 1, "props": 0, "sid": 255, "status": 0, "adv_type": 0,
        "flags": 6, "extended": 0, "response": 0, "complete_name": 1,
        "has_flags": 1, "has_tx": 1, "has_company": 1, "truncated": 0, "changed": 0,
        "tx": -4, "company": 0x004C, "name": list(name.encode("utf-8")),
        "manufacturer": [1, 2, 3], "service": [], "uuid": [[0x18, 0x0F]],
        "first_us": utc_us, "primary_phy": 1, "secondary_phy": 0, "services": [],
        "appearances": 1, "rssi_sum": rssi, "last_us": utc_us, "min": rssi, "max": rssi,
    }
    return pack_hr3(rec)


def make_ed_hr3(gen: int, rec_id: int, *, channel: int = 15, dbm: int = -48, utc_us: int = 1700000000_000000) -> bytes:
    rec = _base_rec(gen, rec_id, 5, channel=channel, rssi=127, utc_us=utc_us)
    rec["payload"] = {"dbm": dbm}
    return pack_hr3(rec)


def make_csi_hr3(gen: int, rec_id: int, *, src: list[int], channel: int = 6, rssi: int = -52, utc_us: int = 1700000000_000000) -> bytes:
    rec = _base_rec(gen, rec_id, 2, channel=channel, rssi=rssi, utc_us=utc_us)
    rec["payload"] = {
        "src": src, "phy": 6, "rate": 12, "first_word_invalid": 0, "raw": 1, "summary": 1,
        "sum_squares": 12500, "iq": [10, 20, -15, 25, 30, -10, 5, 12],
    }
    return pack_hr3(rec)
