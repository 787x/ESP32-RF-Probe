#include "history_codec.h"
#include <string.h>
#include <math.h>
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif
uint32_t h_crc(const void *p, size_t n)
{
#ifdef ESP_PLATFORM
    return esp_rom_crc32_le(0, p, n);
#else
    const uint8_t *b = p;
    uint32_t v = ~0u;
    while (n--) {
        v ^= *b++;
        for (int i = 0; i < 8; i++)
            v = (v >> 1) ^ ((v & 1) ? 0xedb88320 : 0);
    }
    return ~v;
#endif
}
uint64_t h_get(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    while (n)
        v = v * 256 + p[--n];
    return v;
}
void h_put(uint8_t *p, uint64_t v, unsigned n)
{
    while (n--) {
        *p++ = v;
        v >>= 8;
    }
}
void h_source(history_record_t *r)
{
    monitor_event_t *e = &r->event;
    unsigned t = e->meta.type;
    r->protocol = t <= OBS_CSI       ? RF_WIFI
                  : t == OBS_BLE     ? RF_BLE
                  : t == OBS_154     ? RF_154
                  : t == OBS_ED      ? RF_ED
                  : t == OBS_CHANNEL ? e->channel_stats.protocol
                  : t == OBS_STATE   ? e->state.owner
                                     : RF_NONE;
    r->band = r->protocol == RF_WIFI ? (e->channel > 14 ? 5 : 24) : r->protocol ? 24 : 0;
}
bool h_match(const history_record_t *r, const history_filter_t *f)
{
    const probe_record_meta_t *m = &r->event.meta;
    if ((f->boot || f->session || f->revision) && history_snapshot(r) && !history_source_valid(r))
        return false;
    int64_t time = f->utc ? m->wall_us : m->timestamp_us;
    return (!f->utc || m->wall_time_valid) && (!f->since_us || time >= f->since_us) &&
           (!f->until_us || time < f->until_us) && (!f->boot || m->boot_id == f->boot) &&
           (!f->session || m->session == f->session) &&
           (!f->revision || m->revision == f->revision) &&
           (!f->types || (f->types & (1u << m->type))) &&
           (!f->protocol || f->protocol == r->protocol) && (!f->band || f->band == r->band) &&
           (!f->channel || f->channel == r->event.channel);
}
// Symmetric field walk. No pointer, enum width or alignment from the compiler is on disk.
#define V(x, n)                                                                                    \
    do {                                                                                           \
        if (left < n)                                                                              \
            return 0;                                                                              \
        if (read) {                                                                                \
            (x) = h_get(p, n);                                                                     \
        } else                                                                                     \
            h_put(p, (x), n);                                                                      \
        p += n;                                                                                    \
        left -= n;                                                                                 \
    } while (0)
#define B(x) V(x, 1)
#define W(x) V(x, 2)
#define D(x) V(x, 4)
#define Q(x) V(x, 8)
#define ARRAY(x, n, op)                                                                            \
    do {                                                                                           \
        if ((n) > sizeof(x) / sizeof((x)[0]))                                                      \
            return 0;                                                                              \
        for (unsigned k_ = 0; k_ < (n); k_++) {                                                    \
            op((x)[k_]);                                                                           \
        }                                                                                          \
    } while (0)
#define ENERGY(x)                                                                                  \
    do {                                                                                           \
        D((x).samples);                                                                            \
        Q((x).sum);                                                                                \
        W((x).min);                                                                                \
        W((x).max);                                                                                \
    } while (0)
#define METRIC(x)                                                                                  \
    do {                                                                                           \
        uint8_t ok = isfinite(x);                                                                  \
        B(ok);                                                                                     \
        if (ok > 1)                                                                                \
            return 0;                                                                              \
        if (ok) {                                                                                  \
            uint32_t bits;                                                                         \
            memcpy(&bits, &(x), 4);                                                                \
            D(bits);                                                                               \
            memcpy(&(x), &bits, 4);                                                                \
            if (!isfinite(x))                                                                      \
                return 0;                                                                          \
        } else                                                                                     \
            (x) = NAN;                                                                             \
    } while (0)
