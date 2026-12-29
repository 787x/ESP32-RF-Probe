"""Protocol-specific historical analyzers: BLE, IEEE 802.15.4 / ED, CSI, and multi-device compare."""
from __future__ import annotations

import json
import math
from typing import Any

from server.db.database import Database
from server.ingest.decoder import bytes_to_hex


def _time_clause(
    device_ids: list[str] | None,
    utc: bool,
    since: int | None,
    until: int | None,
    extra: list[str],
    extra_args: list[Any],
) -> tuple[str, list[Any]]:
    where = list(extra)
    args = list(extra_args)
    if device_ids:
        ph = ",".join("?" for _ in device_ids)
        where.append(f"device_id IN ({ph})")
        args.extend(device_ids)
    if utc:
        where.append("utc_valid = 1")
        if since is not None:
            where.append("utc_us >= ?")
            args.append(since)
        if until is not None:
            where.append("utc_us < ?")
            args.append(until)
    else:
        if since is not None:
            where.append("timestamp_us >= ?")
            args.append(since)
        if until is not None:
            where.append("timestamp_us < ?")
            args.append(until)
    return (f"WHERE {' AND '.join(where)}" if where else ""), args


def analyze_ble(
    db: Database,
    *,
    device_ids: list[str] | None = None,
    utc: bool = True,
    since: int | None = None,
    until: int | None = None,
    limit: int = 500,
) -> dict[str, Any]:
    """Aggregate BLE advertisement history (rec_type = 3)."""
    clause, args = _time_clause(device_ids, utc, since, until, ["rec_type = 3"], [])
    sql = (
        f"SELECT device_id, utc_us, timestamp_us, rssi, rssi_valid, is_snapshot, identity, payload_json "
        f"FROM records {clause} ORDER BY id ASC"
    )
    devices: dict[str, dict[str, Any]] = {}
    companies: dict[int, int] = {}
    uuids_count: dict[str, int] = {}
    total_rows = 0

    with db.read() as conn:
        for row in conn.execute(sql, args):
            total_rows += 1
            parsed = json.loads(row["payload_json"])
            p = parsed.get("payload") or {}
            addr = row["identity"] or bytes_to_hex(p.get("addr"))
            if not addr:
                continue
            addr_type = int(p.get("addr_type", 0))
            key = f"{row['device_id']}/{addr}/{addr_type}"
            ts = int(row["utc_us"]) if utc and row["utc_us"] is not None else int(row["timestamp_us"])
            cur = devices.get(key)
            if cur is None:
                cur = {
                    "probe": row["device_id"],
                    "addr": addr,
                    "addr_type": addr_type,
                    "name": "",
                    "company": None,
                    "adv_type": int(p.get("adv_type", 0)),
                    "extended": bool(p.get("extended")),
                    "primary_phy": int(p.get("primary_phy", 0)),
                    "secondary_phy": int(p.get("secondary_phy", 0)),
                    "tx": p.get("tx") if p.get("has_tx") else None,
                    "uuids": set(),
                    "records": 0,
                    "snapshots": 0,
                    "rssi_n": 0,
                    "rssi_sum": 0,
                    "min_rssi": None,
                    "max_rssi": None,
                    "first": ts,
                    "last": ts,
                    "points": [],
                }
                devices[key] = cur
            cur["records"] += 1
            if ts < cur["first"]:
                cur["first"] = ts
            if ts > cur["last"]:
                cur["last"] = ts
            if p.get("name"):
                name = bytes(p["name"]).decode("utf-8", errors="replace").rstrip("\x00")
                if name:
                    cur["name"] = name
            if p.get("has_company"):
                comp = int(p.get("company", 0))
                cur["company"] = comp
                companies[comp] = companies.get(comp, 0) + 1
            for u in p.get("uuid") or []:
                uh = bytes_to_hex(u)
                if uh:
                    cur["uuids"].add(uh)
                    uuids_count[uh] = uuids_count.get(uh, 0) + 1
            if row["is_snapshot"]:
                cur["snapshots"] += 1
            elif row["rssi_valid"] and row["rssi"] is not None:
                rv = int(row["rssi"])
                cur["rssi_n"] += 1
                cur["rssi_sum"] += rv
                cur["min_rssi"] = rv if cur["min_rssi"] is None else min(cur["min_rssi"], rv)
                cur["max_rssi"] = rv if cur["max_rssi"] is None else max(cur["max_rssi"], rv)
                if len(cur["points"]) < 120:
                    cur["points"].append({"ts": ts, "rssi": rv})

    items = []
    for d in devices.values():
        avg_rssi = round(d["rssi_sum"] / d["rssi_n"], 1) if d["rssi_n"] else None
        items.append(
            {
                "probe": d["probe"],
                "addr": d["addr"],
                "addrType": d["addr_type"],
                "name": d["name"],
                "company": d["company"],
                "advType": d["adv_type"],
                "extended": d["extended"],
                "primaryPhy": d["primary_phy"],
                "secondaryPhy": d["secondary_phy"],
                "tx": d["tx"],
                "uuids": sorted(d["uuids"]),
                "records": d["records"],
                "snapshots": d["snapshots"],
                "samples": d["rssi_n"],
                "avgRssi": avg_rssi,
                "minRssi": d["min_rssi"],
                "maxRssi": d["max_rssi"],
                "first": d["first"],
                "last": d["last"],
                "points": d["points"],
            }
        )
    items.sort(key=lambda x: (x["avgRssi"] is not None, x["avgRssi"] or -999, x["records"]), reverse=True)
    return {
        "totalRows": total_rows,
        "uniqueDevices": len(items),
        "devices": items[:limit],
        "topCompanies": sorted(
            [{"company": f"0x{k:04x}", "count": v} for k, v in companies.items()],
            key=lambda x: x["count"],
            reverse=True,
        )[:15],
        "topUuids": sorted(
            [{"uuid": k, "count": v} for k, v in uuids_count.items()],
            key=lambda x: x["count"],
            reverse=True,
        )[:15],
    }


