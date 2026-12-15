#pragma once
#include "probe_config.h"

typedef struct {
    uint64_t id;
    int64_t timestamp_us;
    uint16_t type, schema;
    bool wall_time_valid;
} probe_record_meta_t;

typedef enum { RF_NONE, RF_WIFI, RF_BLE, RF_154, RF_ED, RF_COUNT } rf_id_t;
typedef enum {
    MON_IDLE,
    MON_READY,
    MON_STARTING,
    MON_ACTIVE,
    MON_STOPPING,
    MON_PAUSED,
    MON_FAULT
} monitor_phase_t;
typedef enum { OBS_WIFI, OBS_AP, OBS_CSI, OBS_BLE, OBS_154, OBS_ED, OBS_STATS, OBS_STATE } observation_t;
typedef struct {
    uint64_t planned_us, actual_us, wait_us, startup_us, shutdown_us;
    uint32_t switches, delayed, interrupted, start_errors, stop_errors, timeouts, overruns, skipped;
    esp_err_t error;
} radio_metrics_t;
typedef struct {
    uint32_t received, parsed, invalid, filtered, duplicates, dropped, allocation_failures;
    int64_t last_us, sum;
    int8_t min, max;
    uint32_t accepted;
} monitor_counts_t;
typedef struct {
    monitor_phase_t phase;
    rf_id_t owner;
    uint8_t channel, mask;
    uint32_t stats_s, backlog, subscriber_drops, allocation_failures, release_errors;
    esp_err_t plan_error;
    rf_id_t failed_driver;
    bool transition_overdue;
    radio_metrics_t radio[RF_COUNT];
    monitor_counts_t counts[RF_COUNT];
    uint32_t csi_valid, csi_invalid, csi_dropped, csi_limited;
} monitor_status_t;
typedef struct {
    uint32_t samples;
    int64_t sum;
    int8_t min, max;
} energy_stats_t;
typedef struct {
    int64_t from_us;
    monitor_counts_t counts[RF_COUNT];
    uint32_t wifi_type[3], wifi_channel[178], unique_bssid, unique_ssid, overflow;
    energy_stats_t ed[16];
} monitor_stats_t;
typedef struct {
    uint8_t type, subtype, phy, rate, src[6], dst[6], bssid[6], ssid[32], ssid_len;
    bool has_src, has_dst, has_bssid, has_ssid, hidden, rsn, privacy;
    uint16_t beacon_interval, capabilities;
    uint8_t rates[32], rates_len, country[3], vendor[16], vendor_len;
    uint32_t group_cipher, pairwise, akm;
} wifi_obs_t;
typedef struct {
    uint8_t addr[6], addr_type, props, sid, status, adv_type, flags, name_len, name[64];
    bool extended, response, complete_name, has_flags, has_tx, has_company, truncated, changed;
    int8_t tx;
    uint16_t company;
    uint8_t manufacturer[64], manufacturer_len, service[64], service_len;
    uint8_t uuid[8][16], uuid_size[8], uuid_count;
    uint32_t appearances;
    int64_t rssi_sum, last_us;
    int8_t min, max;
} ble_obs_t;
typedef struct {
    uint8_t type, version, seq, src_mode, dst_mode, src[8], dst[8], lqi, security_control;
    uint16_t src_pan, dst_pan;
    bool has_seq, has_src_pan, has_dst_pan, security, ack, compressed;
} mac_obs_t;
#define CSI_MAX 1024
typedef struct {
    probe_record_meta_t meta; // id stays zero until storage assigns it
    uint64_t sequence;
    uint16_t length;
    uint8_t channel;
    int8_t rssi;
    union {
        wifi_obs_t wifi;
        ble_obs_t ble;
        mac_obs_t mac;
        struct {
            uint8_t src[6], phy, rate;
            bool first_word_invalid;
            uint16_t size;
            int8_t iq[CSI_MAX];
        } csi;
        int8_t dbm;
        monitor_stats_t stats;
        struct {
            monitor_phase_t phase;
            rf_id_t owner;
            esp_err_t error;
        } state;
    };
} monitor_event_t;

#define MON_WIFI 1
#define MON_BLE 2
#define MON_154 4
#define MON_ALL 7
esp_err_t monitor_init(void);
esp_err_t monitor_start(unsigned mask);    // intersect mask with enabled protocols
esp_err_t monitor_set_mask(unsigned mask); // replace active selection, zero cancels
esp_err_t monitor_pause(void);
esp_err_t monitor_resume(void);
esp_err_t monitor_stop(void);
esp_err_t monitor_apply(const probe_config_t *cfg); // validate, persist and replan active monitors
esp_err_t monitor_status(monitor_status_t *out);
typedef uint32_t monitor_subscription_t;
typedef struct {
    unsigned queued, capacity, dropped;
} monitor_queue_t;
// Read one current-window record, by slot, with address privacy applied.
esp_err_t monitor_ble_record(unsigned index, ble_obs_t *out);
// Copy out without waiting for arrivals. A caller owns its copy even after unsubscribe.
esp_err_t monitor_subscribe(monitor_subscription_t *id);
esp_err_t monitor_unsubscribe(monitor_subscription_t id);
esp_err_t monitor_read(monitor_subscription_t id, monitor_event_t *event);
esp_err_t monitor_queue(monitor_subscription_t id, monitor_queue_t *out);
