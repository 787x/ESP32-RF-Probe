#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define PROBE_SCHEMA 2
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
        char name[33], timezone[16];
        uint32_t mode, log_level, health_s;
    } system;
    struct { char country[3]; } region;
    struct { uint32_t enabled, band24, band5, dwell_ms, management; } wifi_monitor;
    struct { uint32_t enabled, interval_ms, window_ms, deduplicate; } ble_monitor;
    struct { uint32_t enabled, channel, energy; } ieee802154;
    struct { uint32_t policy, stats_s, scan_s, task_count; } scheduler;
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
