"""FastAPI application factory and entry point for ESP32-C5-RF-Probe Server."""
from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
from typing import Any

from fastapi import FastAPI
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles

from server.api.alerts import create_alerts_router
from server.api.analytics import create_analytics_router
from server.api.auth import make_admin_guard
from server.api.devices import create_devices_router
from server.api.storage import create_storage_router
from server.api.ws import create_ws_router
from server.config import STATIC_DIR, ServerConfig
from server.db.database import Database
from server.db.repository import Repository
from server.ingest.http_ingest import create_ingest_router
from server.ingest.mqtt_worker import MqttWorker
from server.ingest.pipeline import IngestPipeline
from server.ingest.udp_listener import UdpListener
from server.services.alert_engine import AlertEngine
from server.services.probe_control import ProbeController
from server.services.retention_service import RetentionService
from server.services.ws_hub import WsHub


def create_app(cfg: ServerConfig | None = None) -> FastAPI:
    cfg = cfg or ServerConfig()
    db = Database(cfg.db_path)
    repo = Repository(db)
    hub = WsHub()
    alerts = AlertEngine(repo, hub)
    retention = RetentionService(cfg, repo)
    controller = ProbeController(repo, hub)

    def _on_record(device_id: str, norm: dict[str, Any]) -> None:
        alerts.on_record(device_id, norm)
        hub.emit_threadsafe(
            "record",
            {
                "device_id": device_id,
                "rec_id": norm["rec_id"],
                "rec_type": norm["rec_type"],
                "channel": norm["channel"],
            },
        )

    pipeline = IngestPipeline(
        repo,
        on_record=_on_record,
        on_heartbeat=alerts.on_heartbeat,
        on_device_online=controller.notify_device_online,
    )
    mqtt_worker = MqttWorker(cfg, pipeline)
    udp_listener = UdpListener(cfg.host, cfg.udp_port, pipeline)

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        loop = asyncio.get_running_loop()
        hub.bind_loop(loop)
        controller.bind_loop(loop)
        mqtt_worker.start()
        if cfg.udp_enabled:
            await udp_listener.start()

        stop_evt = asyncio.Event()

        async def _offline_loop():
            while not stop_evt.is_set():
                try:
                    await asyncio.wait_for(stop_evt.wait(), timeout=cfg.offline_check_interval_s)
                except asyncio.TimeoutError:
                    alerts.check_offline_devices(cfg.default_offline_timeout_s)

        async def _retention_loop():
            while not stop_evt.is_set():
                try:
                    await asyncio.wait_for(stop_evt.wait(), timeout=cfg.retention_interval_s)
                except asyncio.TimeoutError:
                    retention.run_cleanup()

        t_off = asyncio.create_task(_offline_loop())
        t_ret = asyncio.create_task(_retention_loop())
        try:
            yield
        finally:
            stop_evt.set()
            t_off.cancel()
            t_ret.cancel()
            udp_listener.stop()
            mqtt_worker.stop()

    app = FastAPI(title="ESP32-C5 RF Probe Server", version="1.0.0", lifespan=lifespan)
    # Expose internals on app.state for tests and diagnostics
    app.state.cfg = cfg
    app.state.db = db
    app.state.repo = repo
    app.state.pipeline = pipeline
    app.state.alerts = alerts
    app.state.retention = retention
    app.state.controller = controller
    app.state.hub = hub
    app.state.mqtt_worker = mqtt_worker

    guard = make_admin_guard(cfg)

    @app.get("/api/v1/health")
    async def health() -> dict[str, Any]:
        return {
            "ok": True,
            "authRequired": bool(cfg.admin_token),
            "mqttConnected": mqtt_worker.connected,
            "udpEnabled": cfg.udp_enabled,
        }

    app.include_router(create_ingest_router(cfg, pipeline))
    app.include_router(create_devices_router(repo, controller, guard))
    app.include_router(create_analytics_router(db, guard))
    app.include_router(create_alerts_router(repo, guard))
    app.include_router(create_storage_router(repo, retention, pipeline, guard))
    app.include_router(create_ws_router(cfg, hub))

    if STATIC_DIR.exists():
        @app.middleware("http")
        async def static_no_cache(request, call_next):
            response = await call_next(request)
            if request.url.path == "/" or request.url.path.startswith("/static/"):
                response.headers["Cache-Control"] = "no-cache"
            return response

        app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")

        @app.get("/")
        async def serve_index() -> FileResponse:
            return FileResponse(str(STATIC_DIR / "index.html"))

    return app


app = create_app()


if __name__ == "__main__":
    import uvicorn

    c = ServerConfig()
    kwargs: dict[str, Any] = {"host": c.host, "port": c.port}
    if c.tls_cert and c.tls_key:
        kwargs["ssl_certfile"] = c.tls_cert
        kwargs["ssl_keyfile"] = c.tls_key
    uvicorn.run("server.main:app", **kwargs)
