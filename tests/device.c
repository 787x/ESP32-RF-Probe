#include "probe.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <inttypes.h>
#include "esp_random.h"
#include <stdlib.h>

#define EASTERN "EST5EDT,M3.2.0/2,M11.1.0/2"
#include "nvs_flash.h"

static char *text;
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

// API-level injections only. The real IDF commit is a no-op on a valid handle.
static struct {
    unsigned sets, commits, fail_set_at;
    bool fail_first_commit, fail_second_commit;
} fault;
esp_err_t __real_nvs_set_str(nvs_handle_t ns, const char *key, const char *value);
esp_err_t __wrap_nvs_set_str(nvs_handle_t ns, const char *key, const char *value)
{
    if (!strcmp(key,"snapshot") && ++fault.sets == fault.fail_set_at) {
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    return __real_nvs_set_str(ns,key,value);
}

esp_err_t __real_nvs_commit(nvs_handle_t ns);
esp_err_t __wrap_nvs_commit(nvs_handle_t ns)
{
    ++fault.commits;
    if (fault.commits == 1 && fault.fail_first_commit) return ESP_ERR_NVS_INVALID_HANDLE;
    if (fault.commits == 2 && fault.fail_second_commit) return ESP_FAIL;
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
        {"wifi_monitor.enabled",true,true}, {"ieee802154.channel",true,true}
    };
    size_t checked = 0, country_fields = 0;
    probe_field_t field;
    probe_config_t defaults = probe_defaults();
    CHECK(probe_encode(&defaults,text,PROBE_TEXT_MAX) == ESP_OK);
    const char *line = text;
    for (size_t i = 0; i < probe_schema_count(); ++i) {
        CHECK(probe_schema_field(i,&field) == ESP_OK);
        if (strstr(field.name,".country_ie")) {
            CHECK(field.type == FIELD_STRING && field.format && !strcmp(field.format,"country-ie"));
            CHECK(field.min == 3 && field.max == 3 && field.step == 1 && !field.choices);
            CHECK(!strcmp(field.unit,"bytes") && !*field.initial.text && field.writable);
            ++country_fields;
        }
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
            CHECK(field.writable && field.implemented && field.type == FIELD_BOOL);
    }
    CHECK(country_fields == PROBE_PROFILES);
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
        {"version=7", ESP_ERR_INVALID_VERSION, CONFIG_SCHEMA_MISMATCH},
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
        CHECK(probe_export(text,PROBE_TEXT_MAX) == ESP_ERR_INVALID_STATE);
        size_t size = PROBE_TEXT_MAX;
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

static void test_preferences(probe_config_t *c)
{
    const char *valid[] = {"UTC0","CST-8","JST-9","MST7",EASTERN,"<+0545>-5:45",
        "ABC3DEF2,J60/1:30,J300/3","ABC0DEF,59,300","EST5EDT"};
    const char *invalid[] = {"UTC","A1","America/Phoenix","UTC-","UTC25","ABC0:60",
        "UTC0:00:60","EST5EDT,","EST5EDT,M0.1.0,M11.1.0","EST5EDT,M3.6.0,M11.1.0",
        "EST5EDT,M3.2.7,M11.1.0","EST5EDT,M3.2.0/168,M11.1.0","EST5EDT,J0,J365",
        "EST5EDT,1,366","EST5EDT,M3.2.0","UTC0\n","UTC0!","UTC99999","<A>0"};
    for (size_t i = 0; i < sizeof(valid)/sizeof(valid[0]); ++i) {
        snprintf(text,PROBE_TEXT_MAX,"version=2\nsystem.timezone=%s",valid[i]);
        CHECK(probe_decode(text,c) == ESP_OK && !strcmp(c->system.timezone,valid[i]));
    }
    *c = probe_defaults();
    for (size_t i = 0; i < sizeof(invalid)/sizeof(invalid[0]); ++i) {
        strcpy(c->system.timezone,invalid[i]);
        CHECK(probe_save(c) == ESP_ERR_INVALID_ARG);
    }
    memset(c->system.timezone,'A',sizeof(c->system.timezone));
    CHECK(probe_save(c) == ESP_ERR_INVALID_SIZE);
    snprintf(text,PROBE_TEXT_MAX,"version=2\nsystem.timezone=%064d",0);
    CHECK(probe_import(text) == ESP_ERR_INVALID_SIZE);
    CHECK(probe_import("version=2\nsystem.timezone=EST5EDT,J10") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=gb") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=UK") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nregion.country=GB\nsystem.timezone=" EASTERN
        "\nbeacon_test.count=2\nbeacon_test.profiles[0].ssid=a\nbeacon_test.profiles[0].country_ie=GBI"
        "\nbeacon_test.profiles[1].ssid=b\nbeacon_test.profiles[1].country_ie=DE ") == ESP_OK);
    CHECK(probe_dispatch(0) && probe_load() == ESP_OK && probe_export(text,PROBE_TEXT_MAX) == ESP_OK);
    CHECK(strstr(text,"country_ie=DE \n") && probe_decode(text,c) == ESP_OK);
    CHECK(!strcmp(c->system.timezone,EASTERN) && !strcmp(c->region.country,"GB"));
    strcpy(c->region.country,"BR");
    CHECK(probe_save(c) == ESP_OK && probe_dispatch(0) && probe_get(c) == ESP_OK);
    CHECK(!strcmp(c->beacon_test.profiles[0].country_ie,"GBI") &&
          !strcmp(c->beacon_test.profiles[1].country_ie,"DE "));
    const char *bad_ie[] = {"00 ","gBI","ZZO","GBX","DE","DEI!"};
    for (size_t i = 0; i < sizeof(bad_ie)/sizeof(bad_ie[0]); ++i) {
        strncpy(c->beacon_test.profiles[0].country_ie,bad_ie[i],4);
        CHECK(probe_validate(c) != ESP_OK);
    }
    strcpy(c->beacon_test.profiles[0].country_ie,"AUO");
    CHECK(probe_save(c) == ESP_OK && probe_dispatch(0) && probe_load() == ESP_OK);
    CHECK(probe_get(c) == ESP_OK && !strcmp(c->region.country,"BR"));
}

