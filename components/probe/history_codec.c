#include "history_codec.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#include "esp_timer.h"
#endif

static uint64_t now_us(void)
{
#ifdef ESP_PLATFORM
    return (uint64_t)esp_timer_get_time();
#else
    return 0;
#endif
}

void h_codec_init(history_codec_t *c, bool alloc_deflate)
{
    if (!c)
        return;
    memset(c, 0, sizeof(*c));
    if (alloc_deflate)
        c->comp = h_comp_ctx_alloc();
}

void h_codec_deinit(history_codec_t *c)
{
    if (!c)
        return;
    if (c->comp) {
        h_comp_ctx_free(c->comp);
        c->comp = NULL;
    }
}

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
        *p++ = (uint8_t)v;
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

bool h_comp_overrides_valid(const char *s)
{
    if (!s || !*s)
        return true;
    const char *p = s;
    while (*p) {
        if (*p < '0' || *p > '9')
            return false;
        unsigned t = 0;
        while (*p >= '0' && *p <= '9') {
            t = t * 10 + (unsigned)(*p++ - '0');
            if (t >= STORAGE_TYPES)
                return false;
        }
        if (*p++ != ':')
            return false;
        if (*p < '0' || *p > '4')
            return false;
        p++;
        if (*p == ',') {
            p++;
            if (!*p)
                return false;
        } else if (*p)
            return false;
    }
    return true;
}

