#include "history_stop.h"
#include <string.h>
#define ST s->status
#define CFG s->config
static unsigned oldest(h_store_t *s, h_cache_t *c, bool pending, unsigned max)
{
    unsigned k = c->capacity;
    uint64_t first = UINT64_MAX;
    for (unsigned i = 0; i < c->capacity; i++) {
        history_record_t *r = c->records + i;
        unsigned priority = s->rules[r->event.meta.type].priority;
        if (!r->token || (pending && !r->pending) || priority > max)
            continue;
        if (priority < max || r->token < first) {
            max = priority;
            k = i;
            first = r->token;
        }
    }
    return k;
}
static void discard(h_store_t *s, history_record_t *r)
{
    if (r->pending)
        ST.pending -= sizeof(*r);
    ST.records--;
    ST.cache -= sizeof(*r);
    memset(r, 0, sizeof(*r));
}
static uint32_t losses(h_store_t *s, unsigned t)
{
    uint64_t n = (uint64_t)ST.write_loss[t] + ST.cache_loss[t];
    return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}
static void invalidate(h_cache_t *c, unsigned type)
{
    if (type == OBS_AP || type == OBS_BLE)
        memset(c->changes, 0, sizeof(c->changes));
}
static bool cache(h_store_t *s, h_cache_t *c, history_record_t *r)
{
    unsigned t = r->event.meta.type;
    history_rule_t rule = s->rules[t];
    if (!rule.dest || ST.stopped) {
        h_loss(&ST.filtered[t], 1);
        return false;
    }
    unsigned i = 0;
    while (i < c->capacity && c->records[i].token)
        i++;
    if (i == c->capacity) {
        // A manual flush pins the already accepted range for a bounded time.
        if (c->flushing) {
            h_loss(&ST.cache_loss[t], 1);
            return false;
        }
        if (CFG.ram_full == 1) {
            uint64_t first = UINT64_MAX;
            for (unsigned j = 0; j < c->capacity; j++)
                if (c->records[j].token < first) {
                    first = c->records[j].token;
                    i = j;
                }
        } else if (CFG.ram_full == 2)
            i = oldest(s, c, false, rule.priority);
        if (i == c->capacity) {
            h_loss(&ST.cache_loss[t], 1);
            if (CFG.ram_full >= 3) {
                ST.stopped = true;
                if (CFG.ram_full == 4)
                    h_stop_request(s, c);
            }
            return false;
        }
        h_loss(&ST.cache_loss[c->records[i].event.meta.type], 1);
        invalidate(c, c->records[i].event.meta.type);
        discard(s, c->records + i);
    }
    r->generation = ST.generation;
    r->token = ++c->serial;
    r->pending = CFG.mode != 1 && (CFG.mode == 2 || rule.dest == 2);
    r->storage_missing = losses(s, t);
    r->event.meta.id = 0;
    c->records[i] = *r;
    ST.records++;
    ST.cache += sizeof(*r);
    if (r->pending) {
        if (!ST.pending)
            c->deadline = s->now + CFG.batch_s * 1000000LL;
        ST.pending += sizeof(*r);
    }
    if (ST.cache > ST.peak)
        ST.peak = ST.cache;
    return true;
}
void h_notice(h_store_t *s, h_cache_t *c, unsigned type, unsigned reason, unsigned subject,
              uint64_t value, uint64_t end)
{
    history_record_t *r = &c->trial;
    memset(r, 0, sizeof(*r));
    r->event.meta = c->source;
    r->event.meta.type = type;
    r->event.meta.schema = 1;
    r->event.meta.timestamp_us = s->now;
    r->event.meta.wall_time_valid = false;
    r->event.meta.wall_us = 0;
    r->reason = reason;
    r->subject = subject;
    r->value = value;
    r->end = end;
    cache(s, c, r);
}
static void close_batch(h_store_t *s, h_cache_t *c)
{
    h_batch_t *b = &c->batch;
    if (!b->count)
        return;
    b->lost += b->count - b->index;
    if (b->lost) {
        h_loss(&ST.partial_batches, 1);
        h_notice(s, c, HIST_LOSS, 1, c->sub[0], b->window, b->lost);
    }
    b->index = b->lost = b->count = 0;
}
static void skip_batches(h_store_t *s, h_cache_t *c, uint32_t through)
{
    h_batch_t *b = &c->batch;
    if (through > b->window) {
        h_loss(&ST.missing_batches, through - b->window);
        h_notice(s, c, HIST_LOSS, 2, c->sub[0], b->window + 1, through);
        b->window = through;
    }
}
static void track(h_store_t *s, h_cache_t *c, monitor_event_t *e)
{
    h_batch_t *b = &c->batch;
    if (!e->delivery_window)
        return;
    if (e->delivery_window != b->window) {
        close_batch(s, c);
        skip_batches(s, c, e->delivery_window - 1);
        b->window = e->delivery_window;
        b->count = e->batch_count;
        b->generated = e->generated;
    }
    unsigned before = b->lost;
    if (e->batch_index > b->index + 1)
        b->lost += e->batch_index - b->index - 1;
    if (e->batch_index <= b->index || e->batch_count != b->count || e->generated != b->generated ||
        e->generated < b->count || e->batch_index > b->count)
        b->lost++;
    b->index = e->batch_index > b->count ? b->count : e->batch_index;
    c->incoming.delivery_missing = b->lost - before;
    if (b->index == b->count)
        close_batch(s, c);
}
void h_queue(h_store_t *s, h_cache_t *c, unsigned ix, const monitor_queue_t *q)
{
    monitor_queue_t *prev = c->queue + ix;
    for (int i = 0; i < OBS_COUNT; i++) {
        unsigned lost = q->by_type[i] - prev->by_type[i];
        if (lost) {
            h_loss(&ST.delivery[i], lost);
            h_notice(s, c, HIST_LOSS, 3, i, lost, q->lost_window);
        }
    }
    h_loss(&ST.purged, q->privacy_purged - prev->privacy_purged);
    if (!ix && !q->queued) {
        close_batch(s, c);
        skip_batches(s, c, q->windows_expected);
    }
    ST.subscription_capacity[ix] = q->capacity;
    ST.subscription_peak[ix] = q->peak;
    if (!ix) {
        ST.last_expected = q->last_expected;
        ST.lost_window = q->lost_window;
        ST.closed_window = q->closed_window;
        h_loss(&ST.undersized, q->undersized - prev->undersized);
    }
    *prev = *q;
}
static bool changed(h_cache_t *c, monitor_event_t *e, unsigned *key_out, unsigned *value_out)
{
    if (e->meta.type == OBS_BLE) {
        ble_obs_t *b = &e->ble;
        if (!memcmp(b->addr, "\0\0\0\0\0", 6))
            return true;
        *key_out = h_crc(b->addr, 6) ^ 0xb1e00000u ^ b->sid ^ ((unsigned)b->response << 16) ^
                   ((unsigned)b->addr_type << 8);
        *value_out = h_crc(b, offsetof(ble_obs_t, changed)) ^
                     h_crc(&b->tx, offsetof(ble_obs_t, first_us) - offsetof(ble_obs_t, tx)) ^
                     h_crc(&b->primary_phy,
                           offsetof(ble_obs_t, appearances) - offsetof(ble_obs_t, primary_phy));
        unsigned i = *key_out % 128;
        return !*key_out || c->changes[i].key != *key_out || c->changes[i].value != *value_out;
    }
    wifi_obs_t *a = &e->wifi;
    if (!a->has_bssid || !memcmp(a->bssid, "\0\0\0\0\0", 6))
        return true;
    uint32_t key = h_crc(a->bssid, 6), slot = key % 128;
    uint8_t desc[] = {a->primary, a->width_mhz, a->center0, a->center1,      a->ht,
                      a->he,      a->vht,       a->rsn,     a->wpa,          a->sae,
                      a->privacy, a->pmf,       a->owe,     a->pmf_required, e->channel};
    uint32_t value = h_crc(desc, sizeof(desc)) ^ h_crc(a->ssid, a->ssid_len) ^ a->group_cipher ^
                     a->pairwise ^ a->akm;
    *key_out = key;
    *value_out = value;
    if (key && c->changes[slot].key == key && c->changes[slot].value == value)
        return false;
    return true;
}
void h_consume(h_store_t *s, h_cache_t *c, bool snapshot)
{
    history_record_t *r = &c->incoming;
    monitor_event_t *e = &r->event;
    unsigned t = e->meta.type;
    if (t >= OBS_COUNT)
        return;
    if (!snapshot)
        c->source = e->meta;
    s->boot = e->meta.boot_id;
    r->reader = snapshot ? 0 : c->sub[t < OBS_STATS];
    r->windows = t == OBS_STATS || t == OBS_CHANNEL;
    r->first_window = snapshot ? s->now : e->window_id;
    r->first_sequence = e->sequence;
    h_source(r);
    track(s, c, e);
    r->storage_missing = losses(s, t);
    unsigned key = 0, value = 0;
    history_rule_t rule = s->rules[t];
    bool device = t == OBS_AP || t == OBS_BLE;
    bool different = !CFG.changes || !device || changed(c, e, &key, &value);
    unsigned slot = key % 128;
    if (snapshot && c->compensating &&
        (!key || c->retry_keys[slot] != key || !CFG.changes))
        return;
    if (key && c->retry_keys[slot] == key) {
        c->retry_keys[slot] = 0;
        c->retry_count--;
    }
    if (!rule.dest ||
        (r->protocol && CFG.protocols && !(CFG.protocols & (1u << (r->protocol - 1)))) ||
        (r->band && CFG.bands && !(CFG.bands & (r->band == 5 ? 2 : 1))) ||
        (CFG.channel && t != OBS_STATS && t != OBS_STATE && CFG.channel != e->channel) ||
        (!different && (!snapshot || c->compensating))) {
        h_loss(&ST.filtered[t], 1);
        return;
    }
    if (key && different) {
        if (!c->retry_keys[slot])
            c->retry_count++;
        c->retry_keys[slot] = key;
        if (!snapshot || !c->compensating)
            c->retry_until[slot] = s->now + 60000000;
    }
    if (rule.hz &&
         !(t == OBS_STATE && (e->state.error || e->state.phase == MON_FAULT)) && c->last[t] &&
         (snapshot ? s->now : e->meta.timestamp_us) - c->last[t] < 1000000LL / rule.hz) {
        h_loss(&ST.filtered[t], 1);
        return;
    }
    if (ST.stopped) {
        h_loss(&ST.cache_loss[t], 1);
        return;
    }
    if (!rule.detail) {
        e->detail = 0;
        e->payload_bytes = 0;
        memset(&e->wifi, 0, sizeof(*e) - offsetof(monitor_event_t, wifi));
    } else if (t == OBS_CSI && rule.detail == 1) {
        if (!e->csi.summary) {
            h_loss(&ST.filtered[t], 1);
            return;
        }
        e->detail = 2;
        e->csi.size = 0;
        e->csi.raw = false;
        memset(e->csi.iq, 0, CSI_MAX);
    }
    if (r->windows && CFG.stats_s) {
        for (unsigned i = 0; i < c->capacity; i++) {
            history_record_t *prev = c->records + i;
            if ((c->flushing && prev->token <= c->flush_to) || !prev->token ||
                prev->event.meta.type != t || prev->event.channel != e->channel ||
                prev->protocol != r->protocol)
                continue;
            int64_t start =
                t == OBS_STATS ? prev->event.stats.from_us : prev->event.channel_stats.from_us;
            if (prev->event.meta.timestamp_us - start >= CFG.stats_s * 1000000LL)
                continue;
            c->trial = *prev;
            if (h_merge(&c->trial, r)) {
                *prev = c->trial;
                return;
            }
        }
    }
    if (cache(s, c, r)) {
        c->last[t] = snapshot ? s->now : e->meta.timestamp_us;
        if (key) {
            if (c->retry_keys[slot] == key) {
                c->retry_keys[slot] = 0;
                c->retry_count--;
            }
            c->changes[key % 128].key = key;
            c->changes[key % 128].value = value;
        }
    }
}
bool h_drain(h_store_t *s, h_cache_t *c, unsigned budget, bool force)
{
    if (!ST.pending)
        return true;
    if (force || CFG.mode == 2 || s->now >= c->deadline || ST.pending >= CFG.batch_kib * 1024u ||
        ST.records * 100 >= CFG.high * c->capacity)
        c->draining = true;
    if (!c->draining)
        return true;
    bool ok = true;
    while (budget-- && ST.pending) {
        unsigned index = c->capacity;
        uint64_t first = UINT64_MAX;
        for (unsigned i = 0; i < c->capacity; i++) {
            history_record_t *r = c->records + i;
            if ((c->flushing && r->token > c->flush_to) || !r->pending || r->token >= first)
                continue;
            if (!force && CFG.stats_s && r->windows) {
                int64_t start = r->event.meta.type == OBS_STATS ? r->event.stats.from_us
                                                                : r->event.channel_stats.from_us;
                if (r->event.meta.timestamp_us - start < CFG.stats_s * 1000000LL &&
                    s->now < start + CFG.stats_s * 1000000LL + CFG.stall_ms * 1000LL)
                    continue;
            }
            first = r->token;
            index = i;
        }
        if (index == c->capacity)
            break;
        history_record_t *r = c->records + index;
        unsigned t = r->event.meta.type;
        c->trial = *r;
        if (!h_append(s, &c->trial)) {
            if (ST.error == ESP_ERR_NOT_FINISHED && (!force || c->flushing))
                break;
            if (ST.full && CFG.overflow == 3)
                h_stop_request(s, c);
            if (force || ST.stopped || ST.write_limited || ST.state == H_IO ||
                ST.state == H_CORRUPT)
                return false; // Caller still owns a retryable pending item.
            invalidate(c, t);
            h_loss(&ST.write_loss[t], 1);
            ok = false;
        }
        discard(s, r);
        if (!force && s->now < c->deadline && ST.records * 100 <= CFG.low * c->capacity &&
            ST.pending < CFG.batch_kib * 1024u) {
            c->draining = false;
            break;
        }
    }
    if (!ST.pending)
        c->draining = false;
    return ok && (!force || c->flushing || !ST.pending);
}
history_result_t h_cached(h_store_t *s, h_cache_t *c, const history_filter_t *f,
                          history_cursor_t *cur, history_record_t *r, history_range_t *gap)
{
    if (!h_cursor(f, cur))
        return H_STALE;
    uint64_t high = c ? c->serial : 0;
    if ((cur->started && cur->limit > high) || (!cur->started && cur->after > high))
        return H_STALE;
    if (!cur->started) {
        cur->limit = high;
        if (f->to && cur->limit > f->to)
            cur->limit = f->to;
        cur->started = true;
        if (f->reverse && (!cur->after || cur->after > cur->limit))
            cur->after = cur->limit;
        if (!f->reverse && f->from && cur->after < f->from - 1)
            cur->after = f->from - 1;
    }
    for (unsigned k = 0; k < (CFG.query_budget ? CFG.query_budget : 16); k++) {
        if (cur->done ||
            (f->reverse ? (!cur->after || cur->after < f->from) : cur->after >= cur->limit)) {
            cur->done = true;
            return H_END;
        }
        uint64_t id = f->reverse ? cur->after : cur->after + 1;
        cur->after = f->reverse ? id - 1 : id;
        unsigned i = 0;
        while (i < c->capacity && c->records[i].token != id)
            i++;
        if (i == c->capacity) {
            // Collapse an arbitrarily old prefix in one bounded scan. Only
            // absent tokens are gaps. A filtered row still ends the gap.
            uint64_t edge = f->reverse ? (f->from ? f->from : 1) : cur->limit;
            for (unsigned j = 0; j < c->capacity; j++) {
                uint64_t token = c->records[j].token;
                if (!token)
                    continue;
                if (f->reverse && token < id && token >= edge)
                    edge = token + 1;
                if (!f->reverse && token > id && token <= edge)
                    edge = token - 1;
            }
            *gap = f->reverse ? (history_range_t){edge, id} : (history_range_t){id, edge};
            cur->after = f->reverse ? edge - 1 : edge;
            return H_GAP;
        }
        if (h_match(&c->records[i], f)) {
            *r = c->records[i];
            return H_RECORD;
        }
    }
    return H_MORE;
}
