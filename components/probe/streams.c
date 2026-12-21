#include "esp_random.h"
#include "history_internal.h"
#include "management.h"
#include "mbedtls/base64.h"
#include <sys/param.h>

#define LIVE_STATS_CAP 32
static monitor_subscription_t sub;
static monitor_event_t *events;
static monitor_event_t *stats_events;
static unsigned live_cap;
static uint32_t stream_gen;
static uint64_t head, floor_id;
static uint64_t stats_head, stats_floor;
static unsigned live_detail_drops, live_stats_drops;
static int64_t until;

static bool is_high_prio_event(uint8_t type) {
    return type == OBS_STATS || type == OBS_CHANNEL || type == OBS_ED;
}

void live_reset(void) {
    if (sub)
        monitor_unsubscribe(sub);
    sub = 0;
    floor_id = head;
    stats_floor = stats_head;
    stream_gen++;
    if (!stream_gen)
        stream_gen = 1;
}

void live_tick(void) {
    if (!sub || !events || !live_cap)
        return;
    if (NOW > until) {
        live_reset();
        return;
    }
    for (int i = 0; i < 64; i++) {
        monitor_event_t *slot = events + head % live_cap;
        if (monitor_read(sub, slot))
            break;
        if (is_high_prio_event(slot->meta.type) && stats_events) {
            stats_events[stats_head % LIVE_STATS_CAP] = *slot;
            stats_head++;
            if (stats_head - stats_floor > LIVE_STATS_CAP) {
                stats_floor++;
                live_stats_drops++;
            }
        }
        head++;
        if (head - floor_id > live_cap) {
            floor_id++;
            live_detail_drops++;
        }
    }
}

static bool hex(cJSON *o, const char *key, const uint8_t *v, unsigned n) {
    char b[129];
    if (n > 64)
        n = 64;
    for (unsigned i = 0; i < n; i++)
        sprintf(b + i * 2, "%02x", v[i]);
    b[n * 2] = 0;
    return STR(o, key, b) != NULL;
}

