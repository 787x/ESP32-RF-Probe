"""Core idempotent ingest pipeline, durable prefix ACK, and verify-prefix migration."""
from __future__ import annotations

import json
import re
import time
from typing import Any, Callable

from server.db.repository import Repository
from server.ingest.decoder import decode_and_normalize_hr3, extract_hr3_bytes

_DEV_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
_HEX12_RE = re.compile(r"^[0-9a-f]{12}$")
_HEX32_RE = re.compile(r"^[0-9a-f]{32}$")


class IngestPipeline:
    """
    Handles all incoming payloads (HTTP/HTTPS, MQTT/MQTTS, UDP):
    - Status heartbeats (source 0/1)
    - Durable HR3 history records (source 2) with exact RP1 DURABLE PREFIX ACK
    - Migration verify-prefix with MIGRATE PREFIX ACK
    """

    def __init__(
        self,
        repo: Repository,
        *,
        on_record: Callable[[str, dict[str, Any]], None] | None = None,
        on_heartbeat: Callable[[str, dict[str, Any], dict[str, Any] | None], None] | None = None,
        on_device_online: Callable[[str, str], None] | None = None,
    ) -> None:
        self.repo = repo
        self.on_record = on_record
        self.on_heartbeat = on_heartbeat
        self.on_device_online = on_device_online

    def ingest_bytes(
        self,
        raw: bytes,
        *,
        device: str = "default",
        client: int = 0,
        tx: str | None = None,
        expected_generation: str | None = None,
        source_ip: str = "",
    ) -> dict[str, Any]:
        if not _DEV_RE.fullmatch(device):
            raise ValueError("invalid device id")
        if tx is not None and (
            not _HEX32_RE.fullmatch(tx)
            or not _HEX12_RE.fullmatch(device)
            or not expected_generation
        ):
            raise ValueError("invalid transaction")
        client = int(client)
        if not 0 <= client <= 3:
            raise ValueError("invalid client")

        content, envelope_identity, heartbeat = extract_hr3_bytes(raw)
        now = time.time()

        # Case 1: Status heartbeat (source 0 or source 1)
        if heartbeat is not None:
            if tx or envelope_identity or expected_generation:
                raise ValueError("missing HR3 in transactional ingest")
            hb_dev = str(heartbeat.get("device") or device)
            if not _DEV_RE.fullmatch(hb_dev):
                hb_dev = device
            with self.repo.db.write() as conn:
                self.repo.touch_device(conn, hb_dev, ip=source_ip, heartbeat=heartbeat, now=now)
                prev_hb = self.repo.insert_heartbeat(conn, hb_dev, heartbeat, now)
            if self.on_heartbeat:
                self.on_heartbeat(hb_dev, heartbeat, prev_hb)
            if self.on_device_online:
                self.on_device_online(hb_dev, source_ip)
            return {"stored": f"{hb_dev}/stats/{int(now * 1000)}"}

        # Case 2: HR3 history record (source 2)
        norm = decode_and_normalize_hr3(
            content,
            envelope_identity=envelope_identity,
            expected_generation=expected_generation,
        )
        gen = norm["generation"]
        rec_id = norm["rec_id"]
        key = f"{device}/{client}/{gen}/{rec_id}"

        inserted_new = False
        with self.repo.db.write() as conn:
            self.repo.touch_device(conn, device, ip=source_ip, now=now)
            existing = conn.execute(
                "SELECT raw_hr3 FROM records WHERE device_id = ? AND generation = ? AND client = ? AND rec_id = ?",
                (device, gen, client, rec_id),
            ).fetchone()
            if existing is not None:
                if bytes(existing["raw_hr3"]) != content:
                    raise ValueError("record identity conflict")
            else:
                conn.execute(
                    """
                    INSERT INTO records (
                        device_id, generation, client, rec_id, rec_type,
                        boot_id, session, revision, timestamp_us, utc_us, utc_valid,
                        protocol, band, channel, rssi, rssi_valid, is_snapshot,
                        identity, ssid, country_code, payload_json, raw_hr3, ingested_at
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                    """,
                    (
                        device,
                        gen,
                        client,
                        rec_id,
                        norm["rec_type"],
                        norm["boot_id"],
                        norm["session"],
                        norm["revision"],
                        norm["timestamp_us"],
                        norm["utc_us"],
                        norm["utc_valid"],
                        norm["protocol"],
                        norm["band"],
                        norm["channel"],
                        norm["rssi"],
                        norm["rssi_valid"],
                        norm["is_snapshot"],
                        norm["identity"],
                        norm["ssid"],
                        norm["country_code"],
                        json.dumps(norm["parsed"], separators=(",", ":")),
                        content,
                        now,
                    ),
                )
                inserted_new = True
            durable_through = self.repo.advance_contiguous_prefix(conn, device, gen, client)

        if inserted_new and self.on_record:
            self.on_record(device, norm)
        if self.on_device_online:
            self.on_device_online(device, source_ip)

        result: dict[str, Any] = {"stored": key}
        if durable_through < rec_id:
            result["missingFrom"] = str(durable_through + 1)
        if durable_through >= rec_id:
            result["ack"] = {
                "generation": gen,
                "client": client,
                "through": str(rec_id),
                "device": device,
                "tx": tx,
                "confirm": "DURABLE PREFIX",
            }
        return result

    def verify_prefix(
        self,
        *,
        device: str,
        generation: str,
        client: int,
        tx: str,
        expected_through: int | str,
    ) -> dict[str, Any]:
        if not _HEX12_RE.fullmatch(device) or not _HEX32_RE.fullmatch(tx) or not generation:
            raise ValueError("invalid verify-prefix request")
        client = int(client)
        expected = int(expected_through)
        if not 0 <= client <= 3 or expected <= 0:
            raise ValueError("invalid client or watermark")

        with self.repo.db.write() as conn:
            durable = self.repo.advance_contiguous_prefix(conn, device, str(generation), client)
        if durable < expected:
            raise ValueError(f"incomplete durable prefix: have {durable}, need {expected}")
        return {
            "ack": {
                "generation": str(generation),
                "client": client,
                "through": str(durable),
                "device": device,
                "tx": tx,
                "confirm": "MIGRATE PREFIX",
            }
        }
