"""Alert rules and alert events APIs."""
from __future__ import annotations

from typing import Any

from fastapi import APIRouter, Depends, HTTPException
from pydantic import BaseModel, Field

from server.db.repository import Repository


class AlertRuleIn(BaseModel):
    name: str = Field(..., min_length=1, max_length=80)
    rule_type: str
    device_id: str = ""
    params: dict[str, Any] = Field(default_factory=dict)
    severity: str = "warning"
    cooldown_s: int = Field(default=300, ge=10, le=86400)
    enabled: bool = True


class AlertRulePatch(BaseModel):
    name: str | None = None
    rule_type: str | None = None
    device_id: str | None = None
    params: dict[str, Any] | None = None
    severity: str | None = None
    cooldown_s: int | None = Field(default=None, ge=10, le=86400)
    enabled: bool | None = None


def create_alerts_router(repo: Repository, guard) -> APIRouter:
    router = APIRouter(prefix="/api/v1/alerts", tags=["alerts"], dependencies=[Depends(guard)])

    @router.get("")
    async def list_alerts(
        status: str = "", device_id: str = "", limit: int = 100, offset: int = 0
    ) -> dict[str, Any]:
        return repo.list_alerts(
            status=status,
            device_id=device_id,
            limit=min(500, max(1, limit)),
            offset=max(0, offset),
        )

    @router.post("/{alert_id}/ack")
    async def ack_alert(alert_id: int) -> dict[str, Any]:
        if not repo.ack_alert(alert_id, "acked"):
            raise HTTPException(status_code=404, detail="alert not found")
        return {"ok": True, "id": alert_id}

    @router.get("/rules")
    async def list_rules() -> dict[str, Any]:
        return {"rules": repo.list_alert_rules()}

    @router.post("/rules")
    async def create_rule(body: AlertRuleIn) -> dict[str, Any]:
        return repo.create_alert_rule(body.model_dump())

    @router.put("/rules/{rule_id}")
    async def update_rule(rule_id: int, body: AlertRulePatch) -> dict[str, Any]:
        res = repo.update_alert_rule(rule_id, body.model_dump(exclude_none=True))
        if not res:
            raise HTTPException(status_code=404, detail="rule not found")
        return res

    @router.delete("/rules/{rule_id}")
    async def delete_rule(rule_id: int) -> dict[str, Any]:
        if not repo.delete_alert_rule(rule_id):
            raise HTTPException(status_code=404, detail="rule not found")
        return {"ok": True}

    return router