static bool render(cJSON *r, const monitor_event_t *e, bool include_csi_iq) {
    if (!NUM(r, "type", e->meta.type) || !NUM(r, "ch", e->channel))
        return false;
    BIG(r, "us", e->meta.timestamp_us);
    BIG(r, "boot", e->meta.boot_id);
    if (!NUM(r, "session", e->meta.session) || !NUM(r, "revision", e->meta.revision))
        return false;
    BIG(r, "sequence", e->sequence);
    BIG(r, "window", e->window_id);
    if (!NUM(r, "partial", e->partial) || !NUM(r, "uncertain", e->attribution_uncertain) ||
        !NUM(r, "index", e->batch_index) || !NUM(r, "batch", e->batch_count) ||
        !NUM(r, "captureId", e->capture_id) || !NUM(r, "deliveryWindow", e->delivery_window) ||
        !NUM(r, "generated", e->generated) || !NUM(r, "length", e->length) ||
        !NUM(r, "payloadBytes", e->payload_bytes) || !NUM(r, "dumped", e->dumped) ||
        !NUM(r, "copied", e->copied) || !NUM(r, "detail", e->detail))
        return false;
    if (e->meta.type <= OBS_154 && e->rssi != 127)
        NUM(r, "rssi", e->rssi);
    if (e->meta.wall_time_valid)
        BIG(r, "utc_us", e->meta.wall_us);
    if (!e->detail)
        return true;
    switch (e->meta.type) {
    case OBS_WIFI:
    case OBS_AP: {
        const wifi_obs_t *w = &e->wifi;
        hex(r, "ssid", w->ssid, w->ssid_len);
        hex(r, "bssid", w->bssid, 6);
        NUM(r, "phy", w->phy);
        NUM(r, "width", w->width_mhz);
        NUM(r, "primary", w->primary);
        NUM(r, "center0", w->center0);
        if (w->center1)
            NUM(r, "center1", w->center1);
        NUM(r, "gen", w->he ? 6 : w->vht ? 5 : w->ht ? 4 : 3);
        NUM(r, "sec", (w->privacy ? 1 : 0) | (w->wpa ? 2 : 0) | (w->rsn ? 4 : 0) |
                          (w->sae ? 8 : 0) | (w->owe ? 16 : 0));
        if (w->hidden)
            NUM(r, "hidden", 1);
        unsigned char c0 = w->country[0], c1 = w->country[1];
        bool ok0 = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || (c0 >= '0' && c0 <= '9');
        bool ok1 = (c1 >= 'A' && c1 <= 'Z') || (c1 >= 'a' && c1 <= 'z') || (c1 >= '0' && c1 <= '9');
        if (ok0 && ok1) {
            char cc[4] = {(char)c0, (char)c1, 0, 0};
            if (w->country[2] == 'I' || w->country[2] == 'O')
                cc[2] = (char)w->country[2];
            STR(r, "country", cc);
        }
        NUM(r, "retry", w->retry);
        NUM(r, "truncated", w->truncated);
        NUM(r, "frame", w->type);
        NUM(r, "subtype", w->subtype);
        if (w->has_load) {
            NUM(r, "bssLoad", w->utilization);
            NUM(r, "stations", w->stations);
        }
        break;
    }
    case OBS_BLE: {
        const ble_obs_t *b = &e->ble;
        hex(r, "address", b->addr, 6);
        NUM(r, "addressType", b->addr_type);
        NUM(r, "advType", b->adv_type);
        NUM(r, "truncated", b->truncated);
        if (b->has_tx)
            NUM(r, "txPower", b->tx);
        if (b->appearances)
            NUM(r, "appearances", b->appearances);
        if (b->last_us)
            BIG(r, "lastUs", b->last_us);
        hex(r, "name", b->name, b->name_len);
        if (b->has_company)
            NUM(r, "company", b->company);
        if (b->uuid_count)
            hex(r, "uuid", b->uuid[0], b->uuid_size[0]);
        break;
    }
    case OBS_154:
        NUM(r, "lqi", e->mac.lqi);
        NUM(r, "frameType", e->mac.type);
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
        NUM(r, "phy", e->csi.phy);
        NUM(r, "rate", e->csi.rate);
        hex(r, "source", e->csi.src, 6);
        if (e->csi.summary)
            NUM(r, "power", e->csi.sum_squares);
        if (include_csi_iq && e->csi.raw && e->csi.size && e->csi.size <= sizeof(e->csi.iq)) {
            size_t b64_cap = ((e->csi.size + 2) / 3) * 4 + 4;
            char *b64 = EXT(b64_cap);
            size_t out_n = 0;
            if (!b64)
                return false;
            {
                bool ok = !mbedtls_base64_encode((unsigned char *)b64, b64_cap, &out_n,
                                                 (const unsigned char *)e->csi.iq, e->csi.size) &&
                          STR(r, "iq", b64);
                free(b64);
                if (!ok)
                    return false;
            }
        }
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
        NUM(r, "estimated", c->estimated);
        if (c->listen_us && c->estimated)
            NUM(r, "airtime", c->airtime_fraction);
        if (c->ed.samples) {
            NUM(r, "dbm", (double)c->ed.sum / c->ed.samples);
            NUM(r, "edSamples", c->ed.samples);
        }
        break;
    }
    }
    return true;
}

esp_err_t table_read(cJSON *p, cJSON *o) {
    uint32_t type = OBS_AP, start = 0, limit = 16;
    if (!opt_u32(p, "type", OBS_AP, 1, 10, &type) || (type != OBS_AP && type != OBS_BLE) ||
        !opt_u32(p, "offset", 0, 0, 4096, &start) || !opt_u32(p, "limit", 16, 1, 32, &limit))
        return ESP_ERR_INVALID_ARG;
    unsigned end = type == OBS_AP ? effective->scheduler.ap_slots : effective->ble_monitor.records;
    if (start >= end)
        return ESP_ERR_INVALID_ARG;
    monitor_event_t *e = EXT(sizeof(*e));
    if (!e)
        return ESP_ERR_NO_MEM;
    cJSON *rows = cJSON_AddArrayToObject(o, "rows");
    if (!rows) {
        free(e);
        return ESP_ERR_NO_MEM;
    }
    unsigned n = 0;
    while (start < end && n < limit) {
        esp_err_t err = monitor_snapshot(type, start++, e);
        if (err == ESP_ERR_NOT_FOUND)
            continue;
        if (err) {
            free(e);
            return err;
        }
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddItemToArray(rows, r)) {
            cJSON_Delete(r);
            free(e);
            return ESP_ERR_NO_MEM;
        }
        if (!render(r, e, false)) {
            free(e);
            return ESP_ERR_NO_MEM;
        }
        n++;
    }
    free(e);
    NUM(o, "next", start < end ? start : 0);
    return ESP_OK;
}

