#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define PROBE_SCHEMA 3
#define PROBE_TEXT_MAX 3072
#define PROBE_HISTORY_BYTES 0x7e0000
#define PROBE_PROFILES 2

typedef enum {
    NETWORK_STANDBY, MONITOR_AUTO, MANUAL, SCHEDULED, BEACON_AUTO
} probe_mode_t;

typedef struct {
    char ssid[33], country_ie[4];
} probe_profile_t;

typedef struct {
    uint32_t version;
    struct {
        char name[33], timezone[64];
        uint32_t mode, log_level, health_s;
    } system;
    struct { char country[3]; } region;
    struct { uint32_t enabled, band24, band5, dwell_ms, management, control, data, subtypes,
        rssi_floor, csi, csi_hz, deduplicate, scan_s;
        char channels[97], ssids[66], bssids[52]; } wifi_monitor;
    struct { uint32_t enabled, interval_ms, window_ms, deduplicate, controller_dedup,
        scan_duration_ms, active_scan, extended_scan, rssi_floor, records, scan_s;
        char addresses[52], uuids[66], manufacturers[20]; } ble_monitor;
    struct { uint32_t enabled, channel, energy, receive_enabled, ed_us, dwell_ms,
        rssi_floor, frame_types, scan_s, ed_s;
        char channels[48], ed_channels[48], pans[20], addresses[34]; } ieee802154;
    struct { uint32_t policy, stats_s, scan_s, task_count, slice_ms, max_wait_ms,
        wifi_weight, ble_weight, ieee_weight; } scheduler;
    struct { uint32_t address; } privacy;
    struct {
        uint32_t enabled, mode, batch_s, quota_bytes, retention_days, overflow, compression;
    } storage;
    struct { uint32_t push, pull, period_s, format; } reporting;
    struct { uint32_t usb, ble, wifi, usb_chunk, ble_chunk, wifi_port; } transport;
    struct {
        uint32_t enabled, auto_start, rf_gate, count;
        probe_profile_t profiles[PROBE_PROFILES];
    } beacon_test;
} probe_config_t;

typedef enum { FIELD_UINT, FIELD_BOOL, FIELD_ENUM, FIELD_STRING } probe_field_type_t;
typedef struct {
    const char *name, *unit, *choices;
    probe_field_type_t type;
    uint32_t min, max, step;
    union { uint32_t number; const char *text; } initial;
    bool writable, implemented;
    const char *format;  // Optional string syntax hint, independent of choices.
} probe_field_t;

size_t probe_schema_count(void);
esp_err_t probe_schema_field(size_t index, probe_field_t *out);

typedef enum {
    CONFIG_UNINITIALIZED, CONFIG_READY, CONFIG_INVALID, CONFIG_SCHEMA_MISMATCH,
    CONFIG_NVS_INIT_FAILED, CONFIG_NVS_INCOMPATIBLE, CONFIG_IO_FAILED, CONFIG_UNSUPPORTED, CONFIG_MISSING
} probe_config_state_t;
typedef struct {
    bool synchronized;  // NVS is known to represent the current valid RAM snapshot.
    esp_err_t save_error, rollback_error;
} probe_persistence_t;

probe_persistence_t probe_persistence_status(void);
probe_config_state_t probe_config_state(void);
// Returns state and its original load error from the same snapshot.
probe_config_state_t probe_config_status(esp_err_t *error);

probe_config_t probe_defaults(void);
esp_err_t probe_validate(const probe_config_t *cfg);
esp_err_t probe_encode(const probe_config_t *cfg, char *out, size_t size);
esp_err_t probe_decode(const char *text, probe_config_t *out);
esp_err_t probe_config_init(void);
esp_err_t probe_load(void);
esp_err_t probe_get(probe_config_t *out);
esp_err_t probe_save(const probe_config_t *cfg);
esp_err_t probe_restore(void);
esp_err_t probe_export(char *out, size_t size);
esp_err_t probe_import(const char *text);
void probe_gate_confirm(void);
bool probe_gate_required(void);
