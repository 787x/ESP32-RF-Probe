#include "probe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

#define EASTERN "EST5EDT,M3.2.0/2,M11.1.0/2"
#include "nvs_flash.h"

static char text[PROBE_TEXT_MAX];
static unsigned saves;
static void observe(probe_event_t e)
{
    if (e == CONFIG_SAVED) ++saves;
}

static esp_err_t injected_error;
esp_err_t __real_nvs_flash_init(void);
esp_err_t __wrap_nvs_flash_init(void)
{
    return injected_error ? injected_error : __real_nvs_flash_init();
}

#define CHECK(x) do { if (!(x)) { \
    printf("TEST FAIL line %d: %s\n",__LINE__,#x); \
    fflush(stdout); \
    for (;;) vTaskSuspend(NULL); \
} } while (0)

void test_nvs_init_errors(void)
{
    CHECK(probe_restore() == ESP_ERR_INVALID_STATE);
    injected_error = ESP_ERR_NVS_NO_FREE_PAGES;
    CHECK(probe_config_init() == injected_error);
    CHECK(probe_config_state() == CONFIG_NVS_INIT_FAILED);
    CHECK(probe_restore() == ESP_ERR_INVALID_STATE);
    injected_error = ESP_ERR_NVS_NEW_VERSION_FOUND;
    CHECK(probe_config_init() == injected_error);
    CHECK(probe_config_state() == CONFIG_NVS_INCOMPATIBLE);
    CHECK(probe_restore() == ESP_ERR_INVALID_STATE);
    injected_error = ESP_OK;
}

esp_err_t __real_nvs_get_str(nvs_handle_t ns, const char *key, char *out, size_t *len);
esp_err_t __wrap_nvs_get_str(nvs_handle_t ns, const char *key, char *out, size_t *len)
{
    if (injected_error && !strcmp(key,"snapshot")) return injected_error;
    return __real_nvs_get_str(ns,key,out,len);
}

