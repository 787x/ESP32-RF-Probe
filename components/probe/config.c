#include "probe_config.h"
#include "posix_tz.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *key;
    size_t offset, width;
    uint32_t min, max;
    bool reserved;
    probe_field_type_t type;
    const char *unit, *choices;
} field_t;

#define NUMBER(k,a,b,r,t,u) {#k, offsetof(probe_config_t,k), 0, a, b, r, t, u, NULL}
#define NUM(k,a,b,r) NUMBER(k,a,b,r,FIELD_UINT,NULL)
#define STR(k,minlen,list) {#k, offsetof(probe_config_t,k), sizeof(((probe_config_t *)0)->k), \
                            minlen, sizeof(((probe_config_t *)0)->k)-1, false, FIELD_STRING, "bytes", list}
#define FUTURE(k,a,b) NUM(k,a,b,true)
#define FLAG(k) NUMBER(k,0,1,true,FIELD_BOOL,NULL)
#define ENUM(k,b,r) NUMBER(k,0,b,r,FIELD_ENUM,NULL)
#define MEASURE(k,a,b,u) NUMBER(k,a,b,true,FIELD_UINT,u)
// ISO 3166-1 alpha-2, sorted. Source: https://github.com/datasets/country-list
static const char countries[] = "00|"
    "AD|AE|AF|AG|AI|AL|AM|AO|AQ|AR|AS|AT|AU|AW|AX|AZ|BA|BB|BD|BE|BF|BG|BH|BI|"
    "BJ|BL|BM|BN|BO|BQ|BR|BS|BT|BV|BW|BY|BZ|CA|CC|CD|CF|CG|CH|CI|CK|CL|CM|CN|"
    "CO|CR|CU|CV|CW|CX|CY|CZ|DE|DJ|DK|DM|DO|DZ|EC|EE|EG|EH|ER|ES|ET|FI|FJ|FK|"
    "FM|FO|FR|GA|GB|GD|GE|GF|GG|GH|GI|GL|GM|GN|GP|GQ|GR|GS|GT|GU|GW|GY|HK|HM|"
    "HN|HR|HT|HU|ID|IE|IL|IM|IN|IO|IQ|IR|IS|IT|JE|JM|JO|JP|KE|KG|KH|KI|KM|KN|"
    "KP|KR|KW|KY|KZ|LA|LB|LC|LI|LK|LR|LS|LT|LU|LV|LY|MA|MC|MD|ME|MF|MG|MH|MK|"
    "ML|MM|MN|MO|MP|MQ|MR|MS|MT|MU|MV|MW|MX|MY|MZ|NA|NC|NE|NF|NG|NI|NL|NO|NP|"
    "NR|NU|NZ|OM|PA|PE|PF|PG|PH|PK|PL|PM|PN|PR|PS|PT|PW|PY|QA|RE|RO|RS|RU|RW|"
    "SA|SB|SC|SD|SE|SG|SH|SI|SJ|SK|SL|SM|SN|SO|SR|SS|ST|SV|SX|SY|SZ|TC|TD|TF|"
    "TG|TH|TJ|TK|TL|TM|TN|TO|TR|TT|TV|TW|TZ|UA|UG|UM|US|UY|UZ|VA|VC|VE|VG|VI|"
    "VN|VU|WF|WS|YE|YT|ZA|ZM|ZW";