int h_comp_type_override(const char *s, unsigned type)
{
    if (!s || !*s || type >= STORAGE_TYPES)
        return -1;
    const char *p = s;
    while (*p) {
        unsigned t = 0;
        while (*p >= '0' && *p <= '9')
            t = t * 10 + (unsigned)(*p++ - '0');
        if (*p++ != ':')
            return -1;
        if (*p < '0' || *p > '4')
            return -1;
        int mode = *p++ - '0';
        if (t == type)
            return mode;
        if (*p == ',')
            p++;
        else
            break;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Legacy HR3 v1 symmetric fixed-width field walk
// ---------------------------------------------------------------------------

#define V(x, n)                                                                                    \
    do {                                                                                           \
        if (left < n)                                                                              \
            return 0;                                                                              \
        if (read) {                                                                                \
            (x) = h_get(p, n);                                                                     \
        } else if (!measure) {                                                                     \
            h_put(p, (x), n);                                                                      \
        }                                                                                          \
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

static unsigned fields(uint8_t *start, unsigned left, history_record_t *r, bool read, bool measure)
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
    return (unsigned)(p - start);
}

// ---------------------------------------------------------------------------
// Compact Field Encoding v2 (CFE v2) â€” lossless, bounds-checked, PR10-reusable
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t *p;
    unsigned pos, cap;
    bool err;
} cfe_w_t;

typedef struct {
    const uint8_t *p;
    unsigned pos, len;
    bool err;
} cfe_r_t;

static void cw_byte(cfe_w_t *w, uint8_t b)
{
    if (w->pos >= w->cap) {
        w->err = true;
        return;
    }
    w->p[w->pos++] = b;
}

static void cw_bytes(cfe_w_t *w, const void *src, unsigned n)
{
    if (n > w->cap - w->pos) {
        w->err = true;
        return;
    }
    if (n) {
        memcpy(w->p + w->pos, src, n);
        w->pos += n;
    }
}

static void cw_uvar(cfe_w_t *w, uint64_t v)
{
    while (v >= 0x80u) {
        cw_byte(w, (uint8_t)((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    cw_byte(w, (uint8_t)v);
}

static void cw_svar(cfe_w_t *w, int64_t v)
{
    uint64_t zz = v >= 0 ? ((uint64_t)v << 1) : (((uint64_t)(-(v + 1)) << 1) | 1ULL);
    cw_uvar(w, zz);
}

static void cw_fixed(cfe_w_t *w, uint64_t v, unsigned n)
{
    if (n > w->cap - w->pos) {
        w->err = true;
        return;
    }
    h_put(w->p + w->pos, v, n);
    w->pos += n;
}

static uint8_t cr_byte(cfe_r_t *r)
{
    if (r->pos >= r->len) {
        r->err = true;
        return 0;
    }
    return r->p[r->pos++];
}

static void cr_bytes(cfe_r_t *r, void *dst, unsigned n)
{
    if (n > r->len - r->pos) {
        r->err = true;
        return;
    }
    if (n) {
        memcpy(dst, r->p + r->pos, n);
        r->pos += n;
    }
}

static uint64_t cr_uvar(cfe_r_t *r)
{
    uint64_t v = 0;
    unsigned shift = 0;
    for (unsigned i = 0; i < 10; i++) {
        uint8_t b = cr_byte(r);
        if (r->err)
            return 0;
        if (i == 9 && b > 1) {
            r->err = true;
            return 0;
        }
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if (!(b & 0x80u))
            return v;
        shift += 7;
    }
    r->err = true;
    return 0;
}

static int64_t cr_svar(cfe_r_t *r)
{
    uint64_t u = cr_uvar(r);
    return (u & 1ULL) ? -(int64_t)(u >> 1) - 1 : (int64_t)(u >> 1);
}

static uint64_t cr_bounded(cfe_r_t *r, uint64_t limit)
{
    uint64_t v = cr_uvar(r);
    if (v > limit)
        r->err = true;
    return v;
}

static int64_t cr_signed(cfe_r_t *r, int64_t limit)
{
    int64_t v = cr_svar(r);
    if (v < -limit - 1 || v > limit)
        r->err = true;
    return v;
}

static uint64_t cr_fixed(cfe_r_t *r, unsigned n)
{
    if (n > r->len - r->pos) {
        r->err = true;
        return 0;
    }
    uint64_t v = h_get(r->p + r->pos, n);
    r->pos += n;
    return v;
}

static inline int64_t i64_sub(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a - (uint64_t)b);
}

static inline int64_t i64_add(int64_t a, int64_t b)
{
    return (int64_t)((uint64_t)a + (uint64_t)b);
}

static void cw_suite(cfe_w_t *w, uint32_t v)
{
    if ((v & 0xFFFFFF00u) == 0x000FAC00u && (v & 0xFFu) < 0x80u)
        cw_byte(w, (uint8_t)(0x80u | (v & 0xFFu)));
    else if (!v)
        cw_byte(w, 0);
    else {
        cw_byte(w, 1);
        cw_fixed(w, v, 4);
    }
}

static uint32_t cr_suite(cfe_r_t *r)
{
    uint8_t tag = cr_byte(r);
    if (r->err)
        return 0;
    if (tag & 0x80u)
        return 0x000FAC00u | (tag & 0x7Fu);
    if (tag == 0)
        return 0;
    if (tag == 1)
        return (uint32_t)cr_fixed(r, 4);
    r->err = true;
    return 0;
}

static void cw_sparse_u32(cfe_w_t *w, const uint32_t *arr, unsigned n)
{
    unsigned nz = 0;
    for (unsigned i = 0; i < n; i++)
        if (arr[i])
            nz++;
    cw_uvar(w, nz);
    unsigned prev = 0;
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = arr[i];
        if (!v)
            continue;
        unsigned d = i - prev;
        if (d < 8 && v <= 16)
            cw_byte(w, (uint8_t)((d << 4) | (v - 1)));
        else if (d < 127) {
            cw_byte(w, (uint8_t)(0x80u | d));
            cw_uvar(w, (uint64_t)(v - 1));
        } else {
            cw_byte(w, 0xFFu);
            cw_uvar(w, d);
            cw_uvar(w, (uint64_t)(v - 1));
        }
        prev = i + 1;
    }
}

static void cr_sparse_u32(cfe_r_t *r, uint32_t *arr, unsigned n)
{
    uint64_t nz = cr_uvar(r);
    if (r->err || nz > n) {
        r->err = true;
        return;
    }
    unsigned idx = 0;
    for (unsigned k = 0; k < nz; k++) {
        uint8_t b = cr_byte(r);
        if (r->err)
            return;
        uint64_t d, v;
        if (!(b & 0x80u)) {
            d = b >> 4;
            v = (uint64_t)(b & 0x0Fu) + 1;
        } else if (b != 0xFFu) {
            d = b & 0x7Fu;
            v = cr_uvar(r) + 1;
        } else {
            d = cr_uvar(r);
            v = cr_uvar(r) + 1;
        }
        if (r->err || d > n || idx + d >= n || v == 0 || v > UINT32_MAX) {
            r->err = true;
            return;
        }
        idx += (unsigned)d;
        arr[idx++] = (uint32_t)v;
    }
}

static bool energy_nz(const energy_stats_t *e)
{
    return e->samples || e->sum || e->min || e->max;
}

static void cw_energy(cfe_w_t *w, const energy_stats_t *e)
{
    cw_uvar(w, e->samples);
    cw_svar(w, e->min);
    cw_svar(w, (int64_t)e->max - (int64_t)e->min);
    int64_t mid = ((int64_t)e->min + (int64_t)e->max) / 2;
    int64_t pred = (int64_t)((uint64_t)e->samples * (uint64_t)mid);
    cw_svar(w, i64_sub(e->sum, pred));
}

static void cr_energy(cfe_r_t *r, energy_stats_t *e)
{
    uint64_t s = cr_uvar(r);
    int64_t mn = cr_svar(r);
    int64_t sp = cr_svar(r);
    int64_t res = cr_svar(r);
    if (mn < INT16_MIN || mn > INT16_MAX || sp < INT16_MIN - mn || sp > INT16_MAX - mn) {
        r->err = true;
        return;
    }
    int64_t mx = mn + sp;
    if (r->err || s > UINT32_MAX || mn < INT16_MIN || mn > INT16_MAX || mx < INT16_MIN ||
        mx > INT16_MAX) {
        r->err = true;
        return;
    }
    e->samples = (uint32_t)s;
    e->min = (int16_t)mn;
    e->max = (int16_t)mx;
    int64_t mid = (mn + mx) / 2;
    int64_t pred = (int64_t)((uint64_t)e->samples * (uint64_t)mid);
    e->sum = i64_add(pred, res);
}

static uint8_t float_code(float v, uint32_t *bits_out)
{
    if (!isfinite(v))
        return 0;
    uint32_t bits;
    memcpy(&bits, &v, 4);
    if (bits == 0x00000000u)
        return 1;
    if (bits == 0x3F800000u)
        return 2;
    *bits_out = bits;
    return 3;
}

static float float_decode(cfe_r_t *r, uint8_t code)
{
    if (code == 0)
        return NAN;
    if (code == 1)
        return 0.0f;
    if (code == 2)
        return 1.0f;
    uint32_t bits = (uint32_t)cr_fixed(r, 4);
    float v;
    memcpy(&v, &bits, 4);
    if (!isfinite(v)) {
        r->err = true;
        return NAN;
    }
    return v;
}

unsigned h_raw_length(history_codec_t *c, history_record_t *r)
{
    return fields(c->raw, H_MAX - H_HEADER, r, false, true);
}

unsigned h_cfe_encode(const history_record_t *r, uint8_t *dst, unsigned cap)
{
    return h_delta_encode(r, dst, cap, NULL);
}

static void advance(h_predict_t *p, const monitor_event_t *e)
{
    p->interval = i64_sub(e->meta.timestamp_us, p->timestamp);
    p->timestamp = e->meta.timestamp_us;
    p->sequence = e->sequence;
    p->window = e->window_id;
}

unsigned h_delta_encode(const history_record_t *r, uint8_t *dst, unsigned cap, h_predict_t *pred)
{
    const monitor_event_t *e = &r->event;
    const probe_record_meta_t *m = &e->meta;
    unsigned t = m->type;
    if (t >= STORAGE_TYPES || m->schema != (t < OBS_COUNT ? 3 : 1) || e->detail > 3 ||
        e->channel > 177)
        return 0;
    if (!e->detail && t >= OBS_STATS && t < OBS_COUNT)
        return 0;

    cfe_w_t w = {.p = dst, .cap = cap};
    bool has_batch = e->dumped || e->copied || e->payload_bytes || e->batch_index ||
                     e->batch_count || e->generated;
    bool has_missing = r->delivery_missing || r->storage_missing;
    unsigned wmode = r->windows == 0 ? 0 : (r->windows == 1 ? 1 : 2);
    unsigned bmode = pred ? 0 : m->boot_id == 0 ? 0 : (m->boot_id < (1ULL << 49) ? 1 : 2);

    uint64_t f = (uint64_t)(e->detail & 3) | ((uint64_t)!!e->partial << 2) |
                 ((uint64_t)!!e->attribution_uncertain << 3) |
                 ((uint64_t)!!m->wall_time_valid << 4) | ((uint64_t)!!r->rolled << 5) |
                 ((uint64_t)!!r->pending << 6) | ((uint64_t)bmode << 7) |
                 ((uint64_t)!!m->session << 9) | ((uint64_t)!!m->revision << 10) |
                 ((uint64_t)!!e->sequence << 11) | ((uint64_t)!!e->window_id << 12) |
                 ((uint64_t)!!e->capture_id << 13) | ((uint64_t)!!e->delivery_window << 14) |
                 ((uint64_t)has_batch << 15) | ((uint64_t)!!e->length << 16) |
                 ((uint64_t)!!e->channel << 17) | ((uint64_t)(e->rssi != 127) << 18) |
                 ((uint64_t)!!r->reader << 19) | ((uint64_t)wmode << 20) |
                 ((uint64_t)has_missing << 22) |
                 ((uint64_t)(r->first_window != e->window_id) << 23) |
                 ((uint64_t)(r->first_sequence != e->sequence) << 24) |
                 ((uint64_t)!!r->token << 25);
    cw_uvar(&w, f);
    cw_svar(&w, pred ? i64_sub(i64_sub(m->timestamp_us, pred->timestamp), pred->interval)
                     : m->timestamp_us);
    if (m->wall_time_valid)
        cw_fixed(&w, (uint64_t)m->wall_us, 8);
    if (bmode == 1)
        cw_uvar(&w, m->boot_id);
    else if (bmode == 2)
        cw_fixed(&w, m->boot_id, 8);
    if (m->session)
        cw_uvar(&w, m->session);
    if (m->revision)
        cw_uvar(&w, m->revision);
    if (e->sequence)
        cw_uvar(&w, pred ? e->sequence - pred->sequence : e->sequence);
    if (e->window_id)
        cw_uvar(&w, pred ? e->window_id - pred->window : e->window_id);
    if (pred)
        advance(pred, e);
    if (e->capture_id)
        cw_uvar(&w, e->capture_id);
    if (e->delivery_window)
        cw_uvar(&w, e->delivery_window);
    if (has_batch) {
        uint8_t bm = (uint8_t)((!!e->dumped) | (!!e->copied << 1) | (!!e->payload_bytes << 2) |
                               (!!e->batch_index << 3) | (!!e->batch_count << 4) |
                               (!!e->generated << 5));
        cw_byte(&w, bm);
        if (e->dumped) cw_uvar(&w, e->dumped);
        if (e->copied) cw_uvar(&w, e->copied);
        if (e->payload_bytes) cw_uvar(&w, e->payload_bytes);
        if (e->batch_index) cw_uvar(&w, e->batch_index);
        if (e->batch_count) cw_uvar(&w, e->batch_count);
        if (e->generated) cw_uvar(&w, e->generated);
    }
    if (e->length)
        cw_uvar(&w, e->length);
    if (e->channel)
        cw_byte(&w, e->channel);
    if (e->rssi != 127)
        cw_byte(&w, (uint8_t)e->rssi);
    if (r->reader)
        cw_uvar(&w, r->reader);
    if (wmode == 2)
        cw_uvar(&w, r->windows);
    if (has_missing) {
        cw_uvar(&w, r->delivery_missing);
        cw_uvar(&w, r->storage_missing);
    }
    if (r->first_window != e->window_id)
        cw_svar(&w, i64_sub((int64_t)r->first_window, (int64_t)e->window_id));
    if (r->first_sequence != e->sequence)
        cw_svar(&w, i64_sub((int64_t)r->first_sequence, (int64_t)e->sequence));
    if (r->token)
        cw_uvar(&w, r->token);

    if (t >= OBS_COUNT || r->rolled) {
        uint8_t sm = (uint8_t)((!!r->reason) | (!!r->subject << 1) | (!!r->value << 2) |
                               (!!r->end << 3));
        cw_byte(&w, sm);
        if (r->reason) cw_uvar(&w, r->reason);
        if (r->subject) cw_uvar(&w, r->subject);
        if (r->value) cw_uvar(&w, r->value);
        if (r->end) cw_uvar(&w, r->end);
    }

    if (!e->detail)
        return w.err ? 0 : w.pos;

    switch (t) {
    case OBS_WIFI:
    case OBS_AP: {
        const wifi_obs_t *a = &e->wifi;
        if (a->pair_count > 8 || a->akm_count > 8 || a->ssid_len > 32 || a->rates_len > 32 ||
            a->vendor_len > 16)
            return 0;
        static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        bool src_eq_bssid = a->has_src && a->has_bssid && !memcmp(a->src, a->bssid, 6);
        bool dst_is_bcast = a->has_dst && !memcmp(a->dst, bcast, 6);
        bool bi_100 = a->beacon_interval == 100;
        bool pw_eq_c0 = a->pair_count > 0 && a->pairwise == a->ciphers[0];
        bool gc_eq_pw = a->pairwise != 0 && a->group_cipher == a->pairwise;
        bool akm_eq_a0 = a->akm_count > 0 && a->akm == a->akms[0];
        uint64_t bf =
            ((uint64_t)!!a->retry << 0) | ((uint64_t)!!a->truncated << 1) |
            ((uint64_t)!!a->has_load << 2) | ((uint64_t)!!a->ht << 3) |
            ((uint64_t)!!a->vht << 4) | ((uint64_t)!!a->he << 5) |
            ((uint64_t)!!a->ht_op << 6) | ((uint64_t)!!a->vht_op << 7) |
            ((uint64_t)!!a->he_op << 8) | ((uint64_t)!!a->cap40 << 9) |
            ((uint64_t)!!a->cap80 << 10) | ((uint64_t)!!a->cap160 << 11) |
            ((uint64_t)!!a->wpa << 12) | ((uint64_t)!!a->sae << 13) |
            ((uint64_t)!!a->owe << 14) | ((uint64_t)!!a->pmf << 15) |
            ((uint64_t)!!a->pmf_required << 16) | ((uint64_t)!!a->suites_clipped << 17) |
            ((uint64_t)!!a->has_src << 18) | ((uint64_t)!!a->has_dst << 19) |
            ((uint64_t)!!a->has_bssid << 20) | ((uint64_t)!!a->has_ssid << 21) |
            ((uint64_t)!!a->hidden << 22) | ((uint64_t)!!a->rsn << 23) |
            ((uint64_t)!!a->privacy << 24) | ((uint64_t)src_eq_bssid << 25) |
            ((uint64_t)dst_is_bcast << 26) | ((uint64_t)bi_100 << 27) |
            ((uint64_t)pw_eq_c0 << 28) | ((uint64_t)gc_eq_pw << 29) |
            ((uint64_t)akm_eq_a0 << 30);
        cw_uvar(&w, bf);

        bool ctry_nz = a->country[0] || a->country[1] || a->country[2];
        uint64_t pm =
            ((uint64_t)!!a->utilization << 0) | ((uint64_t)!!a->primary << 1) |
            ((uint64_t)!!a->center0 << 2) | ((uint64_t)!!a->center1 << 3) |
            ((uint64_t)!!a->width_mhz << 4) | ((uint64_t)!!a->multiple_bssid << 5) |
            ((uint64_t)!!a->stations << 6) | ((uint64_t)!!a->admission << 7) |
            ((uint64_t)!!a->noise << 8) | ((uint64_t)!!a->secondary << 9) |
            ((uint64_t)!!a->signal1 << 10) | ((uint64_t)!!a->signal2 << 11) |
            ((uint64_t)!!a->type << 12) | ((uint64_t)!!a->subtype << 13) |
            ((uint64_t)!!a->phy << 14) | ((uint64_t)!!a->rate << 15) |
            ((uint64_t)(a->beacon_interval && !bi_100) << 16) |
            ((uint64_t)!!a->capabilities << 17) |
            ((uint64_t)(a->group_cipher && !gc_eq_pw) << 18) |
            ((uint64_t)(a->pairwise && !pw_eq_c0) << 19) |
            ((uint64_t)(a->akm && !akm_eq_a0) << 20) |
            ((uint64_t)!!a->pair_count << 21) | ((uint64_t)!!a->akm_count << 22) |
            ((uint64_t)!!a->ssid_len << 23) | ((uint64_t)!!a->rates_len << 24) |
            ((uint64_t)ctry_nz << 25) | ((uint64_t)!!a->vendor_len << 26);
        cw_uvar(&w, pm);

        if (a->has_src) cw_bytes(&w, a->src, 6);
        if (a->has_dst && !dst_is_bcast) cw_bytes(&w, a->dst, 6);
        if (a->has_bssid && !src_eq_bssid) cw_bytes(&w, a->bssid, 6);

        if (pm & (1ULL << 0)) cw_uvar(&w, a->utilization);
        if (pm & (1ULL << 1)) cw_uvar(&w, a->primary);
        if (pm & (1ULL << 2)) cw_uvar(&w, a->center0);
        if (pm & (1ULL << 3)) cw_uvar(&w, a->center1);
        if (pm & (1ULL << 4)) cw_uvar(&w, a->width_mhz);
        if (pm & (1ULL << 5)) cw_uvar(&w, a->multiple_bssid);
        if (pm & (1ULL << 6)) cw_uvar(&w, a->stations);
        if (pm & (1ULL << 7)) cw_uvar(&w, a->admission);
        if (pm & (1ULL << 8)) cw_svar(&w, a->noise);
        if (pm & (1ULL << 9)) cw_uvar(&w, a->secondary);
        if (pm & (1ULL << 10)) cw_uvar(&w, a->signal1);
        if (pm & (1ULL << 11)) cw_uvar(&w, a->signal2);
        if (pm & (1ULL << 12)) cw_uvar(&w, a->type);
        if (pm & (1ULL << 13)) cw_uvar(&w, a->subtype);
        if (pm & (1ULL << 14)) cw_uvar(&w, a->phy);
        if (pm & (1ULL << 15)) cw_uvar(&w, a->rate);
        if (pm & (1ULL << 16)) cw_uvar(&w, a->beacon_interval);
        if (pm & (1ULL << 17)) cw_uvar(&w, a->capabilities);
        if (pm & (1ULL << 18)) cw_suite(&w, a->group_cipher);
        if (pm & (1ULL << 19)) cw_suite(&w, a->pairwise);
        if (pm & (1ULL << 20)) cw_suite(&w, a->akm);
        if (pm & (1ULL << 21)) {
            cw_uvar(&w, a->pair_count);
            for (unsigned i = 0; i < a->pair_count; i++)
                cw_suite(&w, a->ciphers[i]);
        }
        if (pm & (1ULL << 22)) {
            cw_uvar(&w, a->akm_count);
            for (unsigned i = 0; i < a->akm_count; i++)
                cw_suite(&w, a->akms[i]);
        }
        if (pm & (1ULL << 23)) {
            cw_uvar(&w, a->ssid_len);
            cw_bytes(&w, a->ssid, a->ssid_len);
        }
        if (pm & (1ULL << 24)) {
            cw_uvar(&w, a->rates_len);
            cw_bytes(&w, a->rates, a->rates_len);
        }
        if (pm & (1ULL << 25))
            cw_bytes(&w, a->country, 3);
        if (pm & (1ULL << 26)) {
            cw_uvar(&w, a->vendor_len);
            cw_bytes(&w, a->vendor, a->vendor_len);
        }
        break;
    }
    case OBS_CSI: {
        if (e->csi.size > CSI_MAX || (e->csi.size % 2) || (!e->csi.raw && e->csi.size))
            return 0;
        cw_bytes(&w, e->csi.src, 6);
        uint8_t bf = (uint8_t)((!!e->csi.first_word_invalid) | (!!e->csi.raw << 1) |
                               (!!e->csi.summary << 2) | (!!e->csi.phy << 3) |
                               (!!e->csi.rate << 4) | (!!e->csi.sum_squares << 5) |
                               (!!e->csi.size << 6) | (!!e->csi.size << 7));
        cw_byte(&w, bf);
        if (e->csi.phy) cw_byte(&w, e->csi.phy);
        if (e->csi.rate) cw_byte(&w, e->csi.rate);
        if (e->csi.sum_squares) cw_uvar(&w, e->csi.sum_squares);
        if (e->csi.size) {
            cw_uvar(&w, e->csi.size);
            unsigned half = e->csi.size / 2;
            uint8_t pi = 0, pq = 0;
            for (unsigned k = 0; k < half; k++) {
                uint8_t ci = (uint8_t)e->csi.iq[2 * k];
                cw_byte(&w, (uint8_t)(ci - pi));
                pi = ci;
            }
            for (unsigned k = 0; k < half; k++) {
                uint8_t cq = (uint8_t)e->csi.iq[2 * k + 1];
                cw_byte(&w, (uint8_t)(cq - pq));
                pq = cq;
            }
        }
        break;
    }
    case OBS_BLE: {
        const ble_obs_t *a = &e->ble;
        if (a->name_len > 64 || a->manufacturer_len > 64 || a->service_len > 64 ||
            a->uuid_count > 8 || a->service_count > 4)
            return 0;
        for (unsigned i = 0; i < a->uuid_count; i++)
            if (a->uuid_size[i] > 16)
                return 0;
        for (unsigned i = 0; i < a->service_count; i++)
            if (a->service_sizes[i] > 64)
                return 0;
        cw_bytes(&w, a->addr, 6);
        bool last_eq_ts = a->last_us == m->timestamp_us;
        bool sid_ff = a->sid == 0xFF;
        uint64_t bf = ((uint64_t)!!a->extended << 0) | ((uint64_t)!!a->response << 1) |
                      ((uint64_t)!!a->complete_name << 2) | ((uint64_t)!!a->has_flags << 3) |
                      ((uint64_t)!!a->has_tx << 4) | ((uint64_t)!!a->has_company << 5) |
                      ((uint64_t)!!a->truncated << 6) | ((uint64_t)!!a->changed << 7) |
                      ((uint64_t)last_eq_ts << 8) | ((uint64_t)sid_ff << 9);
        cw_uvar(&w, bf);
        uint64_t pm =
            ((uint64_t)!!a->addr_type << 0) | ((uint64_t)!!a->props << 1) |
            ((uint64_t)(a->sid && !sid_ff) << 2) | ((uint64_t)!!a->status << 3) |
            ((uint64_t)!!a->adv_type << 4) | ((uint64_t)!!a->flags << 5) |
            ((uint64_t)!!a->tx << 6) | ((uint64_t)!!a->company << 7) |
            ((uint64_t)!!a->primary_phy << 8) | ((uint64_t)!!a->secondary_phy << 9) |
            ((uint64_t)!!a->appearances << 10) | ((uint64_t)!!a->min << 11) |
            ((uint64_t)!!a->max << 12) | ((uint64_t)(a->first_us != 0) << 13) |
            ((uint64_t)(a->last_us != 0 && !last_eq_ts) << 14) |
            ((uint64_t)(a->rssi_sum != 0) << 15) | ((uint64_t)!!a->name_len << 16) |
            ((uint64_t)!!a->manufacturer_len << 17) | ((uint64_t)!!a->service_len << 18) |
            ((uint64_t)!!a->uuid_count << 19) | ((uint64_t)!!a->service_count << 20);
        cw_uvar(&w, pm);
        if (pm & (1ULL << 0)) cw_uvar(&w, a->addr_type);
        if (pm & (1ULL << 1)) cw_uvar(&w, a->props);
        if (pm & (1ULL << 2)) cw_uvar(&w, a->sid);
        if (pm & (1ULL << 3)) cw_uvar(&w, a->status);
        if (pm & (1ULL << 4)) cw_uvar(&w, a->adv_type);
        if (pm & (1ULL << 5)) cw_uvar(&w, a->flags);
        if (pm & (1ULL << 6)) cw_svar(&w, a->tx);
        if (pm & (1ULL << 7)) cw_uvar(&w, a->company);
        if (pm & (1ULL << 8)) cw_uvar(&w, a->primary_phy);
        if (pm & (1ULL << 9)) cw_uvar(&w, a->secondary_phy);
        if (pm & (1ULL << 10)) cw_uvar(&w, a->appearances);
        if (pm & (1ULL << 11)) cw_svar(&w, a->min);
        if (pm & (1ULL << 12)) cw_svar(&w, a->max);
        if (pm & (1ULL << 13)) cw_svar(&w, i64_sub(m->timestamp_us, a->first_us));
        if (pm & (1ULL << 14)) cw_svar(&w, i64_sub(m->timestamp_us, a->last_us));
        if (pm & (1ULL << 15)) {
            int64_t mid = ((int64_t)a->min + (int64_t)a->max) / 2;
            int64_t pred = (int64_t)((uint64_t)a->appearances * (uint64_t)mid);
            cw_svar(&w, i64_sub(a->rssi_sum, pred));
        }
        if (pm & (1ULL << 16)) {
            cw_uvar(&w, a->name_len);
            cw_bytes(&w, a->name, a->name_len);
        }
        if (pm & (1ULL << 17)) {
            cw_uvar(&w, a->manufacturer_len);
            cw_bytes(&w, a->manufacturer, a->manufacturer_len);
        }
        if (pm & (1ULL << 18)) {
            cw_uvar(&w, a->service_len);
            cw_bytes(&w, a->service, a->service_len);
        }
        if (pm & (1ULL << 19)) {
            cw_uvar(&w, a->uuid_count);
            for (unsigned i = 0; i < a->uuid_count; i++) {
                cw_uvar(&w, a->uuid_size[i]);
                cw_bytes(&w, a->uuid[i], a->uuid_size[i]);
            }
        }
        if (pm & (1ULL << 20)) {
            cw_uvar(&w, a->service_count);
            for (unsigned i = 0; i < a->service_count; i++) {
                cw_uvar(&w, a->service_sizes[i]);
                cw_bytes(&w, a->services[i], a->service_sizes[i]);
            }
        }
        break;
    }
    case OBS_154: {
        const mac_obs_t *a = &e->mac;
        uint8_t bf = (uint8_t)((!!a->has_seq) | (!!a->has_src_pan << 1) |
                               (!!a->has_dst_pan << 2) | (!!a->security << 3) |
                               (!!a->ack << 4) | (!!a->compressed << 5));
        cw_byte(&w, bf);
        unsigned slen = 8, dlen = 8;
        while (slen && !a->src[slen - 1]) slen--;
        while (dlen && !a->dst[dlen - 1]) dlen--;
        uint64_t pm = ((uint64_t)!!a->type << 0) | ((uint64_t)!!a->version << 1) |
                      ((uint64_t)!!a->seq << 2) | ((uint64_t)!!a->src_mode << 3) |
                      ((uint64_t)!!a->dst_mode << 4) | ((uint64_t)!!a->lqi << 5) |
                      ((uint64_t)!!a->security_control << 6) | ((uint64_t)!!a->src_pan << 7) |
                      ((uint64_t)!!a->dst_pan << 8) | ((uint64_t)(slen > 0) << 9) |
                      ((uint64_t)(dlen > 0) << 10);
        cw_uvar(&w, pm);
        if (pm & (1ULL << 0)) cw_uvar(&w, a->type);
        if (pm & (1ULL << 1)) cw_uvar(&w, a->version);
        if (pm & (1ULL << 2)) cw_uvar(&w, a->seq);
        if (pm & (1ULL << 3)) cw_uvar(&w, a->src_mode);
        if (pm & (1ULL << 4)) cw_uvar(&w, a->dst_mode);
        if (pm & (1ULL << 5)) cw_uvar(&w, a->lqi);
        if (pm & (1ULL << 6)) cw_uvar(&w, a->security_control);
        if (pm & (1ULL << 7)) cw_uvar(&w, a->src_pan);
        if (pm & (1ULL << 8)) cw_uvar(&w, a->dst_pan);
        if (pm & (1ULL << 9)) {
            cw_byte(&w, (uint8_t)slen);
            cw_bytes(&w, a->src, slen);
        }
        if (pm & (1ULL << 10)) {
            cw_byte(&w, (uint8_t)dlen);
            cw_bytes(&w, a->dst, dlen);
        }
        break;
    }
    case OBS_ED:
        cw_byte(&w, (uint8_t)e->dbm);
        break;
    case OBS_STATE:
        cw_byte(&w, (uint8_t)e->state.phase);
        cw_byte(&w, (uint8_t)e->state.owner);
        cw_svar(&w, e->state.error);
        break;
    case OBS_STATS: {
        const monitor_stats_t *a = &e->stats;
        bool to_eq_ts = a->to_us == m->timestamp_us;
        uint64_t hm = ((uint64_t)!!a->incomplete << 0) | ((uint64_t)!!a->mask << 1) |
                      ((uint64_t)!!a->phase << 2) | ((uint64_t)!!a->unassigned << 3) |
                      ((uint64_t)!!a->stale_callbacks << 4) |
                      ((uint64_t)(a->unique_bssid != 0xFFFFFFFFu) << 5) |
                      ((uint64_t)(a->unique_ssid != 0xFFFFFFFFu) << 6) |
                      ((uint64_t)!!a->overflow << 7) | ((uint64_t)to_eq_ts << 8);
        cw_uvar(&w, hm);
        if (!to_eq_ts)
            cw_svar(&w, i64_sub(m->timestamp_us, a->to_us));
        cw_svar(&w, i64_sub(a->to_us, a->from_us));
        if (a->mask) cw_byte(&w, a->mask);
        if (a->phase) cw_byte(&w, a->phase);
        if (a->unassigned) cw_uvar(&w, a->unassigned);
        if (a->stale_callbacks) cw_uvar(&w, a->stale_callbacks);
        if (a->unique_bssid != 0xFFFFFFFFu) cw_uvar(&w, a->unique_bssid);
        if (a->unique_ssid != 0xFFFFFFFFu) cw_uvar(&w, a->unique_ssid);
        if (a->overflow) cw_uvar(&w, a->overflow);

        uint8_t rm = 0;
        for (unsigned i = 0; i < 5; i++) {
            const monitor_counts_t *b = &a->counts[i];
            if (a->listening_us[i] || b->fragments || b->received || b->parsed || b->invalid ||
                b->filtered || b->duplicates || b->dropped || b->allocation_failures ||
                b->accepted || b->last_us || b->sum || b->min || b->max)
                rm |= (uint8_t)(1u << i);
        }
        cw_byte(&w, rm);
        for (unsigned i = 0; i < 5; i++) {
            if (!(rm & (1u << i)))
                continue;
            const monitor_counts_t *b = &a->counts[i];
            bool p_eq_r = b->parsed == b->received;
            bool a_eq_p = b->accepted == b->parsed;
            uint64_t fm =
                ((uint64_t)!!a->listening_us[i] << 0) | ((uint64_t)!!b->fragments << 1) |
                ((uint64_t)!!b->received << 2) | ((uint64_t)(b->parsed && !p_eq_r) << 3) |
                ((uint64_t)!!b->invalid << 4) | ((uint64_t)!!b->filtered << 5) |
                ((uint64_t)!!b->duplicates << 6) | ((uint64_t)!!b->dropped << 7) |
                ((uint64_t)!!b->allocation_failures << 8) |
                ((uint64_t)(b->accepted && !a_eq_p) << 9) | ((uint64_t)(b->last_us != 0) << 10) |
                ((uint64_t)(b->sum != 0) << 11) | ((uint64_t)!!b->min << 12) |
                ((uint64_t)!!b->max << 13) | ((uint64_t)p_eq_r << 14) | ((uint64_t)a_eq_p << 15);
            cw_uvar(&w, fm);
            if (fm & (1ULL << 0)) cw_uvar(&w, a->listening_us[i]);
            if (fm & (1ULL << 1)) cw_uvar(&w, b->fragments);
            if (fm & (1ULL << 2)) cw_uvar(&w, b->received);
            if (fm & (1ULL << 3)) cw_uvar(&w, b->parsed);
            if (fm & (1ULL << 4)) cw_uvar(&w, b->invalid);
            if (fm & (1ULL << 5)) cw_uvar(&w, b->filtered);
            if (fm & (1ULL << 6)) cw_uvar(&w, b->duplicates);
            if (fm & (1ULL << 7)) cw_uvar(&w, b->dropped);
            if (fm & (1ULL << 8)) cw_uvar(&w, b->allocation_failures);
            if (fm & (1ULL << 9)) cw_uvar(&w, b->accepted);
            if (fm & (1ULL << 10)) cw_svar(&w, i64_sub(a->to_us, b->last_us));
            if (fm & (1ULL << 11)) {
                int64_t mid = ((int64_t)b->min + (int64_t)b->max) / 2;
                int64_t pred = (int64_t)((uint64_t)b->received * (uint64_t)mid);
                cw_svar(&w, i64_sub(b->sum, pred));
            }
            if (fm & (1ULL << 12)) cw_byte(&w, (uint8_t)b->min);
            if (fm & (1ULL << 13)) cw_byte(&w, (uint8_t)b->max);
        }
        uint8_t tm = (uint8_t)((!!a->wifi_type[0]) | (!!a->wifi_type[1] << 1) |
                               (!!a->wifi_type[2] << 2));
        cw_byte(&w, tm);
        for (unsigned i = 0; i < 3; i++)
            if (a->wifi_type[i])
                cw_uvar(&w, a->wifi_type[i]);
        cw_sparse_u32(&w, a->wifi_channel, 178);
        uint32_t em = 0;
        for (unsigned i = 0; i < 16; i++)
            if (energy_nz(&a->ed[i]))
                em |= 1u << i;
        cw_uvar(&w, em);
        for (unsigned i = 0; i < 16; i++)
            if (em & (1u << i))
                cw_energy(&w, &a->ed[i]);
        break;
    }
    case OBS_CHANNEL: {
        const monitor_channel_stats_t *a = &e->channel_stats;
        if (a->state > SAMPLE_INCOMPLETE || a->protocol >= RF_COUNT || a->channel != e->channel)
            return 0;
        bool to_eq_ts = a->to_us == m->timestamp_us;
        bool est_eq_b = a->estimated_bytes == a->bytes;
        bool est_eq_f = a->estimated == a->frames;
        bool suc_eq_v = a->successes == a->visits;
        uint64_t bf = ((uint64_t)(a->protocol & 7)) | ((uint64_t)(a->state & 7) << 3) |
                      ((uint64_t)!!a->incomplete << 6) | ((uint64_t)!!a->unavailable << 7) |
                      ((uint64_t)to_eq_ts << 8) | ((uint64_t)est_eq_b << 9) |
                      ((uint64_t)est_eq_f << 10) | ((uint64_t)suc_eq_v << 11);
        cw_uvar(&w, bf);
        if (!to_eq_ts)
            cw_svar(&w, i64_sub(m->timestamp_us, a->to_us));
        cw_svar(&w, i64_sub(a->to_us, a->from_us));

        uint64_t pm =
            ((uint64_t)!!a->band << 0) | ((uint64_t)!!a->scope << 1) |
            ((uint64_t)!!a->histogram_db << 2) | ((uint64_t)(a->last_success_us != 0) << 3) |
            ((uint64_t)(a->unique_bssid != 0xFFFFFFFFu) << 4) |
            ((uint64_t)(a->estimated_bytes && !est_eq_b) << 5) |
            ((uint64_t)!!a->unknown_bytes << 6) | ((uint64_t)!!a->uncertain_us << 7) |
            ((uint64_t)!!a->planned_us << 8) | ((uint64_t)!!a->listen_us << 9) |
            ((uint64_t)!!a->wait_us << 10) | ((uint64_t)!!a->bytes << 11) |
            ((uint64_t)!!a->airtime_us << 12) | ((uint64_t)!!a->visits << 13) |
            ((uint64_t)(a->successes && !suc_eq_v) << 14) | ((uint64_t)!!a->failures << 15) |
            ((uint64_t)!!a->frames << 16) | ((uint64_t)!!a->invalid << 17) |
            ((uint64_t)!!a->filtered << 18) | ((uint64_t)!!a->duplicates << 19) |
            ((uint64_t)!!a->dropped << 20) | ((uint64_t)!!a->retries << 21) |
            ((uint64_t)(a->estimated && !est_eq_f) << 22) | ((uint64_t)!!a->unknown << 23);
        cw_uvar(&w, pm);
        if (pm & (1ULL << 0)) cw_byte(&w, a->band);
        if (pm & (1ULL << 1)) cw_byte(&w, a->scope);
        if (pm & (1ULL << 2)) cw_byte(&w, a->histogram_db);
        if (pm & (1ULL << 3)) cw_svar(&w, i64_sub(a->to_us, a->last_success_us));
        if (pm & (1ULL << 4)) cw_uvar(&w, a->unique_bssid);
        if (pm & (1ULL << 5)) cw_uvar(&w, a->estimated_bytes);
        if (pm & (1ULL << 6)) cw_uvar(&w, a->unknown_bytes);
        if (pm & (1ULL << 7)) cw_uvar(&w, a->uncertain_us);
        if (pm & (1ULL << 8)) cw_uvar(&w, a->planned_us);
        if (pm & (1ULL << 9)) cw_uvar(&w, a->listen_us);
        if (pm & (1ULL << 10)) cw_uvar(&w, a->wait_us);
        if (pm & (1ULL << 11)) cw_uvar(&w, a->bytes);
        if (pm & (1ULL << 12)) cw_uvar(&w, a->airtime_us);
        if (pm & (1ULL << 13)) cw_uvar(&w, a->visits);
        if (pm & (1ULL << 14)) cw_uvar(&w, a->successes);
        if (pm & (1ULL << 15)) cw_uvar(&w, a->failures);
        if (pm & (1ULL << 16)) cw_uvar(&w, a->frames);
        if (pm & (1ULL << 17)) cw_uvar(&w, a->invalid);
        if (pm & (1ULL << 18)) cw_uvar(&w, a->filtered);
        if (pm & (1ULL << 19)) cw_uvar(&w, a->duplicates);
        if (pm & (1ULL << 20)) cw_uvar(&w, a->dropped);
        if (pm & (1ULL << 21)) cw_uvar(&w, a->retries);
        if (pm & (1ULL << 22)) cw_uvar(&w, a->estimated);
        if (pm & (1ULL << 23)) cw_uvar(&w, a->unknown);

        uint32_t flat[120];
        memcpy(flat, a->types, 8 * sizeof(uint32_t));
        memcpy(flat + 8, a->subtypes[0], 16 * sizeof(uint32_t));
        memcpy(flat + 24, a->subtypes[1], 16 * sizeof(uint32_t));
        memcpy(flat + 40, a->subtypes[2], 16 * sizeof(uint32_t));
        memcpy(flat + 56, a->histogram, 16 * sizeof(uint32_t));
        memcpy(flat + 72, a->phy, 16 * sizeof(uint32_t));
        memcpy(flat + 88, a->rates, 32 * sizeof(uint32_t));
        cw_sparse_u32(&w, flat, 120);

        const energy_stats_t *es[6] = {&a->rssi,      &a->noise, &a->bss_load,
                                       &a->bss_by_ap, &a->lqi,   &a->ed};
        uint64_t em = 0;
        for (unsigned i = 0; i < 6; i++)
            if (energy_nz(es[i]))
                em |= 1ULL << i;
        float ms[5] = {a->coverage, a->frames_s, a->bytes_s, a->airtime_fraction,
                       a->estimate_coverage};
        uint32_t mbits[5] = {0};
        uint8_t mcode[5];
        for (unsigned i = 0; i < 5; i++) {
            mcode[i] = float_code(ms[i], &mbits[i]);
            em |= (uint64_t)mcode[i] << (6 + 2 * i);
        }
        cw_uvar(&w, em);
        for (unsigned i = 0; i < 6; i++)
            if (em & (1ULL << i))
                cw_energy(&w, es[i]);
        for (unsigned i = 0; i < 5; i++)
            if (mcode[i] == 3)
                cw_fixed(&w, mbits[i], 4);
        break;
    }
    default:
        return 0;
    }
    return w.err ? 0 : w.pos;
}

bool h_cfe_decode(const uint8_t *src, unsigned len, uint8_t type, history_record_t *rec)
{
    return h_delta_decode(src, len, type, rec, NULL);
}

bool h_delta_decode(const uint8_t *src, unsigned len, uint8_t type, history_record_t *rec,
                    h_predict_t *pred)
{
    if (!src || !len || type >= STORAGE_TYPES || !rec)
        return false;
    cfe_r_t rd = {.p = src, .len = len};
    monitor_event_t *e = &rec->event;
    probe_record_meta_t *m = &e->meta;
    m->type = type;
    m->schema = type < OBS_COUNT ? 3 : 1;

    uint64_t f = cr_uvar(&rd);
    if (rd.err || (f >> 26))
        return false;
    e->detail = (uint8_t)(f & 3);
    e->partial = (f >> 2) & 1;
    e->attribution_uncertain = (f >> 3) & 1;
    m->wall_time_valid = (f >> 4) & 1;
    rec->rolled = (f >> 5) & 1;
    rec->pending = (f >> 6) & 1;
    unsigned bmode = (unsigned)((f >> 7) & 3);
    unsigned wmode = (unsigned)((f >> 20) & 3);
    if (bmode > 2 || wmode > 2)
        return false;

    m->timestamp_us = cr_svar(&rd);
    if (pred) {
        if (bmode)
            return false;
        m->boot_id = pred->boot;
        m->timestamp_us = i64_add(i64_add(pred->timestamp, pred->interval), m->timestamp_us);
    }
    if (m->wall_time_valid)
        m->wall_us = (int64_t)cr_fixed(&rd, 8);
    if (bmode == 1)
        m->boot_id = cr_uvar(&rd);
    else if (bmode == 2)
        m->boot_id = cr_fixed(&rd, 8);
    if (f & (1ULL << 9)) m->session = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    if (f & (1ULL << 10)) m->revision = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    if (f & (1ULL << 11)) e->sequence = cr_uvar(&rd);
    if (f & (1ULL << 12)) e->window_id = cr_uvar(&rd);
    if (pred) {
        if (f & (1ULL << 11)) e->sequence += pred->sequence;
        if (f & (1ULL << 12)) e->window_id += pred->window;
        advance(pred, e);
    }
    if (f & (1ULL << 13)) e->capture_id = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    if (f & (1ULL << 14)) e->delivery_window = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    if (f & (1ULL << 15)) {
        uint8_t bm = cr_byte(&rd);
        if (bm & ~0x3Fu)
            return false;
        if (bm & 1) e->dumped = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (bm & 2) e->copied = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (bm & 4) e->payload_bytes = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (bm & 8) e->batch_index = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (bm & 16) e->batch_count = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (bm & 32) e->generated = (uint16_t)cr_bounded(&rd, UINT16_MAX);
    }
    if (f & (1ULL << 16)) e->length = (uint16_t)cr_bounded(&rd, UINT16_MAX);
    if (f & (1ULL << 17)) e->channel = cr_byte(&rd);
    e->rssi = (f & (1ULL << 18)) ? (int8_t)cr_byte(&rd) : 127;
    if (f & (1ULL << 19)) rec->reader = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    rec->windows = wmode == 0 ? 0 : (wmode == 1 ? 1 : (uint32_t)cr_bounded(&rd, UINT32_MAX));
    if (f & (1ULL << 22)) {
        rec->delivery_missing = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        rec->storage_missing = (uint32_t)cr_bounded(&rd, UINT32_MAX);
    }
    rec->first_window = (f & (1ULL << 23))
                            ? (uint64_t)i64_add((int64_t)e->window_id, cr_svar(&rd))
                            : e->window_id;
    rec->first_sequence = (f & (1ULL << 24))
                              ? (uint64_t)i64_add((int64_t)e->sequence, cr_svar(&rd))
                              : e->sequence;
    if (f & (1ULL << 25)) rec->token = cr_uvar(&rd);

    if (rd.err || e->channel > 177)
        return false;

    if (type >= OBS_COUNT || rec->rolled) {
        uint8_t sm = cr_byte(&rd);
        if (rd.err || (sm & ~0x0Fu))
            return false;
        if (sm & 1) rec->reason = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (sm & 2) rec->subject = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (sm & 4) rec->value = cr_uvar(&rd);
        if (sm & 8) rec->end = cr_uvar(&rd);
    }

    if (!e->detail) {
        if (type >= OBS_STATS && type < OBS_COUNT)
            return false;
        return !rd.err && rd.pos == rd.len;
    }

    switch (type) {
    case OBS_WIFI:
    case OBS_AP: {
        wifi_obs_t *a = &e->wifi;
        uint64_t bf = cr_uvar(&rd);
        uint64_t pm = cr_uvar(&rd);
        if (rd.err || (bf >> 31) || (pm >> 27))
            return false;
        a->retry = (bf >> 0) & 1;
        a->truncated = (bf >> 1) & 1;
        a->has_load = (bf >> 2) & 1;
        a->ht = (bf >> 3) & 1;
        a->vht = (bf >> 4) & 1;
        a->he = (bf >> 5) & 1;
        a->ht_op = (bf >> 6) & 1;
        a->vht_op = (bf >> 7) & 1;
        a->he_op = (bf >> 8) & 1;
        a->cap40 = (bf >> 9) & 1;
        a->cap80 = (bf >> 10) & 1;
        a->cap160 = (bf >> 11) & 1;
        a->wpa = (bf >> 12) & 1;
        a->sae = (bf >> 13) & 1;
        a->owe = (bf >> 14) & 1;
        a->pmf = (bf >> 15) & 1;
        a->pmf_required = (bf >> 16) & 1;
        a->suites_clipped = (bf >> 17) & 1;
        a->has_src = (bf >> 18) & 1;
        a->has_dst = (bf >> 19) & 1;
        a->has_bssid = (bf >> 20) & 1;
        a->has_ssid = (bf >> 21) & 1;
        a->hidden = (bf >> 22) & 1;
        a->rsn = (bf >> 23) & 1;
        a->privacy = (bf >> 24) & 1;
        bool src_eq_bssid = (bf >> 25) & 1;
        bool dst_is_bcast = (bf >> 26) & 1;
        bool bi_100 = (bf >> 27) & 1;
        bool pw_eq_c0 = (bf >> 28) & 1;
        bool gc_eq_pw = (bf >> 29) & 1;
        bool akm_eq_a0 = (bf >> 30) & 1;

        if (a->has_src) cr_bytes(&rd, a->src, 6);
        if (a->has_dst) {
            if (dst_is_bcast)
                memset(a->dst, 0xFF, 6);
            else
                cr_bytes(&rd, a->dst, 6);
        }
        if (a->has_bssid) {
            if (src_eq_bssid)
                memcpy(a->bssid, a->src, 6);
            else
                cr_bytes(&rd, a->bssid, 6);
        }

        if (pm & (1ULL << 0)) a->utilization = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 1)) a->primary = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 2)) a->center0 = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 3)) a->center1 = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 4)) a->width_mhz = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 5)) a->multiple_bssid = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 6)) a->stations = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 7)) a->admission = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 8)) a->noise = (int8_t)cr_signed(&rd, INT8_MAX);
        if (pm & (1ULL << 9)) a->secondary = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 10)) a->signal1 = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 11)) a->signal2 = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 12)) a->type = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 13)) a->subtype = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 14)) a->phy = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 15)) a->rate = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 16))
            a->beacon_interval = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        else if (bi_100)
            a->beacon_interval = 100;
        if (pm & (1ULL << 17)) a->capabilities = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 18)) a->group_cipher = cr_suite(&rd);
        if (pm & (1ULL << 19)) a->pairwise = cr_suite(&rd);
        if (pm & (1ULL << 20)) a->akm = cr_suite(&rd);
        if (pm & (1ULL << 21)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 8)
                return false;
            a->pair_count = (uint8_t)n;
            for (unsigned i = 0; i < n; i++)
                a->ciphers[i] = cr_suite(&rd);
        }
        if (pm & (1ULL << 22)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 8)
                return false;
            a->akm_count = (uint8_t)n;
            for (unsigned i = 0; i < n; i++)
                a->akms[i] = cr_suite(&rd);
        }
        if (pw_eq_c0) {
            if (!a->pair_count)
                return false;
            a->pairwise = a->ciphers[0];
        }
        if (gc_eq_pw)
            a->group_cipher = a->pairwise;
        if (akm_eq_a0) {
            if (!a->akm_count)
                return false;
            a->akm = a->akms[0];
        }
        if (pm & (1ULL << 23)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 32)
                return false;
            a->ssid_len = (uint8_t)n;
            cr_bytes(&rd, a->ssid, (unsigned)n);
        }
        if (pm & (1ULL << 24)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 32)
                return false;
            a->rates_len = (uint8_t)n;
            cr_bytes(&rd, a->rates, (unsigned)n);
        }
        if (pm & (1ULL << 25))
            cr_bytes(&rd, a->country, 3);
        if (pm & (1ULL << 26)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 16)
                return false;
            a->vendor_len = (uint8_t)n;
            cr_bytes(&rd, a->vendor, (unsigned)n);
        }
        break;
    }
    case OBS_CSI: {
        cr_bytes(&rd, e->csi.src, 6);
        uint8_t bf = cr_byte(&rd);
        if (rd.err)
            return false;
        e->csi.first_word_invalid = (bf >> 0) & 1;
        e->csi.raw = (bf >> 1) & 1;
        e->csi.summary = (bf >> 2) & 1;
        if (bf & (1u << 3)) e->csi.phy = cr_byte(&rd);
        if (bf & (1u << 4)) e->csi.rate = cr_byte(&rd);
        if (bf & (1u << 5)) e->csi.sum_squares = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (bf & (1u << 6)) {
            uint64_t sz = cr_uvar(&rd);
            if (rd.err || sz > CSI_MAX || (sz % 2) || (!e->csi.raw && sz))
                return false;
            e->csi.size = (uint16_t)sz;
            if (bf & (1u << 7)) {
                unsigned half = (unsigned)sz / 2;
                uint8_t pi = 0, pq = 0;
                for (unsigned k = 0; k < half; k++) {
                    pi = (uint8_t)(pi + cr_byte(&rd));
                    e->csi.iq[2 * k] = (int8_t)pi;
                }
                for (unsigned k = 0; k < half; k++) {
                    pq = (uint8_t)(pq + cr_byte(&rd));
                    e->csi.iq[2 * k + 1] = (int8_t)pq;
                }
            } else {
                cr_bytes(&rd, e->csi.iq, (unsigned)sz);
            }
        }
        break;
    }
    case OBS_BLE: {
        ble_obs_t *a = &e->ble;
        cr_bytes(&rd, a->addr, 6);
        uint64_t bf = cr_uvar(&rd);
        uint64_t pm = cr_uvar(&rd);
        if (rd.err || (bf >> 10) || (pm >> 21))
            return false;
        a->extended = (bf >> 0) & 1;
        a->response = (bf >> 1) & 1;
        a->complete_name = (bf >> 2) & 1;
        a->has_flags = (bf >> 3) & 1;
        a->has_tx = (bf >> 4) & 1;
        a->has_company = (bf >> 5) & 1;
        a->truncated = (bf >> 6) & 1;
        a->changed = (bf >> 7) & 1;
        bool last_eq_ts = (bf >> 8) & 1;
        bool sid_ff = (bf >> 9) & 1;

        if (pm & (1ULL << 0)) a->addr_type = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 1)) a->props = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 2))
            a->sid = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        else if (sid_ff)
            a->sid = 0xFF;
        if (pm & (1ULL << 3)) a->status = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 4)) a->adv_type = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 5)) a->flags = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 6)) a->tx = (int8_t)cr_signed(&rd, INT8_MAX);
        if (pm & (1ULL << 7)) a->company = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 8)) a->primary_phy = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 9)) a->secondary_phy = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 10)) a->appearances = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 11)) a->min = (int8_t)cr_signed(&rd, INT8_MAX);
        if (pm & (1ULL << 12)) a->max = (int8_t)cr_signed(&rd, INT8_MAX);
        if (pm & (1ULL << 13)) a->first_us = i64_sub(m->timestamp_us, cr_svar(&rd));
        if (pm & (1ULL << 14))
            a->last_us = i64_sub(m->timestamp_us, cr_svar(&rd));
        else if (last_eq_ts)
            a->last_us = m->timestamp_us;
        if (pm & (1ULL << 15)) {
            int64_t mid = ((int64_t)a->min + (int64_t)a->max) / 2;
            int64_t pred = (int64_t)((uint64_t)a->appearances * (uint64_t)mid);
            a->rssi_sum = i64_add(pred, cr_svar(&rd));
        }
        if (pm & (1ULL << 16)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 64)
                return false;
            a->name_len = (uint8_t)n;
            cr_bytes(&rd, a->name, (unsigned)n);
        }
        if (pm & (1ULL << 17)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 64)
                return false;
            a->manufacturer_len = (uint8_t)n;
            cr_bytes(&rd, a->manufacturer, (unsigned)n);
        }
        if (pm & (1ULL << 18)) {
            uint64_t n = cr_uvar(&rd);
            if (rd.err || n > 64)
                return false;
            a->service_len = (uint8_t)n;
            cr_bytes(&rd, a->service, (unsigned)n);
        }
        if (pm & (1ULL << 19)) {
            uint64_t cnt = cr_uvar(&rd);
            if (rd.err || cnt > 8)
                return false;
            a->uuid_count = (uint8_t)cnt;
            for (unsigned i = 0; i < cnt; i++) {
                uint64_t n = cr_uvar(&rd);
                if (rd.err || n > 16)
                    return false;
                a->uuid_size[i] = (uint8_t)n;
                cr_bytes(&rd, a->uuid[i], (unsigned)n);
            }
        }
        if (pm & (1ULL << 20)) {
            uint64_t cnt = cr_uvar(&rd);
            if (rd.err || cnt > 4)
                return false;
            a->service_count = (uint8_t)cnt;
            for (unsigned i = 0; i < cnt; i++) {
                uint64_t n = cr_uvar(&rd);
                if (rd.err || n > 64)
                    return false;
                a->service_sizes[i] = (uint8_t)n;
                cr_bytes(&rd, a->services[i], (unsigned)n);
            }
        }
        break;
    }
    case OBS_154: {
        mac_obs_t *a = &e->mac;
        uint8_t bf = cr_byte(&rd);
        uint64_t pm = cr_uvar(&rd);
        if (rd.err || (bf >> 6) || (pm >> 11))
            return false;
        a->has_seq = (bf >> 0) & 1;
        a->has_src_pan = (bf >> 1) & 1;
        a->has_dst_pan = (bf >> 2) & 1;
        a->security = (bf >> 3) & 1;
        a->ack = (bf >> 4) & 1;
        a->compressed = (bf >> 5) & 1;
        if (pm & (1ULL << 0)) a->type = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 1)) a->version = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 2)) a->seq = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 3)) a->src_mode = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 4)) a->dst_mode = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 5)) a->lqi = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 6)) a->security_control = (uint8_t)cr_bounded(&rd, UINT8_MAX);
        if (pm & (1ULL << 7)) a->src_pan = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 8)) a->dst_pan = (uint16_t)cr_bounded(&rd, UINT16_MAX);
        if (pm & (1ULL << 9)) {
            uint8_t n = cr_byte(&rd);
            if (rd.err || n > 8)
                return false;
            cr_bytes(&rd, a->src, n);
        }
        if (pm & (1ULL << 10)) {
            uint8_t n = cr_byte(&rd);
            if (rd.err || n > 8)
                return false;
            cr_bytes(&rd, a->dst, n);
        }
        break;
    }
    case OBS_ED:
        e->dbm = (int8_t)cr_byte(&rd);
        break;
    case OBS_STATE:
        e->state.phase = (monitor_phase_t)cr_byte(&rd);
        e->state.owner = (rf_id_t)cr_byte(&rd);
        e->state.error = (esp_err_t)cr_signed(&rd, INT32_MAX);
        break;
    case OBS_STATS: {
        monitor_stats_t *a = &e->stats;
        uint64_t hm = cr_uvar(&rd);
        if (rd.err || (hm >> 9))
            return false;
        a->incomplete = (hm >> 0) & 1;
        bool to_eq_ts = (hm >> 8) & 1;
        a->to_us = to_eq_ts ? m->timestamp_us : i64_sub(m->timestamp_us, cr_svar(&rd));
        a->from_us = i64_sub(a->to_us, cr_svar(&rd));
        if (hm & (1ULL << 1)) a->mask = cr_byte(&rd);
        if (hm & (1ULL << 2)) a->phase = cr_byte(&rd);
        if (hm & (1ULL << 3)) a->unassigned = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (hm & (1ULL << 4)) a->stale_callbacks = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        a->unique_bssid = (hm & (1ULL << 5)) ? (uint32_t)cr_bounded(&rd, UINT32_MAX) : 0xFFFFFFFFu;
        a->unique_ssid = (hm & (1ULL << 6)) ? (uint32_t)cr_bounded(&rd, UINT32_MAX) : 0xFFFFFFFFu;
        if (hm & (1ULL << 7)) a->overflow = (uint32_t)cr_bounded(&rd, UINT32_MAX);

        uint8_t rm = cr_byte(&rd);
        if (rd.err || (rm & ~0x1Fu))
            return false;
        for (unsigned i = 0; i < 5; i++) {
            if (!(rm & (1u << i)))
                continue;
            monitor_counts_t *b = &a->counts[i];
            uint64_t fm = cr_uvar(&rd);
            if (rd.err || (fm >> 16))
                return false;
            if (fm & (1ULL << 0)) a->listening_us[i] = cr_uvar(&rd);
            if (fm & (1ULL << 1)) b->fragments = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 2)) b->received = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 3))
                b->parsed = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            else if (fm & (1ULL << 14))
                b->parsed = b->received;
            if (fm & (1ULL << 4)) b->invalid = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 5)) b->filtered = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 6)) b->duplicates = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 7)) b->dropped = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 8)) b->allocation_failures = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            if (fm & (1ULL << 9))
                b->accepted = (uint32_t)cr_bounded(&rd, UINT32_MAX);
            else if (fm & (1ULL << 15))
                b->accepted = b->parsed;
            if (fm & (1ULL << 10)) b->last_us = i64_sub(a->to_us, cr_svar(&rd));
            int64_t sum_res = (fm & (1ULL << 11)) ? cr_svar(&rd) : 0;
            if (fm & (1ULL << 12)) b->min = (int8_t)cr_byte(&rd);
            if (fm & (1ULL << 13)) b->max = (int8_t)cr_byte(&rd);
            if (fm & (1ULL << 11)) {
                int64_t mid = ((int64_t)b->min + (int64_t)b->max) / 2;
                int64_t pred = (int64_t)((uint64_t)b->received * (uint64_t)mid);
                b->sum = i64_add(pred, sum_res);
            }
        }
        uint8_t tm = cr_byte(&rd);
        if (rd.err || (tm & ~7u))
            return false;
        for (unsigned i = 0; i < 3; i++)
            if (tm & (1u << i))
                a->wifi_type[i] = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        cr_sparse_u32(&rd, a->wifi_channel, 178);
        uint64_t em = cr_uvar(&rd);
        if (rd.err || (em >> 16))
            return false;
        for (unsigned i = 0; i < 16; i++)
            if (em & (1ULL << i))
                cr_energy(&rd, &a->ed[i]);
        break;
    }
    case OBS_CHANNEL: {
        monitor_channel_stats_t *a = &e->channel_stats;
        uint64_t bf = cr_uvar(&rd);
        if (rd.err || (bf >> 12))
            return false;
        a->protocol = (rf_id_t)(bf & 7);
        a->state = (sample_state_t)((bf >> 3) & 7);
        a->incomplete = (bf >> 6) & 1;
        a->unavailable = (bf >> 7) & 1;
        a->channel = e->channel;
        if (a->state > SAMPLE_INCOMPLETE || a->protocol >= RF_COUNT)
            return false;
        bool to_eq_ts = (bf >> 8) & 1;
        bool est_eq_b = (bf >> 9) & 1;
        bool est_eq_f = (bf >> 10) & 1;
        bool suc_eq_v = (bf >> 11) & 1;
        a->to_us = to_eq_ts ? m->timestamp_us : i64_sub(m->timestamp_us, cr_svar(&rd));
        a->from_us = i64_sub(a->to_us, cr_svar(&rd));

        uint64_t pm = cr_uvar(&rd);
        if (rd.err || (pm >> 24))
            return false;
        if (pm & (1ULL << 0)) a->band = cr_byte(&rd);
        if (pm & (1ULL << 1)) a->scope = cr_byte(&rd);
        if (pm & (1ULL << 2)) a->histogram_db = cr_byte(&rd);
        if (pm & (1ULL << 3)) a->last_success_us = i64_sub(a->to_us, cr_svar(&rd));
        a->unique_bssid = (pm & (1ULL << 4)) ? (uint32_t)cr_bounded(&rd, UINT32_MAX) : 0xFFFFFFFFu;
        if (pm & (1ULL << 5)) a->estimated_bytes = cr_uvar(&rd);
        if (pm & (1ULL << 6)) a->unknown_bytes = cr_uvar(&rd);
        if (pm & (1ULL << 7)) a->uncertain_us = cr_uvar(&rd);
        if (pm & (1ULL << 8)) a->planned_us = cr_uvar(&rd);
        if (pm & (1ULL << 9)) a->listen_us = cr_uvar(&rd);
        if (pm & (1ULL << 10)) a->wait_us = cr_uvar(&rd);
        if (pm & (1ULL << 11)) a->bytes = cr_uvar(&rd);
        if (est_eq_b) a->estimated_bytes = a->bytes;
        if (pm & (1ULL << 12)) a->airtime_us = cr_uvar(&rd);
        if (pm & (1ULL << 13)) a->visits = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 14)) a->successes = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (suc_eq_v) a->successes = a->visits;
        if (pm & (1ULL << 15)) a->failures = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 16)) a->frames = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 17)) a->invalid = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 18)) a->filtered = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 19)) a->duplicates = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 20)) a->dropped = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 21)) a->retries = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (pm & (1ULL << 22)) a->estimated = (uint32_t)cr_bounded(&rd, UINT32_MAX);
        if (est_eq_f) a->estimated = a->frames;
        if (pm & (1ULL << 23)) a->unknown = (uint32_t)cr_bounded(&rd, UINT32_MAX);

        uint32_t flat[120] = {0};
        cr_sparse_u32(&rd, flat, 120);
        memcpy(a->types, flat, 8 * sizeof(uint32_t));
        memcpy(a->subtypes[0], flat + 8, 16 * sizeof(uint32_t));
        memcpy(a->subtypes[1], flat + 24, 16 * sizeof(uint32_t));
        memcpy(a->subtypes[2], flat + 40, 16 * sizeof(uint32_t));
        memcpy(a->histogram, flat + 56, 16 * sizeof(uint32_t));
        memcpy(a->phy, flat + 72, 16 * sizeof(uint32_t));
        memcpy(a->rates, flat + 88, 32 * sizeof(uint32_t));

        uint64_t em = cr_uvar(&rd);
        if (rd.err || (em >> 16))
            return false;
        energy_stats_t *es[6] = {&a->rssi,      &a->noise, &a->bss_load,
                                 &a->bss_by_ap, &a->lqi,   &a->ed};
        for (unsigned i = 0; i < 6; i++)
            if (em & (1ULL << i))
                cr_energy(&rd, es[i]);
        a->coverage = float_decode(&rd, (uint8_t)((em >> 6) & 3));
        a->frames_s = float_decode(&rd, (uint8_t)((em >> 8) & 3));
        a->bytes_s = float_decode(&rd, (uint8_t)((em >> 10) & 3));
        a->airtime_fraction = float_decode(&rd, (uint8_t)((em >> 12) & 3));
        a->estimate_coverage = float_decode(&rd, (uint8_t)((em >> 14) & 3));
        break;
    }
    default:
        return false;
    }
    return !rd.err && rd.pos == rd.len;
}