static bool fail_set, fail_commit;
esp_err_t __real_nvs_set_str(nvs_handle_t ns, const char *key, const char *value);
esp_err_t __wrap_nvs_set_str(nvs_handle_t ns, const char *key, const char *value)
{
    if (fail_set && !strcmp(key,"snapshot")) {
        fail_set = false;
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    return __real_nvs_set_str(ns,key,value);
}

esp_err_t __real_nvs_commit(nvs_handle_t ns);
esp_err_t __wrap_nvs_commit(nvs_handle_t ns)
{
    if (fail_commit) {
        fail_commit = false;
        return ESP_ERR_NVS_INVALID_HANDLE;
    }
    return __real_nvs_commit(ns);
}

static void test_countries(const char *choices)
{
    CHECK(choices && strlen(choices) == 749 && !strncmp(choices,"00|",3));
    probe_config_t c = probe_defaults();
    c.beacon_test.count = 1;
    probe_profile_t *p = &c.beacon_test.profiles[0];
    strcpy(p->ssid,"lab");
    for (unsigned i = 1; i <= 249; ++i) {
        const char *code = choices + 3*i;
        CHECK(strncmp(code-3,code,2) < 0 && code[2] == (i == 249 ? 0 : '|'));
        memcpy(c.region.country,code,2);
        memcpy(p->country_ie,code,2);
        for (unsigned j = 0; j < 3; ++j) {
            p->country_ie[2] = " IO"[j];
            CHECK(probe_validate(&c) == ESP_OK);
        }
    }
}

static void test_schema(void)
{
    static const struct { const char *name; bool writable, implemented; } expected_fields[] = {
        {"version",false,true}, {"system.name",true,true}, {"system.timezone",true,true},
        {"region.country",true,true}, {"system.health_s",true,true},
        {"wifi_monitor.enabled",false,false}, {"ieee802154.channel",false,false}
    };
    size_t checked = 0;
    probe_field_t field;
    probe_config_t defaults = probe_defaults();
    CHECK(probe_encode(&defaults,text,sizeof(text)) == ESP_OK);
    const char *line = text;
    for (size_t i = 0; i < probe_schema_count(); ++i) {
        CHECK(probe_schema_field(i,&field) == ESP_OK);
        char expected[128];
        if (field.type == FIELD_STRING) {
            snprintf(expected,sizeof(expected),"%s=%s\n",field.name,field.initial.text);
        } else {
            CHECK(field.initial.number >= field.min && field.initial.number <= field.max);
            snprintf(expected,sizeof(expected),"%s=%lu\n",field.name,(unsigned long)field.initial.number);
        }
        CHECK(!strncmp(line,expected,strlen(expected)));
        line += strlen(expected);
        for (size_t j = 0; j < sizeof(expected_fields)/sizeof(expected_fields[0]); ++j) {
            if (strcmp(field.name,expected_fields[j].name)) continue;
            CHECK(field.writable == expected_fields[j].writable);
            CHECK(field.implemented == expected_fields[j].implemented);
            ++checked;
        }
        if (!strcmp(field.name,"region.country")) {
            CHECK(field.type == FIELD_STRING && field.min == 2 && field.max == 2 &&
                  field.step == 1 && !strcmp(field.initial.text,"00"));
            test_countries(field.choices);
        }
        if (!strcmp(field.name,"system.timezone"))
            CHECK(field.type == FIELD_STRING && !field.choices && field.min == 4 &&
                  field.max == 63 && field.step == 1 && !strcmp(field.format,"posix-tz") &&
                  !strcmp(field.initial.text,"UTC0"));
        if (!strcmp(field.name,"system.health_s"))
            CHECK(field.writable && field.implemented && !strcmp(field.unit,"s"));
        if (!strcmp(field.name,"wifi_monitor.enabled"))
            CHECK(!field.writable && !field.implemented && field.type == FIELD_BOOL);
    }
    CHECK(checked == sizeof(expected_fields)/sizeof(expected_fields[0]));
    CHECK(!*line && probe_schema_field(probe_schema_count(),&field) == ESP_ERR_INVALID_ARG);
}

static void test_failed_reload(void)
{
    static const struct {
        const char *snapshot;
        esp_err_t error;
        probe_config_state_t state;
    } cases[] = {
        {"version=2\nsystem.mode=99", ESP_ERR_INVALID_ARG, CONFIG_INVALID},
        {"version=2\ntransport.usb=1", ESP_ERR_NOT_SUPPORTED, CONFIG_UNSUPPORTED},
        {"version=3", ESP_ERR_INVALID_VERSION, CONFIG_SCHEMA_MISMATCH},
        {"version=2", ESP_ERR_NVS_INVALID_HANDLE, CONFIG_IO_FAILED},
        {"version=2", ESP_ERR_NVS_NOT_FOUND, CONFIG_MISSING}
    };
    nvs_handle_t ns;
    probe_config_t cfg;
    probe_info_t info;
    CHECK(nvs_open("probe_test",NVS_READWRITE,&ns) == ESP_OK);
    CHECK(probe_load() == ESP_OK && probe_gate_required());
    probe_gate_confirm();
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        CHECK(probe_get(&cfg) == ESP_OK && !probe_gate_required());
        CHECK(nvs_set_str(ns,"snapshot",cases[i].snapshot) == ESP_OK);
        CHECK(nvs_commit(ns) == ESP_OK);
        if (cases[i].state == CONFIG_IO_FAILED || cases[i].state == CONFIG_MISSING)
            injected_error = cases[i].error;
        esp_err_t result = probe_load();
        injected_error = ESP_OK;
        esp_err_t reported;
        CHECK(result == cases[i].error && probe_config_status(&reported) == cases[i].state);
        CHECK(reported == result);
        CHECK(probe_info(&info) == ESP_OK && info.config_state == cases[i].state);
        CHECK(info.config_error == result && info.boot_config_error == ESP_OK);
        CHECK(probe_capability(FEATURE_CONFIG) == CAP_UNAVAILABLE);
        CHECK(probe_get(&cfg) == ESP_ERR_INVALID_STATE && probe_gate_required());
        CHECK(probe_export(text,sizeof(text)) == ESP_ERR_INVALID_STATE);
        size_t size = sizeof(text);
        CHECK(nvs_get_str(ns,"snapshot",text,&size) == ESP_OK);
        CHECK(size == strlen(cases[i].snapshot)+1 && !strcmp(text,cases[i].snapshot));
        CHECK(probe_restore() == ESP_OK && probe_config_state() == CONFIG_READY);
        CHECK(probe_get(&cfg) == ESP_OK && cfg.beacon_test.rf_gate == 1);
        CHECK(probe_info(&info) == ESP_OK && info.config_error == ESP_OK);
        CHECK(probe_capability(FEATURE_CONFIG) == CAP_ON && probe_dispatch(0));
    }
    nvs_close(ns);
    cfg.transport.usb = 1;
    CHECK(probe_save(&cfg) == ESP_ERR_NOT_SUPPORTED);
    CHECK(probe_get(&cfg) == ESP_OK && !cfg.transport.usb && !probe_gate_required());
}

