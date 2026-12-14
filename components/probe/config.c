#include "probe_config.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *key;
    size_t offset, width;
    uint32_t min, max;
    bool reserved;
} field_t;

#define NUM(k,a,b,r) {#k, offsetof(probe_config_t,k), 0, a, b, r}
#define STR(k) {#k, offsetof(probe_config_t,k), sizeof(((probe_config_t *)0)->k), 0, 0, false}
#define FUTURE(k,a,b) NUM(k,a,b,true)
#define FLAG(k) FUTURE(k,0,1)
static const field_t fields[] = {
    NUM(version,PROBE_SCHEMA,PROBE_SCHEMA,false), STR(system.name), STR(system.timezone),
    NUM(system.mode,0,BEACON_AUTO,false), NUM(system.log_level,0,4,false),
    NUM(system.health_s,5,3600,false), STR(region.country),
    FLAG(wifi_monitor.enabled), FLAG(wifi_monitor.band24), FLAG(wifi_monitor.band5),
    FUTURE(wifi_monitor.dwell_ms,10,1000), FLAG(wifi_monitor.management),
    FLAG(ble_monitor.enabled), FUTURE(ble_monitor.interval_ms,3,10240),
    FUTURE(ble_monitor.window_ms,3,10240), FLAG(ble_monitor.deduplicate),
    FLAG(ieee802154.enabled), FUTURE(ieee802154.channel,11,26), FLAG(ieee802154.energy),
    FLAG(scheduler.policy), FUTURE(scheduler.stats_s,1,3600),
    FUTURE(scheduler.scan_s,1,86400), FUTURE(scheduler.task_count,0,16),
    FLAG(storage.enabled), FLAG(storage.mode), FUTURE(storage.batch_s,1,3600),
    FUTURE(storage.quota_bytes,4096,PROBE_HISTORY_BYTES),
    FUTURE(storage.retention_days,1,3650), FLAG(storage.overflow), FLAG(storage.compression),
    FLAG(reporting.push), FLAG(reporting.pull), FUTURE(reporting.period_s,1,86400),
    FUTURE(reporting.format,0,2), FLAG(transport.usb), FLAG(transport.ble), FLAG(transport.wifi),
    FUTURE(transport.usb_chunk,64,4096), FUTURE(transport.ble_chunk,1,512),
    FUTURE(transport.wifi_port,1,65535), FLAG(beacon_test.enabled),
    NUM(beacon_test.auto_start,0,1,false), NUM(beacon_test.rf_gate,0,1,false),
    NUM(beacon_test.count,0,PROBE_PROFILES,false),
    STR(beacon_test.profiles[0].ssid), STR(beacon_test.profiles[0].country_ie),
    STR(beacon_test.profiles[1].ssid), STR(beacon_test.profiles[1].country_ie)
};
#define COUNT (sizeof(fields)/sizeof(fields[0]))

probe_config_t probe_defaults(void)
{
    return (probe_config_t){
        .version = PROBE_SCHEMA,
        .system = {"C5-Probe", "UTC0", NETWORK_STANDBY, 3, 60},
        .region = {"00"},
        .wifi_monitor = {.dwell_ms = 100},
        .ble_monitor = {.interval_ms = 100, .window_ms = 50, .deduplicate = 1},
        .ieee802154 = {.channel = 11},
        .scheduler = {.stats_s = 10, .scan_s = 60},
        .storage = {.batch_s = 30, .quota_bytes = PROBE_HISTORY_BYTES, .retention_days = 30},
        .reporting = {.period_s = 60},
        .transport = {.usb_chunk = 512, .ble_chunk = 20, .wifi_port = 80},
        .beacon_test = {.rf_gate = 1}
    };
}

static bool valid_country(const char *s)
{
    return !strcmp(s,"00") || !strcmp(s,"CN") || !strcmp(s,"US") || !strcmp(s,"JP");
}

