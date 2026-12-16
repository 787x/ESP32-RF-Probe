#pragma once
#include "monitor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include <stdatomic.h>
#define TRY(call)                                                                                       \
    do {                                                                                                \
        esp_err_t rc_ = (call);                                                                         \
        if (rc_ != ESP_OK) return rc_;                                                                  \
    } while (0)
typedef struct {
    int64_t us;
    uint32_t capture;
    uint16_t length, n, dumped;
    uint8_t channel, phy, rate, addr[6], addr_type, props, sid, status, adv_type;
    int8_t rssi, tx, noise;
    uint8_t primary_phy, secondary_phy, secondary;
    uint32_t signal1;
    uint16_t signal2;
    uint32_t epoch;
    bool truncated;
    bool extended, response, wifi;
    uint8_t bytes[768];
} packet_t;
typedef struct {
    int64_t us;
    uint32_t capture;
    uint8_t length, channel, lqi;
    int8_t rssi;
    bool ed;
    uint8_t bytes[127];
} short_packet_t;
typedef struct {
    int64_t us;
    uint32_t capture;
    uint16_t size;
    int8_t rssi;
    uint8_t channel, phy, rate, src[6];
    bool invalid_word;
    int8_t bytes[CSI_MAX];
} csi_packet_t;
typedef struct {
    QueueHandle_t frames, short_frames, csi, loss;
    atomic_uint capture;
    atomic_uint unassigned, stale, filtered;
    atomic_uint active_channel, wifi_channel, ble_epoch;
    atomic_uint rx[RF_COUNT], drops[RF_COUNT], release_errors, valid, invalid, lost, limited;
} ingress_t;
typedef struct {
    int64_t us;
    uint32_t capture;
    uint8_t id, ch;
    uint32_t epoch;
} loss_t;
extern ingress_t ingress;
esp_err_t pipeline_prepare(const probe_config_t *c, unsigned mask);
void pipeline_begin(const probe_config_t *cfg, unsigned mask, bool paused, bool new_session,
                    bool revised);
void pipeline_finish(monitor_phase_t phase);
void pipeline_extend(unsigned ch, unsigned us);
void pipeline_plan(rf_id_t id, unsigned ch, unsigned planned, int64_t wait);
void pipeline_result(rf_id_t id, unsigned ch, esp_err_t error);
void pipeline_channels(const monitor_plan_entry_t *entries);

void driver_commit_plan(unsigned mask);
unsigned driver_initialized(void);
bool readers_init(void);
void readers_purge(void);
void readers_status(monitor_status_t *s);
void readers_batch(uint64_t window, const uint8_t counts[5]);
void readers_send(const monitor_event_t *e);
esp_err_t pipeline_init(void);

void pipeline_status(monitor_status_t *s);
bool ap_merge(wifi_obs_t *f, const wifi_obs_t *old);
void pipeline_confirm(int64_t now);
void pipeline_uncertain(rf_id_t id,unsigned ch,int64_t since,int64_t now);
void pipeline_state(const monitor_status_t *s);
void enqueue(rf_id_t id, const packet_t *p);
esp_err_t ble_prepare(void);
esp_err_t ble_window(const probe_config_t *c);
esp_err_t ble_cancel(void);
bool ble_active(void);
esp_err_t driver_prepare(const probe_config_t *c, unsigned mask, uint8_t *list, unsigned *count,
                         rf_id_t *failed);
esp_err_t driver_begin(rf_id_t id, uint8_t channel, const probe_config_t *c);
esp_err_t driver_end(rf_id_t id);
bool ed_pending_cancel(void);
int64_t ed_finished(void);
bool driver_active(rf_id_t id);

bool probe_finish_pending(uint32_t id, esp_err_t result);
esp_err_t monitor_apply_locked(const probe_config_t *cfg, uint32_t *detached_id);
esp_err_t monitor_shutdown_locked(void);
esp_err_t monitor_start_locked(const probe_config_t *cfg, unsigned mask);
