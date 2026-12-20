#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "history_stop.h"
#include "history_internal.h"
#include "monitor_internal.h"
#include <string.h>
extern bool pending_verification(void);

#define EXTERNAL (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define ST store->status
static h_store_t *store;
static h_cache_t *active, *candidate;
static SemaphoreHandle_t guard;
static const esp_partition_t *partition;
static TaskHandle_t writer;
static bool started, staging, reuse;
static uint8_t privacy[sizeof(((probe_config_t *)0)->privacy)];
static void receive(h_cache_t *c, unsigned ix, unsigned budget);
static bool same_storage(const storage_config_t *a, const storage_config_t *b)
{
    storage_config_t x = *a, y = *b;
    x.compression = y.compression = 0;
    x.comp_level = y.comp_level = 0;
    x.comp_algo = y.comp_algo = 0;
    x.block_bytes = y.block_bytes = 0;
    x.comp_budget_us = y.comp_budget_us = 0;
    memset(x.comp_types, 0, sizeof(x.comp_types));
    memset(y.comp_types, 0, sizeof(y.comp_types));
    if (memcmp(&x, &y, offsetof(storage_config_t, order)) || strcmp(x.order, y.order))
        return false;
    for (unsigned i = 0; i < STORAGE_TYPES; i++)
        if (strcmp(x.rule[i], y.rule[i]))
            return false;
    return true;
}
static uint64_t epoch;
static int64_t since, rate_at;
static uint64_t rate_bytes;
static esp_err_t startup_error;
static uint8_t bounce[512];
static uint64_t nonce(void)
{
    uint64_t n;
    esp_fill_random(&n, sizeof(n));
    return n ? n : 1;
}
static bool read_flash(unsigned off, void *dst, unsigned n)
{
    uint8_t *p = dst;
    while (n) {
        unsigned k = n > sizeof(bounce) ? sizeof(bounce) : n;
        if (esp_partition_read(partition, off, bounce, k))
            return false;
        memcpy(p, bounce, k);
        p += k;
        off += k;
        n -= k;
    }
    return true;
}
static bool write_flash(unsigned off, const void *src, unsigned n)
{
    const uint8_t *p = src;
    while (n) {
        unsigned k = n > sizeof(bounce) ? sizeof(bounce) : n;
        memcpy(bounce, p, k);
        if (esp_partition_write(partition, off, bounce, k))
            return false;
        p += k;
        off += k;
        n -= k;
    }
    return true;
}
static bool erase_flash(unsigned i)
{
    return !esp_partition_erase_range(partition, i * PAGE, PAGE);
}
static bool enter(void)
{
    uint8_t local = 0;
    if (!store || !guard || !esp_ptr_internal(&local) || !xSemaphoreTake(guard, pdMS_TO_TICKS(500)))
        return false;
    store->plan = monitor_plan_epoch();
    return true;
}
static void leave(void)
{
    xSemaphoreGive(guard);
}
static void drop(h_cache_t *c, bool count)
{
    if (!c)
        return;
    for (int i = 0; i < 2; i++)
        if (c->sub[i]) {
            monitor_queue_t q;
            if (count && !monitor_queue(c->sub[i], &q)) {
                if (!i && (q.queued || c->batch.count || q.windows_expected != c->batch.window))
                    h_loss(&ST.unsettled_batches, 1);
                h_loss(&ST.purged, q.queued + q.privacy_purged - c->queue[i].privacy_purged);
                for (int j = 0; j < OBS_COUNT; j++)
                    h_loss(&ST.delivery[j], q.by_type[j] - c->queue[i].by_type[j]);
            }
            monitor_unsubscribe(c->sub[i]);
        }
    if (count) {
        h_loss(&ST.retry_cancelled, c->retry_count);
        if (c->stop_requested) {
            ST.stop_state = H_STOP_EXPIRED;
            ST.stop_result = ESP_ERR_INVALID_STATE;
        }
        for (unsigned i = 0; i < c->capacity; i++)
            if (c->records[i].token)
                h_loss(&ST.cache_loss[c->records[i].event.meta.type], 1);
        h_loss(&ST.purged, ST.records);
        ST.records = ST.pending = ST.cache = 0;
    }
    memset(c, 0, c->allocated);
    free(c);
}
static esp_err_t allocate_cache(const probe_config_t *cfg)
{
    const storage_config_t *p = &cfg->storage;
    if (!p->enabled)
        return ESP_OK;
    if (!writer || !readers_init())
        return ESP_ERR_NO_MEM;
    monitor_estimate_t e;
    esp_err_t err = monitor_estimate(cfg, &e);
    if (err)
        return err;
    unsigned batches =
        1 + (p->stall_ms + cfg->scheduler.stats_s * 1000 - 1) / (cfg->scheduler.stats_s * 1000);
    unsigned records = e.records * batches + 16;
    if (records > 256)
        records = 256;
    if (active && same_storage(p, &store->config) &&
        !memcmp(privacy, &cfg->privacy, sizeof(privacy)) &&
        active->ap_slots == cfg->scheduler.ap_slots &&
        active->ble_slots == cfg->ble_monitor.records && active->queue[0].capacity == records) {
        reuse = true;
        return ESP_OK;
    }
    unsigned cap = p->cache_kib * 1024 / sizeof(history_record_t);
    if (cap > p->records)
        cap = p->records;
    unsigned bytes = sizeof(h_cache_t) + cap * sizeof(history_record_t);
    h_cache_t *c = heap_caps_calloc(1, bytes, EXTERNAL);
    if (!c)
        return ESP_ERR_NO_MEM;
    candidate = c;
    c->allocated = bytes;
    c->capacity = cap;
    c->ap_slots = cfg->scheduler.ap_slots;
    c->ble_slots = cfg->ble_monitor.records;
    unsigned details = 0, rate = 0;
    for (unsigned t = 0; t < OBS_STATS; t++) {
        history_rule_t rule;
        history_rule(p->rule[t], &rule);
        if (rule.dest) {
            details |= 1u << t;
            rate += rule.hz ? rule.hz : 256;
        }
    }
    unsigned detail_cap = 8 + (uint64_t)rate * p->stall_ms / 1000;
    if (detail_cap > 256)
        detail_cap = 256;
    monitor_options_t opts[2] = {{.types = (1 << OBS_STATS) | (1 << OBS_CHANNEL) | (1 << OBS_STATE),
                                  .capacity = records,
                                  .overflow = DROP_LOW,
                                  .budget = records * sizeof(monitor_event_t)},
                                 {.types = details,
                                  .capacity = detail_cap,
                                  .overflow = DROP_NEW,
                                  .budget = detail_cap * sizeof(monitor_event_t)}};
    for (int i = 0; i < 2; i++)
        if (opts[i].types) {
            err = readers_history_prepare(opts + i, c->sub + i, i, active ? active->sub[i] : 0);
            if (err)
                return err;
            err = monitor_queue(c->sub[i], &c->queue[i]);
            if (err)
                return err;
        }
    if (heap_caps_get_free_size(EXTERNAL) < p->reserve_kib * 1024 ||
        heap_caps_get_free_size(INTERNAL) < p->internal_kib * 1024)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
esp_err_t history_stage(const probe_config_t *cfg)
{
    if (!started)
        return ESP_OK;
    if (!store || !guard)
        return cfg->storage.enabled ? ESP_ERR_NO_MEM : ESP_OK;
    if (!enter())
        return ESP_ERR_TIMEOUT;
    if (active && active->flushing) {
        leave();
        return ESP_ERR_INVALID_STATE;
    }
    reuse = false;
    esp_err_t err = allocate_cache(cfg);
    if (err) {
        drop(candidate, false);
        candidate = NULL;
    } else {
        staging = true;
    }
    leave();
    return err;
}
void history_finish(const probe_config_t *cfg)
{
    if (!staging)
        return;
    xSemaphoreTake(guard, portMAX_DELAY);
    if (reuse) {
        if (cfg) {
            // same_storage already verified all non-compression settings.
            store->config = cfg->storage;
            ST.comp_mode_active = store->legacy_only && cfg->storage.compression > HCOMP_LEGACY
                                      ? HCOMP_LEGACY : cfg->storage.compression;
            ST.comp_legacy_locked = store->legacy_only;
        }
        staging = reuse = false;
        leave();
        return;
    }
    if (cfg) {
        store->plan = monitor_plan_epoch();
        readers_history_boundary();
        unsigned before = ST.purged;
        bool private_change = memcmp(privacy, &cfg->privacy, sizeof(privacy)) != 0;
        memcpy(privacy, &cfg->privacy, sizeof(privacy));
        unsigned kept = 0, pending = 0;
        if (candidate && active && !private_change) {
            // Drain only the finite old queues. Never write or evict Flash during
            // APPLY.
            for (unsigned i = 0; i < 2; i++)
                receive(active, i, 256);
            const storage_config_t *p = &cfg->storage;
            for (unsigned i = 0; i < active->capacity && kept < candidate->capacity; i++) {
                history_record_t *old = active->records + i;
                if (!old->token)
                    continue;
                unsigned t = old->event.meta.type;
                history_rule_t rule;
                history_rule(p->rule[t], &rule);
                bool flash = p->mode != 1 && (p->mode == 2 || rule.dest == 2);
                if (!rule.dest || flash != old->pending || rule.detail != store->rules[t].detail)
                    continue;
                candidate->records[kept++] = *old;
                pending += old->pending;
                old->token = 0;
            }
            // A fresh epoch with no migrated rows has no missing prefix.
            candidate->serial = kept ? active->serial : 0;
            candidate->deadline = active->deadline;
            ST.records -= kept;
        }
        drop(active, true);
        ST.records = kept;
        ST.cache = kept * sizeof(history_record_t);
        ST.pending = pending * sizeof(history_record_t);
        active = candidate;
        epoch = nonce();
        h_configure(store, &cfg->storage);
        startup_error = ESP_OK;
        ST.sub_bytes = 0;
        if (active) {
            for (int i = 0; i < 2; i++) {
                ST.sub_bytes += active->queue[i].bytes;
                unsigned cap = active->queue[i].capacity;
                memset(&active->queue[i], 0, sizeof(monitor_queue_t));
                active->queue[i].capacity = cap;
            }
            if (kept < active->capacity)
                h_notice(store, active, HIST_DIAGNOSTIC, 1, 0, ST.state, ST.recovery_errors);
            if (before != ST.purged && ST.records < active->capacity)
                h_notice(store, active, HIST_LOSS, 4, 0, ST.purged - before, 0);
        }
    } else
        drop(candidate, false);
    candidate = NULL;
    staging = false;
    leave();
}
void history_suspend(void)
{
    if (!started || !guard || !store)
        return;
    xSemaphoreTake(guard, portMAX_DELAY);
    drop(active, true);
    active = NULL;
    ST.enabled = false;
    ST.sub_bytes = 0;
    epoch = nonce();
    leave();
}
static void receive(h_cache_t *c, unsigned ix, unsigned budget)
{
    if (!c->sub[ix])
        return;
    while (budget--) {
        memset(&c->incoming, 0, sizeof(c->incoming));
        if (monitor_read(c->sub[ix], &c->incoming.event))
            break;
        h_consume(store, c, false);
    }
    monitor_queue_t q;
    if (!monitor_queue(c->sub[ix], &q)) {
        h_queue(store, c, ix, &q);
        c->queue[ix].queued = q.queued;
    }
}
static void run(void *arg)
{
    int64_t maintain_at = 0;
    for (;;) {
        vTaskDelay(1);
        if (!enter())
            continue;
        bool stop = false;
        store->now = esp_timer_get_time();
        // Stack watermark scans walk the entire unused stack. Sample with
        // the write-rate counters instead of every scheduler tick.
        if (!ST.stack || store->now - rate_at >= 1000000)
            ST.stack = uxTaskGetStackHighWaterMark(NULL);
        uint32_t plan = 0;
        uint64_t instance = epoch;
        if (active && !staging) {
            receive(active, 0, 256);
            receive(active, 1, 32);
            if (!ST.stopped)
                h_snapshots(store, active, monitor_snapshot, esp_timer_get_time);
            store->maintenance = store->config.maintenance;
            // OTA state may require a partition read. Check before draining
            // or doing maintenance, even when no regular rows are pending.
            if (ST.pending || store->now >= maintain_at)
                store->legacy_only = pending_verification();
            unsigned cap_bytes = active->capacity * sizeof(history_record_t);
            store->under_pressure =
                (cap_bytes && ST.cache * 100 >= cap_bytes * store->config.high) ||
                heap_caps_get_free_size(EXTERNAL) < store->config.reserve_kib * 1024;
            for (unsigned i = 0; i < 2; ++i) {
                const monitor_queue_t *q = &active->queue[i];
                if (q->capacity && q->queued * 100 >= q->capacity * store->config.high)
                    store->under_pressure = true;
            }
            if (!active->flushing && !ST.write_limited &&
                (ST.state == H_READY || ST.state == H_BLANK) && !(ST.stopped && ST.full) &&
                !h_drain(store, active, store->config.writes, false) && !ST.stopped &&
                ST.state == H_READY && !ST.full)
                h_notice(store, active, HIST_LOSS, 5, 0, 1, 0);
            if (!active->flushing && store->now >= maintain_at) {
                maintain_at = store->now + 1000000;
                h_maintain(store);
            }
        }
        if (active && !staging) {
            if (ST.stop_state == H_STOP_RUNNING && active->stop_requested) {
                monitor_command_t result;
                esp_err_t err = monitor_command(ST.stop_ticket, &result);
                if (err)
                    h_stop_result(store, active, err, ST.stop_ticket, false);
                else if (result.state == CMD_FINISHED || result.state == CMD_CANCELLED)
                    h_stop_result(store, active, result.result, ST.stop_ticket,
                                  result.state == CMD_CANCELLED);
            }
            stop = h_stop_due(store, active);
            plan = active->stop_epoch;
        }
        if (store->now - rate_at >= 1000000) {
            uint32_t rate = (ST.written - rate_bytes) * 1000000 / (store->now - rate_at);
            if (rate > ST.peak_rate)
                ST.peak_rate = rate;
            rate_at = store->now;
            rate_bytes = ST.written;
        }
        leave();
        if (stop) {
            uint32_t ticket = 0;
            esp_err_t rc = monitor_stop_epoch(plan, &ticket);
            xSemaphoreTake(guard, portMAX_DELAY);
            if (epoch == instance && active) {
                store->now = esp_timer_get_time();
                store->plan = monitor_plan_epoch();
                h_stop_result(store, active, rc, ticket, false);
            }
            leave();
        }
    }
}
void history_start(const probe_config_t *cfg)
{
    started = true;
    since = rate_at = esp_timer_get_time();
    epoch = nonce();
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "history");
    guard = xSemaphoreCreateMutex();
    store = heap_caps_calloc(1, sizeof(*store), EXTERNAL);
    if (!guard || !store) {
        startup_error = ESP_ERR_NO_MEM;
        return;
    }
    store->codec.comp = h_comp_ctx_alloc();
    store->legacy_only = pending_verification();
    if (!partition || partition->encrypted || partition->address != 0x820000 ||
        partition->size != PROBE_HISTORY_BYTES)
        ST.state = H_NO_HW;
    else
        h_mount(store, (h_io_t){read_flash, write_flash, erase_flash}, nonce());
    if (cfg)
        h_configure(store, &cfg->storage);
    if (!readers_init() || xTaskCreate(run, "history", 12288, NULL, 3, &writer) != pdPASS) {
        startup_error = ESP_ERR_NO_MEM;
        return;
    }
    if (cfg) {
        startup_error = history_stage(cfg);
        if (!startup_error)
            history_finish(cfg);
    }
}
probe_cap_t history_capability(probe_feature_t feature)
{
    if (!enter())
        return CAP_UNAVAILABLE;
    probe_cap_t cap = CAP_UNAVAILABLE;
    bool usable = ST.index_state == H_INDEX_COMPLETE;
    if (feature == FEATURE_STORAGE) {
        if (active && store->config.mode == 1)
            usable = true;
        if (usable && !startup_error && !ST.stopped && !ST.write_limited)
            cap = active ? CAP_ON : CAP_OFF;
    } else if (usable) {
        cap = CAP_ON;
    }
    if (!usable && ST.state == H_NO_HW)
        cap = CAP_NO_HW;
    leave();
    return cap;
}
static void visit_summary(void *context, const history_record_t *row)
{
    summary_add(context, row);
}

