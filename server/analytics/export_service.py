"""Paginated raw record search and bounded-memory streaming export (JSONL / CSV / HR3)."""
from __future__ import annotations

import csv
import io
import json
from typing import Any, Iterator

from server.db.database import Database


def _build_filter(
    *,
    device_id: str = "",
    rec_type: int | None = None,
    protocol: int = 0,
    band: int = 0,
    channel: int = 0,
    identity: str = "",
    country: str = "",
    since: int | None = None,
    until: int | None = None,
) -> tuple[str, list[Any]]:
    where: list[str] = []
    args: list[Any] = []
    if device_id:
        where.append("device_id = ?")
        args.append(device_id)
    if rec_type is not None and rec_type >= 0:
        where.append("rec_type = ?")
        args.append(rec_type)
    if protocol:
        where.append("protocol = ?")
        args.append(protocol)
    if band:
        where.append("band = ?")
        args.append(band)
    if channel:
        where.append("channel = ?")
        args.append(channel)
    if identity:
        where.append("identity = ?")
        args.append(identity.replace(":", "").replace("-", "").lower())
    if country:
        cc = country.strip().upper()
        if cc == "NONE":
            where.append("country_code = ''")
        elif len(cc) == 2:
            where.append("country_code LIKE ?")
            args.append(cc + "%")
        else:
            where.append("country_code = ?")
            args.append(cc)
    if since is not None:
        where.append("utc_valid = 1 AND utc_us >= ?")
        args.append(since)
    if until is not None:
        where.append("utc_valid = 1 AND utc_us < ?")
        args.append(until)
    return (f"WHERE {' AND '.join(where)}" if where else ""), args


def query_records(
    db: Database,
    *,
    device_id: str = "",
    rec_type: int | None = None,
    protocol: int = 0,
    band: int = 0,
    channel: int = 0,
    identity: str = "",
    country: str = "",
    since: int | None = None,
    until: int | None = None,
    limit: int = 100,
    offset: int = 0,
) -> dict[str, Any]:
    clause, args = _build_filter(
        device_id=device_id,
        rec_type=rec_type,
        protocol=protocol,
        band=band,
        channel=channel,
        identity=identity,
        country=country,
        since=since,
        until=until,
    )
    with db.read() as conn:
        total = conn.execute(f"SELECT COUNT(*) FROM records {clause}", args).fetchone()[0]
        rows = conn.execute(
            f"SELECT id, device_id, generation, client, rec_id, rec_type, boot_id, session, "
            f"timestamp_us, utc_us, utc_valid, protocol, band, channel, rssi, rssi_valid, "
            f"is_snapshot, identity, ssid, country_code, payload_json, ingested_at "
            f"FROM records {clause} ORDER BY id DESC LIMIT ? OFFSET ?",
            [*args, limit, offset],
        ).fetchall()
        items = []
        for r in rows:
            d = dict(r)
            d["parsed"] = json.loads(d.pop("payload_json", "{}"))
            items.append(d)
    return {"total": total, "items": items}


def stream_export(
    db: Database,
    *,
    fmt: str = "jsonl",
    device_id: str = "",
    rec_type: int | None = None,
    protocol: int = 0,
    band: int = 0,
    channel: int = 0,
    identity: str = "",
    country: str = "",
    since: int | None = None,
    until: int | None = None,
    batch_size: int = 256,
) -> Iterator[bytes]:
    """Yield exported records in bounded chunks to keep memory flat."""
    clause, args = _build_filter(
        device_id=device_id,
        rec_type=rec_type,
        protocol=protocol,
        band=band,
        channel=channel,
        identity=identity,
        country=country,
        since=since,
        until=until,
    )

    if fmt == "csv":
        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(
            [
                "id",
                "device_id",
                "generation",
                "client",
                "rec_id",
                "rec_type",
                "utc_us",
                "timestamp_us",
                "protocol",
                "band",
                "channel",
                "rssi",
                "identity",
                "ssid",
                "country_code",
                "is_snapshot",
            ]
        )
        yield buf.getvalue().encode("utf-8")

    last_id = 0
    while True:
        step_clause = f"{clause} AND id > ?" if clause else "WHERE id > ?"
        with db.read() as conn:
            rows = conn.execute(
                f"SELECT id, device_id, generation, client, rec_id, rec_type, utc_us, timestamp_us, "
                f"protocol, band, channel, rssi, identity, ssid, country_code, is_snapshot, "
                f"payload_json, raw_hr3 FROM records {step_clause} ORDER BY id ASC LIMIT ?",
                [*args, last_id, batch_size],
            ).fetchall()
        if not rows:
            break
        last_id = int(rows[-1]["id"])
        if fmt == "hr3":
            for r in rows:
                yield bytes(r["raw_hr3"])
        elif fmt == "csv":
            buf = io.StringIO()
            writer = csv.writer(buf)
            for r in rows:
                writer.writerow(
                    [
                        r["id"],
                        r["device_id"],
                        r["generation"],
                        r["client"],
                        r["rec_id"],
                        r["rec_type"],
                        r["utc_us"] if r["utc_us"] is not None else "",
                        r["timestamp_us"],
                        r["protocol"],
                        r["band"],
                        r["channel"],
                        r["rssi"] if r["rssi"] is not None else "",
                        r["identity"],
                        r["ssid"],
                        r["country_code"],
                        r["is_snapshot"],
                    ]
                )
            yield buf.getvalue().encode("utf-8")
        else:  # jsonl
            lines = []
            for r in rows:
                obj = {
                    "device": r["device_id"],
                    "generation": r["generation"],
                    "client": r["client"],
                    "id": r["rec_id"],
                    "type": r["rec_type"],
                    "utc_us": r["utc_us"],
                    "timestamp_us": r["timestamp_us"],
                    "protocol": r["protocol"],
                    "band": r["band"],
                    "channel": r["channel"],
                    "rssi": r["rssi"],
                    "identity": r["identity"],
                    "ssid": r["ssid"],
                    "country": r["country_code"],
                    "record": json.loads(r["payload_json"]),
                }
                lines.append(json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n")
            yield "".join(lines).encode("utf-8")