static void test_transition_times(void)
{
    static const char *accepted[] = {"24","25","167","25:30","167:59:59"};
    static const char *rejected[] = {"168","25:60","25:00:60","","25:","25::00",
                                     "25:30:","25x","-1","+2","0001"};
    probe_config_t c = probe_defaults();
    for (size_t i = 0; i < sizeof(accepted)/sizeof(*accepted); ++i) {
        snprintf(c.system.timezone,sizeof(c.system.timezone),"EST5EDT,M3.2.0/%s,M11.1.0",accepted[i]);
        CHECK(probe_validate(&c) == ESP_OK);
    }
    for (size_t i = 0; i < sizeof(rejected)/sizeof(*rejected); ++i) {
        snprintf(c.system.timezone,sizeof(c.system.timezone),"EST5EDT,M3.2.0/%s,M11.1.0",rejected[i]);
        CHECK(probe_validate(&c) == ESP_ERR_INVALID_ARG);
    }
    CHECK(!strcmp(getenv("TZ"),EASTERN));
    // 2024-03-10 00:00 EST plus the unsigned transition time, in UTC.
    static const struct { const char *tz; time_t instant; } limits[] = {
        {"EST5EDT,M3.2.0/25,M11.1.0",1710136800},
        {"EST5EDT,M3.2.0/167:59:59,M11.1.0",1710651599}
    };
    for (size_t i = 0; i < sizeof(limits)/sizeof(*limits); ++i) {
        CHECK(setenv("TZ",limits[i].tz,1) == 0);
        tzset();
        struct tm local;
        time_t before = limits[i].instant - 1;
        CHECK(localtime_r(&before,&local) && local.tm_isdst == 0);
        CHECK(localtime_r(&limits[i].instant,&local) && local.tm_isdst > 0);
    }
    CHECK(setenv("TZ",EASTERN,1) == 0);
    tzset();
    ESP_LOGI("test","extended DST boundaries verified");
}

