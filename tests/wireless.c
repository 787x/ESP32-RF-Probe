#include "probe.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#define CHECK(x)                                                                                         \
    do {                                                                                                 \
        if (!(x)) {                                                                                      \
            ESP_LOGE("test", "TEST FAIL wireless %d %s", __LINE__, #x);                                  \
            for (;;)                                                                                     \
                vTaskSuspend(NULL);                                                                      \
        }                                                                                                \
    } while (0)
static monitor_event_t event;
void prepare_wireless(void)
{
    probe_config_t c = probe_defaults();
    c.system.mode = MONITOR_AUTO;
    c.wifi_monitor.enabled = c.wifi_monitor.band24 = c.wifi_monitor.band5 = c.wifi_monitor.management = 1;
    c.wifi_monitor.csi = 1;
#ifndef CONFIG_ESP_WIFI_CSI_ENABLED
    CHECK(probe_capability(FEATURE_CSI) == CAP_NO_BUILD);
    CHECK(probe_validate(&c) == ESP_ERR_NOT_SUPPORTED);
    c.wifi_monitor.csi = 0;
    ESP_LOGI("pr2", "PASS CSI CAP_NO_BUILD and configuration rejection");
#endif
    strcpy(c.wifi_monitor.channels, "1,6,11,36,40,44,48");
    c.wifi_monitor.dwell_ms = 170;
    c.ble_monitor.enabled = c.ble_monitor.extended_scan = 1;
    c.ble_monitor.scan_duration_ms = 500;
    c.ieee802154.enabled = c.ieee802154.receive_enabled = c.ieee802154.energy = 1;
    strcpy(c.ieee802154.channels, "11,15,20,25");
    c.scheduler.scan_s = c.scheduler.stats_s = 2;
    c.privacy.address = 2;
    CHECK(probe_save(&c) == ESP_OK);
    CHECK(probe_load() == ESP_OK);
}
void wireless_tests(void)
{
    probe_info_t s;
    CHECK(!probe_info(&s) && s.mode == MONITOR_AUTO && s.state == MONITOR_READY);
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
    CHECK(probe_capability(FEATURE_CSI) == CAP_ON);
#endif
    CHECK(probe_capability(FEATURE_WIFI_5) == CAP_ON && probe_capability(FEATURE_WIFI_24) == CAP_ON);
    CHECK(probe_capability(FEATURE_EXT_SCAN) == CAP_ON && probe_capability(FEATURE_ED) == CAP_ON);
    uint32_t fast, slow;
    CHECK(!monitor_subscribe(&fast) && !monitor_subscribe(&slow));
    uint64_t last = 0;
    unsigned low = 0, high = 0, ble = 0, ext = 0, ed = 0, mac = 0, stats = 0;
    int64_t start = esp_timer_get_time(), next = start;
#ifdef PROBE_SOAK
    const int seconds = 1810;
#else
    const int seconds = 12;
#endif
    while (esp_timer_get_time() - start < seconds * 1000000LL) {
        while (monitor_read(fast, &event) == ESP_OK) {
            CHECK(event.sequence > last && !event.meta.id && event.meta.timestamp_us > 0);
            last = event.sequence;
            if (event.meta.type == OBS_AP && event.wifi.subtype == 8) {
                if (event.channel > 14)
                    high++;
                else
                    low++;
            }
            if (event.meta.type == OBS_BLE) {
                ble++;
                ext += event.ble.extended;
            }
            if (event.meta.type == OBS_154) mac++;
            if (event.meta.type == OBS_ED) ed++;
            if (event.meta.type == OBS_STATS) stats++;
        }
        if (esp_timer_get_time() >= next) {
            CHECK(!probe_info(&s));
            ESP_LOGI("pr2",
                     "t=%lld phase=%d owner=%d ch=%u beacon24=%u beacon5=%u ble=%u ext=%u mac=%u ed=%u "
                     "stats=%u csi=%lu/%lu heap=%zu psram=%zu",
                     (esp_timer_get_time() - start) / 1000000, s.monitor.phase, s.monitor.owner,
                     s.monitor.channel, low, high, ble, ext, mac, ed, stats, s.monitor.csi_valid,
                     s.monitor.csi_invalid, s.internal_free, s.external_free);
            for (int i = 1; i < RF_COUNT; i++) {
                radio_metrics_t *m = &s.monitor.radio[i];
                monitor_counts_t *k = &s.monitor.counts[i];
                ESP_LOGI("pr2",
                         "id=%d switches=%lu err=%d start=%lu stop=%lu timeout=%lu actual=%llu rx=%lu "
                         "bad=%lu drop=%lu dup=%lu",
                         i, m->switches, m->error, m->start_errors, m->stop_errors, m->timeouts,
                         m->actual_us, k->received, k->invalid, k->dropped, k->duplicates);
            }
            next += seconds > 20 ? 10000000 : 2000000;
        }
        vTaskDelay(1);
    }
    CHECK(!monitor_pause());
    CHECK(!probe_info(&s) && !s.running.scanning && !s.monitor.owner && s.monitor.phase == MON_PAUSED);
    monitor_queue_t q;
    CHECK(!monitor_queue(slow, &q) && q.queued == q.capacity && q.dropped);
    CHECK(!monitor_unsubscribe(slow) && monitor_read(slow, &event) == ESP_ERR_NOT_FOUND);
    CHECK(!monitor_unsubscribe(fast));
    probe_config_t changed;
    CHECK(!probe_get(&changed));
    changed.scheduler.stats_s = 1;
    changed.ble_monitor.window_ms = 200;
    CHECK(monitor_apply(&changed) == ESP_ERR_INVALID_ARG);
    CHECK(!probe_info(&s) && s.monitor.stats_s == 2 && s.monitor.phase == MON_PAUSED);
    changed.ble_monitor.window_ms = 50;
    // Valid syntax, but the driver country does not authorize channel 14.
    strcpy(changed.region.country, "US");
    strcpy(changed.wifi_monitor.channels, "14");
    CHECK(monitor_apply(&changed) == ESP_ERR_NOT_SUPPORTED);
    CHECK(probe_persistence_status().synchronized);
    CHECK(!probe_load() && !probe_get(&changed));
    CHECK(!strcmp(changed.region.country, "00") && changed.scheduler.stats_s == 2);
    CHECK(!probe_info(&s) && s.monitor.phase == MON_PAUSED);
    changed.scheduler.stats_s = 1;
    changed.scheduler.policy = 1;
    changed.scheduler.wifi_weight = 2;
    changed.scheduler.slice_ms = 90;
    changed.ble_monitor.extended_scan = 0;
    changed.wifi_monitor.channels[0] = 0;
    CHECK(!monitor_apply(&changed));
    CHECK(!probe_info(&s) && s.monitor.stats_s == 1 && s.monitor.phase == MON_PAUSED);
    CHECK(!monitor_resume());
    vTaskDelay(pdMS_TO_TICKS(1500));
    CHECK(!probe_info(&s) && s.monitor.phase != MON_FAULT && !s.monitor.radio[RF_WIFI].error);
    ESP_LOGI("pr2", "PASS live replan, region rollback, legacy scan and automatic channel selection");
    CHECK(!monitor_stop());
    CHECK(!probe_info(&s) && !s.running.scanning && !s.monitor.owner);
    for (int i = 1; i < RF_COUNT; i++)
        CHECK(s.monitor.radio[i].switches > 1 && !s.monitor.radio[i].stop_errors &&
              !s.monitor.radio[i].interrupted);
    CHECK(stats > 0 && ed > 0);
    CHECK(!monitor_start(MON_BLE));
    vTaskDelay(pdMS_TO_TICKS(40));
    CHECK(!probe_info(&s) && s.running.ble && !s.running.wifi && !s.running.ieee802154);
    CHECK(!monitor_stop());
    ESP_LOGI("pr2", "windows pass duration=%d slow_drops=%u", seconds, q.dropped);
}
