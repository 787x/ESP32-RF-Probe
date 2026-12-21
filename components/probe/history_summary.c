#include "history_summary.h"
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

void summary_reset(summary_table_t *t)
{
    for (unsigned i = 0; i < SUMMARY_MAX / 16; ++i)
        free(t->blocks[i]);
    memset(t, 0, sizeof(*t));
}

static void hex(char *out, const uint8_t *bytes, unsigned n)
{
    const char *digits = "0123456789abcdef";
    for (unsigned i = 0; i < n; i++) {
        *out++ = digits[bytes[i] >> 4];
        *out++ = digits[bytes[i] & 15];
    }
    *out = 0;
}

static void merge(summary_metric_t *m, uint64_t n, double sum, int lo, int hi)
{
    if (!n || lo > hi)
        return;
    if (!m->n || lo < m->min)
        m->min = lo;
    if (!m->n || hi > m->max)
        m->max = hi;
    m->n += n;
    m->sum += sum;
}
static void energy(summary_metric_t *m, const energy_stats_t *e)
{
    merge(m, e->samples, e->sum, e->min, e->max);
}
static summary_group_t *lookup(summary_table_t *t, const summary_key_t *key)
{
    unsigned h = 2166136261u;
    for (unsigned i = 0; i < sizeof(*key); i++)
        h = (h ^ ((const unsigned char *)key)[i]) * 16777619u;
    for (;;) {
        uint16_t *slot = &t->slots[h++ % (2 * SUMMARY_MAX)];
        if (!*slot) {
            if (t->count >= t->options.capacity) {
                t->overflow++;
                return NULL;
            }
            unsigned index = t->count;
            if (!(index % 16)) {
#ifdef ESP_PLATFORM
                t->blocks[index / 16] = heap_caps_calloc(16, sizeof(summary_group_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
                t->blocks[index / 16] = calloc(16, sizeof(summary_group_t));
#endif
                if (!t->blocks[index / 16]) {
                    t->allocation_failed = true;
                    return NULL;
                }
            }
            *slot = ++t->count;
            summary_group_t *g = summary_group(t, index);
            g->index = index;
            g->key = *key;
            return g;
        }
        summary_group_t *g = summary_group(t, *slot - 1);
        if (!memcmp(&g->key, key, sizeof(*key)))
            return g;
    }
}

// Index the most recent observation by device independently of bucket and RF footprint.
// Each entry references one existing group, so the table remains at most half full.
static summary_group_t *previous_ap(summary_table_t *t, summary_group_t *g)
{
    const summary_key_t *k = &g->key;
    unsigned hash = 0;
    for (const char *p = k->identity; *p; ++p)
        hash = hash * 31u + (unsigned char)*p;
    for (;;) {
        uint16_t *slot = &t->last_ap[hash++ % (2 * SUMMARY_MAX)];
        summary_group_t *prev = *slot ? summary_group(t, *slot - 1) : NULL;
        if (prev) {
            const summary_key_t *p = &prev->key;
            if (p->boot != k->boot || p->revision != k->revision || p->session != k->session ||
                p->band != k->band || strcmp(p->identity, k->identity))
                continue;
        }
        *slot = (uint16_t)(g->index + 1);
        return prev;
    }
}

static bool country_match(const char *filter, const uint8_t raw[3])
{
    unsigned char c0 = raw[0], c1 = raw[1], c2 = raw[2];
    bool valid = isalnum(c0) && isalnum(c1);
    if (!strcmp(filter, "NONE"))
        return !valid;
    if (!valid)
        return false;
    if (toupper(c0) != (unsigned char)filter[0] || toupper(c1) != (unsigned char)filter[1])
        return false;
    if (filter[2])
        return toupper(c2) == (unsigned char)filter[2];
    return true;
}

void summary_add(summary_table_t *t, const history_record_t *r)
{
    if (t->allocation_failed)
        return;
    const summary_options_t *o = &t->options;
    const monitor_event_t *e = &r->event;
    const probe_record_meta_t *m = &e->meta;
    const wifi_obs_t *w = &e->wifi;
    unsigned type = m->type;
    int64_t stamp = o->filter.utc ? m->wall_us : m->timestamp_us;
    int64_t width = o->seconds * INT64_C(1000000);
    summary_key_t k;
    memset(&k, 0, sizeof k);
    if (!o->filter.utc)
        k.boot = m->boot_id;
    if (width) {
        // Use Euclidean floor. Reject a negative boundary outside int64_t.
        int64_t rem = stamp % width;
        if (rem < 0)
            rem += width;
        if (stamp < INT64_MIN + rem) {
            t->skipped++;
            return;
        }
        k.bucket = stamp - rem;
    }
    if (o->split) {
        k.boot = m->boot_id;
        k.session = m->session;
        k.revision = m->revision;
    }
    if (o->type)
        k.type = type;
    if (o->protocol)
        k.protocol = r->protocol;
    if (o->band)
        k.band = r->band;
    if (o->channel && !(o->device && (type == OBS_AP || type == OBS_BLE)))
        k.channel = e->channel;
    bool ap = type == OBS_AP || type == OBS_WIFI;
    bool device = o->device && (ap || type == OBS_BLE);
    if ((o->device && !o->channel && !device) || (o->ssid && !ap) ||
        (o->country[0] && (!ap || !e->detail || !country_match(o->country, w->country)))) {
        t->skipped++;
        return;
    }
    if (device || o->identity[0] || o->ssid) {
        char id[65] = {0};
        if (ap && e->detail && (o->ssid ? w->has_ssid && w->ssid_len <= 32 : w->has_bssid))
            hex(id, o->ssid ? w->ssid : w->bssid, o->ssid ? w->ssid_len : 6);
        else if (!o->ssid && type == OBS_BLE && e->detail)
            hex(id, e->ble.addr, 6);
        if (!*id || (!o->ssid && !strcmp(id, "000000000000")) ||
            (o->identity[0] && strcmp(id, o->identity))) {
            t->skipped++;
            return;
        }
        if (device || o->ssid) {
            strcpy(k.identity, id);
            k.boot = m->boot_id;
            k.revision = m->revision;
            if (type == OBS_BLE)
                k.addr_type = e->ble.addr_type;
        }
    }
    // Spectrum needs separate RF footprints even within the same time bucket.
    if (device && o->channel && type == OBS_AP) {
        k.primary = w->primary ? w->primary : e->channel;
        k.center = w->center0;
        k.width = w->width_mhz;
    }
    summary_group_t *g = lookup(t, &k);
    if (!g)
        return;
    if (!g->records || stamp < g->first)
        g->first = stamp;
    if (!g->records || stamp > g->last)
        g->last = stamp;
    g->records++;
    g->unsynced += !m->wall_time_valid;
    g->rolled += r->rolled;
    g->missing += r->delivery_missing;
    // This is a cumulative loss watermark, not a per-window increment.
    if (r->storage_missing > g->storage_peak)
        g->storage_peak = r->storage_missing;
    if (history_snapshot(r)) {
        g->snapshots++;
        return;
    }
    if (history_rssi_valid(r))
        merge(&g->signal, 1, e->rssi, e->rssi, e->rssi);
    if (type == OBS_ED && e->detail)
        merge(&g->ed, 1, e->dbm, e->dbm, e->dbm);
    if (ap && e->detail) {
        if (w->has_load) {
            merge(&g->load, 1, w->utilization, w->utilization, w->utilization);
            merge(&g->stations, 1, w->stations, w->stations, w->stations);
        }
        if (device && !o->ssid) {
            unsigned sec = w->privacy | w->wpa << 1 | w->rsn << 2 | w->sae << 3 | w->owe << 4;
            unsigned primary = w->primary ? w->primary : e->channel;
            summary_group_t *prev = type == OBS_AP ? previous_ap(t, g) : g;
            if (prev && prev->gen &&
                (prev->primary != primary || prev->width != w->width_mhz || prev->sec != sec))
                g->changes++;
            g->primary = primary;
            g->center = w->center0;
            g->width = w->width_mhz;
            g->sec = sec;
            g->gen = w->he ? 6 : w->vht ? 5 : w->ht ? 4 : 3;
            if (w->ssid_len <= 32 && w->has_ssid)
                hex(g->ssid, w->ssid, w->ssid_len);
            unsigned char c0 = w->country[0], c1 = w->country[1], c2 = w->country[2];
            if (isalnum(c0) && isalnum(c1)) {
                g->country[0] = (char)toupper(c0);
                g->country[1] = (char)toupper(c1);
                g->country[2] = (c2 == 'I' || c2 == 'O' || c2 == 'X' ||
                                 c2 == 'i' || c2 == 'o' || c2 == 'x')
                                    ? (char)toupper(c2)
                                    : 0;
                g->country[3] = 0;
            }
        }
    }
    // OBS_STATS and OBS_CHANNEL can describe the same interval. Never
    // fold protocol totals into the channel denominator.
    if (type == OBS_STATS) {
        g->stats_rows++;
        g->stats_incomplete += e->stats.incomplete || e->partial;
        for (unsigned i = 0; i < RF_COUNT; i++) {
            g->stats_listen[i] += e->stats.listening_us[i];
            g->received[i] += e->stats.counts[i].received;
            g->losses[i] += e->stats.counts[i].dropped;
        }
    }
    if (type != OBS_CHANNEL)
        return;
    const monitor_channel_stats_t *c = &e->channel_stats;
    uint64_t windows = r->windows ? r->windows : 1;
    g->windows += windows;
    g->planned += c->planned_us;
    g->dropped += c->dropped;
    if (width && c->to_us >= c->from_us &&
        (uint64_t)c->to_us - (uint64_t)c->from_us > (uint64_t)(stamp - k.bucket))
        g->crossings++;
    if (!c->listen_us || c->uncertain_us || c->incomplete || c->unavailable || e->partial ||
        e->attribution_uncertain || c->dropped || r->delivery_missing ||
        (c->state != SAMPLE_QUIET && c->state != SAMPLE_ACTIVITY)) {
        g->rejected++;
        return;
    }
    // A merged row proves at least one listening interval, not how many.
    g->valid++;
    g->unknown_windows += windows - 1;
    if (r->protocol == RF_WIFI)
        g->scopes |= 1u << (c->scope <= 7 ? c->scope : 0);
    g->listen += c->listen_us;
    g->frames += c->frames;
    g->air += c->airtime_us;
    g->estimated += c->estimated;
    g->unknown += c->unknown;
    for (unsigned i = 0; i < 8; i++)
        g->types[i] += c->types[i];
    for (unsigned i = 0; i < 16; i++)
        g->phy[i] += c->phy[i];
    for (unsigned i = 0; i < 48; i++)
        g->subtypes[i] += c->subtypes[i / 16][i % 16];
    if (o->type)
        energy(&g->signal, &c->rssi);
    energy(&g->noise, &c->noise);
    if (o->type)
        energy(&g->load, &c->bss_load);
    if (o->type)
        energy(&g->ed, &c->ed);
    unsigned bin = 0;
    double rate = c->frames * 1e6 / c->listen_us;
    while (bin < 11 && rate >= (1u << bin))
        bin++;
    g->rate_us[bin] += c->listen_us;
}
