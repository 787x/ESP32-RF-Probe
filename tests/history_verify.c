// Explicitly enabled integration test. Run after history_device on the isolated C5 only.
#include "history.h"
#include "probe.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            printf("PR3 FAIL line %d\n", __LINE__);                                                \
            return false;                                                                          \
        }                                                                                          \
    } while (0)
static bool compare(bool recording, probe_config_t *c, monitor_event_t *e, history_status_t *h)
{
    c->storage.enabled = recording;
    CHECK(!probe_save(c));
    CHECK(!monitor_init());
    monitor_subscription_t stream, blocked;
    CHECK(!monitor_subscribe_ex(
        &(monitor_options_t){.capacity = 100, .types = (1 << OBS_STATS) | (1 << OBS_CHANNEL)},
        &stream));
    CHECK(!monitor_subscribe_ex(&(monitor_options_t){.capacity = 1, .types = 1 << OBS_BLE},
                                &blocked));
    CHECK(!monitor_start(MON_ALL));
    uint32_t counts[2] = {0};
    unsigned windows = 0, incomplete = 0, samples = 0, ble = 0;
    uint64_t listen = 0;
    int64_t start = esp_timer_get_time();
    while (esp_timer_get_time() - start < 30000000LL) {
        while (!monitor_read(stream, e)) {
            if (e->meta.type == OBS_STATS) {
                windows++;
                incomplete += e->stats.incomplete;
                ble += e->stats.counts[RF_BLE].received;
            } else if (e->channel_stats.protocol == RF_WIFI) {
                counts[e->channel > 14] += e->channel_stats.frames;
                listen += e->channel_stats.listen_us;
            } else if (e->channel_stats.protocol == RF_ED)
                samples += e->channel_stats.ed.samples;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    CHECK(!monitor_stop());
    vTaskDelay(pdMS_TO_TICKS(250));
    monitor_queue_t fast, slow;
    CHECK(!monitor_queue(stream, &fast) && !monitor_queue(blocked, &slow));
    CHECK(!monitor_unsubscribe(stream) && !monitor_unsubscribe(blocked));
    CHECK(!history_flush() && !history_status(h) && !h->pending);
    printf("PR3 compare recording=%d windows=%u incomplete=%u listen_wifi_us=%llu frames24=%lu "
           "frames5=%lu ble=%u ed=%u fast_drop=%u blocked_drop=%u internal=%lu external=%lu "
           "stack=%lu written=%llu high=%llu\n",
           recording, windows, incomplete, listen, counts[0], counts[1], ble, samples, fast.dropped,
           slow.dropped, h->internal_free, h->external_free, h->stack, h->written, h->high_id);
    CHECK(windows && listen && samples && !fast.dropped);
    return true;
}
static bool verify(void)
{
    CHECK(!probe_start());
    probe_config_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    monitor_event_t *e = heap_caps_malloc(sizeof(*e), MALLOC_CAP_SPIRAM);
    history_status_t *h = heap_caps_malloc(sizeof(*h), MALLOC_CAP_SPIRAM);
    history_record_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    CHECK(c && h && r && e && !probe_get(c) && !history_status(h) && h->state == H_READY);
    history_filter_t last = {.reverse = true};
    history_cursor_t cursor = {0};
    history_range_t gap;
    if (!strcmp(c->system.name, "PR3-check")) {
        CHECK(!c->storage.enabled && h->ack[0] && h->ack[0] == h->ack[1]);
        history_filter_t exact = {.from = h->ack[0], .to = h->ack[0]};
        CHECK(history_next(&exact, &cursor, r, &gap) == H_RECORD && r->protected_record &&
              r->archived);
        history_range_t range = {exact.from, exact.to};
        unsigned deleted;
        CHECK(!history_clear(h->generation, &exact, false, &deleted) && !deleted);
        CHECK(!history_protect(h->generation, range, false));
        CHECK(!history_clear(h->generation, &exact, true, &deleted) && deleted == 1);
        CHECK(!history_clear(h->generation, &exact, false, &deleted) && deleted == 1);
        cursor = (history_cursor_t){0};
        CHECK(history_next(&exact, &cursor, r, &gap) == H_GAP && gap.first == exact.from &&
              gap.last == exact.to);
        CHECK(!probe_restore() && !history_status(h) && h->high_id >= exact.to);
        printf("PR3 VERIFY PASS protected ACK=%llu gap=%llu high=%llu\n", exact.to, gap.first,
               h->high_id);
        return true;
    }
    CHECK(!c->storage.enabled && h->high_id && history_next(&last, &cursor, r, &gap) == H_RECORD);
    uint64_t before = h->high_id;
    CHECK(!probe_preset(STORAGE_BALANCED, c));
    strcpy(c->wifi_monitor.channels, "1,6,11,36,40,44,48");
    c->wifi_monitor.dwell_ms = 170;
    c->ble_monitor.scan_duration_ms = 500;
    c->ble_monitor.deduplicate = 0;
    c->scheduler.scan_s = c->scheduler.stats_s = 2;
    c->storage.stats_s = 6;
    c->storage.batch_s = 2;
    c->storage.snapshot_s = 10;
    c->storage.ack_mask = 3;
    c->storage.quota_bytes = 524288;
    c->privacy.address = 2;
    c->privacy.name = c->privacy.ssid = c->privacy.manufacturer = c->privacy.service = 0;
    CHECK(compare(false, c, e, h) && before == h->high_id);
    CHECK(compare(true, c, e, h) && h->high_id > before);
    history_filter_t range = {.from = before + 1, .types = (1u << OBS_STATS) | (1u << OBS_CHANNEL)};
    cursor = (history_cursor_t){0};
    unsigned merged = 0, count = 0;
    for (;;) {
        history_result_t res = history_next(&range, &cursor, r, &gap);
        if (res == H_END)
            break;
        if (res == H_MORE)
            continue;
        CHECK(res == H_RECORD && r->persistent);
        count++;
        merged += r->windows > 1;
    }
    CHECK(merged);
    printf("PR3 merged=%u stats_channels=%u alloc=%lu capacity=%lu\n", merged, count, h->allocated,
           h->cache_capacity);
    c->storage.enabled = 0;
    strcpy(c->system.name, "PR3-check");
    CHECK(!probe_save(c) && !history_status(h) && !h->enabled);
    // Walk the entire stream one record at a time before simulating the clients.
    uint64_t through = h->high_id;
    cursor = (history_cursor_t){0};
    history_filter_t all = {0};
    history_record_t *copy = heap_caps_calloc(1, sizeof(*copy), MALLOC_CAP_SPIRAM);
    CHECK(copy);
    unsigned copied = 0;
    for (;;) {
        history_result_t res = history_next(&all, &cursor, copy, &gap);
        if (res == H_END)
            break;
        if (res == H_GAP || res == H_MORE)
            continue;
        CHECK(res == H_RECORD && copy->generation == h->generation && copy->persistent);
        copied++;
        if (!(copied % 32))
            vTaskDelay(1);
    }
    CHECK(copied && copy->event.meta.id == through);
    // Simulated durable-client acknowledgements on disposable test data.
    CHECK(!history_protect(h->generation, (history_range_t){through, through}, true));
    CHECK(!history_ack(h->generation, 0, through) && !history_ack(h->generation, 0, through));
    cursor = (history_cursor_t){0};
    CHECK(history_next(&last, &cursor, r, &gap) == H_RECORD && !r->archived && r->protected_record);
    CHECK(!history_ack(h->generation, 1, through));
    printf("PR3 scanned=%u simulated ACK through=%llu\n", copied, through);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return false;
}
void history_test(void)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (verify())
        printf("PR3 DONE\n");
}
