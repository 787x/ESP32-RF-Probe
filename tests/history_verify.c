// Explicitly enabled integration test. Run after history_device on the isolated C5 only.
#include "history.h"
#include "probe.h"
#include "nvs.h"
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
// Script contention before admission only. Successful attempts use the real
// PR2 command and ticket. This wrapper is linked only in the verify image.
#include <stdatomic.h>
static atomic_uint refusals;
extern esp_err_t __real_monitor_stop_epoch(uint32_t expected, uint32_t *ticket);
esp_err_t __wrap_monitor_stop_epoch(uint32_t expected, uint32_t *ticket)
{
    if (atomic_load(&refusals)) {
        atomic_fetch_sub(&refusals, 1);
        *ticket = 0;
        return ESP_ERR_INVALID_STATE;
    }
    return __real_monitor_stop_epoch(expected, ticket);
}
static bool check_stop(probe_config_t *c, history_status_t *h)
{
    CHECK(!probe_preset(LONG_TERM, c));
    c->privacy.address = 2;
    c->storage.quota_bytes = 4096;
    c->storage.overflow = 3;
    c->storage.mode = 2;
    for (unsigned pass = 0; pass < 2; pass++) {
        c->storage.enabled = 0;
        CHECK(!probe_save(c) && !monitor_init() && !monitor_start(MON_ALL));
        atomic_store(&refusals, pass ? 2 : 10);
        c->storage.enabled = 1;
        CHECK(!probe_save(c));
        for (unsigned j = 0; j < 160; j++) {
            vTaskDelay(pdMS_TO_TICKS(50));
            CHECK(!history_status(h));
            if (h->stopped && h->stop_state == (pass ? H_STOP_DONE : H_STOP_RETRY))
                break;
        }
        monitor_status_t status;
        CHECK(h->full && h->stopped && !monitor_status(&status));
        if (!pass) {
            CHECK(h->stop_state == H_STOP_RETRY && status.phase != MON_IDLE);
            c->storage.enabled = 0;
            CHECK(!probe_save(c));
            atomic_store(&refusals, 0);
            vTaskDelay(pdMS_TO_TICKS(1500));
            CHECK(!history_status(h) && h->stop_state == H_STOP_EXPIRED &&
                  !monitor_status(&status) && status.phase != MON_IDLE);
            CHECK(!monitor_stop());
        } else {
            monitor_command_t command;
            CHECK(status.phase == MON_IDLE && h->stop_state == H_STOP_DONE &&
                  h->stop_ticket && h->stop_attempts >= 3 &&
                  !monitor_command(h->stop_ticket, &command) &&
                  command.state == CMD_FINISHED && command.result == ESP_OK);
            printf("PR3 Flash STOP expiry and retry PASS attempts=%lu ticket=%lu\n",
                   h->stop_attempts, h->stop_ticket);
        }
    }
    CHECK(!probe_restore());
    return true;
}
static bool print_wire(void *ctx, const void *data, size_t n)
{
    const uint8_t *bytes = data;
    for (size_t i = 0; i < n; i++)
        printf("%02x", bytes[i]);
    return true;
}

