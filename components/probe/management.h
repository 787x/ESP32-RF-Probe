#pragma once
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "history.h"
#include "probe.h"
#include "radio.h"
esp_err_t beacon_rpc(const char *cmd,cJSON *p,cJSON *o);
void beacon_tick(void);
bool beacon_busy(void);
bool beacon_running(void);
esp_err_t shared_wifi_init(void);
esp_err_t shared_wifi_stop(void);
esp_err_t network_grant(unsigned mask);
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#define INPUT 12288
#define OUTPUT 24576
#define EXT(n) heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define NOW (esp_timer_get_time() / 1000)
#define CHECK_RPC(x)                                                                               \
    do {                                                                                           \
        esp_err_t e_ = (x);                                                                        \
        if (e_)                                                                                    \
            return e_;                                                                             \
    } while (0)
#define NUM(o, k, v) cJSON_AddNumberToObject(o, k, v)
#define STR(o, k, v) cJSON_AddStringToObject(o, k, v)
#define BIG(o, k, v)                                                                               \
    do {                                                                                           \
        char b_[24];                                                                               \
        snprintf(b_, sizeof b_, "%llu", (unsigned long long)(v));                                  \
        STR(o, k, b_);                                                                             \
    } while (0)
#define ITEM(o, k) cJSON_GetObjectItemCaseSensitive(o, k)
#define IS(s) (!strcmp(cmd, s))
static inline const char *str(cJSON *o, const char *k) {
    return cJSON_GetStringValue(ITEM(o, k)) ?: "";
}
static inline bool opt_str(cJSON *o, const char *k, const char *def, const char **out) {
    cJSON *v = ITEM(o, k);
    if (!v) {
        *out = def;
        return true;
    }
    if (!cJSON_IsString(v) || !v->valuestring)
        return false;
    *out = v->valuestring;
    return true;
}
static inline bool opt_bool(cJSON *o, const char *k, bool def, bool *out) {
    cJSON *v = ITEM(o, k);
    if (!v) {
        *out = def;
        return true;
    }
    if (!cJSON_IsBool(v))
        return false;
    *out = cJSON_IsTrue(v);
    return true;
}
static inline bool opt_u32(cJSON *o, const char *k, uint32_t def, uint32_t min_v, uint32_t max_v,
                           uint32_t *out) {
    cJSON *v = ITEM(o, k);
    if (!v) {
        *out = def;
        return true;
    }
    if (!cJSON_IsNumber(v) || v->valuedouble < (double)min_v || v->valuedouble > (double)max_v ||
        v->valuedouble != (double)(uint32_t)v->valuedouble)
        return false;
    *out = (uint32_t)v->valuedouble;
    return true;
}
static inline uint32_t number(cJSON *o, const char *k, uint32_t def) {
    cJSON *v = ITEM(o, k);
    return !v ? def
           : cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble < UINT32_MAX &&
                   v->valuedouble == (uint32_t)v->valuedouble
               ? (uint32_t)v->valuedouble
               : UINT32_MAX;
}
static inline bool decimal(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    uint64_t n = 0;
    while (*s) {
        unsigned d = (unsigned)(unsigned char)*s++ - '0';
        if (d > 9 || n > (UINT64_MAX - d) / 10)
            return false;
        n = n * 10 + d;
    }
    *out = n;
    return true;
}
static inline bool opt_u64(cJSON *o, const char *k, uint64_t def, uint64_t *out) {
    cJSON *v = ITEM(o, k);
    if (!v) {
        *out = def;
        return true;
    }
    if (!cJSON_IsString(v) || !v->valuestring)
        return false;
    return decimal(v->valuestring, out);
}
extern probe_config_t *effective, *startup;
extern char access_key[33];
extern atomic_bool online, management_ready, advertising, connected;

