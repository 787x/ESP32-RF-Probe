"""Device management, heartbeats, sync progress, and active RP1 probe control APIs."""
from __future__ import annotations

from typing import Any

from fastapi import APIRouter, Depends, HTTPException
from pydantic import BaseModel, Field

from server.db.repository import Repository
from server.services.probe_control import ProbeController


class DevicePatch(BaseModel):
    alias: str | None = None
    mgmt_url: str | None = None
    mgmt_key: str | None = None
    expected_country: str | None = Field(default=None, max_length=3)
    offline_timeout_s: int | None = Field(default=None, ge=10, le=86400)
    channel_plan: dict[str, int] | None = None


class CommandRequest(BaseModel):
    cmd: str = Field(..., min_length=1, max_length=64)
    params: dict[str, Any] = Field(default_factory=dict)
    queue_if_offline: bool = True


def create_devices_router(repo: Repository, controller: ProbeController, guard) -> APIRouter:
    router = APIRouter(prefix="/api/v1/devices", tags=["devices"], dependencies=[Depends(guard)])

    @router.get("")
    async def list_devices() -> dict[str, Any]:
        return {"devices": repo.list_devices()}

    @router.get("/{device_id}")
    async def get_device(device_id: str) -> dict[str, Any]:
        dev = repo.get_device(device_id)
        if not dev:
            raise HTTPException(status_code=404, detail="device not found")
        return dev

    @router.put("/{device_id}")
    async def update_device(device_id: str, body: DevicePatch) -> dict[str, Any]:
        patch = body.model_dump(exclude_none=True)
        if "expected_country" in patch:
            patch["expected_country"] = patch["expected_country"].strip().upper()
        return repo.upsert_device_settings(device_id, patch)

    @router.get("/{device_id}/heartbeats")
    async def get_heartbeats(device_id: str, limit: int = 100) -> dict[str, Any]:
        return {"items": repo.get_heartbeats(device_id, limit=min(500, max(1, limit)))}

    @router.get("/{device_id}/commands")
    async def list_commands(device_id: str, limit: int = 50) -> dict[str, Any]:
        return {"items": repo.list_commands(device_id, limit=min(200, max(1, limit)))}

    @router.post("/{device_id}/command")
    async def send_command(device_id: str, body: CommandRequest) -> dict[str, Any]:
        try:
            return await controller.execute_for_device(
                device_id, body.cmd, body.params, queue_if_offline=body.queue_if_offline
            )
        except ValueError as exc:
            raise HTTPException(status_code=404, detail=str(exc)) from exc
        except Exception as exc:
            raise HTTPException(status_code=502, detail=f"probe rpc failed: {exc}") from exc

    return router
