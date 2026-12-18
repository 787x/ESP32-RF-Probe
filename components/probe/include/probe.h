#pragma once
#include "monitor.h"
#include "esp_chip_info.h"
#include "esp_system.h"
#include "esp_log.h"

#define PROBE_TAG "probe"
typedef enum { CAP_ON, CAP_OFF, CAP_NO_HW, CAP_NO_BUILD, CAP_UNAVAILABLE } probe_cap_t;
typedef enum {
    FEATURE_CONFIG, FEATURE_PSRAM, FEATURE_HEALTH, FEATURE_HEALTH_LOG, FEATURE_WIFI, FEATURE_BLE,
    FEATURE_154, FEATURE_STORAGE, FEATURE_TRANSPORT, FEATURE_BEACON, FEATURE_SCHEDULER,
    FEATURE_WIFI_5, FEATURE_CSI, FEATURE_EXT_SCAN, FEATURE_ED, FEATURE_DFS, FEATURE_PROMISCUOUS, FEATURE_MANAGEMENT, FEATURE_CONTROL, FEATURE_DATA, FEATURE_AIRTIME, FEATURE_ACTIVE_AP, FEATURE_PASSIVE_AP, FEATURE_BLE_ACTIVE, FEATURE_BLE_PASSIVE, FEATURE_HISTORY_READ, FEATURE_HISTORY_SYNC, FEATURE_HISTORY_EXPORT, FEATURE_RAW_FRAMES, FEATURE_WIFI_24 = FEATURE_WIFI
} probe_feature_t;
typedef enum { INITIALIZING, STANDBY, MANUAL_IDLE, MODE_UNAVAILABLE, DEGRADED, MONITOR_READY } probe_state_t;
typedef enum { CONFIG_SAVED, BOOT_READY, HEALTH_TICK } probe_event_t;
typedef struct {
    const char *firmware, *idf;
    esp_chip_info_t chip;
    esp_reset_reason_t reset;
    uint32_t flash, psram, schema;
    size_t internal_largest,external_largest,internal_free, internal_min, external_free, external_min;
    unsigned tasks, stack_free, queued, dropped;
    int64_t uptime_us;
    probe_mode_t mode;  // Selected at boot, or fallback when mode_valid is false.
    bool mode_valid;
    // Actual service activity, independent of mode.
    struct {
        bool network_management, commands, scanning, beacon_tx;
        bool wifi, ble, ieee802154, recording;
    } running;
    monitor_status_t monitor;
    probe_config_state_t config_state;
    probe_state_t state;
    esp_err_t config_error, hardware_error;
    esp_err_t queue_error, listener_error, timezone_error, boot_event_error;
    esp_err_t boot_config_error;  // Preserved even after a successful recovery.
} probe_info_t;

typedef void (*probe_listener_t)(probe_event_t event);
esp_err_t probe_subscribe(probe_listener_t listener);
esp_err_t probe_publish(probe_event_t event);
bool probe_dispatch(uint32_t wait_ms);
void probe_capabilities(probe_cap_t *out, const probe_config_t *snapshot);
probe_cap_t probe_capability(probe_feature_t feature);
probe_state_t probe_select(uint32_t mode);
esp_err_t probe_start(void);
esp_err_t probe_info(probe_info_t *out);
void probe_log_health(probe_event_t event);