// ---------------------------------------------------------------------------
// Zero RLE + Adaptive HR3 framing
// ---------------------------------------------------------------------------

static unsigned zero_rle(const uint8_t *raw, unsigned n, uint8_t *dst)
{
    unsigned j = 0;
    for (unsigned i = 0; i < n;) {
        if (j + 2 >= n)
            return n;
        if (raw[i])
            dst[j++] = raw[i++];
        else {
            unsigned k = i;
            while (i < n && i - k < 255 && !raw[i])
                i++;
            dst[j++] = 0;
            dst[j++] = (uint8_t)(i - k);
        }
    }
    return j < n ? j : n;
}

static unsigned put_uvar_hdr(uint8_t *dst, unsigned val)
{
    unsigned n = 0;
    while (val >= 0x80u) {
        dst[n++] = (uint8_t)((val & 0x7Fu) | 0x80u);
        val >>= 7;
    }
    dst[n++] = (uint8_t)val;
    return n;
}

unsigned h_encode_ex(history_codec_t *c, history_record_t *r, const h_comp_policy_t *policy,
                     h_encode_meta_t *meta)
{
    if (meta)
        memset(meta, 0, sizeof(*meta));
    uint64_t t0 = now_us();

    unsigned n = fields(c->raw, H_MAX - H_HEADER, r, false, false);
    if (!n)
        return 0;

    uint8_t *w = c->wire, *b = w + H_HEADER;
    unsigned mode = policy ? policy->mode : HCOMP_LEGACY;
    unsigned algo = policy ? policy->algo : HALGO_AUTO;
    unsigned level = policy && policy->level ? policy->level : 6;
    if (level > 9)
        level = 9;
    if (policy && policy->legacy_only && mode > HCOMP_LEGACY)
        mode = HCOMP_LEGACY;

    // Best candidate starts as RAW.
    unsigned best_len = n;
    uint8_t best_codec = HCODEC_RAW;
    memcpy(b, c->raw, n);

    if (mode >= HCOMP_LEGACY) {
        unsigned rle = zero_rle(c->raw, n, c->trial);
        if (rle < best_len) {
            best_len = rle;
            best_codec = HCODEC_ZERO_RLE;
            memcpy(b, c->trial, rle);
        }
    }

    if (mode >= HCOMP_FAST) {
        unsigned cfe_len = h_cfe_encode(r, c->cfe, H_MAX - H_HEADER);
        if (cfe_len && cfe_len < best_len) {
            best_len = cfe_len;
            best_codec = HCODEC_CFE;
            memcpy(b, c->cfe, cfe_len);
        }

        bool try_lz4 = cfe_len >= 64 &&
                       (algo == HALGO_AUTO || algo == HALGO_LZ4) &&
                       (mode >= HCOMP_FAST);
        if (try_lz4) {
            unsigned hlen = put_uvar_hdr(c->trial, cfe_len);
            if (best_len > hlen + 1) {
                unsigned clen = h_lz4_compress(c->cfe, cfe_len, c->trial + hlen,
                                               best_len - hlen - 1);
                if (clen && hlen + clen < best_len) {
                    best_len = hlen + clen;
                    best_codec = HCODEC_CFE_LZ4;
                    memcpy(b, c->trial, best_len);
                }
            }
        }

        bool want_deflate = (mode >= HCOMP_BALANCED) &&
                            (algo == HALGO_AUTO || algo == HALGO_DEFLATE);
        unsigned def_min = mode == HCOMP_MAX ? 64u : 96u;
        if (want_deflate && cfe_len >= def_min) {
            bool skip = (policy && policy->under_pressure) || !c->comp;
            if (!skip && policy && policy->budget_us && t0 &&
                (now_us() - t0) >= policy->budget_us)
                skip = true;
            if (skip) {
                if (meta) {
                    meta->fallback_pressure = true;
                    meta->fallback_memory = !c->comp;
                    meta->fallback_budget = c->comp && !policy->under_pressure;
                }
            } else {
                unsigned dlevel = mode == HCOMP_BALANCED ? (level > 3 ? 3 : level) : level;
                unsigned hlen = put_uvar_hdr(c->trial, cfe_len);
                if (best_len > hlen + 1) {
                    unsigned clen = h_deflate_compress(c->comp, c->cfe, cfe_len, c->trial + hlen,
                                                       best_len - hlen - 1, dlevel);
                    if (clen && hlen + clen < best_len) {
                        best_len = hlen + clen;
                        best_codec = HCODEC_CFE_DEFLATE;
                        memcpy(b, c->trial, best_len);
                    }
                }
                // In MAX mode, also check RAW+DEFLATE for records with long raw runs
                bool try_raw = mode == HCOMP_MAX && n >= 160 && best_len > 1;
                if (try_raw && policy && policy->budget_us && t0 &&
                    now_us() - t0 >= policy->budget_us) {
                    if (meta)
                        meta->fallback_pressure = meta->fallback_budget = true;
                } else if (try_raw) {
                    unsigned clen = h_deflate_compress(c->comp, c->raw, n, c->trial,
                                                       best_len - 1, dlevel);
                    if (clen && clen < best_len) {
                        best_len = clen;
                        best_codec = HCODEC_RAW_DEFLATE;
                        memcpy(b, c->trial, best_len);
                    }
                }
            }
        }
    }

    if (meta) {
        meta->fallback_no_gain = (mode != HCOMP_OFF && best_codec == HCODEC_RAW);
        uint64_t t1 = now_us();
        meta->encode_us = t1 >= t0 ? (uint32_t)(t1 - t0) : 0;
    }

    memcpy(w, "HR3\1", 4);
    h_put(w + 4, r->generation, 8);
    h_put(w + 12, r->event.meta.id, 8);
    h_put(w + 20, best_len, 2);
    h_put(w + 22, n, 2);
    w[24] = (uint8_t)r->event.meta.type;
    w[25] = best_codec;
    w[26] = w[27] = 0;
    memset(w + 28, 0, 4);
    h_put(w + 28, h_crc(w, best_len + H_HEADER), 4);
    r->codec = best_codec;
    r->encoded_bytes = (uint16_t)best_len;
    r->raw_bytes = (uint16_t)n;
    return best_len + H_HEADER;
}