def analyze_ieee_ed(
    db: Database,
    *,
    device_ids: list[str] | None = None,
    utc: bool = True,
    since: int | None = None,
    until: int | None = None,
    bucket_s: int = 60,
) -> dict[str, Any]:
    """Aggregate IEEE 802.15.4 frames (type 4) and Energy Detection (type 5 & type 8 proto=4)."""
    clause, args = _time_clause(device_ids, utc, since, until, ["rec_type IN (4, 5, 8)"], [])
    sql = (
        f"SELECT device_id, rec_type, protocol, channel, utc_us, timestamp_us, rssi, rssi_valid, payload_json "
        f"FROM records {clause} ORDER BY id ASC"
    )
    ed_channels: dict[int, dict[str, Any]] = {
        ch: {"channel": ch, "samples": 0, "sum": 0.0, "min": None, "max": None}
        for ch in range(11, 27)
    }
    ed_buckets: dict[tuple[int, int], dict[str, Any]] = {}
    frames_by_ch: dict[int, int] = {}
    pans: dict[str, dict[str, Any]] = {}
    frame_types: dict[int, int] = {}
    total_frames = 0
    total_ed = 0
    width_us = max(1, bucket_s) * 1_000_000

    with db.read() as conn:
        for row in conn.execute(sql, args):
            rtype = int(row["rec_type"])
            ch = int(row["channel"])
            ts = int(row["utc_us"]) if utc and row["utc_us"] is not None else int(row["timestamp_us"])
            parsed = json.loads(row["payload_json"])
            p = parsed.get("payload") or {}

            if rtype == 4:  # 802.15.4 MAC frame
                total_frames += 1
                frames_by_ch[ch] = frames_by_ch.get(ch, 0) + 1
                ft = int(p.get("type", 0))
                frame_types[ft] = frame_types.get(ft, 0) + 1
                pan_id = int(p.get("dst_pan") or p.get("src_pan") or 0)
                pan_key = f"0x{pan_id:04x}"
                pe = pans.get(pan_key) or {
                    "pan": pan_key,
                    "frames": 0,
                    "channels": set(),
                    "lqiSum": 0,
                    "lqiN": 0,
                    "rssiSum": 0,
                    "rssiN": 0,
                    "secured": 0,
                }
                pe["frames"] += 1
                if ch:
                    pe["channels"].add(ch)
                if p.get("lqi") is not None:
                    pe["lqiSum"] += int(p["lqi"])
                    pe["lqiN"] += 1
                if row["rssi_valid"] and row["rssi"] is not None:
                    pe["rssiSum"] += int(row["rssi"])
                    pe["rssiN"] += 1
                if p.get("security"):
                    pe["secured"] += 1
                pans[pan_key] = pe

            elif rtype == 5 and 11 <= ch <= 26:  # ED point
                dbm = int(p.get("dbm", -100))
                total_ed += 1
                ce = ed_channels[ch]
                ce["samples"] += 1
                ce["sum"] += dbm
                ce["min"] = dbm if ce["min"] is None else min(ce["min"], dbm)
                ce["max"] = dbm if ce["max"] is None else max(ce["max"], dbm)
                bk = (ts // width_us) * width_us
                be = ed_buckets.get((ch, bk)) or {"channel": ch, "bucket": bk, "n": 0, "sum": 0.0, "max": -128}
                be["n"] += 1
                be["sum"] += dbm
                if dbm > be["max"]:
                    be["max"] = dbm
                ed_buckets[(ch, bk)] = be

            elif rtype == 8 and int(row["protocol"]) == 4 and 11 <= ch <= 26:
                ed = p.get("ed") or {}
                n = int(ed.get("samples", 0))
                if n > 0:
                    total_ed += n
                    s = float(ed.get("sum", 0))
                    mn = int(ed.get("min", -100))
                    mx = int(ed.get("max", -100))
                    ce = ed_channels[ch]
                    ce["samples"] += n
                    ce["sum"] += s
                    ce["min"] = mn if ce["min"] is None else min(ce["min"], mn)
                    ce["max"] = mx if ce["max"] is None else max(ce["max"], mx)
                    bk = (ts // width_us) * width_us
                    be = ed_buckets.get((ch, bk)) or {"channel": ch, "bucket": bk, "n": 0, "sum": 0.0, "max": -128}
                    be["n"] += n
                    be["sum"] += s
                    if mx > be["max"]:
                        be["max"] = mx
                    ed_buckets[(ch, bk)] = be

    ed_summary = []
    for ch in range(11, 27):
        ce = ed_channels[ch]
        ed_summary.append(
            {
                "channel": ch,
                "freqMhz": 2405 + 5 * (ch - 11),
                "samples": ce["samples"],
                "avgDbm": round(ce["sum"] / ce["samples"], 1) if ce["samples"] else None,
                "minDbm": ce["min"],
                "maxDbm": ce["max"],
                "frames": frames_by_ch.get(ch, 0),
            }
        )

    heatmap = [
        {
            "channel": b["channel"],
            "bucket": b["bucket"],
            "avgDbm": round(b["sum"] / b["n"], 1),
            "maxDbm": b["max"],
            "samples": b["n"],
        }
        for b in sorted(ed_buckets.values(), key=lambda x: (x["channel"], x["bucket"]))
    ]

    pan_list = [
        {
            "pan": p["pan"],
            "frames": p["frames"],
            "channels": sorted(p["channels"]),
            "avgLqi": round(p["lqiSum"] / p["lqiN"], 1) if p["lqiN"] else None,
            "avgRssi": round(p["rssiSum"] / p["rssiN"], 1) if p["rssiN"] else None,
            "secured": p["secured"],
        }
        for p in sorted(pans.values(), key=lambda x: x["frames"], reverse=True)
    ]
    return {
        "totalFrames": total_frames,
        "totalEdSamples": total_ed,
        "channels": ed_summary,
        "heatmap": heatmap,
        "pans": pan_list,
        "frameTypes": frame_types,
    }


def analyze_csi(
    db: Database,
    *,
    device_ids: list[str] | None = None,
    utc: bool = True,
    since: int | None = None,
    until: int | None = None,
    limit: int = 200,
) -> dict[str, Any]:
    """Analyze CSI observations (rec_type = 2), including amplitude/phase if raw IQ present."""
    clause, args = _time_clause(device_ids, utc, since, until, ["rec_type = 2"], [])
    sql = (
        f"SELECT id, device_id, channel, band, utc_us, timestamp_us, rssi, rssi_valid, identity, payload_json "
        f"FROM records {clause} ORDER BY id DESC LIMIT ?"
    )
    items = []
    with db.read() as conn:
        for row in conn.execute(sql, [*args, limit]):
            parsed = json.loads(row["payload_json"])
            p = parsed.get("payload") or {}
            iq = p.get("iq") or []
            amplitudes = []
            phases = []
            if iq and len(iq) % 2 == 0:
                for i in range(0, len(iq), 2):
                    iv, qv = iq[i], iq[i + 1]
                    amplitudes.append(round(math.hypot(iv, qv), 2))
                    phases.append(round(math.atan2(qv, iv), 3))
            ts = int(row["utc_us"]) if utc and row["utc_us"] is not None else int(row["timestamp_us"])
            items.append(
                {
                    "id": row["id"],
                    "probe": row["device_id"],
                    "src": row["identity"] or bytes_to_hex(p.get("src")),
                    "channel": row["channel"],
                    "band": row["band"],
                    "ts": ts,
                    "rssi": row["rssi"] if row["rssi_valid"] else None,
                    "phy": int(p.get("phy", 0)),
                    "rate": int(p.get("rate", 0)),
                    "sumSquares": int(p.get("sum_squares", 0)),
                    "hasRaw": bool(p.get("raw") and amplitudes),
                    "subcarriers": len(amplitudes),
                    "amplitudes": amplitudes,
                    "phases": phases,
                }
            )
    items.reverse()
    return {"count": len(items), "items": items}