_Static_assert(sizeof(countries) == 250*3, "check ISO code list");
static const field_t fields[] = {
    NUM(version,PROBE_SCHEMA,PROBE_SCHEMA,false), STR(system.name,1,NULL), STR(system.timezone,4,NULL),
    ENUM(system.mode,BEACON_AUTO,false), ENUM(system.log_level,4,false),
    NUMBER(system.health_s,5,3600,false,FIELD_UINT,"s"), STR(region.country,2,countries),
    FLAG(wifi_monitor.enabled), FLAG(wifi_monitor.band24), FLAG(wifi_monitor.band5),
    MEASURE(wifi_monitor.dwell_ms,10,1000,"ms"), FLAG(wifi_monitor.management),
    FLAG(ble_monitor.enabled), MEASURE(ble_monitor.interval_ms,3,10240,"ms"),
    MEASURE(ble_monitor.window_ms,3,10240,"ms"), FLAG(ble_monitor.deduplicate),
    FLAG(ieee802154.enabled), FUTURE(ieee802154.channel,11,26), FLAG(ieee802154.energy),
    ENUM(scheduler.policy,1,true), MEASURE(scheduler.stats_s,1,3600,"s"),
    MEASURE(scheduler.scan_s,1,86400,"s"), FUTURE(scheduler.task_count,0,16),
    FLAG(storage.enabled), ENUM(storage.mode,1,true), MEASURE(storage.batch_s,1,3600,"s"),
    MEASURE(storage.quota_bytes,4096,PROBE_HISTORY_BYTES,"bytes"),
    MEASURE(storage.retention_days,1,3650,"days"), ENUM(storage.overflow,1,true), ENUM(storage.compression,1,true),
    FLAG(reporting.push), FLAG(reporting.pull), MEASURE(reporting.period_s,1,86400,"s"),
    ENUM(reporting.format,2,true), FLAG(transport.usb), FLAG(transport.ble), FLAG(transport.wifi),
    MEASURE(transport.usb_chunk,64,4096,"bytes"), MEASURE(transport.ble_chunk,1,512,"bytes"),
    FUTURE(transport.wifi_port,1,65535), FLAG(beacon_test.enabled),
    NUMBER(beacon_test.auto_start,0,1,false,FIELD_BOOL,NULL), NUMBER(beacon_test.rf_gate,0,1,false,FIELD_BOOL,NULL),
    NUM(beacon_test.count,0,PROBE_PROFILES,false),
    STR(beacon_test.profiles[0].ssid,0,NULL), STR(beacon_test.profiles[0].country_ie,0,NULL),
    STR(beacon_test.profiles[1].ssid,0,NULL), STR(beacon_test.profiles[1].country_ie,0,NULL)
};
#define COUNT (sizeof(fields)/sizeof(fields[0]))

static const probe_config_t defaults = {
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

probe_config_t probe_defaults(void)
{
    return defaults;
}

size_t probe_schema_count(void)
{
    return COUNT;
}

esp_err_t probe_schema_field(size_t index, probe_field_t *out)
{
    if (!out || index >= COUNT) return ESP_ERR_INVALID_ARG;
    const field_t *f = &fields[index];
    const char *value = (const char *)&defaults + f->offset;
    *out = (probe_field_t){
        .name = f->key, .type = f->type, .unit = f->unit, .choices = f->choices,
        .min = f->min, .max = f->max,
        .step = f->offset == offsetof(probe_config_t,storage.quota_bytes) ? 4096 : 1,
        .writable = !f->reserved && (f->type == FIELD_STRING || f->min != f->max),
        .implemented = !f->reserved
    };
    if (f->offset == offsetof(probe_config_t,system.timezone)) out->format = "posix-tz";
    if (f->offset == offsetof(probe_config_t,region.country)) out->format = "iso-alpha2-or-00";
    if (strstr(f->key,".country_ie")) {
        // Empty is the unused-slot sentinel, not a selectable Country IE.
        out->format = "country-ie";
        out->min = out->max;
    }
    if (f->width) out->initial.text = value;
    else memcpy(&out->initial.number,value,sizeof(uint32_t));
    return ESP_OK;
}

static bool listed(const char *value, const char *choices)
{
    size_t len = strlen(value);
    while (choices) {
        size_t n = strcspn(choices,"|");
        if (n == len && !memcmp(choices,value,len)) return true;
        choices = choices[n] ? choices+n+1 : NULL;
    }
    return false;
}

esp_err_t probe_validate(const probe_config_t *c)
{
    if (!c) return ESP_ERR_INVALID_ARG;
    if (c->version != PROBE_SCHEMA) return ESP_ERR_INVALID_VERSION;
    bool unsupported = false;
    for (size_t i = 0; i < COUNT; ++i) {
        const field_t *f = &fields[i];
        const char *p = (const char *)c + f->offset;
        if (f->width) {
            if (!memchr(p, 0, f->width)) return ESP_ERR_INVALID_SIZE;
            if (strlen(p) < f->min || (f->choices && !listed(p,f->choices)))
                return ESP_ERR_INVALID_ARG;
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
    if (!probe_valid_tz(c->system.timezone)) return ESP_ERR_INVALID_ARG;
    if (c->ble_monitor.window_ms > c->ble_monitor.interval_ms ||
        (c->wifi_monitor.enabled && !(c->wifi_monitor.band24 || c->wifi_monitor.band5)) ||
        c->storage.quota_bytes % 4096) return ESP_ERR_INVALID_ARG;

    for (size_t i = 0; i < PROBE_PROFILES; ++i) {
        const probe_profile_t *p = &c->beacon_test.profiles[i];
        if (i >= c->beacon_test.count) {
            if (*p->ssid || *p->country_ie) return ESP_ERR_INVALID_ARG;
            continue;
        }
        char cc[] = {p->country_ie[0], p->country_ie[1], 0};
        if (!*p->ssid || strlen(p->country_ie) != 3 || !listed(cc,countries+3) ||
             !strchr(" IO", p->country_ie[2])) return ESP_ERR_INVALID_ARG;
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
