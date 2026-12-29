-- ESP32-C5-RF-Probe Server SQLite Schema (WAL + synchronous=FULL)

CREATE TABLE IF NOT EXISTS devices (
    device_id TEXT PRIMARY KEY,
    alias TEXT NOT NULL DEFAULT '',
    mgmt_url TEXT NOT NULL DEFAULT '',
    mgmt_key TEXT NOT NULL DEFAULT '',
    expected_country TEXT NOT NULL DEFAULT '',
    channel_plan_json TEXT NOT NULL DEFAULT '{}',
    offline_timeout_s INTEGER NOT NULL DEFAULT 300,
    last_seen_at REAL NOT NULL DEFAULT 0,
    last_ip TEXT NOT NULL DEFAULT '',
    last_heartbeat_json TEXT NOT NULL DEFAULT '{}',
    online_status TEXT NOT NULL DEFAULT 'unknown',
    created_at REAL NOT NULL
);

CREATE TABLE IF NOT EXISTS sync_progress (
    device_id TEXT NOT NULL,
    generation TEXT NOT NULL,
    client INTEGER NOT NULL,
    durable_through INTEGER NOT NULL DEFAULT 0,
    updated_at REAL NOT NULL,
    PRIMARY KEY (device_id, generation, client)
);

CREATE TABLE IF NOT EXISTS records (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id TEXT NOT NULL,
    generation TEXT NOT NULL,
    client INTEGER NOT NULL DEFAULT 0,
    rec_id INTEGER NOT NULL,
    rec_type INTEGER NOT NULL,
    boot_id TEXT NOT NULL DEFAULT '0',
    session INTEGER NOT NULL DEFAULT 0,
    revision INTEGER NOT NULL DEFAULT 0,
    timestamp_us INTEGER NOT NULL DEFAULT 0,
    utc_us INTEGER,
    utc_valid INTEGER NOT NULL DEFAULT 0,
    protocol INTEGER NOT NULL DEFAULT 0,
    band INTEGER NOT NULL DEFAULT 0,
    channel INTEGER NOT NULL DEFAULT 0,
    rssi INTEGER,
    rssi_valid INTEGER NOT NULL DEFAULT 0,
    is_snapshot INTEGER NOT NULL DEFAULT 0,
    identity TEXT NOT NULL DEFAULT '',
    ssid TEXT NOT NULL DEFAULT '',
    country_code TEXT NOT NULL DEFAULT '',
    payload_json TEXT NOT NULL DEFAULT '{}',
    raw_hr3 BLOB NOT NULL,
    ingested_at REAL NOT NULL,
    UNIQUE (device_id, generation, client, rec_id)
);

CREATE INDEX IF NOT EXISTS idx_records_dev_utc
    ON records (device_id, utc_valid, utc_us);
CREATE INDEX IF NOT EXISTS idx_records_dev_type_band_ch
    ON records (device_id, rec_type, band, channel, utc_us);
CREATE INDEX IF NOT EXISTS idx_records_dev_identity
    ON records (device_id, identity, utc_us);
CREATE INDEX IF NOT EXISTS idx_records_dev_country
    ON records (device_id, country_code, utc_us);
CREATE INDEX IF NOT EXISTS idx_records_ingested
    ON records (ingested_at);
CREATE INDEX IF NOT EXISTS idx_records_rec_id
    ON records (device_id, generation, client, rec_id);

CREATE TABLE IF NOT EXISTS device_heartbeats (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id TEXT NOT NULL,
    source INTEGER NOT NULL DEFAULT 0,
    received_at REAL NOT NULL,
    session INTEGER NOT NULL DEFAULT 0,
    phase INTEGER NOT NULL DEFAULT 0,
    mask INTEGER NOT NULL DEFAULT 0,
    channel INTEGER NOT NULL DEFAULT 0,
    rx_json TEXT NOT NULL DEFAULT '[]',
    used_bytes INTEGER NOT NULL DEFAULT 0,
    writable_bytes INTEGER NOT NULL DEFAULT 0,
    pending INTEGER NOT NULL DEFAULT 0,
    index_state INTEGER NOT NULL DEFAULT 0,
    lost INTEGER NOT NULL DEFAULT 0,
    internal_free INTEGER NOT NULL DEFAULT 0,
    raw_json TEXT NOT NULL DEFAULT '{}'
);

CREATE INDEX IF NOT EXISTS idx_hb_dev_time
    ON device_heartbeats (device_id, received_at DESC);

CREATE TABLE IF NOT EXISTS alert_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    rule_type TEXT NOT NULL,
    device_id TEXT NOT NULL DEFAULT '',
    params_json TEXT NOT NULL DEFAULT '{}',
    severity TEXT NOT NULL DEFAULT 'warning',
    cooldown_s INTEGER NOT NULL DEFAULT 300,
    enabled INTEGER NOT NULL DEFAULT 1,
    created_at REAL NOT NULL
);

CREATE TABLE IF NOT EXISTS alerts (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    rule_id INTEGER,
    device_id TEXT NOT NULL,
    rule_type TEXT NOT NULL,
    dedup_key TEXT NOT NULL DEFAULT '',
    severity TEXT NOT NULL DEFAULT 'warning',
    title TEXT NOT NULL,
    detail_json TEXT NOT NULL DEFAULT '{}',
    status TEXT NOT NULL DEFAULT 'open',
    created_at REAL NOT NULL,
    acked_at REAL
);

CREATE INDEX IF NOT EXISTS idx_alerts_status_time
    ON alerts (status, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_alerts_dedup
    ON alerts (dedup_key, created_at DESC);

CREATE TABLE IF NOT EXISTS device_commands (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id TEXT NOT NULL,
    cmd TEXT NOT NULL,
    params_json TEXT NOT NULL DEFAULT '{}',
    status TEXT NOT NULL DEFAULT 'queued',
    result_json TEXT NOT NULL DEFAULT '{}',
    error_text TEXT NOT NULL DEFAULT '',
    created_at REAL NOT NULL,
    executed_at REAL
);

CREATE INDEX IF NOT EXISTS idx_cmds_dev_status
    ON device_commands (device_id, status, id);

CREATE TABLE IF NOT EXISTS server_settings (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL,
    updated_at REAL NOT NULL
);