static void test_preferences(void)
{
    const char *valid[] = {"UTC0","CST-8","JST-9","MST7",EASTERN,"<+0545>-5:45",
        "ABC3DEF2,J60/1:30,J300/3","ABC0DEF,59,300","EST5EDT"};
    const char *invalid[] = {"UTC","A1","America/Phoenix","UTC-","UTC25","ABC0:60",
        "UTC0:00:60","EST5EDT,","EST5EDT,M0.1.0,M11.1.0","EST5EDT,M3.6.0,M11.1.0",
        "EST5EDT,M3.2.7,M11.1.0","EST5EDT,M3.2.0/25,M11.1.0","EST5EDT,J0,J365",
        "EST5EDT,1,366","EST5EDT,M3.2.0","UTC0\n","UTC0!","UTC99999","<A>0"};
    probe_config_t c;
    for (size_t i = 0; i < sizeof(valid)/sizeof(valid[0]); ++i) {
        snprintf(text,sizeof(text),"version=2\nsystem.timezone=%s",valid[i]);
        CHECK(probe_decode(text,&c) == ESP_OK && !strcmp(c.system.timezone,valid[i]));
    }
    c = probe_defaults();
    for (size_t i = 0; i < sizeof(invalid)/sizeof(invalid[0]); ++i) {
        strcpy(c.system.timezone,invalid[i]);
        CHECK(probe_save(&c) == ESP_ERR_INVALID_ARG);
    }
    memset(c.system.timezone,'A',sizeof(c.system.timezone));
    CHECK(probe_save(&c) == ESP_ERR_INVALID_SIZE);
    snprintf(text,sizeof(text),"version=2\nsystem.timezone=%064d",0);
    CHECK(probe_import(text) == ESP_ERR_INVALID_SIZE);
    CHECK(probe_import("version=2\nsystem.timezone=EST5EDT,J10") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=gb") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=UK") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=GB\nsystem.timezone=" EASTERN
        "\nbeacon_test.count=2\nbeacon_test.profiles[0].ssid=a\nbeacon_test.profiles[0].country_ie=GBI"
        "\nbeacon_test.profiles[1].ssid=b\nbeacon_test.profiles[1].country_ie=DE ") == ESP_OK);
    CHECK(probe_dispatch(0) && probe_load() == ESP_OK && probe_export(text,sizeof(text)) == ESP_OK);
    CHECK(strstr(text,"country_ie=DE \n") && probe_decode(text,&c) == ESP_OK);
    CHECK(!strcmp(c.system.timezone,EASTERN) && !strcmp(c.region.country,"GB"));
    strcpy(c.region.country,"BR");
    CHECK(probe_save(&c) == ESP_OK && probe_dispatch(0) && probe_get(&c) == ESP_OK);
    CHECK(!strcmp(c.beacon_test.profiles[0].country_ie,"GBI") &&
          !strcmp(c.beacon_test.profiles[1].country_ie,"DE "));
    const char *bad_ie[] = {"00 ","gBI","ZZO","GBX","DE","DEI!"};
    for (size_t i = 0; i < sizeof(bad_ie)/sizeof(bad_ie[0]); ++i) {
        strncpy(c.beacon_test.profiles[0].country_ie,bad_ie[i],4);
        CHECK(probe_validate(&c) != ESP_OK);
    }
    strcpy(c.beacon_test.profiles[0].country_ie,"AUO");
    CHECK(probe_save(&c) == ESP_OK && probe_dispatch(0) && probe_load() == ESP_OK);
    CHECK(probe_get(&c) == ESP_OK && !strcmp(c.region.country,"BR"));
}

