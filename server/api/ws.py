"""WebSocket endpoint for real-time updates (alerts, heartbeats, command results)."""
from __future__ import annotations

import hmac
from fastapi import APIRouter, WebSocket, WebSocketDisconnect

from server.config import ServerConfig
from server.services.ws_hub import WsHub


def create_ws_router(cfg: ServerConfig, hub: WsHub) -> APIRouter:
    router = APIRouter(tags=["ws"])

    @router.websocket("/ws/live")
    async def ws_live(ws: WebSocket) -> None:
        if cfg.admin_token:
            token = ws.query_params.get("token", "")
            if not token or not hmac.compare_digest(token, cfg.admin_token):
                await ws.close(code=4401)
                return
        await hub.connect(ws)
        try:
            while True:
                # Keep connection alive; ignore client pings/messages
                await ws.receive_text()
        except WebSocketDisconnect:
            hub.disconnect(ws)
        except Exception:
            hub.disconnect(ws)

    return router
