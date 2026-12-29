"""Comprehensive automated test suite for ESP32-C5-RF-Probe Server."""
from __future__ import annotations

import io
import json
import sqlite3
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

from fastapi.testclient import TestClient

from server.config import ServerConfig
from server.db.migrate import import_legacy_sqlite
from server.ingest.mqtt_worker import MqttWorker
from server.main import create_app
from tests.server.helpers import (
    make_ap_hr3,
    make_ble_hr3,
    make_channel_hr3,
    make_csi_hr3,
    make_ed_hr3,
)
from history_decode import records as decode_hr3_stream  # type: ignore

DEV_ID = "aabbccddeeff"
TX1 = "0123456789abcdef0123456789abcdef"
TX2 = "fedcba9876543210fedcba9876543210"


def _make_app(tmp_path: Path, **overrides):
    cfg = ServerConfig(
        db_path=str(tmp_path / "test_server.sqlite"),
        udp_enabled=False,
        mqtt_enabled=False,
        ingest_token=overrides.get("ingest_token", ""),
        admin_token=overrides.get("admin_token", ""),
    )
    return create_app(cfg)


def test_http_ingest_durable_ack_and_migrate(tmp_path: Path):
    app = _make_app(tmp_path, ingest_token="secret-tok")
    with TestClient(app) as client:
        # Unauthorized rejected
        r0 = client.post("/", content=b"{}")
        assert r0.status_code == 401

        hdrs = {
            "Authorization": "Bearer secret-tok",
            "X-Probe-Device": DEV_ID,
            "X-Probe-Generation": "42",
            "X-Probe-Client": "0",
            "X-Probe-Tx": TX1,
        }
        p1 = make_ap_hr3(42, 1, bssid=[0x11, 0x22, 0x33, 0x44, 0x55, 0x66], ssid="Office-5G", channel=36, center0=36, country="CN ")
        r1 = client.post("/", content=p1, headers=hdrs)
        assert r1.status_code == 200
        body1 = r1.json()
        assert body1["ack"]["confirm"] == "DURABLE PREFIX"
        assert body1["ack"]["through"] == "1"
        assert body1["ack"]["tx"] == TX1

        # Idempotent replay succeeds with same ACK
        r1_dup = client.post("/api/v1/ingest", content=p1, headers=hdrs)
        assert r1_dup.status_code == 200
        assert r1_dup.json()["ack"]["through"] == "1"

        # Identity conflict (same rec_id, different content) rejected
        p1_bad = make_ap_hr3(42, 1, bssid=[0x11, 0x22, 0x33, 0x44, 0x55, 0x66], ssid="Tampered", channel=36, center0=36)
        r1_bad = client.post("/", content=p1_bad, headers=hdrs)
        assert r1_bad.status_code == 400

        # JSONL wrapper format for rec_id=2
        p2 = make_channel_hr3(42, 2, channel=36, band=5, frames=60)
        jsonl_body = json.dumps({"generation": "42", "id": "2", "hr3": p2.hex()}).encode()
        r2 = client.post("/", content=jsonl_body, headers={**hdrs, "X-Probe-Tx": TX2})
        assert r2.status_code == 200
        assert r2.json()["ack"]["through"] == "2"

        # Verify-prefix migration handshake
        rv = client.post(
            "/",
            headers={
                **hdrs,
                "X-Probe-Action": "verify-prefix",
                "X-Probe-Expected-Through": "2",
            },
        )
        assert rv.status_code == 200
        assert rv.json()["ack"]["confirm"] == "MIGRATE PREFIX"
        assert rv.json()["ack"]["through"] == "2"


def test_mqtt_worker_rp1_and_verify(tmp_path: Path):
    app = _make_app(tmp_path)
    cfg = app.state.cfg
    cfg.mqtt_subscriptions = json.dumps(
        [{"device": DEV_ID, "client": 1, "topic": "probe/up", "ack_topic": "probe/ack"}]
    )
    worker = MqttWorker(cfg, app.state.pipeline)
    worker._load_subscriptions()

    p1 = make_ap_hr3(99, 1, bssid=[0xAA, 0xBB, 0xCC, 0x00, 0x00, 0x01], channel=6, center0=6)
    wire = f"RP1 {DEV_ID} 99 1 {TX1}\n".encode("ascii") + p1
    reply = worker.handle_packet("probe/up", wire)
    assert reply is not None
    ack_topic, ack_bytes = reply
    assert ack_topic == "probe/ack"
    ack = json.loads(ack_bytes)
    assert ack["ack"]["confirm"] == "DURABLE PREFIX"
    assert ack["ack"]["through"] == "1"

    v_wire = f"RP1-VERIFY {DEV_ID} 99 1 {TX2} 1\n".encode("ascii")
    v_reply = worker.handle_packet("probe/up", v_wire)
    assert v_reply is not None
    assert json.loads(v_reply[1])["ack"]["confirm"] == "MIGRATE PREFIX"


