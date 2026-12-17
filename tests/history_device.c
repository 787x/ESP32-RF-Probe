// Isolated test NVS. Run only on a backed-up board with an erased history
// partition.
#include "history.h"
extern uint32_t monitor_plan_epoch(void);
extern esp_err_t monitor_stop_epoch(uint32_t expected, uint32_t *ticket);
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "probe.h"
#include <stdio.h>
#include <string.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("PR3 FAIL line %d\n", __LINE__);                                                \
            return;                                                                                \
        }                                                                                          \
    } while (0)
static bool sink(void *ctx, const void *p, size_t n)
{
    *(unsigned *)ctx += n;
    return true;
}
static bool sample(void *ctx, const void *p, size_t n)
{
    for (unsigned i = 0; i < n; i++)
        printf("%02x", ((const unsigned char *)p)[i]);
    return true;
}
void history_test(void)
{
    vTaskDelay(pdMS_TO_TICKS(1800));
    CHECK(!probe_start());
    probe_config_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    history_record_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    monitor_event_t *e = heap_caps_malloc(sizeof(*e), MALLOC_CAP_SPIRAM);
    history_status_t h;
    probe_info_t info;
    history_range_t gap;
    history_filter_t f = {.types = 1u << OBS_STATS, .reverse = true};
    history_cursor_t cur = {0};
    CHECK(c && r && e && !probe_get(c) && !history_status(&h) && !probe_info(&info));
    printf("PR3 start state=%d schema=%lu high=%llu generation=%llu scanning=%d\n", h.state,
           (unsigned long)c->version, h.high_id, h.generation, info.running.scanning);
    if (!strcmp(c->system.name, "PR3-reboot")) {
        CHECK(!c->storage.enabled && h.high_id > 0 && h.state == H_READY);
        history_result_t rc;
        do {
            rc = history_next(&f, &cur, r, &gap);
        } while (rc == H_MORE || rc == H_GAP);
        CHECK(rc == H_RECORD && r->persistent);
        printf("PR3 RECOVERY PASS id=%llu sequence=%llu wifi=%lu\n", r->event.meta.id,
               r->event.sequence, (unsigned long)r->event.stats.counts[RF_WIFI].received);
        CHECK(!probe_restore() && !history_status(&h) && h.high_id);
        uint64_t base = h.high_id, written = h.written, erased = h.erased, generated = h.generated;
        unsigned commits = h.flushed;
        CHECK(!probe_preset(LONG_TERM, c));
        c->privacy.address = 2;
        c->privacy.name = c->privacy.ssid = c->privacy.manufacturer = c->privacy.service = 0;
        CHECK(!probe_save(c) && !monitor_init());
        history_cursor_t ram = {0};
        history_filter_t cache = {.cache = true};
        CHECK(history_next(&cache, &ram, r, &gap) == H_RECORD && r->pending);
        uint32_t stale = monitor_plan_epoch(), ticket = 0;
        strcpy(c->system.name, "PR3-reuse");
        c->system.log_level = 2;
        c->reporting.period_s = 90;
        CHECK(!probe_save(c) && !probe_save(c) && !probe_load());
        // Resource preflight must fail without invalidating the existing token.
        unsigned reserve = c->storage.reserve_kib;
        c->storage.reserve_kib = 6144;
        CHECK(probe_save(c) == ESP_ERR_NO_MEM);
        c->storage.reserve_kib = reserve;
        CHECK(history_next(&cache, &ram, r, &gap) == H_END && !history_status(&h) && h.pending);
        printf("PR3 reuse and allocation rollback PASS epoch=%llu pending=%lu\n", ram.epoch,
               h.pending);
        CHECK(!monitor_start(MON_ALL));
        CHECK(monitor_stop_epoch(stale, &ticket) == ESP_ERR_INVALID_STATE && !ticket);
        vTaskDelay(pdMS_TO_TICKS(95000));
        CHECK(!monitor_stop_epoch(monitor_plan_epoch(), &ticket));
        vTaskDelay(pdMS_TO_TICKS(500));
        CHECK(!history_flush() && !history_status(&h) && h.high_id > base && !h.pending);
        printf("PR3 LONG_TERM PASS stats_s=%lu seconds=95 high=%llu commits=%lu "
               "generated=%llu written=%llu erased=%llu heap=%lu ext=%lu stack=%lu\n",
               c->scheduler.stats_s, h.high_id, h.flushed - commits, h.generated - generated,
               h.written - written, h.erased - erased, h.internal_min, h.external_min, h.stack);
        c->storage.batch_s = 300;
        CHECK(!probe_save(c));
        ram = (history_cursor_t){0};
        rc = history_next(&cache, &ram, r, &gap);
        printf("PR3 empty migration rc=%d token=%llu limit=%llu\n", rc,
               rc == H_RECORD ? r->token : 0, ram.limit);
        CHECK(rc == H_RECORD && r->token == 1 && r->pending);
        unsigned purged = h.purged;
        c->privacy.name = 1;
        CHECK(!probe_save(c) && !history_status(&h) && h.purged > purged);
        CHECK(history_next(&cache, &ram, r, &gap) == H_STALE);
        printf("PR3 privacy purge PASS purged=%lu\n", h.purged - purged);
        CHECK(!probe_restore());
        CHECK(!probe_preset(STATS_ONLY, c));
        c->privacy.address = 2;
        CHECK(!probe_save(c) && !probe_load() && !history_status(&h));
        generated = h.generated;
        written = h.written;
        commits = h.flushed;
        CHECK(!monitor_start(MON_ALL));
        vTaskDelay(pdMS_TO_TICKS(250000));
        CHECK(!monitor_stop());
        vTaskDelay(pdMS_TO_TICKS(500));
        CHECK(!history_flush() && !history_status(&h) && h.flushed > commits);
        printf("PR3 STATS_ONLY seconds=250 commits=%lu generated=%llu written=%llu\n",
               h.flushed - commits, h.generated - generated, h.written - written);
        CHECK(!probe_preset(STORAGE_BALANCED, c));
        c->privacy.address = 2;
        c->privacy.name = c->privacy.ssid = c->privacy.manufacturer = c->privacy.service = 0;
        c->storage.snapshot_s = 5;
        strcpy(c->storage.rule[OBS_AP], "2,1,3,0,0,0,0");
        strcpy(c->storage.rule[OBS_BLE], "2,1,2,0,0,0,0");
        CHECK(!probe_save(c) && !monitor_start(MON_ALL));
        base = h.high_id;
        vTaskDelay(pdMS_TO_TICKS(65000));
        CHECK(!monitor_stop());
        vTaskDelay(pdMS_TO_TICKS(500));
        CHECK(!history_flush());
        f = (history_filter_t){.from = base + 1, .types = (1u << OBS_AP) | (1u << OBS_BLE)};
        cur = (history_cursor_t){0};
        unsigned ap = 0, ble = 0;
        for (;;) {
            rc = history_next(&f, &cur, r, &gap);
            if (rc == H_END) break;
            CHECK(rc != H_ERROR && rc != H_STALE);
            if (rc != H_RECORD || !history_snapshot(r)) continue;
            CHECK(history_source_valid(r) && r->event.meta.session && r->event.meta.revision &&
                  !r->event.window_id && !r->event.capture_id &&
                  r->snapshot_us >= r->event.meta.timestamp_us);
            if (r->event.meta.type == OBS_AP) {
                CHECK(r->event.channel);
                ap++;
            } else {
                CHECK(r->event.meta.timestamp_us == r->event.ble.last_us &&
                      (!history_rssi_valid(r) || (r->event.rssi >= r->event.ble.min &&
                       r->event.rssi <= r->event.ble.max)));
                ble++;
            }
        }
        if (!ap || !ble)
            printf("PR3 BLOCKED missing snapshot signal ap=%u ble=%u\n", ap, ble);
        CHECK(ap && ble);
        printf("PR3 snapshots ap=%u ble=%u\n", ap, ble);
        CHECK(!probe_preset(RAM_ONLY, c));
        c->storage.records = 8;
        c->storage.ram_full = 4;
        c->scheduler.stats_s = 2;
        c->privacy.address = 2;
        CHECK(!probe_save(c) && !monitor_start(MON_ALL));
        for (int i = 0; i < 50; ++i) {
            vTaskDelay(pdMS_TO_TICKS(500));
            CHECK(!history_status(&h));
            if (h.stop_state == H_STOP_DONE) break;
        }
        CHECK(!probe_info(&info) && !info.running.scanning && h.stop_state == H_STOP_DONE &&
              h.stop_ticket && !h.stop_result);
        printf("PR3 STOP PASS ticket=%lu attempts=%lu result=0 scanning=0\n", h.stop_ticket, h.stop_attempts);
        CHECK(!probe_restore());
        printf("PR3 DONE\n");
        return;
    }
    CHECK((h.state == H_BLANK || (h.state == H_READY && c->storage.enabled)) &&
          !info.running.scanning);
    CHECK(!probe_preset(STORAGE_BALANCED, c));
    strcpy(c->wifi_monitor.channels, "1,6,11,36,40,44,48");
    c->wifi_monitor.dwell_ms = 170;
    c->ble_monitor.scan_duration_ms = 500;
    c->scheduler.scan_s = c->scheduler.stats_s = 2;
    c->privacy.address = 2;
    c->privacy.name = c->privacy.ssid = c->privacy.manufacturer = c->privacy.service = 0;
    c->storage.quota_bytes = 262144;
    c->storage.batch_s = 1;
    c->storage.snapshot_s = 30;
    c->storage.age_s = 10;
    c->storage.rollup_s = 20;
    c->storage.rule[OBS_AP][0] = '0';
    strcpy(c->storage.order, "15");
    strcpy(c->storage.rule[OBS_STATE], "2,1,8,5,0,0,0");
    c->storage.changes = 0;
    c->ble_monitor.deduplicate = 0;
    CHECK(!probe_save(c) && !monitor_init());
    monitor_subscription_t id;
    CHECK(
        !monitor_subscribe_ex(&(monitor_options_t){.types = 1u << OBS_STATS, .capacity = 16}, &id));
    CHECK(!monitor_start(MON_ALL));
    unsigned exports = 0, matched = 0;
    uint64_t previous = 0, listen[RF_COUNT] = {0}, uncertain = 0, windows = 0;
    unsigned incomplete = 0;
    int64_t start = esp_timer_get_time();
    for (int sec = 1; sec <= 1810; sec++) {
        int64_t left = start + sec * 1000000LL - esp_timer_get_time();
        if (left > 0)
            vTaskDelay(pdMS_TO_TICKS(left / 1000));
        while (!monitor_read(id, e)) {
            if (e->meta.type == OBS_STATS) {
                previous = e->sequence;
                windows++;
                incomplete += e->stats.incomplete;
                for (unsigned j = 1; j < RF_COUNT; j++)
                    listen[j] += e->stats.listening_us[j];
                uncertain += e->stats.unassigned;
            }
        }
        if (sec % 5)
            continue;
        CHECK(!history_status(&h) && !probe_info(&info));
        printf("PR3 s=%d state=%u high=%llu live=%lu pending=%lu peak=%lu "
               "written=%llu erased=%llu "
               "generated=%llu roll=%lu oldest=%llu heap=%u/%u ext=%u/%u alloc=%lu "
               "stack=%lu/%lu/%lu delivery=%lu/%lu cache=%lu/%lu write=%lu/%lu "
               "wifi=%lu ble=%lu "
               "ed=%lu cmp=%u export=%u\n",
               sec, h.state, h.high_id, h.live, h.pending, h.peak, h.written, h.erased, h.generated,
               h.rollups, h.oldest, info.internal_free, info.internal_min, info.external_free,
               info.external_min, h.allocated, h.stack, info.monitor.parser_stack,
               info.monitor.radio_stack, h.delivery[OBS_CHANNEL], h.delivery[OBS_STATS],
               h.cache_loss[OBS_CHANNEL], h.cache_loss[OBS_STATS], h.write_loss[OBS_CHANNEL],
               h.write_loss[OBS_STATS], info.monitor.counts[RF_WIFI].received,
               info.monitor.counts[RF_BLE].received, info.monitor.counts[RF_ED].received, matched,
               exports);
        if (!(sec % 30) || sec == 1810)
            printf("PR3 quality windows=%llu incomplete=%u unassigned=%llu "
                   "listen_us=%llu,%llu,%llu,%llu ble_loss=%lu,%lu,%lu drops=%lu "
                   "rate=%lu peak=%lu "
                   "forecast=%llu live_stats=%lu live_ch=%lu\n",
                   windows, incomplete, uncertain, listen[1], listen[2], listen[3], listen[4],
                   h.delivery[OBS_BLE], h.cache_loss[OBS_BLE], h.write_loss[OBS_BLE],
                   info.monitor.subscriber_drops, h.rate, h.peak_rate, h.forecast_s,
                   h.count[OBS_STATS], h.count[OBS_CHANNEL]);
        CHECK(h.state == H_READY && h.high_id && info.monitor.mask &&
              info.monitor.phase != MON_FAULT);
        cur = (history_cursor_t){0};
        history_result_t result;
        for (unsigned page = 0; page < 64; page++) {
            result = history_next(&f, &cur, r, &gap);
            if (result != H_MORE && result != H_GAP)
                break;
        }
        if (result == H_RECORD) {
            if (previous && r->event.sequence == previous) {
                CHECK(r->event.stats.counts[RF_WIFI].received ==
                          e->stats.counts[RF_WIFI].received &&
                      r->event.stats.from_us == e->stats.from_us);
                matched++;
            }
            history_cursor_t export_cur = {0};
            history_filter_t exact = {.from = r->event.meta.id, .to = r->event.meta.id};
            if (sec == 5) {
                printf("PR3 SAMPLE ");
                history_export(&exact, &export_cur, H_BINARY, 64, sample, NULL);
                printf("\n");
            } else
                CHECK(history_export(&exact, &export_cur, (sec / 5) % 4, 37, sink, &exports) ==
                      H_RECORD);
        }
        if (sec == 10) {
            CHECK(!monitor_unsubscribe(id));
            CHECK(!monitor_pause() && !history_flush() && !monitor_resume());
            CHECK(!monitor_subscribe_ex(
                &(monitor_options_t){.types = 1u << OBS_STATS, .capacity = 16}, &id));
        }
    }
    CHECK(matched && exports && h.erased && h.rollups);
    CHECK(!monitor_stop());
    vTaskDelay(pdMS_TO_TICKS(500));
    CHECK(!history_flush());
    c->storage.enabled = 0;
    strcpy(c->system.name, "PR3-reboot");
    CHECK(!probe_save(c) && !history_status(&h) && !h.pending);
    CHECK(h.control_program + h.data_program == h.written &&
          (h.control_erases + h.data_erases) * 4096ULL == h.erased);
    printf("PR3 wear control=%llu data=%llu retirement=%llu rotation=%llu erases=%lu/%lu\n",
           h.control_program, h.data_program, h.retirement_program, h.rotation_program,
           h.control_erases, h.data_erases);
    printf("PR3 totals written=%llu erased=%llu\n", h.written, h.erased);
    printf("PR3 SOAK PASS high=%llu\n", h.high_id);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}