// Use the same validated cursor as exports. Bound each lock acquisition by
// both block count and elapsed time (one indivisible decode may overrun).
history_result_t summary_step(const summary_snapshot_t *snap, summary_table_t *table,
                              const history_filter_t *filter, history_cursor_t *cur, uint64_t *gaps)
{
    if (!enter()) return H_MORE; // Writer contention: unchanged cursor, bounded by job timeout.
    history_result_t rc = H_STALE;
    if (epoch == snap->epoch && store->deletions == snap->deletions &&
        ST.generation == snap->generation && !staging) {
        int64_t end = esp_timer_get_time() + 4000;
        for (unsigned i = 0; i < 4; i++) {
            history_range_t gap;
            rc = h_visit(store, filter, cur, &gap, visit_summary, table);
            if (rc == H_GAP)
                *gaps += gap.last - gap.first + 1;
            else if (rc != H_MORE)
                break;
            rc = H_MORE;
            if (esp_timer_get_time() >= end) break;
        }
    }
    leave();
    return rc;
}

unsigned summary_detach(void)
{
    // The writer can access the view only while owning this mutex.
    xSemaphoreTake(guard, portMAX_DELAY);
    h_view_t *v = store->view;
    store->view = NULL;
    if (store->block.key >= PAGES * PAGE)
        store->block.key = 0;
    leave();
    unsigned count = v ? v->count : 0;
    free(v);
    return count;
}

