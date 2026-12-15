#pragma once
#include "monitor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include <stdatomic.h>
#define TRY(call)                                                                                        \
    do {                                                                                                 \
        esp_err_t rc_ = (call);                                                                          \
        if (rc_ != ESP_OK) return rc_;                                                                   \
    } while (0)
typedef struct {
    int64_t us;
    uint16_t length, n;
    uint8_t channel, phy, rate, addr[6], addr_type, props, sid, status, adv_type;
    int8_t rssi, tx;
    bool extended, response, wifi;
    uint8_t bytes[768];
} packet_t;
typedef struct {
    int64_t us;
    uint8_t length, channel, lqi;
    int8_t rssi;
    bool ed;
    uint8_t bytes[127];
} short_packet_t;
typedef struct {
    int64_t us;
    uint16_t size;
    int8_t rssi;
    uint8_t channel, phy, rate, src[6];
    bool invalid_word;
    int8_t bytes[CSI_MAX];
} csi_packet_t;
typedef struct {
    QueueHandle_t frames, short_frames, csi;
    atomic_uint rx[RF_COUNT], drops[RF_COUNT], release_errors, valid, invalid, lost, limited;
} ingress_t;
extern ingress_t ingress;
esp_err_t pipeline_init(void);
void pipeline_config(const probe_config_t *c);
void pipeline_status(monitor_status_t *s);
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
int64_t ed_finished(void);
bool driver_active(rf_id_t id);

esp_err_t monitor_commit_locked(const probe_config_t *cfg);
esp_err_t monitor_start_locked(const probe_config_t *cfg, unsigned mask);
