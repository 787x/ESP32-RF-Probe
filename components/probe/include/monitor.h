#pragma once
#include "probe_config.h"

typedef struct {
    uint64_t id;
    int64_t timestamp_us;
    uint16_t type, schema;
    bool wall_time_valid;
    int64_t wall_us;
    uint64_t boot_id;
    uint32_t session, revision;
} probe_record_meta_t;

typedef enum { RF_NONE, RF_WIFI, RF_BLE, RF_154, RF_ED, RF_COUNT } rf_id_t;
typedef enum {
    MON_IDLE,
    MON_READY,
    MON_STARTING,
    MON_ACTIVE,
    MON_STOPPING,
    MON_PAUSED,
    MON_FAULT, MON_LAB_START, MON_LAB_DONE, MON_LAB_STOP, MON_LAB_ERROR
} monitor_phase_t;
void monitor_lab_event(monitor_phase_t phase, unsigned run, unsigned rev, uint8_t channel, esp_err_t error);
typedef enum {
    OBS_WIFI,
    OBS_AP,
    OBS_CSI,
    OBS_BLE,
    OBS_154,
    OBS_ED,
    OBS_STATS,
    OBS_STATE,
    OBS_CHANNEL,
    OBS_COUNT
} observation_t;
typedef struct {
    uint64_t planned_us, actual_us, wait_us, startup_us, shutdown_us;
    uint32_t rounds, switches, delayed, interrupted, start_errors, stop_errors, timeouts, overruns, skipped,
        retries;
    esp_err_t error;
} radio_metrics_t;
typedef struct {
    uint32_t fragments, received, parsed, invalid, filtered, duplicates, dropped, allocation_failures;
    int64_t last_us, sum;
    int8_t min, max;
    uint32_t accepted;
} monitor_counts_t;
typedef enum {
    CMD_NONE,
    CMD_PENDING,
    CMD_EXECUTING,
    CMD_CANCEL_REQUESTED,
    CMD_FINISHED,
    CMD_CANCELLED
} monitor_command_state_t;
typedef struct {
    uint32_t id;
    monitor_command_state_t state;
    esp_err_t result;
    int64_t submitted_us, finished_us;
} monitor_command_t;
esp_err_t monitor_command(uint32_t id, monitor_command_t *out);
esp_err_t monitor_cancel(uint32_t id);
typedef struct {
    monitor_command_t command;
    uint32_t session, revision, initialized_mask, parser_stack, radio_stack, pool_bytes, reader_bytes,
        queue_peak[3], queue_capacity[3];
    uint32_t unassigned, stale, driver_alloc_failures, fragment_losses, csi_filtered, csi_published;
    esp_err_t restore_error;
    monitor_phase_t phase;
    rf_id_t owner;
    uint8_t channel, mask;
    uint32_t stats_s, backlog, subscriber_drops, allocation_failures, release_errors;
    esp_err_t plan_error;
    rf_id_t failed_driver;
    bool transition_overdue, ed_quarantined;
    int64_t active_since, active_until;
    radio_metrics_t radio[RF_COUNT];
    monitor_counts_t counts[RF_COUNT];
    uint32_t csi_valid, csi_invalid, csi_dropped, csi_limited;
} monitor_status_t;
typedef struct {
    uint32_t samples;
    int64_t sum;
    int16_t min, max;
} energy_stats_t;
typedef struct {
    int64_t from_us, to_us;
    bool incomplete;
    uint8_t mask, phase;
    uint32_t unassigned, stale_callbacks;
    uint64_t listening_us[RF_COUNT];
    monitor_counts_t counts[RF_COUNT];
    uint32_t wifi_type[3], wifi_channel[178], unique_bssid, unique_ssid, overflow;
    energy_stats_t ed[16];
} monitor_stats_t;
typedef enum {
    CH_DISABLED,
    CH_EXCLUDED,
    CH_REGULATORY,
    CH_DFS_OFF,
    CH_PENDING,
    CH_TUNED,
    CH_FAILED
} channel_state_t;
typedef struct {
    bool requested, dfs, allowed, scheduled;
    channel_state_t state;
    unsigned dwell_ms;
    int64_t success_us, failure_us;
    esp_err_t error;
} monitor_plan_entry_t;
typedef struct {
    uint64_t planned_us[RF_COUNT], total_us;
    uint32_t records, stats_queue_bytes, pool_bytes;
    bool cycle_risk;
} monitor_estimate_t;
esp_err_t monitor_estimate(const probe_config_t *config,monitor_estimate_t *out);
esp_err_t monitor_preview(const probe_config_t *config, unsigned ch, monitor_plan_entry_t *out);
esp_err_t monitor_channel(unsigned ch, monitor_plan_entry_t *out);
typedef enum {
    SAMPLE_NONE,
    SAMPLE_QUIET,
    SAMPLE_ACTIVITY,
    SAMPLE_FAILED,
    SAMPLE_UNAVAILABLE,
    SAMPLE_INCOMPLETE
} sample_state_t;
typedef struct {
    int64_t from_us, to_us, last_success_us;
    // uncertain_us is excluded from listen_us. Nonzero makes rates unavailable.
    uint64_t estimated_bytes, unknown_bytes, uncertain_us;
    energy_stats_t bss_by_ap;
    uint64_t planned_us, listen_us, wait_us, bytes, airtime_us;
    rf_id_t protocol;
    sample_state_t state;
    uint8_t band, channel, scope, histogram_db;
    uint32_t visits, successes, failures, frames, invalid, filtered, duplicates, dropped, retries,
        unique_bssid;
    uint32_t types[8], subtypes[3][16], histogram[16], phy[16], rates[32], estimated, unknown;
    energy_stats_t rssi, noise, bss_load, lqi, ed;
    bool incomplete, unavailable;
    float coverage, frames_s, bytes_s, airtime_fraction, estimate_coverage;
} monitor_channel_stats_t;
typedef struct {
    bool retry, truncated, has_load, ht, vht, he, ht_op, vht_op, he_op, cap40, cap80, cap160, wpa, sae,
        owe, pmf, pmf_required, suites_clipped;
    uint8_t utilization, primary, center0, center1, width_mhz, multiple_bssid, pair_count, akm_count;
    uint16_t stations, admission;
    uint32_t ciphers[8], akms[8];
    int8_t noise;
    uint8_t secondary;
    uint32_t signal1;
    uint16_t signal2;
    uint8_t type, subtype, phy, rate, src[6], dst[6], bssid[6], ssid[32], ssid_len;
    bool has_src, has_dst, has_bssid, has_ssid, hidden, rsn, privacy;
    uint16_t beacon_interval, capabilities;
    uint8_t rates[32], rates_len, country[3], vendor[16], vendor_len;
    uint32_t group_cipher, pairwise, akm;
} wifi_obs_t;
typedef struct {
    wifi_obs_t latest;
    // changed_us tracks declarations. load_us and last_us track dynamic samples.
    int64_t first_us, last_us, load_us, changed_us;
    energy_stats_t signal;
    uint32_t beacons, responses;
    uint8_t channel, utilization;
    int8_t last_rssi;
    uint16_t stations;
} monitor_ap_t;
esp_err_t monitor_ap_record(unsigned index, monitor_ap_t *out);
typedef struct {
    uint8_t addr[6], addr_type, props, sid, status, adv_type, flags, name_len, name[64];
    bool extended, response, complete_name, has_flags, has_tx, has_company, truncated, changed;
    int8_t tx;
    uint16_t company;
    uint8_t manufacturer[64], manufacturer_len, service[64], service_len;
    uint8_t uuid[8][16], uuid_size[8], uuid_count;
    int64_t first_us;
    uint8_t primary_phy, secondary_phy, service_count, service_sizes[4], services[4][64];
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
    uint64_t sequence, window_id;
    uint32_t capture_id, delivery_window;
    uint16_t dumped, copied;
    uint16_t payload_bytes, batch_index, batch_count, generated;
    uint8_t detail; // 0 omitted, 1 parsed, 2 summary, 3 IQ
    bool partial, attribution_uncertain;
    uint16_t length;
    uint8_t channel;
    int8_t rssi;
    union {
        wifi_obs_t wifi;
        ble_obs_t ble;
        mac_obs_t mac;
        struct {
            uint8_t src[6], phy, rate;
            bool first_word_invalid, raw, summary;
            uint32_t sum_squares;
            uint16_t size;
            int8_t iq[CSI_MAX];
        } csi;
        int8_t dbm;
        monitor_stats_t stats;
        monitor_channel_stats_t channel_stats;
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
    uint64_t closed_window, lost_window;
    uint32_t windows_expected, last_expected, undersized;
    unsigned queued, capacity, dropped, peak, privacy_purged, bytes, by_type[OBS_COUNT];
} monitor_queue_t;
typedef enum { DROP_NEW, DROP_OLD, DROP_LOW } monitor_overflow_t;
typedef struct {
    uint32_t types, protocols, bands; // zero means all. bands: bit0 2.4, bit1 5
    unsigned capacity, budget;
    monitor_overflow_t overflow;
    bool metadata_only;
} monitor_options_t;
esp_err_t monitor_subscribe_ex(const monitor_options_t *options, monitor_subscription_t *id);
// Read one current-window record, by slot, with address privacy applied.
esp_err_t monitor_ble_record(unsigned index, ble_obs_t *out);
// Copy out without waiting for arrivals. A caller owns its copy even after unsubscribe.
esp_err_t monitor_subscribe(monitor_subscription_t *id);
esp_err_t monitor_unsubscribe(monitor_subscription_t id);
esp_err_t monitor_read(monitor_subscription_t id, monitor_event_t *event);
esp_err_t monitor_queue(monitor_subscription_t id, monitor_queue_t *out);

// Atomic device cache observation with its original source. No new RX sequence.
esp_err_t monitor_snapshot(unsigned type, unsigned index, monitor_event_t *out);

typedef struct {
    bool valid;
    int64_t ts_us;
    rf_id_t protocol;
    sample_state_t state;
    uint8_t channel;
    uint32_t frames;
    uint64_t listen_us, wait_us;
    float coverage, estimate_coverage, airtime_fraction;
    uint32_t estimated, ed_samples, unique_bssid;
    int16_t bss_load;
    double dbm;
} monitor_channel_snapshot_t;

size_t monitor_channel_snapshots(monitor_channel_snapshot_t *out, size_t max, uint64_t *window_out,
                                 int64_t *ts_out);