static void test_failed_save(void)
{
    probe_config_t a = probe_defaults(), b = probe_defaults(), got;
    strcpy(a.system.name,"snapshot-A");
    strcpy(b.system.name,"snapshot-B");
    b.beacon_test.rf_gate = 0;
    CHECK(probe_save(&a) == ESP_OK && probe_dispatch(0) && probe_gate_required());
    CHECK(probe_validate(&b) == ESP_OK);
    unsigned before = saves;
    for (int stage = 0; stage < 2; ++stage) {
        fail_set = stage == 0;
        fail_commit = stage == 1;
        CHECK(probe_save(&b) == (stage ? ESP_ERR_NVS_INVALID_HANDLE : ESP_ERR_NVS_NOT_ENOUGH_SPACE));
        CHECK(!fail_set && !fail_commit && !probe_dispatch(0) && saves == before);
        CHECK(probe_config_state() == CONFIG_READY && probe_get(&got) == ESP_OK);
        CHECK(!strcmp(got.system.name,a.system.name) && got.beacon_test.rf_gate && probe_gate_required());
        nvs_handle_t ns;
        size_t len = sizeof(text);
        CHECK(nvs_open("probe_test",NVS_READONLY,&ns) == ESP_OK);
        CHECK(nvs_get_str(ns,"snapshot",text,&len) == ESP_OK);
        nvs_close(ns);
        CHECK(probe_decode(text,&got) == ESP_OK && !strcmp(got.system.name,a.system.name));
        CHECK(got.beacon_test.rf_gate && probe_load() == ESP_OK && probe_gate_required());
    }
    CHECK(probe_restore() == ESP_OK && probe_dispatch(0));
}

