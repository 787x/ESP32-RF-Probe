"""SQLite WAL database initialization, connection management, and legacy migration."""
from __future__ import annotations

import os
import sqlite3
import threading
import time
from contextlib import contextmanager
from pathlib import Path
from typing import Iterator

SCHEMA_PATH = Path(__file__).resolve().parent / "schema.sql"


class Database:
    """Thread-safe SQLite WAL database wrapper with strict durability for RP1 ACK."""

    def __init__(self, path: str) -> None:
        self.path = path
        self._write_lock = threading.RLock()
        if path != ":memory:":
            Path(path).parent.mkdir(parents=True, exist_ok=True)
        self._init_schema()

    def connect(self) -> sqlite3.Connection:
        conn = sqlite3.connect(self.path, timeout=30.0, check_same_thread=False)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA synchronous=FULL")
        conn.execute("PRAGMA foreign_keys=ON")
        conn.execute("PRAGMA busy_timeout=15000")
        return conn

    def _init_schema(self) -> None:
        schema_sql = SCHEMA_PATH.read_text(encoding="utf-8")
        with self.write() as conn:
            conn.executescript(schema_sql)
            self._seed_default_rules(conn)

    @staticmethod
    def _seed_default_rules(conn: sqlite3.Connection) -> None:
        count = conn.execute("SELECT COUNT(*) FROM alert_rules").fetchone()[0]
        if count > 0:
            return
        now = time.time()
        defaults = [
            ("设备离线告警", "device_offline", "", '{"timeout_s": 300}', "warning", 600, 1, now),
            ("异区国家码检测", "foreign_country", "", '{}', "warning", 300, 1, now),
            ("多国家码冲突 BSSID", "country_conflict", "", '{}', "critical", 300, 1, now),
            ("信道高负载告警", "high_channel_load", "", '{"fps_threshold": 120, "bss_load_pct": 80}', "warning", 300, 1, now),
            ("802.15.4 强能量干扰", "ed_interference", "", '{"dbm_threshold": -55}', "warning", 300, 1, now),
            ("探针丢包突增告警", "probe_drop_spike", "", '{"delta_threshold": 100}', "warning", 300, 1, now),
        ]
        conn.executemany(
            "INSERT INTO alert_rules (name, rule_type, device_id, params_json, severity, cooldown_s, enabled, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
            defaults,
        )

    @contextmanager
    def read(self) -> Iterator[sqlite3.Connection]:
        conn = self.connect()
        try:
            yield conn
        finally:
            conn.close()

    @contextmanager
    def write(self) -> Iterator[sqlite3.Connection]:
        with self._write_lock:
            conn = self.connect()
            try:
                with conn:
                    yield conn
            finally:
                conn.close()

    def db_size_bytes(self) -> int:
        if self.path == ":memory:":
            return 0
        total = 0
        for suffix in ("", "-wal", "-shm"):
            p = self.path + suffix
            if os.path.exists(p):
                total += os.path.getsize(p)
        return total

    def wal_checkpoint(self) -> dict[str, int]:
        with self._write_lock:
            conn = self.connect()
            try:
                row = conn.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()
                return {
                    "busy": int(row[0]) if row else 0,
                    "log": int(row[1]) if row else 0,
                    "checkpointed": int(row[2]) if row else 0,
                }
            finally:
                conn.close()
