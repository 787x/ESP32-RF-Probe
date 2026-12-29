"""Repository methods for devices, records, sync progress, heartbeats, alerts, and commands."""
from __future__ import annotations

import json
import sqlite3
import time
from typing import Any

from server.db.database import Database


class Repository:
    def __init__(self, db: Database) -> None:
        self.db = db

    # ---- Devices ----

    def touch_device(
        self,
        conn: sqlite3.Connection,
        device_id: str,
        *,
        ip: str = "",
        heartbeat: dict[str, Any] | None = None,
        now: float | None = None,
    ) -> None:
        ts = now if now is not None else time.time()
        row = conn.execute(
            "SELECT device_id FROM devices WHERE device_id = ?", (device_id,)
        ).fetchone()
        if not row:
            conn.execute(
                "INSERT INTO devices (device_id, last_seen_at, last_ip, last_heartbeat_json, online_status, created_at) "
                "VALUES (?, ?, ?, ?, 'online', ?)",
                (device_id, ts, ip, json.dumps(heartbeat or {}, separators=(",", ":")), ts),
            )
        else:
            if heartbeat is not None:
                conn.execute(
                    "UPDATE devices SET last_seen_at = ?, last_ip = CASE WHEN ? != '' THEN ? ELSE last_ip END, "
                    "last_heartbeat_json = ?, online_status = 'online' WHERE device_id = ?",
                    (ts, ip, ip, json.dumps(heartbeat, separators=(",", ":")), device_id),
                )
            else:
                conn.execute(
                    "UPDATE devices SET last_seen_at = ?, last_ip = CASE WHEN ? != '' THEN ? ELSE last_ip END, "
                    "online_status = 'online' WHERE device_id = ?",
                    (ts, ip, ip, device_id),
                )

    def list_devices(self) -> list[dict[str, Any]]:
        with self.db.read() as conn:
            rows = conn.execute(
                """
                SELECT d.*,
                       (SELECT COUNT(*) FROM records r WHERE r.device_id = d.device_id) AS record_count,
                       (SELECT MAX(durable_through) FROM sync_progress p WHERE p.device_id = d.device_id) AS max_ack,
                       (SELECT COUNT(*) FROM alerts a WHERE a.device_id = d.device_id AND a.status = 'open') AS open_alerts,
                       (SELECT COUNT(*) FROM device_commands c WHERE c.device_id = d.device_id AND c.status = 'queued') AS queued_commands
                FROM devices d
                ORDER BY d.last_seen_at DESC, d.device_id ASC
                """
            ).fetchall()
            out = []
            for r in rows:
                item = dict(r)
                item["has_mgmt_key"] = bool(item.pop("mgmt_key", ""))
                item["channel_plan"] = _loads_safe(item.pop("channel_plan_json", "{}"), {})
                item["last_heartbeat"] = _loads_safe(item.pop("last_heartbeat_json", "{}"), {})
                out.append(item)
            return out

    def get_device(self, device_id: str, *, include_secret: bool = False) -> dict[str, Any] | None:
        with self.db.read() as conn:
            r = conn.execute("SELECT * FROM devices WHERE device_id = ?", (device_id,)).fetchone()
            if not r:
                return None
            item = dict(r)
            secret = item.pop("mgmt_key", "")
            item["has_mgmt_key"] = bool(secret)
            if include_secret:
                item["mgmt_key"] = secret
            item["channel_plan"] = _loads_safe(item.pop("channel_plan_json", "{}"), {})
            item["last_heartbeat"] = _loads_safe(item.pop("last_heartbeat_json", "{}"), {})
            prog = conn.execute(
                "SELECT generation, client, durable_through, updated_at FROM sync_progress "
                "WHERE device_id = ? ORDER BY generation DESC, client ASC",
                (device_id,),
            ).fetchall()
            item["sync_progress"] = [dict(p) for p in prog]
            item["record_count"] = conn.execute(
                "SELECT COUNT(*) FROM records WHERE device_id = ?", (device_id,)
            ).fetchone()[0]
            return item

    def upsert_device_settings(self, device_id: str, patch: dict[str, Any]) -> dict[str, Any]:
        now = time.time()
        with self.db.write() as conn:
            exists = conn.execute(
                "SELECT 1 FROM devices WHERE device_id = ?", (device_id,)
            ).fetchone()
            if not exists:
                conn.execute(
                    "INSERT INTO devices (device_id, created_at) VALUES (?, ?)", (device_id, now)
                )
            allowed = {
                "alias",
                "mgmt_url",
                "mgmt_key",
                "expected_country",
                "offline_timeout_s",
            }
            sets = []
            vals: list[Any] = []
            for k, v in patch.items():
                if k in allowed and v is not None:
                    sets.append(f"{k} = ?")
                    vals.append(v)
                elif k == "channel_plan" and isinstance(v, dict):
                    sets.append("channel_plan_json = ?")
                    vals.append(json.dumps(v, separators=(",", ":")))
            if sets:
                vals.append(device_id)
                conn.execute(f"UPDATE devices SET {', '.join(sets)} WHERE device_id = ?", vals)
        return self.get_device(device_id) or {}

    def get_heartbeats(self, device_id: str, limit: int = 100) -> list[dict[str, Any]]:
        with self.db.read() as conn:
            rows = conn.execute(
                "SELECT * FROM device_heartbeats WHERE device_id = ? ORDER BY received_at DESC LIMIT ?",
                (device_id, limit),
            ).fetchall()
            out = []
            for r in rows:
                d = dict(r)
                d["rx"] = _loads_safe(d.pop("rx_json", "[]"), [])
                d.pop("raw_json", None)
                out.append(d)
            return out

    def insert_heartbeat(
        self, conn: sqlite3.Connection, device_id: str, hb: dict[str, Any], now: float
    ) -> dict[str, Any] | None:
        prev = conn.execute(
            "SELECT lost, received_at FROM device_heartbeats WHERE device_id = ? ORDER BY id DESC LIMIT 1",
            (device_id,),
        ).fetchone()
        rx = hb.get("rx") or []
        source = 1 if ("mask" in hb or "used" in hb or "internal" in hb) else 0
        conn.execute(
            """
            INSERT INTO device_heartbeats
            (device_id, source, received_at, session, phase, mask, channel, rx_json,
             used_bytes, writable_bytes, pending, index_state, lost, internal_free, raw_json)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                device_id,
                source,
                now,
                int(hb.get("session", 0)),
                int(hb.get("phase", 0)),
                int(hb.get("mask", 0)),
                int(hb.get("ch", 0)),
                json.dumps(rx, separators=(",", ":")),
                int(hb.get("used", 0)),
                int(hb.get("writable", 0)),
                int(hb.get("pending", 0)),
                int(hb.get("index", 0)),
                int(hb.get("lost", 0)),
                int(hb.get("internal", 0)),
                json.dumps(hb, separators=(",", ":")),
            ),
        )
        return dict(prev) if prev else None

    # ---- Sync progress & durable prefix ----

    def advance_contiguous_prefix(
        self, conn: sqlite3.Connection, device_id: str, generation: str, client: int
    ) -> int:
        row = conn.execute(
            "SELECT durable_through FROM sync_progress WHERE device_id = ? AND generation = ? AND client = ?",
            (device_id, generation, client),
        ).fetchone()
        cur = int(row["durable_through"]) if row else 0
        while conn.execute(
            "SELECT 1 FROM records WHERE device_id = ? AND generation = ? AND client = ? AND rec_id = ?",
            (device_id, generation, client, cur + 1),
        ).fetchone():
            cur += 1
        conn.execute(
            "INSERT OR REPLACE INTO sync_progress (device_id, generation, client, durable_through, updated_at) "
            "VALUES (?, ?, ?, ?, ?)",
            (device_id, generation, client, cur, time.time()),
        )
        return cur

    def query_progress(self) -> dict[str, Any]:
        with self.db.read() as conn:
            rows = conn.execute(
                "SELECT device_id, generation, client, durable_through, updated_at "
                "FROM sync_progress ORDER BY device_id, generation, client"
            ).fetchall()
            total = conn.execute("SELECT COUNT(*) FROM records").fetchone()[0]
            return {
                "total": total,
                "progress": [
                    {
                        "device": r["device_id"],
                        "generation": r["generation"],
                        "client": r["client"],
                        "through": str(r["durable_through"]),
                        "updatedAt": r["updated_at"],
                    }
                    for r in rows
                ],
            }

    # ---- Alerts ----

    def list_alert_rules(self) -> list[dict[str, Any]]:
        with self.db.read() as conn:
            rows = conn.execute("SELECT * FROM alert_rules ORDER BY id ASC").fetchall()
            out = []
            for r in rows:
                d = dict(r)
                d["params"] = _loads_safe(d.pop("params_json", "{}"), {})
                d["enabled"] = bool(d["enabled"])
                out.append(d)
            return out

    def create_alert_rule(self, data: dict[str, Any]) -> dict[str, Any]:
        now = time.time()
        with self.db.write() as conn:
            cur = conn.execute(
                "INSERT INTO alert_rules (name, rule_type, device_id, params_json, severity, cooldown_s, enabled, created_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                (
                    data["name"],
                    data["rule_type"],
                    data.get("device_id", ""),
                    json.dumps(data.get("params", {}), separators=(",", ":")),
                    data.get("severity", "warning"),
                    int(data.get("cooldown_s", 300)),
                    1 if data.get("enabled", True) else 0,
                    now,
                ),
            )
            rid = cur.lastrowid
        return next(r for r in self.list_alert_rules() if r["id"] == rid)

    def update_alert_rule(self, rule_id: int, data: dict[str, Any]) -> dict[str, Any] | None:
        with self.db.write() as conn:
            row = conn.execute("SELECT * FROM alert_rules WHERE id = ?", (rule_id,)).fetchone()
            if not row:
                return None
            sets = []
            vals: list[Any] = []
            for k in ("name", "rule_type", "device_id", "severity", "cooldown_s"):
                if k in data and data[k] is not None:
                    sets.append(f"{k} = ?")
                    vals.append(data[k])
            if "params" in data and data["params"] is not None:
                sets.append("params_json = ?")
                vals.append(json.dumps(data["params"], separators=(",", ":")))
            if "enabled" in data and data["enabled"] is not None:
                sets.append("enabled = ?")
                vals.append(1 if data["enabled"] else 0)
            if sets:
                vals.append(rule_id)
                conn.execute(f"UPDATE alert_rules SET {', '.join(sets)} WHERE id = ?", vals)
        return next((r for r in self.list_alert_rules() if r["id"] == rule_id), None)

    def delete_alert_rule(self, rule_id: int) -> bool:
        with self.db.write() as conn:
            cur = conn.execute("DELETE FROM alert_rules WHERE id = ?", (rule_id,))
            return cur.rowcount > 0

    def list_alerts(
        self, *, status: str = "", device_id: str = "", limit: int = 100, offset: int = 0
    ) -> dict[str, Any]:
        where = []
        args: list[Any] = []
        if status:
            where.append("status = ?")
            args.append(status)
        if device_id:
            where.append("device_id = ?")
            args.append(device_id)
        clause = f"WHERE {' AND '.join(where)}" if where else ""
        with self.db.read() as conn:
            total = conn.execute(f"SELECT COUNT(*) FROM alerts {clause}", args).fetchone()[0]
            rows = conn.execute(
                f"SELECT * FROM alerts {clause} ORDER BY created_at DESC LIMIT ? OFFSET ?",
                [*args, limit, offset],
            ).fetchall()
            items = []
            for r in rows:
                d = dict(r)
                d["detail"] = _loads_safe(d.pop("detail_json", "{}"), {})
                items.append(d)
            return {"total": total, "items": items}

    def ack_alert(self, alert_id: int, status: str = "acked") -> bool:
        with self.db.write() as conn:
            cur = conn.execute(
                "UPDATE alerts SET status = ?, acked_at = ? WHERE id = ?",
                (status, time.time(), alert_id),
            )
            return cur.rowcount > 0

    # ---- Device Commands Queue ----

    def enqueue_command(self, device_id: str, cmd: str, params: dict[str, Any]) -> dict[str, Any]:
        now = time.time()
        with self.db.write() as conn:
            cur = conn.execute(
                "INSERT INTO device_commands (device_id, cmd, params_json, status, created_at) "
                "VALUES (?, ?, ?, 'queued', ?)",
                (device_id, cmd, json.dumps(params, separators=(",", ":")), now),
            )
            cid = cur.lastrowid
            row = conn.execute("SELECT * FROM device_commands WHERE id = ?", (cid,)).fetchone()
            return _fmt_cmd(dict(row))

    def list_commands(self, device_id: str, limit: int = 50) -> list[dict[str, Any]]:
        with self.db.read() as conn:
            rows = conn.execute(
                "SELECT * FROM device_commands WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                (device_id, limit),
            ).fetchall()
            return [_fmt_cmd(dict(r)) for r in rows]

    def list_queued_commands(self, device_id: str) -> list[dict[str, Any]]:
        with self.db.read() as conn:
            rows = conn.execute(
                "SELECT * FROM device_commands WHERE device_id = ? AND status = 'queued' ORDER BY id ASC",
                (device_id,),
            ).fetchall()
            return [_fmt_cmd(dict(r)) for r in rows]

    def complete_command(
        self, cmd_id: int, status: str, result: dict[str, Any] | None = None, error_text: str = ""
    ) -> None:
        with self.db.write() as conn:
            conn.execute(
                "UPDATE device_commands SET status = ?, result_json = ?, error_text = ?, executed_at = ? WHERE id = ?",
                (
                    status,
                    json.dumps(result or {}, separators=(",", ":")),
                    error_text,
                    time.time(),
                    cmd_id,
                ),
            )

    # ---- Settings ----

    def get_setting(self, key: str, default: str = "") -> str:
        with self.db.read() as conn:
            row = conn.execute("SELECT value FROM server_settings WHERE key = ?", (key,)).fetchone()
            return str(row["value"]) if row else default

    def set_setting(self, key: str, value: str) -> None:
        with self.db.write() as conn:
            conn.execute(
                "INSERT OR REPLACE INTO server_settings (key, value, updated_at) VALUES (?, ?, ?)",
                (key, value, time.time()),
            )

    # ---- Storage Stats ----

    def storage_stats(self) -> dict[str, Any]:
        with self.db.read() as conn:
            total_records = conn.execute("SELECT COUNT(*) FROM records").fetchone()[0]
            total_devices = conn.execute("SELECT COUNT(*) FROM devices").fetchone()[0]
            total_heartbeats = conn.execute("SELECT COUNT(*) FROM device_heartbeats").fetchone()[0]
            by_type_rows = conn.execute(
                "SELECT rec_type, COUNT(*) AS cnt, COALESCE(SUM(LENGTH(raw_hr3)), 0) AS raw_bytes "
                "FROM records GROUP BY rec_type ORDER BY rec_type"
            ).fetchall()
            by_device_rows = conn.execute(
                "SELECT device_id, COUNT(*) AS cnt, MIN(utc_us) AS min_utc, MAX(utc_us) AS max_utc "
                "FROM records GROUP BY device_id ORDER BY cnt DESC"
            ).fetchall()
            return {
                "db_size_bytes": self.db.db_size_bytes(),
                "total_records": total_records,
                "total_devices": total_devices,
                "total_heartbeats": total_heartbeats,
                "by_type": [dict(r) for r in by_type_rows],
                "by_device": [dict(r) for r in by_device_rows],
            }


def _loads_safe(text: str, default: Any) -> Any:
    try:
        return json.loads(text) if text else default
    except Exception:
        return default


def _fmt_cmd(row: dict[str, Any]) -> dict[str, Any]:
    row["params"] = _loads_safe(row.pop("params_json", "{}"), {})
    row["result"] = _loads_safe(row.pop("result_json", "{}"), {})
    return row
