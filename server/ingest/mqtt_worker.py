"""MQTT/MQTTS subscriber worker for RP1 history sync and status reporting."""
from __future__ import annotations

import json
import logging
import sqlite3
import ssl
import struct
import threading
from typing import Any

from server.config import ServerConfig
from server.ingest.pipeline import IngestPipeline

log = logging.getLogger("probe.mqtt")


class MqttWorker:
    """Background MQTT/MQTTS client handling RP1 / RP1-VERIFY and status topics."""

    def __init__(self, cfg: ServerConfig, pipeline: IngestPipeline) -> None:
        self.cfg = cfg
        self.pipeline = pipeline
        self._client: Any = None
        self._thread: threading.Thread | None = None
        self._ready = threading.Event()
        self._subs: dict[str, dict[str, Any]] = {}
        self.connected = False

    def _load_subscriptions(self) -> None:
        try:
            items = json.loads(self.cfg.mqtt_subscriptions or "[]")
        except Exception:
            items = []
        self._subs = {}
        for item in items:
            topic = str(item.get("topic") or "").strip()
            if not topic or set("+#") & set(topic):
                continue
            self._subs[topic] = {
                "device": str(item.get("device") or "default"),
                "client": int(item.get("client", 0)),
                "ack_topic": str(item.get("ack_topic") or "").strip(),
            }

    def handle_packet(self, topic: str, payload: bytes) -> tuple[str, bytes] | None:
        """Process one MQTT payload. Returns (ack_topic, ack_bytes) if ACK should be published."""
        sub = self._subs.get(topic)
        if not sub or len(payload) > 16512:
            return None
        device = sub["device"]
        client = sub["client"]
        ack_topic = sub["ack_topic"]

        if payload.startswith(b"RP1-VERIFY ") or payload.startswith(b"RP1 "):
            header, raw = payload.split(b"\n", 1)
            parts = header.decode("ascii").split(" ")
            if len(parts) == 6 and parts[0] == "RP1-VERIFY":
                _, source, generation, logical, tx, expected = parts
                if (source, logical) != (device, str(client)):
                    raise ValueError("wrong device or client")
                result = self.pipeline.verify_prefix(
                    device=device,
                    generation=generation,
                    client=client,
                    tx=tx,
                    expected_through=expected,
                )
                return (ack_topic, json.dumps(result, separators=(",", ":")).encode()) if ack_topic else None
            if len(parts) == 5 and parts[0] == "RP1":
                _, source, generation, logical, tx = parts
                if (source, logical) != (device, str(client)):
                    raise ValueError("wrong device or client")
                result = self.pipeline.ingest_bytes(
                    raw,
                    device=device,
                    client=client,
                    tx=tx,
                    expected_generation=generation,
                )
                if "ack" not in result:
                    raise ValueError("missing durable prefix")
                return (ack_topic, json.dumps(result, separators=(",", ":")).encode()) if ack_topic else None
            raise ValueError("invalid RP1 MQTT header")

        # Unframed status JSON or unacknowledged HR3 record
        self.pipeline.ingest_bytes(payload, device=device, client=client)
        return None

    def start(self) -> None:
        if not self.cfg.mqtt_enabled:
            return
        self._load_subscriptions()
        if not self._subs:
            log.info("MQTT enabled but no subscriptions configured")
            return
        try:
            import paho.mqtt.client as mqtt
        except ImportError:
            log.warning("paho-mqtt not installed; MQTT worker disabled")
            return

        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        client.max_queued_messages_set(64)
        client.max_inflight_messages_set(8)

        def on_connect(c, userdata, flags, reason, properties):
            self.connected = not reason.is_failure
            if self.connected:
                for topic in self._subs:
                    c.subscribe(topic, qos=1)
                self._ready.set()
                log.info("MQTT connected to %s:%d (%d topics)", self.cfg.mqtt_host, self.cfg.mqtt_port, len(self._subs))

        def on_disconnect(c, userdata, flags, reason, properties):
            self.connected = False
            self._ready.clear()

        def on_message(c, userdata, message):
            if message.retain:
                return
            try:
                reply = self.handle_packet(message.topic, message.payload)
                if reply and reply[0]:
                    c.publish(reply[0], reply[1], qos=1, retain=False)
            except (ValueError, IndexError, TypeError, KeyError, struct.error, sqlite3.Error) as exc:
                log.warning("MQTT message rejected on %s: %s", message.topic, exc)

        client.on_connect = on_connect
        client.on_disconnect = on_disconnect
        client.on_message = on_message
        if self.cfg.mqtt_username:
            client.username_pw_set(self.cfg.mqtt_username, self.cfg.mqtt_password)
        if self.cfg.mqtt_tls:
            ctx = ssl.create_default_context(cafile=self.cfg.mqtt_ca or None)
            client.tls_set_context(ctx)
        self._client = client
        try:
            client.connect_async(self.cfg.mqtt_host, self.cfg.mqtt_port, 30)
            client.loop_start()
        except Exception as exc:
            log.warning("MQTT connect failed: %s", exc)

    def stop(self) -> None:
        if self._client is not None:
            try:
                self._client.loop_stop()
                self._client.disconnect()
            except Exception:
                pass
            self._client = None
        self.connected = False
