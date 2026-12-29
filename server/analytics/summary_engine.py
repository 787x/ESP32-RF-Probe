"""
Server-side history summary aggregation engine.
100% aligned with firmware components/probe/history_summary.c and summary_rpc.c,
while lifting the 1024-group RAM limit and supporting multi-device queries.
"""
from __future__ import annotations

import json
import time
from dataclasses import dataclass, field
from typing import Any

from server.db.database import Database
from server.ingest.decoder import bytes_to_hex, decode_country_code

OBS_WIFI = 0
OBS_AP = 1
OBS_CSI = 2
OBS_BLE = 3
OBS_154 = 4
OBS_ED = 5
OBS_STATS = 6
OBS_STATE = 7
OBS_CHANNEL = 8

RF_WIFI = 1
RF_COUNT = 5
SAMPLE_QUIET = 1
SAMPLE_ACTIVITY = 2
SUMMARY_CODES = 4


@dataclass
class MetricAcc:
    n: int = 0
    total: float = 0.0
    min_v: float = 0.0
    max_v: float = 0.0

    def merge(self, n: int, total: float, lo: float, hi: float) -> None:
        if n <= 0 or lo > hi:
            return
        if self.n == 0:
            self.min_v = lo
            self.max_v = hi
        else:
            if lo < self.min_v:
                self.min_v = lo
            if hi > self.max_v:
                self.max_v = hi
        self.n += n
        self.total += total

    def merge_energy(self, e: dict[str, Any] | None) -> None:
        if not e:
            return
        self.merge(int(e.get("samples", 0)), float(e.get("sum", 0)), float(e.get("min", 0)), float(e.get("max", 0)))

    def to_list(self) -> list[float] | None:
        if not self.n:
            return None
        return [self.n, self.min_v, self.total / self.n, self.max_v]


@dataclass
class GroupAcc:
    key: tuple
    device_id: str
    boot: str
    bucket: int
    revision: int
    session: int
    rec_type: int
    protocol: int
    band: int
    channel: int
    addr_type: int
    identity: str

    first: int = 0
    last: int = 0
    records: int = 0
    snapshots: int = 0
    unsynced: int = 0
    rolled: int = 0
    missing: int = 0
    storage_peak: int = 0

    stats_rows: int = 0
    stats_incomplete: int = 0
    stats_listen: list[int] = field(default_factory=lambda: [0] * RF_COUNT)
    received: list[int] = field(default_factory=lambda: [0] * RF_COUNT)
    losses: list[int] = field(default_factory=lambda: [0] * RF_COUNT)

    signal: MetricAcc = field(default_factory=MetricAcc)
    noise: MetricAcc = field(default_factory=MetricAcc)
    ed: MetricAcc = field(default_factory=MetricAcc)
    load: MetricAcc = field(default_factory=MetricAcc)
    stations: MetricAcc = field(default_factory=MetricAcc)

    ssid_hex: str = ""
    country: str = ""
    codes: list[str] = field(default_factory=list)
    codes_truncated: bool = False
    country_missing: bool = False
    primary: int = 0
    center: int = 0
    width: int = 0
    sec: int = 0
    gen: int = 0
    changes: int = 0

    listen: int = 0
    planned: int = 0
    frames: int = 0
    air: int = 0
    dropped: int = 0
    windows: int = 0
    valid: int = 0
    unknown_windows: int = 0
    rejected: int = 0
    crossings: int = 0
    estimated: int = 0
    unknown: int = 0
    scopes: int = 0
    types: list[int] = field(default_factory=lambda: [0] * 8)
    phy: list[int] = field(default_factory=lambda: [0] * 16)
    subtypes: list[int] = field(default_factory=lambda: [0] * 48)
    rate_us: list[int] = field(default_factory=lambda: [0] * 12)

    def to_dict(self) -> dict[str, Any]:
        v: dict[str, Any] = {
            "device": self.device_id,
            "boot": self.boot,
            "bucket": self.bucket,
            "type": self.rec_type,
            "protocol": self.protocol,
            "band": self.band,
            "channel": self.channel,
            "first": self.first,
            "last": self.last,
            "records": self.records,
            "snapshots": self.snapshots,
            "unsynced": self.unsynced,
            "rolled": self.rolled,
            "missing": self.missing,
            "storageLossPeak": self.storage_peak,
            "session": self.session,
            "revision": self.revision,
        }
        if self.stats_rows:
            v["statsRows"] = self.stats_rows
            v["incompleteStats"] = self.stats_incomplete
            v["protocolListen"] = self.stats_listen
            v["received"] = self.received
            v["losses"] = self.losses
        if self.identity:
            v["identity"] = self.identity
            v["addrType"] = self.addr_type
        if self.gen:
            v["ssid"] = self.ssid_hex
            v["country"] = self.country
            if self.codes and self.country_missing:
                v["mixedMissing"] = 1
            if len(self.codes) > 1:
                v["countries"] = ",".join(self.codes)
                v["codesTruncated"] = 1 if self.codes_truncated else 0
            v["primary"] = self.primary
            v["width"] = self.width
            v["center0"] = self.center
            v["gen"] = self.gen
            v["sec"] = self.sec
            v["changes"] = self.changes
        for name, acc in (
            ("signal", self.signal),
            ("noise", self.noise),
            ("energy", self.ed),
            ("load", self.load),
            ("clients", self.stations),
        ):
            m = acc.to_list()
            if m is not None:
                v[name] = m
        if self.windows:
            v["listen"] = self.listen
            v["planned"] = self.planned
            v["valid"] = self.valid
            v["unknownWindows"] = self.unknown_windows
            v["scopes"] = self.scopes
            v["windows"] = self.windows
            v["rejected"] = self.rejected
            v["crossings"] = self.crossings
            v["dropped"] = self.dropped
            if self.listen:
                v["frames"] = self.frames
                v["fps"] = self.frames * 1e6 / self.listen
                v["airUs"] = self.air
                v["estimated"] = self.estimated
                v["unknown"] = self.unknown
                v["rateUs"] = self.rate_us
                v["frameTypes"] = self.types
                v["phy"] = self.phy
                v["subtypes"] = self.subtypes
        return v