static void test_failed_save(bool confirmed)
{
    enum { SAVE, RESTORE, LOAD };
    static const struct {
        unsigned fail_set_at;
        bool fail_commit, fail_rollback_commit;
        esp_err_t rollback;
        unsigned recovery;
    } cases[] = {
        {1,false,false,ESP_OK,SAVE},
        {0,true,false,ESP_OK,LOAD},
        {2,true,false,ESP_ERR_NVS_NOT_ENOUGH_SPACE,LOAD},
        {2,true,false,ESP_ERR_NVS_NOT_ENOUGH_SPACE,SAVE},
        {0,true,true,ESP_FAIL,RESTORE}
    };
    probe_config_t *cases_cfg=heap_caps_calloc(3,sizeof(probe_config_t),MALLOC_CAP_SPIRAM);
    CHECK(cases_cfg);
    probe_config_t *a=cases_cfg,*b=cases_cfg+1,*got=cases_cfg+2;
    *a=probe_defaults();*b=*a;
    strcpy(a->system.name,"snapshot-A");
    strcpy(b->system.name,"snapshot-B");
    b->beacon_test.rf_gate = 0;
    CHECK(probe_validate(b) == ESP_OK);
    for (size_t i = 0; i < sizeof(cases)/sizeof(*cases); ++i) {
        CHECK(probe_save(a) == ESP_OK && probe_dispatch(0));
        CHECK(probe_gate_required() == !confirmed);
        unsigned before = saves;
        memset(&fault,0,sizeof(fault));
        fault.fail_set_at = cases[i].fail_set_at;
        fault.fail_first_commit = cases[i].fail_commit;
        fault.fail_second_commit = cases[i].fail_rollback_commit;
        esp_err_t original = cases[i].fail_commit ? ESP_ERR_NVS_INVALID_HANDLE : ESP_ERR_NVS_NOT_ENOUGH_SPACE;
        CHECK(probe_save(b) == original);
        CHECK(fault.sets == 2 && fault.commits == (cases[i].fail_set_at ? 1 : 2));
        CHECK(!probe_dispatch(0) && saves == before);
        CHECK(probe_config_state() == CONFIG_READY && probe_get(got) == ESP_OK);
        CHECK(!strcmp(got->system.name,a->system.name) && got->beacon_test.rf_gate);
        CHECK(probe_gate_required() == !confirmed && probe_capability(FEATURE_CONFIG) == CAP_ON);
        probe_persistence_t p = probe_persistence_status();
        CHECK(p.synchronized == (cases[i].rollback == ESP_OK));
        CHECK(p.save_error == original && p.rollback_error == cases[i].rollback);

        nvs_handle_t ns;
        size_t len = PROBE_TEXT_MAX;
        CHECK(nvs_open("probe_test",NVS_READONLY,&ns) == ESP_OK);
        char key[8];
        size_t k=sizeof(key);
        CHECK(!nvs_get_str(ns,"snapshot",key,&k));
        CHECK(!nvs_get_blob(ns,key,text,&len));
        nvs_close(ns);
        const probe_config_t *disk = cases[i].fail_set_at == 2 ? b : a;
        CHECK(probe_decode(text,got) == ESP_OK && !strcmp(got->system.name,disk->system.name));
        CHECK(got->beacon_test.rf_gate == disk->beacon_test.rf_gate);
        if (!p.synchronized) {
            fault.fail_set_at = fault.sets + 1;
            CHECK(probe_restore() == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
            p = probe_persistence_status();
            CHECK(!p.synchronized && p.save_error == original && p.rollback_error == cases[i].rollback);
            CHECK(!probe_dispatch(0) && saves == before && probe_gate_required() == !confirmed);
        }
        if (cases[i].recovery == LOAD) {
            CHECK(probe_load() == ESP_OK && !probe_dispatch(0) && saves == before);
            CHECK(probe_get(got) == ESP_OK && !strcmp(got->system.name,disk->system.name));
        } else {
            CHECK((cases[i].recovery == RESTORE ? probe_restore() : probe_save(a)) == ESP_OK);
            CHECK(probe_dispatch(0) && saves == before+1);
        }
        p = probe_persistence_status();
        CHECK(p.synchronized && !p.save_error && !p.rollback_error);
        ESP_LOGI("test","NVS case %u confirmed=%d disk=%s recovered",(unsigned)i,confirmed,disk->system.name);
    }
    free(cases_cfg);
}

static void run_tests(void)
{
    test_schema();
    probe_info_t s;
    probe_config_t *work=heap_caps_calloc(2,sizeof(probe_config_t),MALLOC_CAP_SPIRAM);
    CHECK(work);

    CHECK(probe_info(&s) == ESP_OK && s.chip.model == CHIP_ESP32C5);
    CHECK(s.mode_valid && s.config_state == CONFIG_READY);
    CHECK(!s.queue_error && !s.timezone_error && !s.listener_error && !s.boot_event_error);
    CHECK(!s.running.network_management && !s.running.commands && !s.running.scanning && !s.running.beacon_tx);
    CHECK(probe_capability(FEATURE_WIFI_24) == CAP_OFF);
    CHECK(probe_capability(FEATURE_WIFI_5) == CAP_OFF);
    CHECK(s.flash == 16777216 && s.psram == 8388608 && s.external_free && s.internal_free);
    CHECK(s.internal_min <= s.internal_free && s.external_min <= s.external_free && s.tasks);
    CHECK(probe_capability(FEATURE_CONFIG) == CAP_ON && probe_capability(FEATURE_PSRAM) == CAP_ON);
    for (int i = FEATURE_WIFI; i <= FEATURE_SCHEDULER; ++i)
        CHECK(probe_capability(i) == (i<=FEATURE_STORAGE ? CAP_OFF : i==FEATURE_SCHEDULER ? CAP_ON : CAP_NO_BUILD));
    CHECK(!s.running.recording && probe_capability(FEATURE_HISTORY_READ)==CAP_ON &&
          probe_capability(FEATURE_HISTORY_SYNC)==CAP_ON &&
          probe_capability(FEATURE_RAW_FRAMES)==CAP_NO_BUILD);
    CHECK(probe_get(&work[0]) == ESP_OK && work[0].version == PROBE_SCHEMA);
    CHECK(probe_subscribe(observe) == ESP_OK && probe_dispatch(0));
    CHECK(probe_publish((probe_event_t)99) == ESP_ERR_INVALID_ARG);
    CHECK(probe_info(NULL) == ESP_ERR_INVALID_ARG);
    CHECK(probe_select(MONITOR_AUTO) == MONITOR_READY && probe_select(99) == MODE_UNAVAILABLE);
    CHECK(probe_select(SCHEDULED) == MODE_UNAVAILABLE && probe_select(BEACON_AUTO) == MODE_UNAVAILABLE);
    CHECK(probe_export(text,PROBE_TEXT_MAX) == ESP_OK && probe_decode(text,&work[1]) == ESP_OK);
    CHECK(work[1].system.mode == work[0].system.mode && work[1].beacon_test.rf_gate == work[0].beacon_test.rf_gate);
    CHECK(probe_import("version=7") == ESP_ERR_INVALID_VERSION);
    CHECK(probe_import("version=2\ntransport.usb=1") == ESP_ERR_NOT_SUPPORTED);
    CHECK(probe_import("version=2\nsystem.mode=7") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.mode=2\nsystem.mode=3") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.timezone=UTC") == ESP_ERR_INVALID_ARG);
    CHECK(probe_decode("version=2\nsystem.timezone=CST-8\nregion.country=CN",&work[1]) == ESP_OK);
    CHECK(probe_import("version=2\nregion.country=XX") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nieee802154.channel=27") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nble_monitor.window_ms=101") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nbeacon_test.count=3") == ESP_ERR_INVALID_ARG);
    CHECK(probe_import("version=2\nsystem.health_s=4294967301") == ESP_ERR_INVALID_ARG);
    CHECK(probe_decode("version=1\nsystem.name=old",&work[1]) == ESP_OK &&
          work[1].version == PROBE_SCHEMA && work[1].system.health_s == 60 && work[1].beacon_test.rf_gate);
    CHECK(probe_decode("version=2\nbeacon_test.count=1\nbeacon_test.profiles[0].ssid=lab\n"
                       "beacon_test.profiles[0].country_ie=JP ",&work[1]) == ESP_OK);
    CHECK(!strcmp(work[1].region.country,"00"));
    CHECK(probe_load() == ESP_OK && probe_get(&work[1]) == ESP_OK && work[1].system.mode == work[0].system.mode);
    if (s.mode == NETWORK_STANDBY) {
        CHECK(s.state == STANDBY && probe_gate_required() && !work[0].beacon_test.enabled &&
              !work[0].wifi_monitor.enabled && !work[0].ble_monitor.enabled && !work[0].ieee802154.enabled);
        CHECK(probe_import("version=2\nsystem.mode=2\nsystem.timezone=" EASTERN "\nbeacon_test.rf_gate=0\nbeacon_test.auto_start=1") == ESP_OK);
        CHECK(!probe_gate_required());
    } else if (s.mode == MANUAL) {
        CHECK(s.state == MANUAL_IDLE && !probe_gate_required() && work[0].beacon_test.auto_start);
        CHECK(!strcmp(work[0].system.timezone,EASTERN));
        struct tm local;
        time_t winter = 1705320000, summer = 1721044800; // 12:00 UTC, January/July 2024
        CHECK(localtime_r(&winter,&local) && local.tm_hour == 7 && local.tm_isdst == 0);
        CHECK(localtime_r(&summer,&local) && local.tm_hour == 8 && local.tm_isdst > 0);
        test_transition_times();
        work[0].system.mode = BEACON_AUTO;
        work[0].beacon_test.rf_gate = 1;
        CHECK(probe_save(&work[0]) == ESP_OK && probe_gate_required());
        probe_gate_confirm();
        CHECK(!probe_gate_required());
    } else {
        CHECK(s.mode == BEACON_AUTO && s.state == MODE_UNAVAILABLE && probe_gate_required());
        CHECK(probe_restore() == ESP_OK && probe_load() == ESP_OK);
        CHECK(probe_get(&work[0]) == ESP_OK && work[0].system.mode == NETWORK_STANDBY && !work[0].beacon_test.auto_start);
    }
    CHECK(probe_dispatch(0) && saves == 1);
    if (s.mode == MANUAL) {
        extern void pipeline_unit_tests(void);
        pipeline_unit_tests();
        extern void recovery_tests(probe_config_t *,probe_config_t *,unsigned *);
        recovery_tests(work,work+1,&saves);
    }
    ESP_LOGI("test","PASS mode %u",(unsigned)s.mode);
    if (s.mode != BEACON_AUTO) {
        vTaskDelay(pdMS_TO_TICKS(1800));
        esp_restart();
    }
    test_preferences(work);
    test_failed_save(false);
    test_failed_reload();
    test_failed_save(true);

    free(work);
}
static nvs_handle_t test_ns;
static char *scratch;

