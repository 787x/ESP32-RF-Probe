"""Real-time alert evaluation engine with cooldown deduplication."""
from __future__ import annotations

import json
import time
from typing import Any

from server.db.repository import Repository
from server.services.ws_hub import WsHub


class AlertEngine:
    def __init__(self, repo: Repository, hub: WsHub) -> None:
        self.repo = repo
        self.hub = hub
        # Track observed country codes per (device_id, bssid) for conflict detection
        self._bssid_countries: dict[tuple[str, str], set[str]] = {}

    def _emit_if_not_cooled(
        self,
        rule: dict[str, Any],
        device_id: str,
        dedup_key: str,
        title: str,
        detail: dict[str, Any],
    ) -> dict[str, Any] | None:
        now = time.time()
        cooldown = max(10, int(rule.get("cooldown_s", 300)))
        with self.repo.db.write() as conn:
            last = conn.execute(
                "SELECT created_at FROM alerts WHERE dedup_key = ? ORDER BY created_at DESC LIMIT 1",
                (dedup_key,),
            ).fetchone()
            if last and (now - float(last["created_at"])) < cooldown:
                return None
            cur = conn.execute(
                "INSERT INTO alerts (rule_id, device_id, rule_type, dedup_key, severity, title, detail_json, status, created_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, 'open', ?)",
                (
                    rule["id"],
                    device_id,
                    rule["rule_type"],
                    dedup_key,
                    rule.get("severity", "warning"),
                    title,
                    json.dumps(detail, ensure_ascii=False, separators=(",", ":")),
                    now,
                ),
            )
            alert_id = cur.lastrowid
        alert = {
            "id": alert_id,
            "rule_id": rule["id"],
            "device_id": device_id,
            "rule_type": rule["rule_type"],
            "severity": rule.get("severity", "warning"),
            "title": title,
            "detail": detail,
            "status": "open",
            "created_at": now,
        }
        self.hub.emit_threadsafe("alert", alert)
        return alert

    def _matching_rules(self, rule_type: str, device_id: str) -> list[dict[str, Any]]:
        return [
            r
            for r in self.repo.list_alert_rules()
            if r["enabled"]
            and r["rule_type"] == rule_type
            and (not r["device_id"] or r["device_id"] == device_id)
        ]

    def on_record(self, device_id: str, norm: dict[str, Any]) -> None:
        rtype = norm["rec_type"]
        payload = (norm.get("parsed") or {}).get("payload") or {}

        # 1. Wi-Fi AP country checks (foreign_country & country_conflict)
        if rtype in (0, 1) and norm.get("country_code"):
            cc = norm["country_code"]
            cc2 = cc[:2]
            bssid = norm.get("identity") or ""
            dev = self.repo.get_device(device_id)
            expected = ((dev or {}).get("expected_country") or "").strip().upper()[:2]
            if expected and expected != "00" and cc2 != expected:
                for rule in self._matching_rules("foreign_country", device_id):
                    self._emit_if_not_cooled(
                        rule,
                        device_id,
                        f"foreign:{device_id}:{bssid}:{cc2}",
                        f"检测到异区国家码 {cc}（期望 {expected}）",
                        {"bssid": bssid, "ssid": norm.get("ssid", ""), "country": cc, "expected": expected, "channel": norm.get("channel", 0)},
                    )
            if bssid:
                key = (device_id, bssid)
                seen = self._bssid_countries.setdefault(key, set())
                seen.add(cc2)
                if len(seen) > 1:
                    codes = sorted(seen)
                    for rule in self._matching_rules("country_conflict", device_id):
                        self._emit_if_not_cooled(
                            rule,
                            device_id,
                            f"conflict:{device_id}:{bssid}",
                            f"BSSID {bssid} 广播多个国家码: {', '.join(codes)}",
                            {"bssid": bssid, "ssid": norm.get("ssid", ""), "countries": codes, "channel": norm.get("channel", 0)},
                        )

        # 2. Channel high load check (OBS_CHANNEL = 8)
        if rtype == 8:
            listen = int(payload.get("listen_us") or 0)
            frames = int(payload.get("frames") or 0)
            fps = (frames * 1e6 / listen) if listen > 0 else 0.0
            bss_load = payload.get("bss_load") or {}
            bss_pct = (bss_load["sum"] / bss_load["samples"] * 100.0 / 255.0) if bss_load.get("samples") else 0.0
            ch = norm.get("channel", 0)
            for rule in self._matching_rules("high_channel_load", device_id):
                p = rule.get("params") or {}
                fps_th = float(p.get("fps_threshold", 120))
                load_th = float(p.get("bss_load_pct", 80))
                if fps >= fps_th or bss_pct >= load_th:
                    self._emit_if_not_cooled(
                        rule,
                        device_id,
                        f"load:{device_id}:ch{ch}",
                        f"信道 {ch} 高负载（{fps:.1f} 帧/s, BSS Load {bss_pct:.0f}%）",
                        {"channel": ch, "fps": round(fps, 1), "bss_load_pct": round(bss_pct, 1)},
                    )

        # 3. 802.15.4 ED interference check (OBS_ED = 5)
        if rtype == 5:
            dbm = int(payload.get("dbm", -100))
            ch = norm.get("channel", 0)
            for rule in self._matching_rules("ed_interference", device_id):
                th = float((rule.get("params") or {}).get("dbm_threshold", -55))
                if dbm >= th:
                    self._emit_if_not_cooled(
                        rule,
                        device_id,
                        f"ed:{device_id}:ch{ch}",
                        f"802.15.4 信道 {ch} 强能量干扰 ({dbm} dBm)",
                        {"channel": ch, "dbm": dbm, "threshold": th},
                    )

    def on_heartbeat(
        self, device_id: str, hb: dict[str, Any], prev_hb: dict[str, Any] | None
    ) -> None:
        self.hub.emit_threadsafe("heartbeat", {"device_id": device_id, "heartbeat": hb})
        cur_lost = int(hb.get("lost", 0))
        prev_lost = int(prev_hb.get("lost", 0)) if prev_hb else cur_lost
        delta = cur_lost - prev_lost
        if delta > 0:
            for rule in self._matching_rules("probe_drop_spike", device_id):
                th = int((rule.get("params") or {}).get("delta_threshold", 100))
                if delta >= th:
                    self._emit_if_not_cooled(
                        rule,
                        device_id,
                        f"drops:{device_id}",
                        f"探针 {device_id} 丢包突增 +{delta}（累计 {cur_lost}）",
                        {"delta": delta, "total_lost": cur_lost},
                    )

    def check_offline_devices(self, default_timeout_s: int = 300) -> list[dict[str, Any]]:
        now = time.time()
        triggered: list[dict[str, Any]] = []
        for dev in self.repo.list_devices():
            last_seen = float(dev.get("last_seen_at") or 0)
            if last_seen <= 0:
                continue
            timeout = int(dev.get("offline_timeout_s") or default_timeout_s)
            elapsed = now - last_seen
            if elapsed > timeout:
                if dev.get("online_status") != "offline":
                    with self.repo.db.write() as conn:
                        conn.execute(
                            "UPDATE devices SET online_status = 'offline' WHERE device_id = ?",
                            (dev["device_id"],),
                        )
                for rule in self._matching_rules("device_offline", dev["device_id"]):
                    rule_to = int((rule.get("params") or {}).get("timeout_s", timeout))
                    if elapsed > rule_to:
                        a = self._emit_if_not_cooled(
                            rule,
                            dev["device_id"],
                            f"offline:{dev['device_id']}",
                            f"探针 {dev.get('alias') or dev['device_id']} 已离线 {int(elapsed)} 秒",
                            {"elapsed_s": int(elapsed), "timeout_s": rule_to},
                        )
                        if a:
                            triggered.append(a)
        return triggered