def _country_match(flt: str, code: str) -> bool:
    if not flt:
        return True
    if flt == "NONE":
        return not code
    if not code:
        return False
    return code.startswith(flt) if len(flt) == 2 else code == flt


def run_summary(
    db: Database,
    *,
    device_ids: list[str] | None = None,
    group: str = "spectrum",
    types_mask: int = 314,
    protocol: int = 0,
    band: int = 0,
    channel: int = 0,
    identity: str = "",
    country: str = "",
    utc: bool = True,
    since: int | None = None,
    until: int | None = None,
    bucket_s: int = 0,
    split: bool = False,
    capacity: int = 20000,
) -> dict[str, Any]:
    """Execute history summary query directly over archived SQLite records."""
    t0 = time.perf_counter()

    opt_device = group in ("spectrum", "device")
    opt_ssid = group == "ssid"
    opt_channel = group in ("spectrum", "channel")
    opt_band = opt_channel or opt_device or opt_ssid or group == "band"
    opt_protocol = opt_band or group == "protocol"
    opt_type = opt_protocol or group == "type"

    ident_filter = identity.replace(":", "").replace("-", "").strip().lower()
    cc_filter = country.strip().upper()
    width_us = int(bucket_s) * 1_000_000 if bucket_s > 0 else 0

    where: list[str] = []
    args: list[Any] = []
    if device_ids:
        placeholders = ",".join("?" for _ in device_ids)
        where.append(f"device_id IN ({placeholders})")
        args.extend(device_ids)
    if types_mask:
        allowed_types = [t for t in range(12) if (types_mask & (1 << t))]
        if allowed_types:
            placeholders = ",".join("?" for _ in allowed_types)
            where.append(f"rec_type IN ({placeholders})")
            args.extend(allowed_types)
    if protocol:
        where.append("protocol = ?")
        args.append(protocol)
    if band:
        where.append("band = ?")
        args.append(band)
    if channel:
        where.append("channel = ?")
        args.append(channel)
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
    if ident_filter and not opt_ssid:
        where.append("identity = ?")
        args.append(ident_filter)
    if cc_filter:
        if cc_filter == "NONE":
            where.append("country_code = ''")
        elif len(cc_filter) == 2:
            where.append("country_code LIKE ?")
            args.append(cc_filter + "%")
        else:
            where.append("country_code = ?")
            args.append(cc_filter)

    clause = f"WHERE {' AND '.join(where)}" if where else ""
    sql = (
        f"SELECT device_id, rec_id, rec_type, boot_id, session, revision, timestamp_us, utc_us, "
        f"utc_valid, protocol, band, channel, rssi, rssi_valid, is_snapshot, identity, country_code, payload_json "
        f"FROM records {clause} ORDER BY device_id ASC, rec_id ASC"
    )

    groups: dict[tuple, GroupAcc] = {}
    last_ap: dict[tuple, GroupAcc] = {}
    skipped = 0
    overflow = 0
    scanned = 0
    high_id = 0

    with db.read() as conn:
        cur = conn.execute(sql, args)
        for row in cur:
            scanned += 1
            rec_id = int(row["rec_id"])
            if rec_id > high_id:
                high_id = rec_id
            dev_id = row["device_id"]
            rtype = int(row["rec_type"])
            boot_id = str(row["boot_id"])
            session = int(row["session"])
            revision = int(row["revision"])
            stamp = int(row["utc_us"]) if utc else int(row["timestamp_us"])
            if width_us:
                bucket = (stamp // width_us) * width_us
            else:
                bucket = 0

            parsed = json.loads(row["payload_json"])
            detail = int(parsed.get("detail", 0))
            payload = parsed.get("payload") or {}
            rec_proto = int(row["protocol"])
            rec_band = int(row["band"])
            rec_ch = int(row["channel"])

            is_ap = rtype in (OBS_AP, OBS_WIFI)
            is_device = opt_device and (is_ap or rtype == OBS_BLE)

            cc_code = row["country_code"] or ""
            if not cc_code and is_ap and detail and payload.get("country"):
                cc_code = decode_country_code(payload.get("country"))

            if (
                (opt_device and not opt_channel and not is_device)
                or (opt_ssid and not is_ap)
                or (cc_filter and (not is_ap or not detail or not _country_match(cc_filter, cc_code)))
            ):
                skipped += 1
                continue

            key_boot = "" if utc else boot_id
            key_session = 0
            key_revision = 0
            if split:
                key_boot = boot_id
                key_session = session
                key_revision = revision

            key_type = rtype if opt_type else 0
            key_proto = rec_proto if opt_protocol else 0
            key_band = rec_band if opt_band else 0
            key_ch = rec_ch if (opt_channel and not (opt_device and rtype in (OBS_AP, OBS_BLE))) else 0
            key_ident = ""
            key_addr_type = 0
            key_primary = 0
            key_center = 0
            key_width = 0

            if is_device or ident_filter or opt_ssid:
                cid = ""
                if is_ap and detail:
                    if opt_ssid:
                        if payload.get("has_ssid") and payload.get("ssid"):
                            cid = bytes_to_hex(payload["ssid"])
                    elif payload.get("has_bssid") and payload.get("bssid"):
                        cid = bytes_to_hex(payload["bssid"])
                elif not opt_ssid and rtype == OBS_BLE and detail and payload.get("addr"):
                    cid = bytes_to_hex(payload["addr"])
                if not cid or (not opt_ssid and cid == "000000000000") or (ident_filter and cid != ident_filter):
                    skipped += 1
                    continue
                if is_device or opt_ssid:
                    key_ident = cid
                    key_boot = boot_id
                    key_revision = revision
                    if rtype == OBS_BLE:
                        key_addr_type = int(payload.get("addr_type", 0))

            if is_device and opt_channel and rtype == OBS_AP:
                key_primary = int(payload.get("primary") or rec_ch)
                key_center = int(payload.get("center0") or 0)
                key_width = int(payload.get("width_mhz") or 0)

            gkey = (
                dev_id,
                key_boot,
                bucket,
                key_revision,
                key_session,
                key_type,
                key_proto,
                key_band,
                key_ch,
                key_addr_type,
                key_primary,
                key_center,
                key_width,
                key_ident,
            )
            g = groups.get(gkey)
            if g is None:
                if len(groups) >= capacity:
                    overflow += 1
                    continue
                g = GroupAcc(
                    key=gkey,
                    device_id=dev_id,
                    boot=key_boot,
                    bucket=bucket,
                    revision=key_revision,
                    session=key_session,
                    rec_type=key_type,
                    protocol=key_proto,
                    band=key_band,
                    channel=key_ch,
                    addr_type=key_addr_type,
                    identity=key_ident,
                )
                groups[gkey] = g

            if g.records == 0 or stamp < g.first:
                g.first = stamp
            if g.records == 0 or stamp > g.last:
                g.last = stamp
            g.records += 1
            if not row["utc_valid"]:
                g.unsynced += 1
            if parsed.get("rolled"):
                g.rolled += 1
            g.missing += int(parsed.get("delivery_missing", 0))
            sm = int(parsed.get("storage_missing", 0))
            if sm > g.storage_peak:
                g.storage_peak = sm

            if row["is_snapshot"]:
                g.snapshots += 1
                continue

            if row["rssi_valid"] and row["rssi"] is not None:
                rv = int(row["rssi"])
                g.signal.merge(1, rv, rv, rv)

            if rtype == OBS_ED and detail:
                dbm = int(payload.get("dbm", 0))
                g.ed.merge(1, dbm, dbm, dbm)

            if is_ap and detail:
                if payload.get("has_load"):
                    util = int(payload.get("utilization", 0))
                    stas = int(payload.get("stations", 0))
                    g.load.merge(1, util, util, util)
                    g.stations.merge(1, stas, stas, stas)
                if is_device and not opt_ssid:
                    sec = (
                        int(bool(payload.get("privacy")))
                        | (int(bool(payload.get("wpa"))) << 1)
                        | (int(bool(payload.get("rsn"))) << 2)
                        | (int(bool(payload.get("sae"))) << 3)
                        | (int(bool(payload.get("owe"))) << 4)
                    )
                    primary = int(payload.get("primary") or rec_ch)
                    w_mhz = int(payload.get("width_mhz") or 0)
                    ap_track_key = (dev_id, boot_id, revision, session, rec_band, key_ident)
                    prev = last_ap.get(ap_track_key) if rtype == OBS_AP else g
                    if rtype == OBS_AP:
                        last_ap[ap_track_key] = g
                    if prev and prev.gen and (prev.primary != primary or prev.width != w_mhz or prev.sec != sec):
                        g.changes += 1
                    g.primary = primary
                    g.center = int(payload.get("center0") or 0)
                    g.width = w_mhz
                    g.sec = sec
                    g.gen = 6 if payload.get("he") else (5 if payload.get("vht") else (4 if payload.get("ht") else 3))
                    if payload.get("has_ssid") and payload.get("ssid"):
                        g.ssid_hex = bytes_to_hex(payload["ssid"])
                    if cc_code:
                        g.country = cc_code
                        if cc_code not in g.codes:
                            if len(g.codes) < SUMMARY_CODES:
                                g.codes.append(cc_code)
                            else:
                                g.codes_truncated = True
                    else:
                        g.country_missing = True

            if rtype == OBS_STATS and detail:
                g.stats_rows += 1
                if payload.get("incomplete") or parsed.get("partial"):
                    g.stats_incomplete += 1
                radios = payload.get("radio") or []
                for i in range(min(RF_COUNT, len(radios))):
                    g.stats_listen[i] += int(radios[i].get("listening_us", 0))
                    g.received[i] += int(radios[i].get("received", 0))
                    g.losses[i] += int(radios[i].get("dropped", 0))

            if rtype != OBS_CHANNEL or not detail:
                continue

            windows = int(parsed.get("windows") or 1)
            g.windows += windows
            g.planned += int(payload.get("planned_us", 0))
            g.dropped += int(payload.get("dropped", 0))
            to_us = int(payload.get("to_us", 0))
            from_us = int(payload.get("from_us", 0))
            if width_us and to_us >= from_us and (to_us - from_us) > (stamp - bucket):
                g.crossings += 1

            listen_us = int(payload.get("listen_us", 0))
            state_v = int(payload.get("state", 0))
            if (
                not listen_us
                or payload.get("uncertain_us")
                or payload.get("incomplete")
                or payload.get("unavailable")
                or parsed.get("partial")
                or parsed.get("attribution_uncertain")
                or payload.get("dropped")
                or parsed.get("delivery_missing")
                or state_v not in (SAMPLE_QUIET, SAMPLE_ACTIVITY)
            ):
                g.rejected += 1
                continue

            g.valid += 1
            g.unknown_windows += windows - 1
            if rec_proto == RF_WIFI:
                sc = int(payload.get("scope", 0))
                g.scopes |= 1 << (sc if sc <= 7 else 0)
            frames = int(payload.get("frames", 0))
            g.listen += listen_us
            g.frames += frames
            g.air += int(payload.get("airtime_us", 0))
            g.estimated += int(payload.get("estimated", 0))
            g.unknown += int(payload.get("unknown", 0))

            for i, val in enumerate((payload.get("types") or [])[:8]):
                g.types[i] += int(val)
            for i, val in enumerate((payload.get("phy") or [])[:16]):
                g.phy[i] += int(val)
            subtypes = payload.get("subtypes") or []
            for m_idx in range(min(3, len(subtypes))):
                for s_idx, val in enumerate(subtypes[m_idx][:16]):
                    g.subtypes[m_idx * 16 + s_idx] += int(val)

            if opt_type:
                g.signal.merge_energy(payload.get("rssi"))
                g.load.merge_energy(payload.get("bss_load"))
                g.ed.merge_energy(payload.get("ed"))
            g.noise.merge_energy(payload.get("noise"))

            rate = frames * 1e6 / listen_us
            b_idx = 0
            while b_idx < 11 and rate >= (1 << b_idx):
                b_idx += 1
            g.rate_us[b_idx] += listen_us

    rows = [g.to_dict() for g in groups.values()]
    elapsed_ms = round((time.perf_counter() - t0) * 1000, 1)
    return {
        "state": "ready",
        "total": len(rows),
        "scanned": scanned,
        "skipped": skipped,
        "overflow": overflow,
        "gaps": 0,
        "high": high_id,
        "ms": elapsed_ms,
        "rows": rows,
    }