def test_analytics_summary_and_protocol_views(tmp_path: Path):
    app = _make_app(tmp_path)
    with TestClient(app) as client:
        # Configure expected country so foreign_country & conflict alerts also trigger
        client.put(f"/api/v1/devices/{DEV_ID}", json={"alias": "Lab-C5", "expected_country": "CN"})

        base_utc = 1700000000_000000
        packets = [
            make_ap_hr3(7, 1, bssid=[0x10, 0x20, 0x30, 0x40, 0x50, 0x01], ssid="CorpWiFi", channel=6, center0=6, rssi=-50, country="CN ", utc_us=base_utc),
            make_ap_hr3(7, 2, bssid=[0x10, 0x20, 0x30, 0x40, 0x50, 0x01], ssid="CorpWiFi", channel=6, center0=6, rssi=-54, country="US ", utc_us=base_utc + 10_000_000),
            make_channel_hr3(7, 3, channel=6, band=24, frames=100, listen_us=500_000, bss_load_val=220, utc_us=base_utc + 20_000_000),
            make_ble_hr3(7, 4, addr=[0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01], name="Beacon-1", rssi=-62, utc_us=base_utc + 30_000_000),
            make_ed_hr3(7, 5, channel=15, dbm=-45, utc_us=base_utc + 40_000_000),
            make_csi_hr3(7, 6, src=[0x10, 0x20, 0x30, 0x40, 0x50, 0x01], channel=6, rssi=-52, utc_us=base_utc + 50_000_000),
        ]
        for pkt in packets:
            r = client.post("/", content=pkt, headers={"X-Probe-Device": DEV_ID, "X-Probe-Generation": "7"})
            assert r.status_code == 200

        # 1. Summary API (PR11 parity): types=314 includes AP(1), BLE(3), 15.4(4), ED(5), Channel(8)
        s = client.get("/api/v1/analytics/summary?group=spectrum&types=314&utc=true&bucket=3600").json()
        assert s["state"] == "ready"
        assert s["scanned"] == 5  # AP(2) + Channel(1) + BLE(1) + ED(1)
        ap_rows = [r for r in s["rows"] if r["type"] == 1]
        assert len(ap_rows) == 1
        assert ap_rows[0]["signal"][0] == 2
        assert ap_rows[0]["signal"][2] == -52.0
        assert "CN" in ap_rows[0]["countries"] and "US" in ap_rows[0]["countries"]

        ch_rows = [r for r in s["rows"] if r["type"] == 8]
        assert len(ch_rows) == 1
        assert ch_rows[0]["fps"] == 200.0
        assert sum(ch_rows[0]["rateUs"]) == 500_000

        # 2. BLE view
        ble = client.get("/api/v1/analytics/ble?utc=true").json()
        assert ble["uniqueDevices"] == 1
        assert ble["devices"][0]["name"] == "Beacon-1"

        # 3. IEEE 802.15.4 & ED view
        ieee = client.get("/api/v1/analytics/ieee?utc=true").json()
        assert ieee["totalEdSamples"] == 1
        ch15 = next(c for c in ieee["channels"] if c["channel"] == 15)
        assert ch15["avgDbm"] == -45.0

        # 4. CSI view
        csi = client.get("/api/v1/analytics/csi?utc=true").json()
        assert csi["count"] == 1
        assert csi["items"][0]["hasRaw"] is True
        assert csi["items"][0]["subcarriers"] == 4

        # 5. Alerts triggered: foreign_country, country_conflict, high_channel_load, ed_interference
        alerts = client.get("/api/v1/alerts").json()
        rule_types = {a["rule_type"] for a in alerts["items"]}
        assert {"foreign_country", "country_conflict", "high_channel_load", "ed_interference"} <= rule_types

        # 6. Streaming HR3 export decodes cleanly back to all 6 records
        exp = client.get("/api/v1/storage/export?fmt=hr3")
        assert exp.status_code == 200
        decoded = list(decode_hr3_stream(io.BytesIO(exp.content)))
        assert len(decoded) == 6


