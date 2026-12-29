"""
Active probe control over HTTP RP1 RPC (direct LAN or triggered automatically
when a time-slice probe enters its online management window).
"""
from __future__ import annotations

import asyncio
import json
import logging
import secrets
from typing import Any

import httpx

from server.db.repository import Repository
from server.services.ws_hub import WsHub

log = logging.getLogger("probe.control")


class ProbeController:
    def __init__(self, repo: Repository, hub: WsHub) -> None:
        self.repo = repo
        self.hub = hub
        self._loop: asyncio.AbstractEventLoop | None = None
        self._active_flushes: set[str] = set()

    def bind_loop(self, loop: asyncio.AbstractEventLoop) -> None:
        self._loop = loop

    async def send_rp1(
        self,
        mgmt_url: str,
        mgmt_key: str,
        cmd: str,
        params: dict[str, Any] | None = None,
        *,
        timeout_s: float = 8.0,
    ) -> dict[str, Any]:
        """Send one RP1 command over HTTP POST /rpc matching tools/probe.py."""
        url = mgmt_url.rstrip("/")
        if not url.endswith("/rpc"):
            url = url + "/rpc"
        ident = secrets.token_hex(4)
        key = mgmt_key.strip() or "-"
        body_obj = {"cmd": cmd, **(params or {})}
        wire = f"RP1 {ident} {key} {json.dumps(body_obj, separators=(',', ':'))}"
        if len(wire.encode("utf-8")) > 12288:
            raise ValueError("RP1 command exceeds 12 KiB limit")

        async with httpx.AsyncClient(timeout=timeout_s, verify=False) as client:
            resp = await client.post(
                url,
                content=wire.encode("utf-8"),
                headers={"Content-Type": "text/plain"},
            )
            resp.raise_for_status()
            data = resp.json()
            if isinstance(data, dict) and data.get("state") in ("accepted", "running") and data.get("ticket"):
                # Poll once if detached apply/command is running
                await asyncio.sleep(0.5)
            return data

    async def execute_for_device(
        self,
        device_id: str,
        cmd: str,
        params: dict[str, Any] | None = None,
        *,
        queue_if_offline: bool = True,
    ) -> dict[str, Any]:
        dev = self.repo.get_device(device_id, include_secret=True)
        if not dev:
            raise ValueError("device not found")
        mgmt_url = (dev.get("mgmt_url") or "").strip()
        if not mgmt_url and dev.get("last_ip"):
            mgmt_url = f"http://{dev['last_ip']}"
        mgmt_key = dev.get("mgmt_key") or "-"

        if not mgmt_url:
            if queue_if_offline:
                queued = self.repo.enqueue_command(device_id, cmd, params or {})
                return {"mode": "queued", "command": queued}
            raise ValueError("device management URL not configured")

        try:
            result = await self.send_rp1(mgmt_url, mgmt_key, cmd, params)
            # If this was a status or channel plan fetch, cache channelPlan on device
            if isinstance(result, dict) and "channelPlan" in result:
                self.repo.upsert_device_settings(device_id, {"channel_plan": result["channelPlan"]})
            return {"mode": "immediate", "result": result}
        except Exception as exc:
            if queue_if_offline:
                queued = self.repo.enqueue_command(device_id, cmd, params or {})
                return {"mode": "queued", "reason": str(exc), "command": queued}
            raise

    async def flush_queued_commands(self, device_id: str, source_ip: str = "") -> list[dict[str, Any]]:
        """Execute queued commands when a probe checks in (e.g., during time-slice window)."""
        if device_id in self._active_flushes:
            return []
        queued = self.repo.list_queued_commands(device_id)
        if not queued:
            return []
        dev = self.repo.get_device(device_id, include_secret=True)
        if not dev:
            return []
        mgmt_url = (dev.get("mgmt_url") or "").strip()
        if not mgmt_url and (source_ip or dev.get("last_ip")):
            mgmt_url = f"http://{source_ip or dev['last_ip']}"
        if not mgmt_url:
            return []
        mgmt_key = dev.get("mgmt_key") or "-"

        self._active_flushes.add(device_id)
        executed: list[dict[str, Any]] = []
        try:
            for item in queued:
                try:
                    res = await self.send_rp1(mgmt_url, mgmt_key, item["cmd"], item["params"])
                    self.repo.complete_command(item["id"], "done", result=res)
                    item["status"] = "done"
                    item["result"] = res
                    executed.append(item)
                except Exception as exc:
                    self.repo.complete_command(item["id"], "failed", error_text=str(exc))
                    item["status"] = "failed"
                    item["error_text"] = str(exc)
                    executed.append(item)
                    break  # Stop draining if probe went back offline
            if executed:
                await self.hub.broadcast("commands_flushed", {"device_id": device_id, "items": executed})
        finally:
            self._active_flushes.discard(device_id)
        return executed

    def notify_device_online(self, device_id: str, source_ip: str = "") -> None:
        if self._loop and self._loop.is_running():
            asyncio.run_coroutine_threadsafe(
                self.flush_queued_commands(device_id, source_ip), self._loop
            )
