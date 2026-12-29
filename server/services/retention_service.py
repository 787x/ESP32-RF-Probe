"""Automated data retention, quota cleanup, and SQLite WAL maintenance."""
from __future__ import annotations

import time
from typing import Any

from server.config import ServerConfig
from server.db.repository import Repository


class RetentionService:
    def __init__(self, cfg: ServerConfig, repo: Repository) -> None:
        self.cfg = cfg
        self.repo = repo

    def get_policy(self) -> dict[str, int]:
        days = int(self.repo.get_setting("retention_days", str(self.cfg.retention_days)))
        max_mb = int(self.repo.get_setting("max_db_mb", str(self.cfg.max_db_mb)))
        return {"retention_days": days, "max_db_mb": max_mb}

    def set_policy(self, *, retention_days: int | None = None, max_db_mb: int | None = None) -> dict[str, int]:
        if retention_days is not None:
            self.repo.set_setting("retention_days", str(max(1, int(retention_days))))
        if max_db_mb is not None:
            self.repo.set_setting("max_db_mb", str(max(16, int(max_db_mb))))
        return self.get_policy()

    def run_cleanup(self, *, force_days: int | None = None) -> dict[str, Any]:
        policy = self.get_policy()
        days = force_days if force_days is not None else policy["retention_days"]
        cutoff_s = time.time() - days * 86400
        deleted_records = 0
        deleted_heartbeats = 0

        with self.repo.db.write() as conn:
            cur = conn.execute("DELETE FROM records WHERE ingested_at < ?", (cutoff_s,))
            deleted_records += cur.rowcount
            cur2 = conn.execute("DELETE FROM device_heartbeats WHERE received_at < ?", (cutoff_s,))
            deleted_heartbeats += cur2.rowcount

        # Enforce DB size quota by trimming oldest records in batches
        max_bytes = policy["max_db_mb"] * 1024 * 1024
        quota_deleted = 0
        for _ in range(10):
            if self.repo.db.db_size_bytes() <= max_bytes:
                break
            with self.repo.db.write() as conn:
                cur = conn.execute(
                    "DELETE FROM records WHERE id IN (SELECT id FROM records ORDER BY ingested_at ASC LIMIT 2000)"
                )
                if cur.rowcount <= 0:
                    break
                quota_deleted += cur.rowcount

        ckpt = self.repo.db.wal_checkpoint()
        return {
            "deleted_records": deleted_records + quota_deleted,
            "deleted_heartbeats": deleted_heartbeats,
            "quota_deleted": quota_deleted,
            "wal_checkpoint": ckpt,
            "db_size_bytes": self.repo.db.db_size_bytes(),
        }
