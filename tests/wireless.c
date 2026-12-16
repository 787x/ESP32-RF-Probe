#include "probe.h"
#include "esp_timer.h"
#include <math.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#define CHECK(x)                                                                                        \
    do {                                                                                                \
        if (!(x)) {                                                                                     \
            ESP_LOGE("test", "TEST FAIL wireless %d %s", __LINE__, #x);                                 \
            for (;;)                                                                                    \
                vTaskSuspend(NULL);                                                                     \
        }                                                                                               \
    } while (0)
static monitor_event_t event;
void prepare_wireless(void)
{
    probe_config_t c = probe_defaults();
    c.system.mode = MONITOR_AUTO;
    c.wifi_monitor.enabled = c.wifi_monitor.band24 = c.wifi_monitor.band5 = c.wifi_monitor.management =
        1;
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
    monitor_estimate_t estimate;
    CHECK(!monitor_estimate(&c,&estimate) && estimate.records==17 && estimate.total_us==2094096);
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
    CHECK(!monitor_subscribe_ex(&(monitor_options_t){.capacity = 96, .overflow = DROP_LOW}, &fast) &&
          !monitor_subscribe(&slow));
    uint64_t last = 0;
    unsigned batch_index=0;
    uint64_t (*listened)[178] = heap_caps_calloc(RF_COUNT, sizeof(*listened), MALLOC_CAP_SPIRAM);
    unsigned (*frames)[178] = heap_caps_calloc(RF_COUNT, sizeof(*frames), MALLOC_CAP_SPIRAM);
    CHECK(listened && frames);
    unsigned channels_seen = 0, published = 0;
    int64_t last_csi = 0;
    unsigned uncertain=0, reports=0;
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
            CHECK(event.meta.boot_id && event.meta.revision && event.meta.session &&
                  event.meta.schema == 3);
            CHECK(event.payload_bytes && event.detail && event.window_id);
            if(event.meta.type==OBS_CHANNEL || event.meta.type==OBS_STATS) {
                CHECK(event.batch_index==++batch_index && event.generated==event.batch_count);
                if(event.meta.type==OBS_STATS) {
                    CHECK(batch_index==event.batch_count);
                    batch_index=0;
                }
            }
            if (event.meta.type == OBS_CSI) {
                CHECK(event.csi.summary && !event.csi.raw && !event.csi.size && event.length);
                CHECK(!last_csi || event.meta.timestamp_us - last_csi >= 100000);
                last_csi = event.meta.timestamp_us;
                published++;
            }
            if (event.meta.type == OBS_CHANNEL) {
                const monitor_channel_stats_t *a = &event.channel_stats;
                CHECK(a->to_us > a->from_us && a->listen_us <= a->to_us - a->from_us &&
                      a->coverage >= 0 && a->coverage <= 1);
                reports++;
                if (a->uncertain_us) {
                    uncertain++;
                    CHECK(a->incomplete && isnan(a->frames_s) && isnan(a->bytes_s) &&
                          isnan(a->airtime_fraction) &&
                          a->listen_us+a->uncertain_us <= a->to_us-a->from_us);
                }
                if (!listened[a->protocol][a->channel] && a->listen_us) channels_seen++;
                listened[a->protocol][a->channel] += a->listen_us;
                frames[a->protocol][a->channel] += a->frames + a->ed.samples;
                if (a->protocol == RF_WIFI) CHECK(a->estimated + a->unknown == a->frames);
            }
            if (event.meta.type == OBS_STATS) {
                for (unsigned i = 1; i < RF_COUNT; i++) {
                    monitor_counts_t *k = &event.stats.counts[i];
                    CHECK(k->received == k->parsed + k->invalid + k->dropped + k->fragments);
                }
            }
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
            ESP_LOGI("pr2",
                     "mem min=%zu largest=%zu psmin=%zu pslargest=%zu parser=%lu radio=%lu pool=%lu "
                     "readers=%lu peaks=%lu/%lu/%lu channels=%u published=%u limited=%lu filtered=%lu "
                     "stale=%lu unassigned=%lu",
                     s.internal_min, s.internal_largest, s.external_min, s.external_largest,
                     s.monitor.parser_stack, s.monitor.radio_stack, s.monitor.pool_bytes,
                     s.monitor.reader_bytes, s.monitor.queue_peak[0], s.monitor.queue_peak[1],
                     s.monitor.queue_peak[2], channels_seen, published, s.monitor.csi_limited,
                     s.monitor.csi_filtered, s.monitor.stale, s.monitor.unassigned);
            next += seconds > 20 ? 10000000 : 2000000;
        }
        vTaskDelay(1);
    }
    if(low || high) {
        static monitor_ap_t ap;
        CHECK(!monitor_ap_record(0,&ap) && ap.signal.samples==ap.beacons+ap.responses &&
              ap.last_us>=ap.first_us);
        ESP_LOGI("pr2","AP slot samples=%lu",ap.signal.samples);
    }
    CHECK(!monitor_pause());
    ESP_LOGI("pr2","channel reports=%u uncertain=%u",reports,uncertain);
    monitor_queue_t fast_queue;
    CHECK(!monitor_queue(fast, &fast_queue));
    ESP_LOGI("pr2", "fast peak=%u dropped=%u stats_lost=%u channel_lost=%u", fast_queue.peak,
             fast_queue.dropped, fast_queue.by_type[OBS_STATS], fast_queue.by_type[OBS_CHANNEL]);
    CHECK(!fast_queue.by_type[OBS_STATS] && !fast_queue.by_type[OBS_CHANNEL]);
    for (unsigned i = 1; i < RF_COUNT; i++)
        for (unsigned ch = 0; ch < 178; ch++)
            if (listened[i][ch])
                ESP_LOGI("pr2", "measured id=%u ch=%u listen=%llu observations=%u", i, ch,
                         listened[i][ch], frames[i][ch]);
    CHECK(channels_seen == 16);
    free(listened);
    free(frames);
    CHECK(!probe_info(&s) && !s.running.scanning && !s.monitor.owner && s.monitor.phase == MON_PAUSED);
    monitor_queue_t q;
    CHECK(!monitor_queue(slow, &q) && q.queued == q.capacity && q.dropped);
    CHECK(q.by_type[OBS_WIFI] || q.by_type[OBS_BLE] || q.by_type[OBS_ED]);
    unsigned protected_stats = 0;
    while (!monitor_read(slow, &event))
        if (event.meta.type == OBS_STATS) protected_stats++;
    CHECK(protected_stats);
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
    ESP_LOGI("pr2", "PASS live replan, region validation, legacy scan and automatic channel selection");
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
    // World-safe 01, no country override. Distinguish a successful tune from decoded traffic.
    changed.wifi_monitor.dfs = 1;
    changed.wifi_monitor.band24 = 0;
    changed.wifi_monitor.dwell5_ms = 100;
    strcpy(changed.wifi_monitor.channels, "52,56,60,64");
    strcpy(changed.wifi_monitor.dwell, "52:120");
    changed.scheduler.slice_ms = 250;
    changed.scheduler.scan_s = 1;
    CHECK(!monitor_apply(&changed));
    CHECK(
        !monitor_subscribe_ex(&(monitor_options_t){.capacity = 32, .types = 1u << OBS_CHANNEL}, &fast));
    esp_err_t dfs = monitor_start(MON_WIFI);
    if (!dfs) {
        vTaskDelay(pdMS_TO_TICKS(2300));
        CHECK(!monitor_stop());
        unsigned observed[4] = {0};
        while (!monitor_read(fast, &event)) {
            if (event.channel >= 52 && event.channel <= 64)
                observed[(event.channel - 52) / 4] += event.channel_stats.frames;
        }
        for (unsigned i = 0; i < 4; i++) {
            monitor_plan_entry_t entry;
            CHECK(!monitor_channel(52 + 4 * i, &entry) && entry.requested && entry.dfs);
            CHECK(entry.dwell_ms == (i ? 100 : 120));
            ESP_LOGI("pr2", "DFS ch=%u state=%u err=%d tuned=%lld frames=%u", 52 + 4 * i, entry.state,
                     entry.error, entry.success_us, observed[i]);
        }
    } else
        ESP_LOGW("pr2", "DFS unavailable %d", dfs);
    CHECK(!monitor_unsubscribe(fast));
    changed.wifi_monitor.band24 = 1;
    changed.wifi_monitor.band5 = 0;
    strcpy(changed.wifi_monitor.channels, "11");
    changed.wifi_monitor.order = 2;
    changed.wifi_monitor.dwell[0] = 0;
    changed.wifi_monitor.dfs = 0;
#ifdef CONFIG_ESP_WIFI_CSI_ENABLED
    strcpy(changed.wifi_monitor.csi_channels, "1");
#endif
    CHECK(!monitor_apply(&changed) && !monitor_start(MON_WIFI));
    CHECK(!probe_info(&s));
    vTaskDelay(pdMS_TO_TICKS(100));
    CHECK(!probe_info(&s) && s.running.wifi);
    unsigned initial = s.monitor.csi_published;
    unsigned fixed_switches = s.monitor.radio[RF_WIFI].switches;
    vTaskDelay(pdMS_TO_TICKS(700));
    CHECK(!probe_info(&s) && s.monitor.channel == 11 && s.monitor.csi_published == initial);
    CHECK(s.monitor.radio[RF_WIFI].switches == fixed_switches);
    ESP_LOGI("pr2", "fixed ch=11 CSI filtered=%lu", s.monitor.csi_filtered);
    CHECK(!monitor_set_mask(MON_BLE));
    CHECK(!monitor_set_mask(MON_154));
    CHECK(!monitor_set_mask(MON_WIFI));
    CHECK(!monitor_stop());
    ESP_LOGI("pr2", "windows pass duration=%d slow_drops=%u", seconds, q.dropped);
}