static void check_config(const probe_config_t *expected)
{
    probe_config_t got;
    probe_persistence_t p = probe_persistence_status();
    CHECK(p.synchronized && !p.save_error && !p.rollback_error);
    CHECK(probe_config_state() == CONFIG_READY && probe_get(&got) == ESP_OK);
    CHECK(probe_encode(expected,text,PROBE_TEXT_MAX) == ESP_OK);
    CHECK(probe_encode(&got,scratch,(PROBE_TEXT_MAX+1)) == ESP_OK && !strcmp(text,scratch));
}

static void check_invalid(probe_config_state_t state, esp_err_t error)
{
    probe_config_t got;
    esp_err_t detail;
    CHECK(probe_config_status(&detail) == state && detail == error);
    CHECK(probe_get(&got) == ESP_ERR_INVALID_STATE);
    CHECK(probe_export(text,PROBE_TEXT_MAX) == ESP_ERR_INVALID_STATE);
    CHECK(probe_gate_required() && !probe_persistence_status().synchronized);
}

static void test_malformed(void)
{
    probe_config_t defaults = probe_defaults();
    CHECK(nvs_set_u32(test_ns,"snapshot",12345) == ESP_OK && nvs_commit(test_ns) == ESP_OK);
    CHECK(probe_load() == ESP_ERR_NVS_TYPE_MISMATCH);
    check_invalid(CONFIG_INVALID,ESP_ERR_NVS_TYPE_MISMATCH);
    uint32_t value;
    CHECK(nvs_get_u32(test_ns,"snapshot",&value) == ESP_OK && value == 12345);
    CHECK(probe_restore() == ESP_OK && probe_dispatch(0));
    check_config(&defaults);
    ESP_LOGI("test","TYPE_PASS");

    memset(scratch,'X',3950);
    scratch[3950] = 0;
    CHECK(nvs_set_str(test_ns,"snapshot",scratch) == ESP_OK && nvs_commit(test_ns) == ESP_OK);
    CHECK(probe_load() == ESP_ERR_NVS_INVALID_LENGTH);
    check_invalid(CONFIG_INVALID,ESP_ERR_NVS_INVALID_LENGTH);
    size_t len = (3950+1);
    CHECK(nvs_get_str(test_ns,"snapshot",scratch,&len) == ESP_OK);
    CHECK(len == (3950+1) && strspn(scratch,"X") == 3950);
    CHECK(probe_restore() == ESP_OK && probe_dispatch(0));
    check_config(&defaults);
    ESP_LOGI("test","LENGTH_PASS");
}