esp_err_t live_read(cJSON *p, cJSON *out) {
    uint32_t types = 0, channel = 0, limit = 16;
    bool priority = false, include_iq = false;
    if (!opt_u32(p, "types", 0, 0, 4095, &types) || !opt_u32(p, "channel", 0, 0, 177, &channel) ||
        !opt_u32(p, "limit", 16, 1, 32, &limit) || !opt_bool(p, "priority", false, &priority) ||
        !opt_bool(p, "iq", false, &include_iq))
        return ESP_ERR_INVALID_ARG;
    if (!live_cap) {
        live_cap = startup ? startup->limits.live : 128;
        if (live_cap < 16)
            live_cap = 16;
        if (live_cap > 256)
            live_cap = 256;
    }
    if (!stream_gen)
        stream_gen = esp_random() ?: 1;
    if (!events)
        events = EXT(live_cap * sizeof(*events));
    if (!stats_events)
        stats_events = EXT(LIVE_STATS_CAP * sizeof(*stats_events));
    if (!events || !stats_events)
        return ESP_ERR_NO_MEM;
    if (!sub) {
        CHECK_RPC(monitor_subscribe_ex(
            &(monitor_options_t){.capacity = live_cap, .overflow = DROP_LOW}, &sub));
    }
    until = NOW + 30000;
    live_tick();

    monitor_event_t *ring = priority ? stats_events : events;
    unsigned cap = priority ? LIVE_STATS_CAP : live_cap;
    uint64_t cur_head = priority ? stats_head : head;
    uint64_t cur_floor = priority ? stats_floor : floor_id;

    uint32_t token = (stream_gen & 0x7fffffffU) ?: 1;
    if (priority)
        token |= 0x80000000U;
    NUM(out, "priority", priority);
    if (ITEM(p, "after") && !ITEM(p, "streamGen"))
        return ESP_ERR_INVALID_ARG;
    uint32_t req_gen = 0;
    if (ITEM(p, "streamGen")) {
        if (!opt_u32(p, "streamGen", 0, 1, UINT32_MAX, &req_gen))
            return ESP_ERR_INVALID_ARG;
        if (req_gen != token) {
            NUM(out, "streamSchema", 1);
            NUM(out, "streamGen", token);
            NUM(out, "stale", 1);
            BIG(out, "after", cur_floor);
            cJSON_AddArrayToObject(out, "events");
            return ESP_OK;
        }
    }

    uint64_t pos = cur_floor;
    if (ITEM(p, "after") && !opt_u64(p, "after", cur_floor, &pos))
        return ESP_ERR_INVALID_ARG;
    if (pos > cur_head)
        return ESP_ERR_INVALID_STATE;
    NUM(out, "streamSchema", 1);
    NUM(out, "streamGen", token);
    NUM(out, "stale", 0);
    BIG(out, "missing", pos < cur_floor ? cur_floor - pos : 0);
    pos = MAX(pos, cur_floor);
    monitor_queue_t q;
    CHECK_RPC(monitor_queue(sub, &q));
    NUM(out, "drops", q.dropped);
    NUM(out, "subDrops", q.dropped);
    NUM(out, "ringDrops", priority ? live_stats_drops : live_detail_drops);
    NUM(out, "privacyPurged", q.privacy_purged);
    BIG(out, "lostWindow", q.lost_window);
    NUM(out, "undersized", q.undersized);
    NUM(out, "capacity", cap);
    cJSON *rows = cJSON_AddArrayToObject(out, "events");
    if (!rows)
        return ESP_ERR_NO_MEM;
    for (unsigned i = 0; pos < cur_head && i < limit;) {
        monitor_event_t *e = ring + pos++ % cap;
        if ((types && !(types & (1u << e->meta.type))) || (channel && channel != e->channel))
            continue;
        cJSON *r = cJSON_CreateObject();
        if (!r || !cJSON_AddItemToArray(rows, r)) {
            cJSON_Delete(r);
            return ESP_ERR_NO_MEM;
        }
        if (!render(r, e, include_iq))
            return ESP_ERR_NO_MEM;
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
    if (!opt_u64(p, "from", 0, &f->from) || !opt_u64(p, "to", 0, &f->to) ||
        !opt_u64(p, "boot", 0, &f->boot))
        return false;
    if (f->from && f->to && f->from > f->to)
        return false;
    uint64_t t = 0;
    if (ITEM(p, "since")) {
        if (!opt_u64(p, "since", 0, &t) || t > INT64_MAX)
            return false;
        f->since_us = (int64_t)t;
    }
    if (ITEM(p, "until")) {
        if (!opt_u64(p, "until", 0, &t) || t > INT64_MAX)
            return false;
        f->until_us = (int64_t)t;
    }
    if (f->since_us && f->until_us && f->since_us > f->until_us)
        return false;
    uint32_t v = 0;
    if (!opt_u32(p, "types", 0, 0, 4095, &v))
        return false;
    f->types = v;
    if (!opt_u32(p, "session", 0, 0, UINT32_MAX - 1, &v))
        return false;
    f->session = v;
    if (!opt_u32(p, "revision", 0, 0, UINT32_MAX - 1, &v))
        return false;
    f->revision = v;
    if (!opt_u32(p, "protocol", 0, 0, 4, &v))
        return false;
    f->protocol = v;
    if (!opt_u32(p, "band", 0, 0, 24, &v))
        return false;
    if (v && v != 5 && v != 24)
        return false;
    f->band = v;
    if (!opt_u32(p, "channel", 0, 0, 177, &v))
        return false;
    f->channel = v;
    if (!opt_bool(p, "cache", false, &f->cache) || !opt_bool(p, "reverse", false, &f->reverse) ||
        !opt_bool(p, "utc", false, &f->utc))
        return false;
    return true;
}

static bool filter_has_constraints(const history_filter_t *f) {
    return f->from || f->to || f->boot || f->since_us || f->until_us || f->types || f->session ||
           f->revision || f->protocol || f->band || f->channel || f->cache || f->reverse;
}

esp_err_t history_rpc(const char *cmd, cJSON *p, cJSON *out) {
    const char *allowed = IS("history.summary")
                          ? " cmd from to boot since until types session revision protocol band channel cache utc group bucket capacity identity country combined split job offset cancel timeout "
                          : IS("protect") || IS("unprotect") ? " cmd generation from to "
                          : IS("ack")    ? " cmd generation client through confirm "
                          : IS("format") ? " cmd confirm "
                          : IS("flush")  ? " cmd "
                          : IS("clear") || IS("preview")
                              ? " cmd generation from to boot since until types session revision "
                                "protocol band channel cache reverse utc confirm "
                              : NULL;
    if (allowed) {
        cJSON *v;
        cJSON_ArrayForEach(v, p) {
            char word[32];
            if (!v->string[0] || strlen(v->string) > 28 || strchr(v->string, ' '))
                return ESP_ERR_INVALID_ARG;
            snprintf(word, sizeof word, " %s ", v->string);
            if (!strstr(allowed, word))
                return ESP_ERR_INVALID_ARG;
        }
    }
    if (IS("flush"))
        return history_flush();
    if (IS("format")) {
        const char *confirm = NULL;
        if (!opt_str(p, "confirm", "", &confirm) || strcmp(confirm, "ERASE HISTORY"))
            return ESP_ERR_INVALID_ARG;
        monitor_status_t m;
        monitor_status(&m);
        if (m.phase != MON_IDLE)
            return ESP_ERR_INVALID_STATE;
        bool was_enabled = effective && effective->storage.enabled;
        if (was_enabled)
            history_suspend();
        esp_err_t fe = history_format();
        if (was_enabled && history_stage(effective) == ESP_OK)
            history_finish(effective);
        return fe;
    }
    history_filter_t f;
    memset(&f, 0, sizeof f);
    if (!parse_filter(p, &f))
        return ESP_ERR_INVALID_ARG;
    if (IS("history.summary"))
        return summary_rpc(p, out, &f);
    history_status_t h;
    CHECK_RPC(history_status(&h));
    uint64_t generation = 0, after = 0;
    if (!opt_u64(p, "generation", 0, &generation) || !opt_u64(p, "after", 0, &after))
        return ESP_ERR_INVALID_ARG;
    if (h.index_state != H_INDEX_COMPLETE && !(IS("history") && h.index_state == H_INDEX_PARTIAL &&
                                               f.from && f.from == f.to && !f.cache))
        return ESP_ERR_INVALID_STATE;
    if (IS("ack")) {
        uint64_t through = 0;
        uint32_t client = 4;
        const char *confirm = NULL;
        if (!opt_u32(p, "client", 4, 0, 3, &client) || filter_has_constraints(&f) || !generation ||
            !ITEM(p, "through") || !opt_u64(p, "through", 0, &through) ||
            !opt_str(p, "confirm", "", &confirm) || strcmp(confirm, "DURABLE PREFIX"))
            return ESP_ERR_INVALID_ARG;
        return history_ack(generation, client, through);
    }
    if (IS("protect") || IS("unprotect")) {
        if (!generation || !f.from || !f.to || f.from > f.to || f.cache)
            return ESP_ERR_INVALID_ARG;
        return history_protect(generation, (history_range_t){f.from, f.to}, IS("protect"));
    }
    if (IS("preview") || IS("clear")) {
        if (!generation)
            return ESP_ERR_INVALID_ARG;
        if (IS("clear")) {
            const char *confirm = NULL;
            if (!opt_str(p, "confirm", "", &confirm) || strcmp(confirm, "DELETE RANGE"))
                return ESP_ERR_INVALID_ARG;
        }
        unsigned count = 0;
        esp_err_t ce = history_clear(generation, &f, IS("preview"), &count);
        NUM(out, "count", count);
        if (ce && count > 0)
            NUM(out, "partial", 1);
        return ce;
    }
    if (!IS("history"))
        return ESP_ERR_NOT_SUPPORTED;
    history_cursor_t c = {.generation = generation, .after = after};
    if (!opt_u64(p, "epoch", 0, &c.epoch))
        return ESP_ERR_INVALID_ARG;
    if (ITEM(p, "limit")) {
        uint32_t hash = 0;
        if (!opt_u64(p, "limit", 0, &c.limit) || !generation || !ITEM(p, "hash") ||
            !opt_u32(p, "hash", 0, 0, UINT32_MAX, &hash))
            return ESP_ERR_INVALID_ARG;
        c.started = true;
        c.filter_hash = hash;
    }
    uint32_t fmt = 2;
    if (!opt_u32(p, "format", 2, 0, 3, &fmt))
        return ESP_ERR_INVALID_ARG;
    uint32_t chunk = effective ? effective->storage.export_chunk : 512;
    if (chunk < 64 || chunk > 4096)
        chunk = 512;
    buffer_t *b = EXT(sizeof(*b));
    if (!b)
        return ESP_ERR_NO_MEM;
    history_result_t result = history_export(&f, &c, fmt, chunk, sink, b);
    NUM(out, "code", result);
    esp_err_t err = ESP_OK;
    if (result == H_RECORD || result == H_GAP) {
        size_t n = 0;
        unsigned char *encoded = EXT(16400);
        if (!encoded || mbedtls_base64_encode(encoded, 16400, &n, b->bytes, b->n))
            err = ESP_ERR_NO_MEM;
        else if (!STR(out, "data", (char *)encoded))
            err = ESP_ERR_NO_MEM;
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
