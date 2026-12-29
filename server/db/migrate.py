"""Import legacy tools/receiver.py SQLite database (records_v2 / progress_v2) into server DB."""
from __future__ import annotations

import sqlite3
from typing import Any

from server.ingest.pipeline import IngestPipeline


def import_legacy_sqlite(legacy_path: str, pipeline: IngestPipeline) -> dict[str, int]:
    """Read records_v2 from a legacy receiver.py database and ingest idempotently."""
    conn = sqlite3.connect(legacy_path)
    imported = 0
    skipped = 0
    errors = 0
    try:
        tables = {
            r[0]
            for r in conn.execute(
                "SELECT name FROM sqlite_master WHERE type='table'"
            ).fetchall()
        }
        if "records_v2" not in tables:
            return {"imported": 0, "skipped": 0, "errors": 0}
        rows = conn.execute(
            "SELECT device, generation, client, rec_id, data FROM records_v2 "
            "ORDER BY device, generation, client, CAST(rec_id AS INTEGER) ASC"
        ).fetchall()
        for device, generation, client, _rec_id, raw in rows:
            try:
                pipeline.ingest_bytes(
                    bytes(raw),
                    device=str(device),
                    client=int(client),
                    expected_generation=str(generation),
                )
                imported += 1
            except ValueError:
                skipped += 1
            except Exception:
                errors += 1
    finally:
        conn.close()
    return {"imported": imported, "skipped": skipped, "errors": errors}