def test_probe_control_immediate_and_window_queue(tmp_path: Path):
    received_rp1: list[str] = []

    class MockProbe(BaseHTTPRequestHandler):
        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n).decode("utf-8")
            received_rp1.append(body)
            resp = json.dumps({"ok": True, "phase": 1, "channelPlan": {"1": 4, "6": 5}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(resp)))
            self.end_headers()
            self.wfile.write(resp)

        def log_message(self, *args):
            pass

    srv = HTTPServer(("127.0.0.1", 0), MockProbe)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        app = _make_app(tmp_path)
        with TestClient(app) as client:
            # 1. Queue command when probe has no mgmt_url yet
            client.put(f"/api/v1/devices/{DEV_ID}", json={"alias": "Remote-C5"})
            r_q = client.post(
                f"/api/v1/devices/{DEV_ID}/command",
                json={"cmd": "status", "params": {}, "queue_if_offline": True},
            )
            assert r_q.status_code == 200
            assert r_q.json()["mode"] == "queued"

            # 2. Point device to mock probe and simulate heartbeat (probe entering time-slice window)
            client.put(
                f"/api/v1/devices/{DEV_ID}",
                json={"mgmt_url": f"http://127.0.0.1:{port}", "mgmt_key": "testkey123"},
            )
            hb = json.dumps({"v": 1, "device": DEV_ID, "session": 1, "phase": 0, "rx": [1, 2, 3], "lost": 0}).encode()
            r_hb = client.post("/", content=hb, headers={"X-Probe-Device": DEV_ID})
            assert r_hb.status_code == 200

            # Wait briefly for background flush
            deadline = time.time() + 3.0
            while time.time() < deadline:
                cmds = client.get(f"/api/v1/devices/{DEV_ID}/commands").json()["items"]
                if cmds and cmds[0]["status"] == "done":
                    break
                time.sleep(0.05)
            cmds = client.get(f"/api/v1/devices/{DEV_ID}/commands").json()["items"]
            assert cmds[0]["status"] == "done"
            assert any("testkey123" in w and '"cmd":"status"' in w for w in received_rp1)

            # 3. Direct immediate RPC
            r_now = client.post(
                f"/api/v1/devices/{DEV_ID}/command",
                json={"cmd": "status", "params": {}, "queue_if_offline": False},
            )
            assert r_now.status_code == 200
            assert r_now.json()["mode"] == "immediate"
            # Verify channelPlan cached on device
            dev = client.get(f"/api/v1/devices/{DEV_ID}").json()
            assert dev["channel_plan"].get("6") == 5
    finally:
        srv.shutdown()
        srv.server_close()


def test_legacy_sqlite_import_and_ui_static_self_contained(tmp_path: Path):
    # Create legacy receiver.py sqlite
    legacy_db = tmp_path / "legacy.sqlite"
    conn = sqlite3.connect(legacy_db)
    conn.execute(
        "CREATE TABLE records_v2 (device TEXT, generation TEXT, client INTEGER, rec_id TEXT, data BLOB NOT NULL, PRIMARY KEY(device,generation,client,rec_id))"
    )
    pkt = make_ap_hr3(5, 1, bssid=[0x01, 0x02, 0x03, 0x04, 0x05, 0x06], channel=1, center0=1)
    conn.execute("INSERT INTO records_v2 VALUES (?,?,?,?,?)", (DEV_ID, "5", 0, "1", pkt))
    conn.commit()
    conn.close()

    app = _make_app(tmp_path)
    res = import_legacy_sqlite(str(legacy_db), app.state.pipeline)
    assert res["imported"] == 1

    with TestClient(app) as client:
        # Verify static SPA loads with zero external CDN links
        html = client.get("/")
        assert html.status_code == 200
        assert "http://" not in html.text and "https://" not in html.text
        assert client.get("/static/css/app.css").status_code == 200
        assert client.get("/static/js/app.js").status_code == 200
        assert client.get("/static/js/views/wifi_analyzer.js").status_code == 200


def test_admin_auth_retention_and_offline_alert(tmp_path: Path):
    app = _make_app(tmp_path, admin_token="adm-secret")
    with TestClient(app) as client:
        # Unauthenticated admin API rejected
        assert client.get("/api/v1/devices").status_code == 401
        auth = {"Authorization": "Bearer adm-secret"}
        assert client.get("/api/v1/devices", headers=auth).status_code == 200

        # Ingest one record and age it in DB to verify retention cleanup + offline alert
        pkt = make_ap_hr3(1, 1, bssid=[0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01], channel=6, center0=6)
        assert client.post("/", content=pkt, headers={"X-Probe-Device": DEV_ID}).status_code == 200

        old_ts = time.time() - 40 * 86400
        with app.state.db.write() as conn:
            conn.execute("UPDATE records SET ingested_at = ?", (old_ts,))
            conn.execute("UPDATE devices SET last_seen_at = ?", (old_ts,))

        triggered = app.state.alerts.check_offline_devices(default_timeout_s=300)
        assert any(a["rule_type"] == "device_offline" for a in triggered)

        r_clean = client.post("/api/v1/storage/cleanup?days=30", headers=auth)
        assert r_clean.status_code == 200
        assert r_clean.json()["deleted_records"] == 1
        # Sync progress watermark must be preserved after retention cleanup
        prog = client.get("/progress").json()
        assert prog["progress"][0]["through"] == "1"
