"""Storage statistics, retention policy, raw record search, legacy import, and streaming export APIs."""
from __future__ import annotations

from typing import Any

from fastapi import APIRouter, Depends, HTTPException, Query
from fastapi.responses import StreamingResponse
from pydantic import BaseModel, Field

from server.analytics.export_service import query_records, stream_export
from server.db.migrate import import_legacy_sqlite
from server.db.repository import Repository
from server.ingest.pipeline import IngestPipeline
from server.services.retention_service import RetentionService


class RetentionPatch(BaseModel):
    retention_days: int | None = Field(default=None, ge=1, le=3650)
    max_db_mb: int | None = Field(default=None, ge=16, le=1048576)


class LegacyImportReq(BaseModel):
    path: str = Field(..., min_length=1)


def create_storage_router(
    repo: Repository,
    retention: RetentionService,
    pipeline: IngestPipeline,
    guard,
) -> APIRouter:
    router = APIRouter(prefix="/api/v1/storage", tags=["storage"], dependencies=[Depends(guard)])

    @router.get("/stats")
    async def stats() -> dict[str, Any]:
        data = repo.storage_stats()
        data["policy"] = retention.get_policy()
        return data

    @router.put("/policy")
    async def update_policy(body: RetentionPatch) -> dict[str, Any]:
        return retention.set_policy(
            retention_days=body.retention_days, max_db_mb=body.max_db_mb
        )

    @router.post("/cleanup")
    async def run_cleanup(days: int | None = Query(default=None, ge=1, le=3650)) -> dict[str, Any]:
        return retention.run_cleanup(force_days=days)

    @router.post("/import-legacy")
    async def import_legacy(body: LegacyImportReq) -> dict[str, Any]:
        try:
            return import_legacy_sqlite(body.path, pipeline)
        except Exception as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @router.get("/records")
    async def search_records(
        device_id: str = "",
        rec_type: int | None = Query(default=None),
        protocol: int = 0,
        band: int = 0,
        channel: int = 0,
        identity: str = "",
        country: str = "",
        since: int | None = None,
        until: int | None = None,
        limit: int = Query(default=100, ge=1, le=500),
        offset: int = Query(default=0, ge=0),
    ) -> dict[str, Any]:
        return query_records(
            repo.db,
            device_id=device_id,
            rec_type=rec_type,
            protocol=protocol,
            band=band,
            channel=channel,
            identity=identity,
            country=country,
            since=since,
            until=until,
            limit=limit,
            offset=offset,
        )

    @router.get("/export")
    async def export_records(
        fmt: str = Query(default="jsonl", pattern="^(jsonl|csv|hr3)$"),
        device_id: str = "",
        rec_type: int | None = Query(default=None),
        protocol: int = 0,
        band: int = 0,
        channel: int = 0,
        identity: str = "",
        country: str = "",
        since: int | None = None,
        until: int | None = None,
    ) -> StreamingResponse:
        media = {
            "jsonl": "application/x-ndjson",
            "csv": "text/csv; charset=utf-8",
            "hr3": "application/octet-stream",
        }[fmt]
        ext = {"jsonl": "jsonl", "csv": "csv", "hr3": "hr3"}[fmt]
        gen = stream_export(
            repo.db,
            fmt=fmt,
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
        return StreamingResponse(
            gen,
            media_type=media,
            headers={"Content-Disposition": f'attachment; filename="probe-export.{ext}"'},
        )

    return router
