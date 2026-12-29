"""Unified RP1 payload decoder reusing tools/history_decode.py for HR3 v1."""
from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent.parent.parent / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from history_decode import decode as hr3_decode  # type: ignore  # noqa: E402


def bytes_to_hex(seq: list[int] | bytes | None) -> str:
    if not seq:
        return ""
    return bytes(seq).hex()


def decode_country_code(raw: list[int] | bytes | None) -> str:
    """Match firmware wifi_country_code() normalization."""
    if not raw or len(raw) < 2:
        return ""
    c0, c1 = raw[0], raw[1]
    if not (48 <= c0 <= 57 or 65 <= c0 <= 90 or 97 <= c0 <= 122):
        return ""
    if not (48 <= c1 <= 57 or 65 <= c1 <= 90 or 97 <= c1 <= 122):
        return ""
    base = chr(c0).upper() + chr(c1).upper()
    if len(raw) >= 3:
        c2 = chr(raw[2]).upper()
        if c2 in ("I", "O", "X"):
            return base + c2
    return base


def decode_ssid(raw: list[int] | bytes | None) -> str:
    if not raw:
        return ""
    return bytes(raw).decode("utf-8", errors="replace").rstrip("\x00")


def extract_hr3_bytes(raw: bytes) -> tuple[bytes, tuple[str, str] | None, dict[str, Any] | None]:
    """
    Parse incoming wire payload (JSONL / CBOR / CSV / raw HR3 / status JSON).
    Returns:
      - hr3_bytes (b"" if this is a status heartbeat JSON)
      - envelope_identity: (generation, rec_id) if declared in JSON/CSV wrapper
      - heartbeat_dict: dict if this is a status heartbeat (source 0/1)
    """
    if not 0 < len(raw) <= 16384:
        raise ValueError("invalid packet length")

    if raw.startswith(b"{"):
        obj = json.loads(raw)
        if not isinstance(obj, dict) or obj.get("gap"):
            raise ValueError("invalid JSON object or history gap")
        if "hr3" in obj:
            content = bytes.fromhex(obj["hr3"])
            identity = (str(obj["generation"]), str(obj["id"]))
            return content, identity, None
        return b"", None, obj

    if raw.startswith(b"\x85\x01\xf4") and len(raw) >= 8:
        if (
            raw[3] not in (244, 245)
            or raw[4] not in (244, 245)
            or raw[5] != 89
            or int.from_bytes(raw[6:8], "big") != len(raw) - 8
        ):
            raise ValueError("invalid CBOR envelope")
        return raw[8:], None, None

    if raw.startswith(b"1,0,"):
        fields = raw.decode("ascii").strip().split(",")
        if len(fields) != 38:
            raise ValueError("invalid CSV record")
        identity = (fields[2], fields[3])
        return bytes.fromhex(fields[-1]), identity, None

    if raw.startswith(b"HR3"):
        return raw, None, None

    raise ValueError("unsupported payload format")


def decode_and_normalize_hr3(
    content: bytes,
    *,
    envelope_identity: tuple[str, str] | None = None,
    expected_generation: str | None = None,
) -> dict[str, Any]:
    """Decode HR3 bytes via history_decode.decode() and extract indexed fields."""
    if not content.startswith(b"HR3"):
        raise ValueError("missing HR3 magic")

    parsed = hr3_decode(content)
    generation = str(parsed["generation"])
    rec_id = int(parsed["id"])
    if (
        not rec_id
        or not int(generation)
        or parsed.get("token")
        or parsed.get("pending")
        or (envelope_identity and envelope_identity != (generation, str(rec_id)))
        or (expected_generation is not None and str(expected_generation) != generation)
    ):
        raise ValueError("inconsistent HR3 identity")

    t = int(parsed["type"])
    payload = parsed.get("payload") or {}
    channel = int(parsed.get("channel") or 0)
    protocol = 0
    band = 0
    identity = ""
    ssid = ""
    country_code = ""

    if t in (0, 1):  # Wi-Fi frame / AP
        protocol = 1
        primary = int(payload.get("primary") or 0)
        if primary:
            channel = primary
        if channel:
            band = 24 if channel <= 14 else 5
        bssid = payload.get("bssid")
        if bssid:
            identity = bytes_to_hex(bssid)
        elif payload.get("src"):
            identity = bytes_to_hex(payload.get("src"))
        if payload.get("ssid"):
            ssid = decode_ssid(payload.get("ssid"))
        if payload.get("country"):
            country_code = decode_country_code(payload.get("country"))
    elif t == 2:  # CSI
        protocol = 1
        if channel:
            band = 24 if channel <= 14 else 5
        if payload.get("src"):
            identity = bytes_to_hex(payload.get("src"))
    elif t == 3:  # BLE
        protocol = 2
        band = 24
        if payload.get("addr"):
            identity = bytes_to_hex(payload.get("addr"))
    elif t == 4:  # IEEE 802.15.4 frame
        protocol = 3
        band = 24
        if payload.get("src"):
            identity = bytes_to_hex(payload.get("src"))
    elif t == 5:  # IEEE 802.15.4 ED
        protocol = 4
        band = 24
    elif t == 8:  # Channel summary
        protocol = int(payload.get("protocol") or 0)
        band = int(payload.get("band") or 0)
        if not band and channel:
            band = 24 if (protocol in (2, 3, 4) or channel <= 14) else 5

    utc_us = parsed.get("utc_us")
    utc_valid = 1 if utc_us is not None else 0
    rssi = parsed.get("rssi")
    rssi_valid = 1 if parsed.get("rssi_valid") and rssi is not None else 0

    return {
        "generation": generation,
        "rec_id": rec_id,
        "rec_type": t,
        "boot_id": str(parsed.get("boot_id", 0)),
        "session": int(parsed.get("session", 0)),
        "revision": int(parsed.get("revision", 0)),
        "timestamp_us": int(parsed.get("timestamp_us", 0)),
        "utc_us": int(utc_us) if utc_us is not None else None,
        "utc_valid": utc_valid,
        "protocol": protocol,
        "band": band,
        "channel": channel,
        "rssi": int(rssi) if rssi_valid else None,
        "rssi_valid": rssi_valid,
        "is_snapshot": 1 if parsed.get("snapshot") else 0,
        "identity": identity,
        "ssid": ssid,
        "country_code": country_code,
        "parsed": parsed,
        "raw_hr3": content,
    }
