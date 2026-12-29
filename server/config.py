"""Server configuration loaded from environment variables and defaults."""
from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path


ROOT_DIR = Path(__file__).resolve().parent.parent
SERVER_DIR = Path(__file__).resolve().parent
STATIC_DIR = SERVER_DIR / "static"


def _env_bool(name: str, default: bool = False) -> bool:
    val = os.getenv(name)
    if val is None:
        return default
    return val.strip().lower() in ("1", "true", "yes", "on")


def _env_int(name: str, default: int) -> int:
    val = os.getenv(name)
    if val is None or not val.strip():
        return default
    return int(val)


@dataclass
class ServerConfig:
    host: str = field(default_factory=lambda: os.getenv("PROBE_SERVER_HOST", "0.0.0.0"))
    port: int = field(default_factory=lambda: _env_int("PROBE_SERVER_PORT", 9010))
    db_path: str = field(
        default_factory=lambda: os.getenv(
            "PROBE_SERVER_DB", str(SERVER_DIR / "data" / "probe_server.sqlite")
        )
    )
    # Ingest Bearer token (matches ESP32 target.token; empty = open ingest for LAN/dev)
    ingest_token: str = field(default_factory=lambda: os.getenv("PROBE_ARCHIVE_TOKEN", ""))
    # Admin UI / management API token (empty = no login required in LAN/dev mode)
    admin_token: str = field(default_factory=lambda: os.getenv("PROBE_ADMIN_TOKEN", ""))
    # Optional allowed device ID whitelist (comma-separated 12-hex MACs)
    allowed_devices: str = field(default_factory=lambda: os.getenv("PROBE_ALLOWED_DEVICES", ""))

    # UDP listener
    udp_enabled: bool = field(default_factory=lambda: _env_bool("PROBE_UDP_ENABLED", True))
    udp_port: int = field(default_factory=lambda: _env_int("PROBE_UDP_PORT", 9010))

    # MQTT/MQTTS subscriber (optional)
    mqtt_enabled: bool = field(default_factory=lambda: _env_bool("PROBE_MQTT_ENABLED", False))
    mqtt_host: str = field(default_factory=lambda: os.getenv("PROBE_MQTT_HOST", "127.0.0.1"))
    mqtt_port: int = field(default_factory=lambda: _env_int("PROBE_MQTT_PORT", 8883))
    mqtt_username: str = field(default_factory=lambda: os.getenv("PROBE_MQTT_USERNAME", ""))
    mqtt_password: str = field(default_factory=lambda: os.getenv("PROBE_MQTT_PASSWORD", ""))
    mqtt_tls: bool = field(default_factory=lambda: _env_bool("PROBE_MQTT_TLS", True))
    mqtt_ca: str = field(default_factory=lambda: os.getenv("PROBE_MQTT_CA", ""))
    # JSON list of {"device": "...", "client": 0, "topic": "...", "ack_topic": "..."}
    mqtt_subscriptions: str = field(default_factory=lambda: os.getenv("PROBE_MQTT_SUBSCRIPTIONS", "[]"))

    # Retention defaults
    retention_days: int = field(default_factory=lambda: _env_int("PROBE_RETENTION_DAYS", 30))
    max_db_mb: int = field(default_factory=lambda: _env_int("PROBE_MAX_DB_MB", 2048))
    retention_interval_s: int = field(default_factory=lambda: _env_int("PROBE_RETENTION_INTERVAL_S", 3600))

    # Alert engine
    offline_check_interval_s: int = field(default_factory=lambda: _env_int("PROBE_OFFLINE_CHECK_S", 30))
    default_offline_timeout_s: int = field(default_factory=lambda: _env_int("PROBE_OFFLINE_TIMEOUT_S", 300))

    # TLS for uvicorn (optional)
    tls_cert: str = field(default_factory=lambda: os.getenv("PROBE_TLS_CERT", ""))
    tls_key: str = field(default_factory=lambda: os.getenv("PROBE_TLS_KEY", ""))

    def allowed_device_set(self) -> set[str]:
        return {x.strip().lower() for x in self.allowed_devices.split(",") if x.strip()}
