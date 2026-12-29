"""HTTP/HTTPS RP1 ingest endpoints compatible with firmware report.c and tools/receiver.py."""
from __future__ import annotations

import hmac
import sqlite3
import struct
from fastapi import APIRouter, HTTPException, Request, Response

from server.config import ServerConfig
from server.ingest.pipeline import IngestPipeline


def create_ingest_router(cfg: ServerConfig, pipeline: IngestPipeline) -> APIRouter:
    router = APIRouter(tags=["ingest"])
    allowed_devices = cfg.allowed_device_set()

    def _check_auth(request: Request) -> None:
        if not cfg.ingest_token:
            return
        hdr = request.headers.get("authorization", "")
        if not hdr.startswith("Bearer ") or not hmac.compare_digest(hdr[7:], cfg.ingest_token):
            raise HTTPException(status_code=401, detail="unauthorized")

    async def _handle_post(request: Request) -> dict:
        _check_auth(request)
        device = request.headers.get("x-probe-device", "default")
        if allowed_devices and device.lower() not in allowed_devices:
            raise HTTPException(status_code=400, detail="unexpected device")
        try:
            client = int(request.headers.get("x-probe-client", "0"))
            action = request.headers.get("x-probe-action", "")
            if action == "verify-prefix":
                return pipeline.verify_prefix(
                    device=device,
                    generation=request.headers.get("x-probe-generation", ""),
                    client=client,
                    tx=request.headers.get("x-probe-tx", ""),
                    expected_through=request.headers.get("x-probe-expected-through", "0"),
                )
            body = await request.body()
            if not 0 < len(body) <= 16384:
                raise ValueError("invalid length")
            source_ip = request.client.host if request.client else ""
            return pipeline.ingest_bytes(
                body,
                device=device,
                client=client,
                tx=request.headers.get("x-probe-tx"),
                expected_generation=request.headers.get("x-probe-generation"),
                source_ip=source_ip,
            )
        except (KeyError, ValueError, TypeError, struct.error, IndexError, sqlite3.Error) as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @router.head("/")
    @router.head("/api/v1/ingest")
    async def head_ok() -> Response:
        return Response(status_code=200)

    @router.post("/")
    @router.post("/api/v1/ingest")
    async def post_ingest(request: Request) -> dict:
        return await _handle_post(request)

    @router.get("/status")
    @router.get("/progress")
    async def legacy_progress(request: Request) -> dict:
        _check_auth(request)
        return pipeline.repo.query_progress()

    return router