// Attach under the same lock as the RAM copy and Flash cutoff. The writer
// may retire pages before FreeRTOS schedules the worker for the first time.
static esp_err_t attach_view(const history_filter_t *f)
{
    if (store->view)
        return ESP_ERR_INVALID_STATE;
    size_t largest = heap_caps_get_largest_free_block(EXTERNAL);
    size_t available = heap_caps_get_free_size(EXTERNAL);
    size_t reserve = (size_t)store->config.reserve_kib * 1024;
    size_t bytes = available > reserve ? available - reserve : 0;
    if (bytes > largest)
        bytes = largest;
    unsigned cap = bytes > sizeof(h_view_t) ? (bytes - sizeof(h_view_t)) / sizeof(h_image_t) : 0;
    if (cap > 256)
        cap = 256;
    h_view_t *v = heap_caps_malloc(sizeof(*v) + cap * sizeof(h_image_t), EXTERNAL);
    if (!v)
        return ESP_ERR_NO_MEM;
    memset(v, 0, sizeof(*v));
    v->after = f->from ? f->from - 1 : 0;
    v->high = f->to && f->to < ST.high_id ? f->to : ST.high_id;
    v->capacity = cap;
    store->view = v;
    h_open_view(store);
    return ESP_OK;
}

// Capture the Flash cutoff and volatile rows in one critical section.
// A NULL RAM request is also the cheap validation path for worker and cache.
esp_err_t summary_snapshot(summary_snapshot_t *snap, const summary_options_t *options)
{
    const history_filter_t *f = options ? &options->filter : NULL;
    if (!enter()) return ESP_ERR_TIMEOUT;
    esp_err_t rc = ESP_OK;
    *snap = (summary_snapshot_t){.generation = ST.generation, .high = ST.high_id,
        .epoch = epoch, .removals = store->removals, .deletions = store->deletions, .serial = active ? active->serial : 0};
    if (staging || (f && !f->cache && ST.index_state != H_INDEX_COMPLETE))
        rc = ESP_ERR_INVALID_STATE;
    else if (f && (f->cache || options->combined) && active && ST.records) {
        // Count only matching tokens. The configured cache bounds both passes.
        for (unsigned pass = 0; pass < 2; pass++) {
            unsigned count = 0;
            for (unsigned i = 0; i < active->capacity; i++) {
                history_record_t *r = active->records + i;
                if (!r->token || (options->combined && r->event.meta.id) ||
                    r->token < f->from || (f->to && r->token > f->to) || !h_match(r, f))
                    continue;
                if (pass)
                    snap->ram[count] = *r;
                count++;
            }
            if (!pass) {
                snap->count = count;
                if (!count)
                    break;
                snap->ram = heap_caps_malloc(count * sizeof(*snap->ram), EXTERNAL);
                if (!snap->ram) {
                    rc = ESP_ERR_NO_MEM;
                    break;
                }
            }
        }
    }
    if (!rc && f && !f->cache) {
        rc = attach_view(f);
        if (rc) {
            free(snap->ram);
            snap->ram = NULL;
        }
    }
    leave();
    return rc;
}

