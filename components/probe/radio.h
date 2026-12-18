#pragma once
#include "monitor.h"
// The management worker changes grants only at an idle or paused scheduler boundary.
typedef enum { RF_MONITOR, RF_MANAGEMENT, RF_HOME, RF_SURVEY, RF_UPGRADE, RF_BEACON } radio_grant_t;
esp_err_t radio_grant(radio_grant_t next);
radio_grant_t radio_current(void);
typedef struct {
    esp_err_t (*begin)(rf_id_t, uint8_t, const probe_config_t *);
    esp_err_t (*end)(rf_id_t);
    int64_t (*now)(void);
    void (*publish)(const monitor_status_t *);
} radio_ops_t;
typedef struct {
    monitor_status_t status;
    const radio_ops_t *ops;
    int64_t started;
    unsigned cursor, credit;
} radio_t;
rf_id_t radio_pick(radio_t *r, const bool ready[], const unsigned weights[]);
esp_err_t radio_request(radio_t *r, rf_id_t id, uint8_t ch, const probe_config_t *c, unsigned us);
esp_err_t radio_release(radio_t *r, int64_t completion);
