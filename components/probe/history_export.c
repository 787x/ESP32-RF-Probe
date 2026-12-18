#include "history_codec.h"
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <stdio.h>
#include <inttypes.h>
#include <math.h>
#include <string.h>
unsigned history_export_limit(void);
void history_exported(void);

typedef struct {
    history_codec_t codec;
    history_record_t r;
    char line[2048];
    history_sink_t sink;
    void *ctx;
    unsigned chunk;
} stream_t;
static bool append_hex(stream_t *s, int *len, const char *key, const uint8_t *data, unsigned n)
{
    static const char hx[] = "0123456789abcdef";
    int z = snprintf(s->line + *len, sizeof(s->line) - *len, "\"%s\":\"", key);
    if (z < 0 || (unsigned)z + 2 * n + 3 >= sizeof(s->line) - *len)
        return false;
    *len += z;
    for (unsigned i = 0; i < n; i++) {
        s->line[(*len)++] = hx[data[i] >> 4];
        s->line[(*len)++] = hx[data[i] & 15];
    }
    s->line[(*len)++] = '"';
    s->line[(*len)++] = ',';
    return true;
}
static bool send_bytes(stream_t *s, const void *data, unsigned n)
{
    const uint8_t *p = data;
    while (n) {
        unsigned k = n > s->chunk ? s->chunk : n;
        if (!s->sink(s->ctx, p, k))
            return false;
        p += k;
        n -= k;
    }
    return true;
}
static bool render(stream_t *s, history_format_t format, bool gap)
{
    history_record_t *r = &s->r;
    monitor_event_t *e = &r->event;
    probe_record_meta_t *m = &e->meta;
    unsigned n = h_encode(&s->codec, r, !!r->codec);
    if (!n)
        return false;
    if (format == H_BINARY)
        return send_bytes(s, s->codec.wire, n);
    if (format == H_CBOR) {
        // CBOR sequence of [version, gap, protected, archived, HR3 bytes].
        uint8_t prefix[] = {0x85,
                            1,
                            gap ? 0xf5 : 0xf4,
                            r->protected_record ? 0xf5 : 0xf4,
                            r->archived ? 0xf5 : 0xf4,
                            0x59,
                            n >> 8,
                            n};
        return send_bytes(s, prefix, sizeof(prefix)) && send_bytes(s, s->codec.wire, n);
    }
    bool json = format == H_JSONL;
    unsigned t = m->type;
    bool has = e->detail;
    uint64_t a = 0, b = 0, d = 0;
    if (t >= OBS_COUNT) {
        a = r->reason;
        b = r->value;
        d = r->end;
    } else if (has)
        switch (t) {
        case OBS_AP:
        case OBS_WIFI:
            a = e->wifi.type;
            b = e->wifi.subtype;
            d = e->wifi.ssid_len;
            break;
        case OBS_CSI:
            a = e->csi.size;
            b = e->csi.sum_squares;
            d = e->csi.summary;
            break;
        case OBS_BLE:
            a = e->ble.appearances;
            b = e->ble.name_len;
            d = e->ble.changed;
            break;
        case OBS_154:
            a = e->mac.type;
            b = e->mac.lqi;
            d = e->mac.security;
            break;
        case OBS_ED:
            a = (int64_t)e->dbm;
            break;
        case OBS_STATE:
            a = e->state.phase;
            b = e->state.owner;
            d = (int64_t)e->state.error;
            break;
        case OBS_STATS:
            a = e->stats.from_us;
            b = e->stats.to_us;
            d = e->stats.incomplete;
            break;
        case OBS_CHANNEL:
            a = e->channel_stats.listen_us;
            b = e->channel_stats.frames;
            d = e->channel_stats.state;
            break;
        }
    int len = 0;
#define COL(key, v)                                                                                \
    do {                                                                                           \
        int z = snprintf(s->line + len, sizeof(s->line) - len,                                     \
                         json ? "\"" #key "\":%" PRIu64 "," : "%" PRIu64 ",", (uint64_t)(v));      \
        if (z < 0 || (unsigned)z >= sizeof(s->line) - len)                                         \
            return false;                                                                          \
        len += z;                                                                                  \
    } while (0)
#define BIG(key, v)                                                                                \
    do {                                                                                           \
        int z = snprintf(s->line + len, sizeof(s->line) - len,                                     \
                         json ? "\"" #key "\":\"%" PRIu64 "\"," : "%" PRIu64 ",", (uint64_t)(v));  \
        if (z < 0 || (unsigned)z >= sizeof(s->line) - len)                                         \
            return false;                                                                          \
        len += z;                                                                                  \
    } while (0)
    if (json)
        s->line[len++] = '{';
    COL(version, 1);
    COL(gap, gap);
    BIG(generation, r->generation);
    BIG(id, m->id);
    BIG(token, r->token);
    COL(pending, r->pending);
    COL(type, t);
    COL(schema, m->schema);
    BIG(boot, m->boot_id);
    COL(session, m->session);
    COL(revision, m->revision);
    BIG(mono_us, m->timestamp_us);
    COL(utc_valid, m->wall_time_valid);
    BIG(utc_us, m->wall_time_valid ? m->wall_us : 0);
    BIG(sequence, e->sequence);
    BIG(window, e->window_id);
    COL(capture, e->capture_id);
    COL(protocol, r->protocol);
    COL(band, r->band);
    COL(channel, e->channel);
    COL(detail, e->detail);
    COL(partial, e->partial);
    COL(uncertain, e->attribution_uncertain);
    COL(delivery_missing, r->delivery_missing);
    COL(storage_missing, r->storage_missing);
    COL(windows, r->windows);
    COL(rolled, r->rolled);
    COL(protected, r->protected_record);
    COL(archived, r->archived);
    bool snap = !gap && history_snapshot(r);
    COL(snapshot, snap);
    BIG(snapshot_us, snap ? r->snapshot_us : 0);
    COL(source_valid, !gap && history_source_valid(r));
    bool signal = !gap && history_rssi_valid(r);
    COL(rssi_valid, signal);
    int bytes = snprintf(s->line + len, sizeof(s->line) - len,
                         signal ? (json ? "\"rssi\":%d," : "%d,") :
                                  (json ? "\"rssi\":null," : ","), e->rssi);
    if (bytes < 0 || (unsigned)bytes >= sizeof(s->line) - len)
        return false;
    len += bytes;
    if (t == OBS_ED || t == OBS_STATE) {
        int z = snprintf(s->line + len, sizeof(s->line) - len,
                         json ? "\"a\":%" PRId64 ",\"b\":%" PRId64 ",\"c\":%" PRId64 ","
                              : "%" PRId64 ",%" PRId64 ",%" PRId64 ",",
                         (int64_t)a, (int64_t)b, (int64_t)d);
        if (z < 0 || (unsigned)z >= sizeof(s->line) - len)
            return false;
        len += z;
    } else {
        BIG(a, a);
        BIG(b, b);
        BIG(c, d);
    }
    if (json && !gap && has) {
        if (t == OBS_AP || t == OBS_WIFI) {
            const wifi_obs_t *w = &e->wifi;
            if (!append_hex(s, &len, "ssid", w->ssid, w->ssid_len) ||
                !append_hex(s, &len, "bssid", w->bssid, 6))
                return false;
            COL(width, w->width_mhz);
            COL(primary, w->primary);
            COL(center0, w->center0);
            COL(gen, w->he ? 6 : w->vht ? 5 : w->ht ? 4 : 3);
            COL(sec, (w->privacy ? 1 : 0) | (w->wpa ? 2 : 0) | (w->rsn ? 4 : 0) |
                         (w->sae ? 8 : 0) | (w->owe ? 16 : 0));
            if (w->hidden)
                COL(hidden, 1);
            unsigned char c0 = w->country[0], c1 = w->country[1];
            bool ok0 = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || (c0 >= '0' && c0 <= '9');
            bool ok1 = (c1 >= 'A' && c1 <= 'Z') || (c1 >= 'a' && c1 <= 'z') || (c1 >= '0' && c1 <= '9');
            if (ok0 && ok1) {
                char cc[4] = {(char)c0, (char)c1, 0, 0};
                if (w->country[2] == 'I' || w->country[2] == 'O')
                    cc[2] = (char)w->country[2];
                int z = snprintf(s->line + len, sizeof(s->line) - len, "\"country\":\"%s\",", cc);
                if (z < 0 || (unsigned)z >= sizeof(s->line) - len)
                    return false;
                len += z;
            }
            if (w->has_load) {
                COL(bssLoad, w->utilization);
                COL(stations, w->stations);
            }
        } else if (t == OBS_BLE) {
            const ble_obs_t *bl = &e->ble;
            if (!append_hex(s, &len, "address", bl->addr, 6) ||
                !append_hex(s, &len, "name", bl->name, bl->name_len))
                return false;
        } else if (t == OBS_CHANNEL) {
            const monitor_channel_stats_t *ch = &e->channel_stats;
            COL(uniqueBssid, ch->unique_bssid);
            if (ch->listen_us && ch->estimated && isfinite(ch->airtime_fraction)) {
                int z = snprintf(s->line + len, sizeof(s->line) - len, "\"airtime\":%.4f,",
                                 (double)ch->airtime_fraction);
                if (z < 0 || (unsigned)z >= sizeof(s->line) - len)
                    return false;
                len += z;
            }
            if (ch->bss_load.samples) {
                COL(bssLoad, (uint64_t)(ch->bss_load.sum / ch->bss_load.samples));
            }
        } else if (t == OBS_STATS) {
            COL(bssids, e->stats.unique_bssid);
            COL(ssids, e->stats.unique_ssid);
        }
    }
    if (!send_bytes(s, s->line, len) || (json && !send_bytes(s, "\"hr3\":\"", 7)))
        return false;
    static const char hex[] = "0123456789abcdef";
    unsigned j = 0;
    for (unsigned i = 0; i < n; i++) {
        uint8_t x = s->codec.wire[i];
        s->line[j++] = hex[x >> 4];
        s->line[j++] = hex[x & 15];
        if (j == sizeof(s->line)) {
            if (!send_bytes(s, s->line, j))
                return false;
            j = 0;
        }
    }
    return send_bytes(s, s->line, j) && send_bytes(s, json ? "\"}\n" : "\r\n", json ? 3 : 2);
}
history_result_t history_export(const history_filter_t *filter, history_cursor_t *cursor,
                                history_format_t format, unsigned chunk, history_sink_t sink,
                                void *context)
{
    if (!filter || !cursor || !chunk || !sink || (unsigned)format > H_CSV)
        return H_ERROR;
    stream_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s)
        return H_ERROR;
    unsigned limit = history_export_limit();
    if (!limit) {
        free(s);
        return H_ERROR;
    }
    s->chunk = chunk < limit ? chunk : limit;
    s->ctx = context;
    s->sink = sink;
    history_cursor_t next = *cursor;
    history_range_t gap;
    history_result_t rc = history_next(filter, &next, &s->r, &gap);
    if (rc == H_GAP) {
        memset(&s->r, 0, sizeof(s->r));
        s->r.generation = next.generation;
        s->r.event.meta.type = HIST_LOSS;
        s->r.event.meta.schema = 1;
        s->r.reason = 6;
        s->r.value = gap.first;
        s->r.end = gap.last;
    }
    if (rc == H_RECORD || rc == H_GAP) {
        if (!render(s, format, rc == H_GAP))
            rc = H_ERROR;
        else
            history_exported();
    }
    if (rc != H_ERROR && rc != H_STALE)
        *cursor = next;
    free(s);
    return rc;
}
