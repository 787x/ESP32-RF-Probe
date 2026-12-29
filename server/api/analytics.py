"""Historical analytics APIs: summary (PR11 parity), BLE, IEEE 802.15.4 / ED, CSI."""
from __future__ import annotations

from typing import Any

from fastapi import APIRouter, Depends, Query

from server.analytics.protocol_views import analyze_ble, analyze_csi, analyze_ieee_ed
from server.analytics.summary_engine import run_summary
from server.db.database import Database


def _parse_devices(devices: str) -> list[str] | None:
    if not devices or devices.strip() == "":
        return None
    out = [d.strip() for d in devices.split(",") if d.strip()]
    return out or None


def create_analytics_router(db: Database, guard) -> APIRouter:
    router = APIRouter(prefix="/api/v1/analytics", tags=["analytics"], dependencies=[Depends(guard)])

    @router.get("/summary")
    async def summary(
        devices: str = Query(default="", description="Comma-separated device IDs; empty = all"),
        group: str = Query(default="spectrum"),
        types: int = Query(default=314, ge=0, le=4095),
        protocol: int = Query(default=0, ge=0, le=4),
        band: int = Query(default=0),
        channel: int = Query(default=0, ge=0, le=177),
        identity: str = Query(default=""),
        country: str = Query(default=""),
        utc: bool = Query(default=True),
        since: int | None = Query(default=None),
        until: int | None = Query(default=None),
        bucket: int = Query(default=0, ge=0, le=2592000),
        split: bool = Query(default=False),
        capacity: int = Query(default=20000, ge=1, le=50000),
    ) -> dict[str, Any]:
        return run_summary(
            db,
            device_ids=_parse_devices(devices),
            group=group,
            types_mask=types,
            protocol=protocol,
            band=band,
            channel=channel,
            identity=identity,
            country=country,
            utc=utc,
            since=since,
            until=until,
            bucket_s=bucket,
            split=split,
            capacity=capacity,
        )

    @router.get("/ble")
    async def ble(
        devices: str = Query(default=""),
        utc: bool = Query(default=True),
        since: int | None = Query(default=None),
        until: int | None = Query(default=None),
        limit: int = Query(default=500, ge=1, le=2000),
    ) -> dict[str, Any]:
        return analyze_ble(
            db,
            device_ids=_parse_devices(devices),
            utc=utc,
            since=since,
            until=until,
            limit=limit,
        )

    @router.get("/ieee")
    async def ieee_ed(
        devices: str = Query(default=""),
        utc: bool = Query(default=True),
        since: int | None = Query(default=None),
        until: int | None = Query(default=None),
        bucket: int = Query(default=60, ge=1, le=86400),
    ) -> dict[str, Any]:
        return analyze_ieee_ed(
            db,
            device_ids=_parse_devices(devices),
            utc=utc,
            since=since,
            until=until,
            bucket_s=bucket,
        )

    @router.get("/csi")
    async def csi(
        devices: str = Query(default=""),
        utc: bool = Query(default=True),
        since: int | None = Query(default=None),
        until: int | None = Query(default=None),
        limit: int = Query(default=200, ge=1, le=1000),
    ) -> dict[str, Any]:
        return analyze_csi(
            db,
            device_ids=_parse_devices(devices),
            utc=utc,
            since=since,
            until=until,
            limit=limit,
        )

    return router