// On a blank disposable partition run the targeted test before the usual
// restart/ACK checks. Keep the existing post-soak entry path intact.
static bool device_walks(probe_config_t *c, history_status_t *h, history_record_t *r)
{
    CHECK(!probe_preset(LONG_TERM, c));
    c->privacy.address = 1;
    c->privacy.name = c->privacy.ssid = c->privacy.service = c->privacy.manufacturer = 0;
    strcpy(c->wifi_monitor.channels, "1,6,11,36,40,44,48");
    c->wifi_monitor.dwell_ms = 170;
    c->wifi_monitor.csi = 1;
    c->scheduler.scan_s = c->scheduler.stats_s = 2;
    c->ble_monitor.scan_duration_ms = 500;
    c->ble_monitor.deduplicate = 1;
    c->storage.snapshot_s = 2;
    c->storage.retry_s = 1;
    c->storage.retry_ttl_s = 8;
    c->storage.batch_s = 2;
    strcpy(c->storage.rule[OBS_CSI], "2,1,2,5,0,0,0");
    strcpy(c->storage.rule[OBS_AP], "2,1,3,6,0,0,0");
    strcpy(c->storage.rule[OBS_BLE], "2,1,2,6,0,0,0");
    CHECK(!probe_save(c) && !probe_load() && !probe_get(c) && c->storage.compensate &&
          c->storage.retry_s == 1 && c->storage.retry_ttl_s == 8);
    CHECK(!monitor_init() && !monitor_start(MON_ALL));
    for (unsigned i = 0; i < 6; i++) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        CHECK(!history_status(h) && h->index_state == H_INDEX_COMPLETE);
        printf("PR3 walks generation=%llu high=%llu rounds=%lu/%lu saved=%lu/%lu "
               "pending=%lu accepted=%lu durable=%lu expired=%lu replaced=%lu deferred=%lu missed=%lu\n",
               h->generation, h->high_id, h->snapshot_rounds[0], h->snapshot_rounds[1],
               h->snapshot_committed[0], h->snapshot_committed[1], h->retry_pending,
               h->retry_accepted, h->retry_committed, h->retry_expired, h->retry_replaced,
               h->retry_deferred, h->retry_missed);
    }
    CHECK(!monitor_stop());
    vTaskDelay(pdMS_TO_TICKS(500));
    CHECK(!history_flush() && !history_status(h));
    CHECK(h->snapshot_rounds[0] >= 3 && h->snapshot_rounds[1] >= 3 &&
          h->retry_committed <= h->retry_accepted);
    if (!h->snapshot_committed[0] || !h->snapshot_committed[1])
        printf("PR3 BLOCKED no periodic AP/BLE sample\n");
    CHECK(h->snapshot_committed[0] && h->snapshot_committed[1]);
    printf("PR3 resources heap=%lu ext=%lu stack=%lu alloc=%lu capacity=%lu written=%llu peak=%lu\n",
           h->internal_min, h->external_min, h->stack, h->allocated, h->cache_capacity,
           h->written, h->peak);
    history_cursor_t cursor = {0};
    history_range_t gap;
    history_filter_t f = {.types = 1u << OBS_CSI};
    history_result_t rc;
    do {
        rc = history_next(&f, &cursor, r, &gap);
    } while (rc == H_MORE);
    if (rc == H_END) printf("PR3 BLOCKED no CSI sample\n");
    CHECK(rc == H_RECORD && history_rssi_valid(r) && r->event.csi.summary);
    f.from = f.to = r->event.meta.id;
    cursor = (history_cursor_t){0};
    printf("PR3 CSI rssi=%d hr3=", r->event.rssi);
    rc = history_export(&f, &cursor, H_BINARY, 64, print_wire, NULL);
    printf("\n");
    CHECK(rc == H_RECORD);
    uint32_t accepted = h->retry_accepted, ap = h->snapshot_rounds[0], ble = h->snapshot_rounds[1];
    c->storage.compensate = 0;
    c->privacy.address = 2;
    CHECK(!probe_save(c) && !probe_load() && !probe_get(c) && !c->storage.compensate);
    CHECK(!monitor_start(MON_ALL));
    vTaskDelay(pdMS_TO_TICKS(12000));
    CHECK(!monitor_stop());
    vTaskDelay(pdMS_TO_TICKS(500));
    CHECK(!history_flush() && !history_status(h) && !h->retry_pending &&
          h->retry_accepted == accepted && h->snapshot_rounds[0] > ap &&
          h->snapshot_rounds[1] > ble);
    nvs_stats_t stats;
    CHECK(!nvs_get_stats(NULL, &stats));
    printf("PR3 snapshot switch PASS schema=%u NVS free=%u total=%u\n",
           PROBE_SCHEMA, (unsigned)stats.free_entries, (unsigned)stats.total_entries);
    CHECK(!probe_restore() && !probe_get(c) && !history_status(h));
    return true;
}

static bool verify(void)
{
    CHECK(!probe_start());
    probe_config_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    monitor_event_t *e = heap_caps_malloc(sizeof(*e), MALLOC_CAP_SPIRAM);
    history_status_t *h = heap_caps_malloc(sizeof(*h), MALLOC_CAP_SPIRAM);
    history_record_t *r = heap_caps_malloc(sizeof(*r), MALLOC_CAP_SPIRAM);
    CHECK(c && h && r && e && !probe_get(c) && !history_status(h));
    if (h->state == H_BLANK)
        CHECK(device_walks(c, h, r));
    CHECK(h->state == H_READY);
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
    // A failed comparison can leave its isolated configuration enabled.
    // Inspect that run before retrying, without submitting any new ACK.
    if (c->storage.enabled) {
        printf("PR3 previous live=%lu quota=%lu high=%llu index=%d\n",
               h->live, h->quota, h->high_id, h->index_state);
        history_filter_t tail = {.from = h->high_id > 400 ? h->high_id - 400 : 1};
        history_cursor_t prev = {0};
        for (;;) {
            history_result_t res = history_next(&tail, &prev, r, &gap);
            if (res == H_END) break;
            if (res == H_GAP)
                printf("PR3 previous gap=%llu..%llu\n", gap.first, gap.last);
            else CHECK(res == H_RECORD || res == H_MORE);
        }
        CHECK(!probe_restore() && !probe_get(c) && !history_status(h));
    }
    CHECK(!c->storage.enabled && h->high_id && history_next(&last, &cursor, r, &gap) == H_RECORD);
    CHECK(check_stop(c, h));
    CHECK(!history_status(h));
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
    // Reserve the original comparison budget above retained soak and snapshot
    // data. Pressure and legal gaps are tested separately.
    CHECK(h->live <= 7996 * 1024 - 524288);
    c->storage.quota_bytes = ((h->live + 4095u) & ~4095u) + 524288u;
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
        if (res != H_RECORD)
            printf("PR3 unexpected result=%d after=%llu\n", res, cursor.after);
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
