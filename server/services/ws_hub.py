"""WebSocket broadcast hub for real-time dashboard updates and alerts."""
from __future__ import annotations

import asyncio
import json
from typing import Any

from fastapi import WebSocket


class WsHub:
    def __init__(self) -> None:
        self._clients: set[WebSocket] = set()
        self._loop: asyncio.AbstractEventLoop | None = None

    def bind_loop(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self._clients.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self._clients.discard(ws)

    async def broadcast(self, event_type: str, data: dict[str, Any]) -> None:
        if not self._clients:
            return
        msg = json.dumps({"event": event_type, "data": data}, ensure_ascii=False, separators=(",", ":"))
        dead: list[WebSocket] = []
        for ws in list(self._clients):
            try:
                await ws.send_text(msg)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self._clients.discard(ws)

    def emit_threadsafe(self, event_type: str, data: dict[str, Any]) -> None:
        if self._loop and self._loop.is_running() and self._clients:
            asyncio.run_coroutine_threadsafe(self.broadcast(event_type, data), self._loop)
