#include "probe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static char text[PROBE_TEXT_MAX];
static unsigned saves;
static void observe(probe_event_t e)
{
    if (e == CONFIG_SAVED) ++saves;
}

#define CHECK(x) do { if (!(x)) { ESP_LOGE("test","FAIL line %d: %s",__LINE__,#x); return; } } while (0)

void run_tests(void)
{
    probe_info_t s;
    probe_config_t c, copy;
    CHECK(probe_info(&s) == ESP_OK && s.chip.model == CHIP_ESP32C5);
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
        CHECK(probe_import("version=2\nsystem.mode=2\nbeacon_test.rf_gate=0\nbeacon_test.auto_start=1") == ESP_OK);
        CHECK(!probe_gate_required());
    } else if (s.mode == MANUAL) {
        CHECK(s.state == MANUAL_IDLE && !probe_gate_required() && c.beacon_test.auto_start);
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
    ESP_LOGI("test","ALL PASS");
}