void run_tests(void)
{
    test_schema();
    probe_info_t s;
    probe_config_t c, copy;
    CHECK(probe_info(&s) == ESP_OK && s.chip.model == CHIP_ESP32C5);
    CHECK(s.mode_valid && s.config_state == CONFIG_READY);
    CHECK(!s.queue_error && !s.timezone_error && !s.listener_error && !s.boot_event_error);
    CHECK(!s.running.network_management && !s.running.commands && !s.running.scanning && !s.running.beacon_tx);
    CHECK(probe_capability(FEATURE_WIFI_24) == CAP_NO_BUILD);
    CHECK(probe_capability(FEATURE_WIFI_5) == CAP_NO_BUILD);
    CHECK(s.flash == 16777216 && s.psram == 8388608 && s.external_free && s.internal_free);
    CHECK(s.internal_min <= s.internal_free && s.external_min <= s.external_free && s.tasks);
    CHECK(probe_capability(FEATURE_CONFIG) == CAP_ON && probe_capability(FEATURE_PSRAM) == CAP_ON);
    for (int i = FEATURE_WIFI; i <= FEATURE_SCHEDULER; ++i)
        CHECK(probe_capability(i) == CAP_NO_BUILD);
    CHECK(probe_get(&c) == ESP_OK && c.version == PROBE_SCHEMA);
    CHECK(probe_subscribe(observe) == ESP_OK && probe_dispatch(0));
    CHECK(probe_publish((probe_event_t)99) == ESP_ERR_INVALID_ARG);
    CHECK(probe_info(NULL) == ESP_ERR_INVALID_ARG);
    CHECK(probe_select(MONITOR_AUTO) == MODE_UNAVAILABLE && probe_select(99) == MODE_UNAVAILABLE);
    CHECK(probe_select(SCHEDULED) == MODE_UNAVAILABLE && probe_select(BEACON_AUTO) == MODE_UNAVAILABLE);
    CHECK(probe_export(text,sizeof(text)) == ESP_OK && probe_decode(text,&copy) == ESP_OK);
    CHECK(copy.system.mode == c.system.mode && copy.beacon_test.rf_gate == c.beacon_test.rf_gate);
    CHECK(probe_import("version=3") == ESP_ERR_INVALID_VERSION);
    CHECK(probe_import("version=2\ntransport.usb=1") == ESP_ERR_NOT_SUPPORTED);
    CHECK(probe_import("version=2\nsystem.mode=7") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.mode=2\nsystem.mode=3") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.timezone=UTC") == ESP_ERR_INVALID_ARG);
    CHECK(probe_decode("version=2\nsystem.timezone=CST-8\nregion.country=CN",&copy) == ESP_OK);
    CHECK(probe_import("version=2\nregion.country=XX") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nieee802154.channel=27") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nble_monitor.window_ms=101") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nbeacon_test.count=3") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.health_s=4294967301") == ESP_ERR_INVALID_ARG);
    CHECK(probe_decode("version=1\nsystem.name=old",&copy) == ESP_OK &&
          copy.version == 2 && copy.system.health_s == 60 && copy.beacon_test.rf_gate);
    CHECK(probe_decode("version=2\nbeacon_test.count=1\nbeacon_test.profiles[0].ssid=lab\n"
                       "beacon_test.profiles[0].country_ie=JP ",&copy) == ESP_OK);
    CHECK(!strcmp(copy.region.country,"00"));
    CHECK(probe_load() == ESP_OK && probe_get(&copy) == ESP_OK && copy.system.mode == c.system.mode);
    if (s.mode == NETWORK_STANDBY) {
        CHECK(s.state == STANDBY && probe_gate_required() && !c.beacon_test.enabled &&
              !c.wifi_monitor.enabled && !c.ble_monitor.enabled && !c.ieee802154.enabled);
        CHECK(probe_import("version=2\nsystem.mode=2\nsystem.timezone=" EASTERN "\nbeacon_test.rf_gate=0\nbeacon_test.auto_start=1") == ESP_OK);
        CHECK(!probe_gate_required());
    } else if (s.mode == MANUAL) {
        CHECK(s.state == MANUAL_IDLE && !probe_gate_required() && c.beacon_test.auto_start);
        CHECK(!strcmp(c.system.timezone,EASTERN));
        struct tm local;
        time_t winter = 1705320000, summer = 1721044800; // 12:00 UTC, January/July 2024
        CHECK(localtime_r(&winter,&local) && local.tm_hour == 7 && local.tm_isdst == 0);
        CHECK(localtime_r(&summer,&local) && local.tm_hour == 8 && local.tm_isdst > 0);
        c.system.mode = BEACON_AUTO;
        c.beacon_test.rf_gate = 1;
        CHECK(probe_save(&c) == ESP_OK && probe_gate_required());
        probe_gate_confirm();
        CHECK(!probe_gate_required());
    } else {
        CHECK(s.mode == BEACON_AUTO && s.state == MODE_UNAVAILABLE && probe_gate_required());
        CHECK(probe_restore() == ESP_OK && probe_load() == ESP_OK);
        CHECK(probe_get(&c) == ESP_OK && c.system.mode == NETWORK_STANDBY && !c.beacon_test.auto_start);
    }
    CHECK(probe_dispatch(0) && saves == 1);
    ESP_LOGI("test","PASS mode %u",(unsigned)s.mode);
    if (s.mode != BEACON_AUTO) {
        vTaskDelay(pdMS_TO_TICKS(1800));
        esp_restart();
    }
    test_preferences();
    test_failed_save();
    test_failed_reload();
    ESP_LOGI("test","ALL PASS");
}