extern atomic_bool updating;
extern bool credential_ready, degraded_config;
extern int64_t restart_at;
extern unsigned revision;
typedef enum {
    PAUSE_NONE,
    PAUSE_USER,
    PAUSE_AUTO_WINDOW,
    PAUSE_NET_RECOVERY,
    PAUSE_OTA
} pause_reason_t;
typedef enum {
    AUTO_NONE,
    AUTO_WAITING,
    AUTO_RETRY_WAIT,
    AUTO_STARTED,
    AUTO_PERMANENT_FAIL,
    AUTO_USER_CANCELLED
} auto_start_state_t;
typedef enum {
    OTA_PHASE_NORMAL,
    OTA_PHASE_UPLOADING,
    OTA_PHASE_SELECTED,
    OTA_PHASE_PENDING_VERIFY,
    OTA_PHASE_CONFIRMED,
    OTA_PHASE_FAILED,
    OTA_PHASE_CANCELLED
} ota_phase_t;
static inline bool config_operational(void) {
    return !degraded_config && probe_config_state() == CONFIG_READY &&
           probe_save_phase() != SAVE_DIVERGED;
}
ota_phase_t ota_current_phase(void);
bool ota_mutating_blocked(void);
bool network_needs_recovery(void);
bool network_ready_for_home(void);
void gatt_on_host_reset(void);
esp_err_t shared_wifi_start(void);
bool shared_wifi_is_started(void);
void identity_init(void);
void identity_info(cJSON *o);
esp_err_t identity_get(const uint8_t **cert, const uint8_t **key);
esp_err_t identity_install(cJSON *p, cJSON *o);
void monitor_bind_control(void);
uint32_t management_ticket(void);
uint32_t pending_command(void);
esp_err_t command_tick(void);
esp_err_t jobs_result(esp_err_t fallback);
void jobs_complete(esp_err_t result, int64_t finished);
void bump_revision(void);
void report_prepare(void);
void report_complete(void);
void job_delivery_done(esp_err_t e);
bool io_owner(void);
bool io_survey(void);
void io_request_cancel(void);
bool io_cancel_pending(void);
void rpc_run(char *input, char *out, bool usb);
bool rpc_is_io_cmd(const char *cmd);
void link_request(char *input, char *out, bool usb);
bool io_post_report(int target_index);
bool io_busy(void);
void link_tasks_info(cJSON *o);
esp_err_t web_enable(bool enable);
esp_err_t gatt_register(void);
esp_err_t gatt_enable(bool on);
void gatt_tick(void);
esp_err_t net_enable(bool on);
esp_err_t network_ap_switch_channel(uint8_t ch);
esp_err_t network_hot_reload(void);
esp_err_t survey_scan(cJSON *p, cJSON *out);
esp_err_t net_test(cJSON *p, cJSON *out);
void network_tick(void);
void network_info(cJSON *out);
void network_region_changed(void);
bool network_region_mismatch(void);
esp_err_t jobs_ensure_loaded(void);
esp_err_t targets_ensure_loaded(void);
esp_err_t report_validate_primary(const probe_config_t *c);
esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out);
void jobs_urgent_tick(void);
void jobs_tick(void);
bool clock_trusted(void);
void clock_mark(bool automatic);
void wall_stamp(probe_record_meta_t *m);
void jobs_boot(void);
void jobs_changed(void);
void live_reset(void);
void link_purge(void);
void link_info(cJSON *o);
bool ap_bootstrap_supported(void);
uint8_t ap_bootstrap_mode(void);
esp_err_t ap_bootstrap_set(uint8_t mode);
esp_err_t table_read(cJSON *p, cJSON *o);
bool memory_available(unsigned extra);
void gatt_report(const char *data);
esp_err_t clear_bonds(void);
void report_local(const char *data, bool usb, bool ble);
bool pending_verification(void);
bool upgrade_selected(void);
void jobs_info(cJSON *out);
esp_err_t finish_command(esp_err_t err, bool apply, uint32_t *out_ticket);
esp_err_t ota_command(const char *cmd, cJSON *p, cJSON *out);
void ota_tick(void);
void ota_info(cJSON *out);
void live_tick(void);
esp_err_t live_read(cJSON *p, cJSON *out);
void summary_tick(void);
esp_err_t summary_rpc(cJSON *p, cJSON *out, const history_filter_t *f);
esp_err_t history_rpc(const char *cmd, cJSON *p, cJSON *out);
esp_err_t report_execute(int target_index, cJSON *out);
void delivery_info(cJSON *o);
void report_tick(void);
esp_err_t report_command(const char *cmd, cJSON *p, cJSON *out);
