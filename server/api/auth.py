"""Admin authentication dependency (Bearer token or X-Admin-Token header / query param)."""
from __future__ import annotations

import hmac
from fastapi import HTTPException, Request

from server.config import ServerConfig


def make_admin_guard(cfg: ServerConfig):
    async def verify_admin(request: Request) -> None:
        if not cfg.admin_token:
            return
        hdr = request.headers.get("authorization", "")
        token = hdr[7:] if hdr.startswith("Bearer ") else (
            request.headers.get("x-admin-token")
            or request.query_params.get("token", "")
        )
        if not token or not hmac.compare_digest(token, cfg.admin_token):
            raise HTTPException(status_code=401, detail="admin token required")

    return verify_admin