esp_err_t probe_validate(const probe_config_t *c)
{
    if (!c) return ESP_ERR_INVALID_ARG;
    if (c->version != PROBE_SCHEMA) return ESP_ERR_INVALID_VERSION;
    const probe_config_t defaults = probe_defaults();
    bool unsupported = false;
    for (size_t i = 0; i < COUNT; ++i) {
        const field_t *f = &fields[i];
        const char *p = (const char *)c + f->offset;
        if (f->width) {
            if (!memchr(p, 0, f->width)) return ESP_ERR_INVALID_SIZE;
            for (; *p; ++p) {
                if ((unsigned char)*p < 32 || *p == 127) return ESP_ERR_INVALID_ARG;
            }
        } else {
            uint32_t n;
            memcpy(&n, p, sizeof(n));
            if (n < f->min || n > f->max) return ESP_ERR_INVALID_ARG;
            if (f->reserved && memcmp(p, (const char *)&defaults + f->offset, sizeof(n)))
                unsupported = true;
        }
    }
    if (!c->system.name[0] || !valid_country(c->region.country) ||
        (strcmp(c->system.timezone,"UTC0") && strcmp(c->system.timezone,"CST-8") &&
         strcmp(c->system.timezone,"JST-9")) ||
        c->ble_monitor.window_ms > c->ble_monitor.interval_ms ||
        (c->wifi_monitor.enabled && !(c->wifi_monitor.band24 || c->wifi_monitor.band5)) ||
        c->storage.quota_bytes % 4096) return ESP_ERR_INVALID_ARG;

    for (size_t i = 0; i < PROBE_PROFILES; ++i) {
        const probe_profile_t *p = &c->beacon_test.profiles[i];
        if (i >= c->beacon_test.count) {
            if (*p->ssid || *p->country_ie) return ESP_ERR_INVALID_ARG;
            continue;
        }
        char cc[] = {p->country_ie[0], p->country_ie[1], 0};
        if (!*p->ssid || strlen(p->country_ie) != 3 || !valid_country(cc) ||
            !strcmp(cc,"00") || !strchr(" IO", p->country_ie[2])) return ESP_ERR_INVALID_ARG;
    }
    return unsupported ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t probe_encode(const probe_config_t *c, char *out, size_t size)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    esp_err_t err = probe_validate(c);
    if (err != ESP_OK) return err;
    for (size_t i = 0; i < COUNT; ++i) {
        const field_t *f = &fields[i];
        const char *p = (const char *)c + f->offset;
        char number[12];
        if (!f->width) {
            uint32_t n;
            memcpy(&n,p,sizeof(n));
            snprintf(number,sizeof(number),"%lu",(unsigned long)n);
            p = number;
        }
        int len = snprintf(out,size,"%s=%s\n",f->key,p);
        if (len < 0 || (size_t)len >= size) return ESP_ERR_INVALID_SIZE;
        out += len;
        size -= len;
    }
    return ESP_OK;
}

esp_err_t probe_decode(const char *text, probe_config_t *out)
{
    if (!text || !out) return ESP_ERR_INVALID_ARG;
    if (strnlen(text,PROBE_TEXT_MAX) == PROBE_TEXT_MAX) return ESP_ERR_INVALID_SIZE;
    probe_config_t c = probe_defaults();
    bool seen[COUNT] = {0};
    bool has_health = false;
    while (*text) {
        const char *end = text + strcspn(text,"\n");
        const char *eq = memchr(text,'=',end-text);
        if (!eq) return ESP_ERR_INVALID_ARG;
        size_t i = 0;
        for (; i < COUNT; ++i) {
            if (strlen(fields[i].key) == (size_t)(eq-text) &&
                !memcmp(text,fields[i].key,eq-text)) break;
        }
        if (i == COUNT || seen[i]) return ESP_ERR_INVALID_ARG;
        seen[i] = true;
        const field_t *f = &fields[i];
        if (f->offset == offsetof(probe_config_t,system.health_s)) has_health = true;
        char *dst = (char *)&c + f->offset;
        const char *v = eq + 1;
        if (f->width) {
            if ((size_t)(end-v) >= f->width) return ESP_ERR_INVALID_SIZE;
            memcpy(dst,v,end-v);
            dst[end-v] = 0;
        } else {
            if (v == end) return ESP_ERR_INVALID_ARG;
            uint32_t n = 0;
            for (; v < end; ++v) {
                unsigned digit = *v - '0';
                if (digit > 9 || n > (UINT32_MAX-digit)/10) return ESP_ERR_INVALID_ARG;
                n = n*10 + digit;
            }
            memcpy(dst,&n,sizeof(n));
        }
        text = *end ? end+1 : end;
    }
    if (!seen[0]) return ESP_ERR_INVALID_VERSION;
    // v1 had no periodic health setting. Supply the v2 default.
    if (c.version == 1) {
        if (has_health) return ESP_ERR_INVALID_VERSION;
        c.system.health_s = probe_defaults().system.health_s;
        c.version = PROBE_SCHEMA;
    }
    esp_err_t err = probe_validate(&c);
    if (err == ESP_OK) *out = c;
    return err;
}
