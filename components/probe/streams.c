#include "management.h"
#include "mbedtls/base64.h"
#include <sys/param.h>
#define CACHE 96
static monitor_subscription_t sub;
static monitor_event_t *events;
static uint64_t head, floor_id;
static int64_t until;
void live_reset(void) {
    if (sub)
        monitor_unsubscribe(sub);
    sub = 0;
    floor_id = head;
}
void live_tick(void) {
    if (!sub)
        return;
    if (NOW > until) {
        live_reset();
        return;
    }
    for (int i = 0; i < 64; i++) {
        if (monitor_read(sub, events + head % CACHE))
            break;
        head++;
        if (head - floor_id > CACHE)
            floor_id++;
    }
}
static void hex(cJSON *o, const char *key, const uint8_t *v, unsigned n) {
    char b[129];
    if (n > 64)
        return;
    for (int i = 0; i < n; i++)
        sprintf(b + i * 2, "%02x", v[i]);
    b[n * 2] = 0;
    STR(o, key, b);
}
static void render(cJSON *r, const monitor_event_t *e) {
    NUM(r, "type", e->meta.type);
    NUM(r, "ch", e->channel);
    BIG(r, "us", e->meta.timestamp_us);
    BIG(r, "boot", e->meta.boot_id);
    NUM(r, "session", e->meta.session);
    NUM(r, "revision", e->meta.revision);
    BIG(r, "sequence", e->sequence);
    BIG(r, "window", e->window_id);
    NUM(r, "partial", e->partial);
    NUM(r, "uncertain", e->attribution_uncertain);
    NUM(r, "index", e->batch_index);
    NUM(r, "batch", e->batch_count);
    if (e->meta.type <= OBS_154 && e->rssi != 127)
        NUM(r, "rssi", e->rssi);
    if (e->meta.wall_time_valid)
        BIG(r, "utc_us", e->meta.wall_us);
    if (!e->detail)
        return;
    switch (e->meta.type) {
    case OBS_WIFI:
    case OBS_AP: {
        const wifi_obs_t *w = &e->wifi;
        hex(r, "ssid", w->ssid, w->ssid_len);
        hex(r, "bssid", w->bssid, 6);
        NUM(r, "phy", w->phy);
        NUM(r, "width", w->width_mhz);
        NUM(r, "retry", w->retry);
        NUM(r, "frame", w->type);
        if (w->has_load)
            NUM(r, "bssLoad", w->utilization);
        break;
    }
    case OBS_BLE: {
        const ble_obs_t *b = &e->ble;
        hex(r, "address", b->addr, 6);
        NUM(r, "addressType", b->addr_type);
        hex(r, "name", b->name, b->name_len);
        if (b->has_company)
            NUM(r, "company", b->company);
        if (b->uuid_count)
            hex(r, "uuid", b->uuid[0], b->uuid_size[0]);
        break;
    }
    case OBS_154:
        NUM(r, "lqi", e->mac.lqi);
        if (e->mac.has_src_pan)
            NUM(r, "pan", e->mac.src_pan);
        break;
    case OBS_ED:
        NUM(r, "dbm", e->dbm);
        break;
    case OBS_STATS:
        BIG(r, "from", e->stats.from_us);
        BIG(r, "to", e->stats.to_us);
        NUM(r, "incomplete", e->stats.incomplete);
        NUM(r, "bssids", e->stats.unique_bssid);
        NUM(r, "ssids", e->stats.unique_ssid);
        break;
    case OBS_CSI:
        NUM(r, "size", e->csi.size);
        if (e->csi.summary)
            NUM(r, "power", e->csi.sum_squares);
        break;
    case OBS_CHANNEL: {
        const monitor_channel_stats_t *c = &e->channel_stats;
        NUM(r, "quality", c->state);
        NUM(r, "protocol", c->protocol);
        NUM(r, "frames", c->frames);
        BIG(r, "listen", c->listen_us);
        BIG(r, "wait", c->wait_us);
        NUM(r, "coverage", c->coverage);
        NUM(r, "estimateCoverage", c->estimate_coverage);
        if (c->listen_us && c->estimated)
            NUM(r, "airtime", c->airtime_fraction);
        if (c->ed.samples)
            NUM(r, "dbm", (double)c->ed.sum / c->ed.samples);
        break;
    }
    }
}
esp_err_t table_read(cJSON *p, cJSON *o) {
    unsigned type = number(p, "type", OBS_AP), start = number(p, "offset", 0);
    if (type != OBS_AP && type != OBS_BLE)
        return ESP_ERR_INVALID_ARG;
    unsigned end = type == OBS_AP ? effective->scheduler.ap_slots : effective->ble_monitor.records;
    if (start >= end)
        return ESP_ERR_INVALID_ARG;
    monitor_event_t *e = EXT(sizeof(*e));
    if (!e)
        return ESP_ERR_NO_MEM;
    cJSON *rows = cJSON_AddArrayToObject(o, "rows");
    unsigned n = 0;
    while (start < end && n < 16) {
        esp_err_t err = monitor_snapshot(type, start++, e);
        if (err == ESP_ERR_NOT_FOUND)
            continue;
        if (err) {
            free(e);
            return err;
        }
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToArray(rows, r);
        render(r, e);
        n++;
    }
    free(e);
    NUM(o, "next", start < end ? start : 0);
    return ESP_OK;
}
esp_err_t live_read(cJSON *p, cJSON *out) {
    if (!events)
        events = EXT(CACHE * sizeof(*events));
    if (!events)
        return ESP_ERR_NO_MEM;
    if (!sub)
        CHECK_RPC(monitor_subscribe_ex(
            &(monitor_options_t){.capacity = startup->limits.live, .overflow = DROP_LOW}, &sub));
    until = NOW + 30000;
    live_tick();
    uint64_t pos = floor_id;
    if (ITEM(p, "after") && !decimal(str(p, "after"), &pos))
        return ESP_ERR_INVALID_ARG;
    if (pos > head)
        return ESP_ERR_INVALID_STATE;
    BIG(out, "missing", pos < floor_id ? floor_id - pos : 0);
    pos = MAX(pos, floor_id);
    monitor_queue_t q;
    CHECK_RPC(monitor_queue(sub, &q));
    NUM(out, "drops", q.dropped);
    cJSON *rows = cJSON_AddArrayToObject(out, "events");
    unsigned types = number(p, "types", 0), channel = number(p, "channel", 0);
    for (int i = 0; pos < head && i < 16;) {
        monitor_event_t *e = events + pos++ % CACHE;
        if ((types && !(types & (1u << e->meta.type))) || (channel && channel != e->channel))
            continue;
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToArray(rows, r);
        render(r, e);
        i++;
    }
    BIG(out, "after", pos);
    return ESP_OK;
}
typedef struct {
    uint8_t bytes[12288];
    size_t n;
} buffer_t;
static bool sink(void *ctx, const void *data, size_t n) {
    buffer_t *b = ctx;
    if (n > sizeof b->bytes - b->n)
        return false;
    memcpy(b->bytes + b->n, data, n);
    b->n += n;
    return true;
}
static bool parse_filter(cJSON *p, history_filter_t *f) {
#define READ(k)                                                                                    \
    if (ITEM(p, #k) && !decimal(str(p, #k), &f->k))                                                \
    return false
    READ(from);
    READ(to);
    READ(boot);
#undef READ
    uint64_t t;
    if (ITEM(p, "since")) {
        if (!decimal(str(p, "since"), &t) || t > INT64_MAX)
            return false;
        f->since_us = t;
    }
    if (ITEM(p, "until")) {
        if (!decimal(str(p, "until"), &t) || t > INT64_MAX)
            return false;
        f->until_us = t;
    }
#define VALUE(k, max)                                                                              \
    if (number(p, #k, 0) > max)                                                                    \
        return false;                                                                              \
    f->k = number(p, #k, 0)
    VALUE(types, 4095);
    VALUE(session, UINT32_MAX - 1);
    VALUE(revision, UINT32_MAX - 1);
    VALUE(protocol, 4);
    VALUE(band, 24);
    if (f->band && f->band != 5 && f->band != 24)
        return ESP_ERR_INVALID_ARG;
    VALUE(channel, 177);
#undef VALUE
    f->cache = cJSON_IsTrue(ITEM(p, "cache"));
    f->reverse = cJSON_IsTrue(ITEM(p, "reverse"));
    f->utc = cJSON_IsTrue(ITEM(p, "utc"));
    return true;
}
esp_err_t history_rpc(const char *cmd, cJSON *p, cJSON *out) {
    if (IS("flush"))
        return history_flush();
    if (IS("format"))
        return !strcmp(str(p, "confirm"), "ERASE HISTORY") ? history_format() : ESP_ERR_INVALID_ARG;
    history_status_t h;
    CHECK_RPC(history_status(&h));
    history_filter_t f = {0};
    if (!parse_filter(p, &f))
        return ESP_ERR_INVALID_ARG;
    uint64_t generation = 0, after = 0;
    if (ITEM(p, "generation") && !decimal(str(p, "generation"), &generation))
        return ESP_ERR_INVALID_ARG;
    if (ITEM(p, "after") && !decimal(str(p, "after"), &after))
        return ESP_ERR_INVALID_ARG;
    if (h.index_state != H_INDEX_COMPLETE && !(IS("history") && h.index_state == H_INDEX_PARTIAL &&
                                               f.from && f.from == f.to && !f.cache))
        return ESP_ERR_INVALID_STATE;
    if (IS("ack")) {
        uint64_t through;
        unsigned client = number(p, "client", 4);
        if (client > 3 || f.cache || !generation || !decimal(str(p, "through"), &through) ||
            strcmp(str(p, "confirm"), "DURABLE PREFIX"))
            return ESP_ERR_INVALID_ARG;
        return history_ack(generation, client, through);
    }
    if (IS("protect") || IS("unprotect"))
        return history_protect(generation, (history_range_t){f.from, f.to}, IS("protect"));
    if (IS("preview") || IS("clear")) {
        if (IS("clear") && strcmp(str(p, "confirm"), "DELETE RANGE"))
            return ESP_ERR_INVALID_ARG;
        unsigned count = 0;
        CHECK_RPC(history_clear(generation, &f, IS("preview"), &count));
        NUM(out, "count", count);
        return ESP_OK;
    }
    if (!IS("history"))
        return ESP_ERR_NOT_SUPPORTED;
    history_cursor_t c = {.generation = generation, .after = after};
    if (ITEM(p, "epoch") && !decimal(str(p, "epoch"), &c.epoch))
        return ESP_ERR_INVALID_ARG;
    if (ITEM(p, "limit")) {
        if (!decimal(str(p, "limit"), &c.limit) || !generation || !ITEM(p, "hash"))
            return ESP_ERR_INVALID_ARG;
        c.started = true;
        c.filter_hash = number(p, "hash", 0);
    }
    unsigned fmt = number(p, "format", 2);
    if (fmt > 3)
        return ESP_ERR_INVALID_ARG;
    buffer_t *b = EXT(sizeof(*b));
    if (!b)
        return ESP_ERR_NO_MEM;
    history_result_t result = history_export(&f, &c, fmt, 512, sink, b);
    NUM(out, "code", result);
    esp_err_t err = ESP_OK;
    if (result == H_RECORD || result == H_GAP) {
        size_t n;
        unsigned char *encoded = EXT(16400);
        if (!encoded || mbedtls_base64_encode(encoded, 16400, &n, b->bytes, b->n))
            err = ESP_ERR_NO_MEM;
        else
            STR(out, "data", (char *)encoded);
        free(encoded);
    }
    free(b);
    if (!err && result != H_ERROR && result != H_STALE) {
        BIG(out, "generation", c.generation);
        BIG(out, "after", c.after);
        BIG(out, "limit", c.limit);
        BIG(out, "epoch", c.epoch);
        NUM(out, "hash", c.filter_hash);
        NUM(out, "done", c.done);
    }
    return err;
}