esp_err_t history_status(history_status_t *out)
{
    if (!out)
        return ESP_ERR_INVALID_ARG;
    if (!enter())
        return ESP_ERR_INVALID_STATE;
    h_space(store);
    *out = ST;
    out->block_target = store->legacy_only ? 0 : store->config.block_bytes;
    out->data_sectors = store->used_pages;
    if (active) {
        out->retry_pending = active->retry_count;
        for (int i = 0; i < 2; i++)
            out->snapshot_position[i] = active->walk[i].position;
    }
    out->internal_free = heap_caps_get_free_size(INTERNAL);
    out->external_free = heap_caps_get_free_size(EXTERNAL);
    out->internal_min = heap_caps_get_minimum_free_size(INTERNAL);
    out->external_min = heap_caps_get_minimum_free_size(EXTERNAL);
    out->cache_capacity = active ? active->capacity : 0;
    out->allocated = sizeof(*store) + (store->codec.comp ? (uint32_t)h_comp_ctx_bytes() : 0) +
                     (active ? active->allocated : 0) + ST.sub_bytes;
    out->warning = store->config.warn_kib && ST.written >= store->config.warn_kib * 1024ULL;
    int64_t elapsed = esp_timer_get_time() - since;
    if (elapsed > 0) {
        out->rate = ST.written * 1000000 / elapsed;
        if (ST.generated)
            out->forecast_s = (uint64_t)ST.quota * (elapsed / 1000000) / ST.generated;
    }
    if (startup_error)
        out->error = startup_error;
    leave();
    return ESP_OK;
}
history_result_t history_next(const history_filter_t *f, history_cursor_t *c, history_record_t *out,
                              history_range_t *gap)
{
    if (!f || !c || !out || !gap || !enter())
        return H_ERROR;
    history_result_t rc;
    if (f->cache) {
        if (((c->started || c->after) && (!c->epoch || c->generation != ST.generation)) ||
            (c->generation && c->generation != ST.generation) || (c->epoch && c->epoch != epoch))
            rc = H_STALE;
        else {
            c->epoch = epoch;
            c->generation = ST.generation;
            rc = h_cached(store, active, f, c, out, gap);
        }
    } else
        rc = h_next(store, f, c, out, gap);
    leave();
    return rc;
}
esp_err_t history_flush(void)
{
    if (!enter())
        return ESP_ERR_INVALID_STATE;
    if (staging || (active && active->flushing)) {
        leave();
        return ESP_ERR_INVALID_STATE;
    }
    if (!active || !ST.pending) {
        leave();
        return ESP_OK;
    }
    uint64_t target_epoch = epoch;
    active->flushing = true;
    active->flush_to = active->serial;
    esp_err_t rc = ESP_OK;
    unsigned rounds = active->capacity + PAGES;
    while (rounds--) {
        store->now = esp_timer_get_time();
        store->plan = monitor_plan_epoch();
        store->maintenance = store->config.maintenance;
        if (!h_drain(store, active, store->config.writes, true)) {
            rc = ST.error ? ST.error : ST.full || ST.write_limited ? ESP_ERR_NO_MEM : ESP_FAIL;
            break;
        }
        unsigned i = 0;
        for (; i < active->capacity; i++) {
            history_record_t *r = active->records + i;
            if (r->pending && r->token <= active->flush_to)
                break;
        }
        if (i == active->capacity)
            break;
        if (!rounds) {
            rc = ESP_ERR_TIMEOUT;
            break;
        }
        leave();
        vTaskDelay(1);
        xSemaphoreTake(guard, portMAX_DELAY);
        if (!active || epoch != target_epoch) {
            leave();
            return ESP_ERR_INVALID_STATE;
        }
    }
    active->flushing = false;
    leave();
    return rc;
}
esp_err_t history_format(void)
{
    if (!enter())
        return ESP_ERR_INVALID_STATE;
    bool ok = !staging && !active && !store->view && ST.state != H_NO_HW && h_format(store, nonce());
    if (ok) {
        epoch = nonce();
        rate_at = since = esp_timer_get_time();
        rate_bytes = 0;
    }
    leave();
    return ok ? ESP_OK : ESP_FAIL;
}
esp_err_t history_ack(uint64_t g, unsigned client, uint64_t through)
{
    if (!enter())
        return ESP_ERR_INVALID_STATE;
    bool duplicate = client < 4 && ST.ack[client] >= through;
    bool ok = !staging && g == ST.generation && h_ack(store, client, through);
    if (ok && !duplicate && active)
        h_notice(store, active, HIST_ARCHIVE, 1, client, through, 0);
    leave();
    return ok ? ESP_OK : ESP_FAIL;
}
esp_err_t history_protect(uint64_t g, history_range_t range, bool enable)
{
    if (!enter())
        return ESP_ERR_INVALID_STATE;
    bool ok = !staging && g == ST.generation && h_protect(store, range, enable);
    leave();
    return ok ? ESP_OK : ESP_FAIL;
}
esp_err_t history_preview(unsigned type, history_victim_t *out)
{
    if (!out || !enter())
        return ESP_ERR_INVALID_STATE;
    bool ok = h_victim(store, type, out);
    leave();
    return ok ? ESP_OK : ESP_ERR_NOT_FOUND;
}
esp_err_t history_clear(uint64_t g, const history_filter_t *f, bool preview, unsigned *removed)
{
    if (!f || !removed || !g || f->cache)
        return ESP_ERR_INVALID_ARG;
    history_cursor_t c = {.generation = g};
    history_range_t gap;
    *removed = 0;
    for (;;) {
        if (!enter())
            return ESP_ERR_TIMEOUT;
        if (staging || ST.index_state != H_INDEX_COMPLETE) {
            leave();
            return ESP_ERR_INVALID_STATE;
        }
        history_record_t *r = &store->work;
        history_result_t rc = h_next(store, f, &c, r, &gap);
        if (rc == H_RECORD && !r->protected_record) {
            if (!preview && !h_erase_record(store, r->event.meta.id)) {
                leave();
                return ESP_FAIL;
            }
            (*removed)++;
        }
        leave();
        if (rc == H_END)
            return ESP_OK;
        if (rc == H_STALE || rc == H_ERROR)
            return ESP_FAIL;
        if (!(c.after % 32))
            vTaskDelay(1);
    }
}
unsigned history_export_limit(void)
{
    if (!enter())
        return 0;
    unsigned limit = store->config.export_chunk;
    leave();
    return limit ? limit : 512;
}
void history_exported(void)
{
    if (enter()) {
        ST.exports++;
        leave();
    }
}