enum { FIRST, AUTOMATIC, POWER, WIRELESS };
static void mark(uint8_t phase)
{
    esp_err_t err = phase ? nvs_set_u8(test_ns,"phase",phase) : nvs_erase_key(test_ns,"phase");
    CHECK(err == ESP_OK && nvs_commit(test_ns) == ESP_OK);
}

esp_err_t test_start(void)
{
    test_nvs_init_errors();
    CHECK(nvs_flash_init() == ESP_OK);
    CHECK(nvs_open("probe_test",NVS_READWRITE,&test_ns) == ESP_OK);
    uint8_t phase = FIRST;
    esp_err_t err = nvs_get_u8(test_ns,"phase",&phase);
    CHECK(err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && (phase == AUTOMATIC || phase == POWER || phase == WIRELESS)));
    text=heap_caps_malloc(PROBE_TEXT_MAX,MALLOC_CAP_SPIRAM);
    scratch=heap_caps_malloc(PROBE_TEXT_MAX+1,MALLOC_CAP_SPIRAM);
    probe_config_t *snapshots=heap_caps_calloc(3,sizeof(probe_config_t),MALLOC_CAP_SPIRAM);
    CHECK(text&&scratch&&snapshots);
    probe_config_t *defaults=snapshots,*sample=snapshots+1,*migrated=snapshots+2;
    *defaults=probe_defaults();
    probe_info_t info;
    size_t len = 0;
    // USB reflash with a pending checkpoint restarts the suite, never counts as cold power.
    if (phase==POWER && esp_reset_reason()==ESP_RST_USB) phase=FIRST;
    if (phase == FIRST || (phase == WIRELESS && esp_reset_reason()!=ESP_RST_SW) || (phase == AUTOMATIC && esp_reset_reason() != ESP_RST_SW)) {
        err = nvs_erase_key(test_ns,"snapshot");
        CHECK(err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND);
        CHECK(nvs_commit(test_ns) == ESP_OK);
        CHECK(nvs_get_str(test_ns,"snapshot",NULL,&len) == ESP_ERR_NVS_NOT_FOUND);
        fault.fail_set_at = 1;
        CHECK(probe_start() == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
        check_invalid(CONFIG_IO_FAILED,ESP_ERR_NVS_NOT_ENOUGH_SPACE);
        CHECK(probe_persistence_status().save_error == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
        CHECK(nvs_get_str(test_ns,"snapshot",NULL,&len) == ESP_ERR_NVS_NOT_FOUND);
        CHECK(probe_subscribe(observe) == ESP_OK && probe_dispatch(0));
        CHECK(!probe_dispatch(0) && !saves);
        CHECK(probe_restore() == ESP_OK && probe_dispatch(0) && saves == 1);
        check_config(defaults);
        CHECK(probe_gate_required() && probe_info(&info) == ESP_OK && info.state == DEGRADED);
        CHECK(info.boot_config_error == ESP_ERR_NVS_NOT_ENOUGH_SPACE && !info.config_error);
        mark(AUTOMATIC);
        ESP_LOGI("test","FIRST_WRITE_PASS");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }

    CHECK(nvs_get_str(test_ns,"snapshot",NULL,&len) == ESP_OK);
    CHECK(probe_start() == ESP_OK);
    *sample=*defaults;
    strcpy(sample->system.name,"PR1-C5-POWER-GB");
    strcpy(sample->region.country,"GB");
    uint64_t run_id;
    if (phase == AUTOMATIC) {
        run_tests();
        test_malformed();
        extern void monitor_unit_tests(void);
        monitor_unit_tests();
        *migrated=*defaults;
        for(unsigned i=0;i<96;i++)
            sprintf(migrated->wifi_monitor.bssids+13*i,"%012x%s",i,i==95?"":",");
        strcpy(migrated->wifi_monitor.ssids,"01234567890123456789012345678901,01234567890123456789012345678902");
        strcpy(migrated->ble_monitor.addresses,"000000000001,000000000002,000000000003,000000000004");
        strcpy(migrated->ble_monitor.uuids,"0123456789abcdef0123456789abcdef,1123456789abcdef0123456789abcdef");
        strcpy(migrated->ieee802154.channels,"11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26");
        strcpy(migrated->ieee802154.ed_channels,migrated->ieee802154.channels);
        CHECK(!probe_save(migrated) && !probe_load() && !probe_export(text,PROBE_TEXT_MAX));
        ESP_LOGI("test","blob roundtrip %zu",strlen(text)+1);
        CHECK(strlen(text)>4000);
        check_config(migrated);
        char key[8];
        len=sizeof(key);
        CHECK(!nvs_get_str(test_ns,"snapshot",key,&len));
        len=PROBE_TEXT_MAX;
        CHECK(!nvs_get_blob(test_ns,key,text,&len));
        text[len-1]^=1;
        CHECK(!nvs_set_blob(test_ns,key,text,len) && !nvs_commit(test_ns));
        CHECK(probe_load()==ESP_ERR_INVALID_CRC && probe_config_state()==CONFIG_INVALID);
        CHECK(nvs_set_str(test_ns,"snapshot","version=2\nsystem.name=old-snapshot\nbeacon_test.rf_gate=0")==ESP_OK);
        CHECK(nvs_commit(test_ns)==ESP_OK && probe_load()==ESP_OK);
        CHECK(!probe_get(migrated)&&migrated->version==PROBE_SCHEMA&&!strcmp(migrated->system.name,"old-snapshot")&&!migrated->beacon_test.rf_gate);
        CHECK(!probe_save(migrated)&&!probe_load());
        check_config(migrated);
        extern void prepare_wireless(void);
        prepare_wireless();
        mark(WIRELESS);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else if (phase==WIRELESS) {
        extern void wireless_tests(void);
        wireless_tests();
        ESP_LOGI("test","ALL PASS");
        CHECK(probe_save(sample) == ESP_OK && probe_dispatch(0));
        CHECK(probe_load() == ESP_OK);
        check_config(sample);
        esp_fill_random(&run_id,sizeof(run_id));
        CHECK(nvs_set_u64(test_ns,"run_id",run_id) == ESP_OK);
        mark(POWER);
        ESP_LOGI("test","POWER_CYCLE_REQUIRED RUN_ID=%016" PRIx64,run_id);
    } else {
        CHECK(nvs_get_u64(test_ns,"run_id",&run_id) == ESP_OK);
        CHECK(probe_info(&info) == ESP_OK && info.reset == ESP_RST_POWERON);
        CHECK(info.state == STANDBY && info.mode == NETWORK_STANDBY && info.mode_valid);
        CHECK(!info.running.scanning && !info.running.beacon_tx && probe_gate_required());
        check_config(sample);
        CHECK(probe_restore() == ESP_OK && probe_load() == ESP_OK);
        check_config(defaults);
        CHECK(nvs_erase_key(test_ns,"run_id") == ESP_OK);
        mark(FIRST);
        ESP_LOGI("test","POWER_CYCLE_PASS RUN_ID=%016" PRIx64,run_id);
    }
    free(snapshots);free(text);free(scratch);
    nvs_close(test_ns);
    return ESP_OK;
}