static unsigned fields(uint8_t *start, unsigned left, history_record_t *r, bool read)
{
    uint8_t *p = start;
    monitor_event_t *e = &r->event;
    probe_record_meta_t *m = &e->meta;
    W(m->schema);
    Q(m->boot_id);
    D(m->session);
    D(m->revision);
    Q(m->timestamp_us);
    B(m->wall_time_valid);
    if (m->wall_time_valid)
        Q(m->wall_us);
    Q(e->sequence);
    Q(e->window_id);
    D(e->capture_id);
    D(e->delivery_window);
    W(e->dumped);
    W(e->copied);
    W(e->payload_bytes);
    W(e->batch_index);
    W(e->batch_count);
    W(e->generated);
    B(e->detail);
    B(e->partial);
    B(e->attribution_uncertain);
    W(e->length);
    B(e->channel);
    B(e->rssi);
    D(r->reader);
    D(r->windows);
    D(r->delivery_missing);
    D(r->storage_missing);
    B(r->rolled);
    Q(r->first_window);
    Q(r->first_sequence);
    Q(r->token);
    B(r->pending);
    if (m->type >= STORAGE_TYPES || m->schema != (m->type < OBS_COUNT ? 3 : 1) || e->detail > 3 ||
        e->channel > 177)
        return 0;
    if (m->type >= OBS_COUNT || r->rolled) {
        D(r->reason);
        D(r->subject);
        Q(r->value);
        Q(r->end);
    }
    if (!e->detail)
        return m->type < OBS_STATS || m->type >= OBS_COUNT ? (unsigned)(p - start) : 0;
    switch (m->type) {
    case OBS_WIFI:
    case OBS_AP: {
        wifi_obs_t *a = &e->wifi;
        B(a->retry);
        B(a->truncated);
        B(a->has_load);
        B(a->ht);
        B(a->vht);
        B(a->he);
        B(a->ht_op);
        B(a->vht_op);
        B(a->he_op);
        B(a->cap40);
        B(a->cap80);
        B(a->cap160);
        B(a->wpa);
        B(a->sae);
        B(a->owe);
        B(a->pmf);
        B(a->pmf_required);
        B(a->suites_clipped);
        B(a->utilization);
        B(a->primary);
        B(a->center0);
        B(a->center1);
        B(a->width_mhz);
        B(a->multiple_bssid);
        B(a->pair_count);
        B(a->akm_count);
        W(a->stations);
        W(a->admission);
        ARRAY(a->ciphers, a->pair_count, D);
        ARRAY(a->akms, a->akm_count, D);
        B(a->noise);
        B(a->secondary);
        D(a->signal1);
        W(a->signal2);
        B(a->type);
        B(a->subtype);
        B(a->phy);
        B(a->rate);
        B(a->has_src);
        B(a->has_dst);
        B(a->has_bssid);
        B(a->has_ssid);
        B(a->hidden);
        B(a->rsn);
        B(a->privacy);
        if (a->has_src)
            ARRAY(a->src, 6, B);
        if (a->has_dst)
            ARRAY(a->dst, 6, B);
        if (a->has_bssid)
            ARRAY(a->bssid, 6, B);
        B(a->ssid_len);
        ARRAY(a->ssid, a->ssid_len, B);
        W(a->beacon_interval);
        W(a->capabilities);
        B(a->rates_len);
        ARRAY(a->rates, a->rates_len, B);
        ARRAY(a->country, 3, B);
        B(a->vendor_len);
        ARRAY(a->vendor, a->vendor_len, B);
        D(a->group_cipher);
        D(a->pairwise);
        D(a->akm);
        break;
    }
    case OBS_CSI:
        ARRAY(e->csi.src, 6, B);
        B(e->csi.phy);
        B(e->csi.rate);
        B(e->csi.first_word_invalid);
        B(e->csi.raw);
        B(e->csi.summary);
        D(e->csi.sum_squares);
        W(e->csi.size);
        if (e->csi.size % 2 || (!e->csi.raw && e->csi.size))
            return 0;
        ARRAY(e->csi.iq, e->csi.size, B);
        break;
    case OBS_BLE: {
        ble_obs_t *a = &e->ble;
        ARRAY(a->addr, 6, B);
        B(a->addr_type);
        B(a->props);
        B(a->sid);
        B(a->status);
        B(a->adv_type);
        B(a->flags);
        B(a->extended);
        B(a->response);
        B(a->complete_name);
        B(a->has_flags);
        B(a->has_tx);
        B(a->has_company);
        B(a->truncated);
        B(a->changed);
        B(a->tx);
        W(a->company);
        B(a->name_len);
        ARRAY(a->name, a->name_len, B);
        B(a->manufacturer_len);
        ARRAY(a->manufacturer, a->manufacturer_len, B);
        B(a->service_len);
        ARRAY(a->service, a->service_len, B);
        B(a->uuid_count);
        if (a->uuid_count > 8)
            return 0;
        for (int i = 0; i < a->uuid_count; i++) {
            B(a->uuid_size[i]);
            ARRAY(a->uuid[i], a->uuid_size[i], B);
        }
        Q(a->first_us);
        B(a->primary_phy);
        B(a->secondary_phy);
        B(a->service_count);
        if (a->service_count > 4)
            return 0;
        for (int i = 0; i < a->service_count; i++) {
            B(a->service_sizes[i]);
            ARRAY(a->services[i], a->service_sizes[i], B);
        }
        D(a->appearances);
        Q(a->rssi_sum);
        Q(a->last_us);
        B(a->min);
        B(a->max);
        break;
    }
    case OBS_154: {
        mac_obs_t *a = &e->mac;
        B(a->type);
        B(a->version);
        B(a->seq);
        B(a->src_mode);
        B(a->dst_mode);
        B(a->lqi);
        B(a->security_control);
        B(a->has_seq);
        B(a->has_src_pan);
        B(a->has_dst_pan);
        B(a->security);
        B(a->ack);
        B(a->compressed);
        ARRAY(a->src, 8, B);
        ARRAY(a->dst, 8, B);
        W(a->src_pan);
        W(a->dst_pan);
        break;
    }
    case OBS_ED:
        B(e->dbm);
        break;
    case OBS_STATE:
        B(e->state.phase);
        B(e->state.owner);
        D(e->state.error);
        break;
    case OBS_STATS: {
        monitor_stats_t *a = &e->stats;
        Q(a->from_us);
        Q(a->to_us);
        B(a->incomplete);
        B(a->mask);
        B(a->phase);
        D(a->unassigned);
        D(a->stale_callbacks);
        for (int i = 0; i < 5; i++) {
            Q(a->listening_us[i]);
            monitor_counts_t *b = &a->counts[i];
            D(b->fragments);
            D(b->received);
            D(b->parsed);
            D(b->invalid);
            D(b->filtered);
            D(b->duplicates);
            D(b->dropped);
            D(b->allocation_failures);
            D(b->accepted);
            Q(b->last_us);
            Q(b->sum);
            B(b->min);
            B(b->max);
        }
        ARRAY(a->wifi_type, 3, D);
        ARRAY(a->wifi_channel, 178, D);
        D(a->unique_bssid);
        D(a->unique_ssid);
        D(a->overflow);
        for (int i = 0; i < 16; i++)
            ENERGY(a->ed[i]);
        break;
    }
    case OBS_CHANNEL: {
        monitor_channel_stats_t *a = &e->channel_stats;
        Q(a->from_us);
        Q(a->to_us);
        Q(a->last_success_us);
        Q(a->estimated_bytes);
        Q(a->unknown_bytes);
        Q(a->uncertain_us);
        Q(a->planned_us);
        Q(a->listen_us);
        Q(a->wait_us);
        Q(a->bytes);
        Q(a->airtime_us);
        B(a->protocol);
        B(a->state);
        B(a->band);
        B(a->channel);
        B(a->scope);
        B(a->histogram_db);
        if (a->state > SAMPLE_INCOMPLETE || a->protocol >= RF_COUNT || a->channel != e->channel)
            return 0;
        D(a->visits);
        D(a->successes);
        D(a->failures);
        D(a->frames);
        D(a->invalid);
        D(a->filtered);
        D(a->duplicates);
        D(a->dropped);
        D(a->retries);
        D(a->unique_bssid);
        D(a->estimated);
        D(a->unknown);
        ARRAY(a->types, 8, D);
        for (int i = 0; i < 3; i++)
            ARRAY(a->subtypes[i], 16, D);
        ARRAY(a->histogram, 16, D);
        ARRAY(a->phy, 16, D);
        ARRAY(a->rates, 32, D);
        ENERGY(a->rssi);
        ENERGY(a->noise);
        ENERGY(a->bss_load);
        ENERGY(a->bss_by_ap);
        ENERGY(a->lqi);
        ENERGY(a->ed);
        B(a->incomplete);
        B(a->unavailable);
        METRIC(a->coverage);
        METRIC(a->frames_s);
        METRIC(a->bytes_s);
        METRIC(a->airtime_fraction);
        METRIC(a->estimate_coverage);
        break;
    }
    default:
        return 0;
    }
    return p - start;
}
// Zero run = 00 count, other bytes literal. Stop as soon as savings become impossible.
unsigned h_encode(history_codec_t *c, history_record_t *r, bool compress)
{
    unsigned n = fields(c->raw, H_MAX - H_HEADER, r, false);
    if (!n)
        return 0;
    uint8_t *w = c->wire, *b = w + H_HEADER;
    unsigned j = 0;
    if (compress)
        for (unsigned i = 0; i < n;) {
            if (j + 2 >= n) {
                j = n;
                break;
            }
            if (c->raw[i])
                b[j++] = c->raw[i++];
            else {
                unsigned k = i;
                while (i < n && i - k < 255 && !c->raw[i])
                    i++;
                b[j++] = 0;
                b[j++] = i - k;
            }
        }
    if (!j || j >= n) {
        memcpy(b, c->raw, n);
        j = n;
    }
    memcpy(w, "HR3\1", 4);
    h_put(w + 4, r->generation, 8);
    h_put(w + 12, r->event.meta.id, 8);
    h_put(w + 20, j, 2);
    h_put(w + 22, n, 2);
    w[24] = r->event.meta.type;
    w[25] = j < n;
    w[26] = w[27] = 0;
    memset(w + 28, 0, 4);
    h_put(w + 28, h_crc(w, j + H_HEADER), 4);
    r->codec = w[25];
    r->encoded_bytes = j;
    r->raw_bytes = n;
    return j + H_HEADER;
}
bool h_decode(history_codec_t *c, history_record_t *r, unsigned n)
{
    uint8_t *w = c->wire;
    if (n <= H_HEADER || n > H_MAX || memcmp(w, "HR3\1", 4) || w[25] > 1 || w[26] || w[27] ||
        h_get(w + 20, 2) != n - H_HEADER)
        return false;
    uint32_t crc = h_get(w + 28, 4);
    memset(w + 28, 0, 4);
    bool valid = h_crc(w, n) == crc;
    h_put(w + 28, crc, 4);
    if (!valid)
        return false;
    unsigned raw = h_get(w + 22, 2);
    if (!raw || raw > H_MAX - H_HEADER)
        return false;
    unsigned j = 0;
    for (unsigned i = H_HEADER; i < n; i++) {
        if (j >= raw)
            return false;
        if (!w[i] && w[25]) {
            if (++i >= n || !w[i] || j + w[i] > raw)
                return false;
            memset(c->raw + j, 0, w[i]);
            j += w[i];
        } else
            c->raw[j++] = w[i];
    }
    memset(r, 0, sizeof(*r));
    r->event.meta.type = w[24];
    r->generation = h_get(w + 4, 8);
    r->event.meta.id = h_get(w + 12, 8);
    r->raw_bytes = raw;
    r->encoded_bytes = n - H_HEADER;
    r->codec = w[25];
    if (j != raw || fields(c->raw, j, r, true) != raw)
        return false;
    h_source(r);
    r->persistent = r->event.meta.id != 0;
    return true;
}
