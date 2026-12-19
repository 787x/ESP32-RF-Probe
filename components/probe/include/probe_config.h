#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define PROBE_SCHEMA 11
typedef enum { SAVE_IDLE, SAVE_VALIDATED, SAVE_WRITING, SAVE_APPLYING, SAVE_COMMITTED,
               SAVE_EFFECTIVE, SAVE_FAILED, SAVE_ROLLBACK, SAVE_DIVERGED } probe_save_phase_t;
probe_save_phase_t probe_save_phase(void);
uint32_t probe_apply_ticket(void); // Last detached APPLY ID, zero for a synchronous attempt.
#define PROBE_TEXT_MAX 8192
#define PROBE_HISTORY_BYTES 0x7e0000
#define PROBE_PROFILES 2

typedef enum { NETWORK_STANDBY, MONITOR_AUTO, MANUAL, SCHEDULED, BEACON_AUTO } probe_mode_t;

typedef struct {
    char ssid[33], country_ie[4];
} probe_profile_t;

#define STORAGE_TYPES 12
typedef struct {
    uint32_t enabled, mode, batch_s, quota_bytes, retention_days, overflow, compression;
    uint32_t cache_kib, records, batch_kib, high, low, ram_full, internal_kib, reserve_kib,
        writes, maintenance, free_kib, stats_s, protocols, bands, channel, snapshot_s,
        ack_mask, warn_kib, limit_kib, age_s, rollup_s, cleanup, changes, compensate, retry_s, retry_ttl_s, stall_ms,
        soft_mask, query_budget, export_chunk, comp_level, comp_algo, comp_budget_us, block_bytes;
    char order[6], rule[STORAGE_TYPES][35], comp_types[36];
} storage_config_t;
typedef struct {
    uint32_t version;
    struct {
        char name[33], timezone[64];
        uint32_t mode, log_level, health_s;
    } system;
    struct {
        char country[3];
    } region;
    struct {
        uint32_t enabled, band24, band5, dwell_ms, management, control, data, subtypes, rssi_floor, csi,
            csi_hz, deduplicate, scan_s;
        uint32_t dfs, order, dwell24_ms, dwell5_ms, airtime, csi_floor, csi_phy, csi_raw, csi_summary,
            csi_depth, csi_channel_hz;
        char exclude[80], dwell[97], csi_channels[64], csi_sources[52];
        char channels[145], ssids[66], bssids[1248];
    } wifi_monitor;
    struct {
        uint32_t enabled, interval_ms, window_ms, deduplicate, controller_dedup, scan_duration_ms,
            active_scan, extended_scan, rssi_floor, records, scan_s;
        uint32_t retain_s, duplicate_ms, fragment_ms, coded;
        char addresses[52], uuids[66], manufacturers[20];
    } ble_monitor;
    struct {
        uint32_t enabled, channel, energy, receive_enabled, ed_us, dwell_ms, rssi_floor, frame_types,
            scan_s, ed_s;
        char channels[48], ed_channels[48], pans[20], addresses[34];
    } ieee802154;
    struct {
        uint32_t policy, stats_s, scan_s, task_count, slice_ms, max_wait_ms, wifi_weight, ble_weight,
            ieee_weight, retries, empty, histogram_db, batch, backlog, recovery_ms, summary_only;
        uint32_t command_ms, ed_grace_ms, ap_slots, ap_ttl_s, fragment_slots, fragment_bytes;
    } scheduler;
    struct {
        uint32_t address, ssid, name, manufacturer, service;
    } privacy;
    storage_config_t storage;
    struct {
        uint32_t push, pull, period_s, format, usb_s, ble_s, summary, history, client, batch;
        uint32_t usb_mode, ble_mode, ack_mode;
    } reporting;
    struct {
        uint32_t usb, ble, wifi, usb_chunk, ble_chunk, wifi_port;
    } transport;
    struct {
        uint32_t enabled, auto_start, rf_gate, count;
        probe_profile_t profiles[PROBE_PROFILES];
    } beacon_test;
    struct {
        uint32_t mode, channel, policy, retry_s, attempts, active, scan_ms, window_s, offline_s, adv_ms;
        uint32_t recovery, https, connect_s;
        char ssid[33], backup[33], ap[33], host[33], key[64], key2[64], apkey[64];
        char ip[16], gateway[16], mask[16], dns[16];
    } net;
    struct { char server[65]; uint32_t sync_s; } clock;
    struct { uint32_t mask, duration_s, period_s, minute, days, trigger, threshold, hold_s, rounds, action; } job;
    struct { char url[161], topic[65]; uint32_t timeout_ms, port, retry_s; } target;
    struct { uint32_t clients, idle_s, internal_kib, external_kib, live, queue, mtu, survey; } limits;
} probe_config_t;

typedef enum { FIELD_UINT, FIELD_BOOL, FIELD_ENUM, FIELD_STRING } probe_field_type_t;
typedef struct {
    const char *name, *unit, *choices;
    probe_field_type_t type;
    uint32_t min, max, step;
    union {
        uint32_t number;
        const char *text;
    } initial;
    bool writable, implemented;
    const char *apply, *dependency;
    const char *format; // Optional string syntax hint, independent of choices.
} probe_field_t;

size_t probe_schema_count(void);
esp_err_t probe_schema_field(size_t index, probe_field_t *out);

typedef enum {
    CONFIG_UNINITIALIZED,
    CONFIG_READY,
    CONFIG_INVALID,
    CONFIG_SCHEMA_MISMATCH,
    CONFIG_NVS_INIT_FAILED,
    CONFIG_NVS_INCOMPATIBLE,
    CONFIG_IO_FAILED,
    CONFIG_UNSUPPORTED,
    CONFIG_MISSING
} probe_config_state_t;
typedef struct {
    bool synchronized; // NVS is known to represent the current valid RAM snapshot.
    esp_err_t save_error, rollback_error;
} probe_persistence_t;

probe_persistence_t probe_persistence_status(void);
probe_config_state_t probe_config_state(void);
// Returns state and its original load error from the same snapshot.
probe_config_state_t probe_config_status(esp_err_t *error);

typedef enum { BALANCED, WIFI_5GHZ, WIFI_DEEP, BLE_FOCUS, IEEE_FOCUS, LOW_DATA, LONG_TERM, STORAGE_BALANCED, DETAIL, RAM_ONLY, STORAGE_OFF, STATS_ONLY } probe_preset_t;
esp_err_t probe_preset(probe_preset_t preset, probe_config_t *out);
probe_config_t probe_defaults(void);
void probe_defaults_into(probe_config_t *out);
esp_err_t probe_validate(const probe_config_t *cfg);
esp_err_t probe_encode(const probe_config_t *cfg, char *out, size_t size);
esp_err_t probe_patch(const char *text, probe_config_t *out);
esp_err_t probe_decode(const char *text, probe_config_t *out);
esp_err_t probe_config_init(void);
esp_err_t probe_load(void);
esp_err_t probe_get(probe_config_t *out);
esp_err_t probe_save(const probe_config_t *cfg);
esp_err_t probe_restore(void);
esp_err_t probe_export(char *out, size_t size);
esp_err_t probe_import(const char *text);
bool probe_country_ie(const char *ie);
void probe_gate_confirm(void);
bool probe_gate_required(void);