unsigned h_encode(history_codec_t *c, history_record_t *r, bool compress)
{
    h_comp_policy_t p = {.mode = compress ? HCOMP_LEGACY : HCOMP_OFF, .level = 6};
    return h_encode_ex(c, r, &p, NULL);
}

bool h_decode(history_codec_t *c, history_record_t *r, unsigned n)
{
    uint8_t *w = c->wire;
    if (n <= H_HEADER || n > H_MAX || memcmp(w, "HR3\1", 4) || w[25] >= HCODEC_COUNT ||
        w[26] || w[27] || h_get(w + 20, 2) != n - H_HEADER)
        return false;
    uint32_t crc = (uint32_t)h_get(w + 28, 4);
    memset(w + 28, 0, 4);
    bool valid = h_crc(w, n) == crc;
    h_put(w + 28, crc, 4);
    if (!valid)
        return false;
    unsigned raw = (unsigned)h_get(w + 22, 2);
    if (!raw || raw > H_MAX - H_HEADER)
        return false;

    uint8_t codec = w[25];
    uint8_t type = w[24];
    unsigned enc_len = n - H_HEADER;
    const uint8_t *enc = w + H_HEADER;

    memset(r, 0, sizeof(*r));
    r->event.meta.type = type;
    r->generation = h_get(w + 4, 8);
    r->event.meta.id = h_get(w + 12, 8);
    r->raw_bytes = (uint16_t)raw;
    r->encoded_bytes = (uint16_t)enc_len;
    r->codec = codec;

    if (codec == HCODEC_RAW || codec == HCODEC_ZERO_RLE) {
        unsigned j = 0;
        for (unsigned i = 0; i < enc_len; i++) {
            if (j >= raw)
                return false;
            if (!enc[i] && codec == HCODEC_ZERO_RLE) {
                if (++i >= enc_len || !enc[i] || j + enc[i] > raw)
                    return false;
                memset(c->raw + j, 0, enc[i]);
                j += enc[i];
            } else
                c->raw[j++] = enc[i];
        }
        if (j != raw || fields(c->raw, j, r, true, false) != raw)
            return false;
    } else if (codec == HCODEC_CFE) {
        if (!h_cfe_decode(enc, enc_len, type, r))
            return false;
    } else if (codec == HCODEC_CFE_LZ4 || codec == HCODEC_CFE_DEFLATE) {
        cfe_r_t hr = {.p = enc, .len = enc_len};
        uint64_t cfe_len = cr_uvar(&hr);
        if (hr.err || !cfe_len || cfe_len > H_MAX - H_HEADER || hr.pos >= enc_len)
            return false;
        const uint8_t *comp = enc + hr.pos;
        unsigned comp_len = enc_len - hr.pos;
        bool ok = false;
        if (codec == HCODEC_CFE_LZ4) {
            ok = h_lz4_decompress(comp, comp_len, c->cfe, (unsigned)cfe_len);
        } else {
            h_comp_ctx_t *ctx = c->comp;
            bool owned = false;
            if (!ctx) {
                ctx = h_comp_ctx_alloc();
                owned = true;
            }
            if (ctx)
                ok = h_deflate_decompress(ctx, comp, comp_len, c->cfe, (unsigned)cfe_len);
            if (owned && ctx)
                h_comp_ctx_free(ctx);
        }
        if (!ok || !h_cfe_decode(c->cfe, (unsigned)cfe_len, type, r))
            return false;
    } else if (codec == HCODEC_RAW_DEFLATE) {
        bool ok = false;
        h_comp_ctx_t *ctx = c->comp;
        bool owned = false;
        if (!ctx) {
            ctx = h_comp_ctx_alloc();
            owned = true;
        }
        if (ctx)
            ok = h_deflate_decompress(ctx, enc, enc_len, c->raw, raw);
        if (owned && ctx)
            h_comp_ctx_free(ctx);
        if (!ok || fields(c->raw, raw, r, true, false) != raw)
            return false;
    } else {
        return false;
    }

    if (codec >= HCODEC_CFE && codec <= HCODEC_CFE_DEFLATE &&
        fields(c->raw, H_MAX - H_HEADER, r, false, true) != raw)
        return false;
    h_source(r);
    r->persistent = r->event.meta.id != 0;
    return true;
}
