#pragma once
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "history.h"
#include "probe.h"
#include "radio.h"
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
static inline uint32_t number(cJSON *o, const char *k, uint32_t def) {
    cJSON *v = ITEM(o, k);
    return !v ? def
           : cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble < UINT32_MAX &&
                   v->valuedouble == (uint32_t)v->valuedouble
               ? (uint32_t)v->valuedouble
               : UINT32_MAX;
}
static inline bool decimal(const char *s, uint64_t *out) {
    if (!*s)
        return false;
    uint64_t n = 0;
    while (*s) {
        unsigned d = *s++ - '0';
        if (d > 9 || n > (UINT64_MAX - d) / 10)
            return false;
        n = n * 10 + d;
    }
    *out = n;
    return true;
}
extern probe_config_t *effective, *startup;
extern char access_key[33];
extern atomic_bool online, management_ready, advertising, connected;
extern bool updating;
extern int64_t restart_at;
extern unsigned revision;
void rpc_run(char *input, char *out, bool usb);
void link_request(char *input, char *out, bool usb);
esp_err_t web_enable(bool enable);
esp_err_t gatt_register(void);
esp_err_t gatt_enable(bool on);
void gatt_tick(void);
esp_err_t net_enable(bool on);
esp_err_t survey_scan(cJSON *p, cJSON *out);
void network_tick(void);
void network_info(cJSON *out);
esp_err_t jobs_command(const char *cmd, cJSON *p, cJSON *out);
void jobs_tick(void);
bool clock_trusted(void);
void clock_mark(bool automatic);
void wall_stamp(probe_record_meta_t *m);
void jobs_boot(void);
void jobs_changed(void);
void live_reset(void);
void link_purge(void);
void link_info(cJSON *o);
esp_err_t table_read(cJSON *p, cJSON *o);
bool memory_available(unsigned extra);
void gatt_report(const char *data);
esp_err_t clear_bonds(void);
void report_local(const char *data, bool usb, bool ble);
bool pending_verification(void);
bool upgrade_selected(void);
void jobs_info(cJSON *out);
esp_err_t finish_command(esp_err_t err, bool apply);
esp_err_t ota_command(const char *cmd, cJSON *p, cJSON *out);
void ota_tick(void);
void ota_info(cJSON *out);
void live_tick(void);
esp_err_t live_read(cJSON *p, cJSON *out);
esp_err_t history_rpc(const char *cmd, cJSON *p, cJSON *out);
