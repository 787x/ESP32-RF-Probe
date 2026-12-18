#include "history_internal.h"
#include "monitor_internal.h"
#include "parse.h"
#include "filters.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include <stdlib.h>
#include <string.h>

#include "survey.h"
#define SEEN 256
typedef struct {
    uint8_t addr[6], type, sid, props;
    uint16_t n;
    int64_t start;
    uint8_t bytes[1650];
} fragment_t;
typedef struct {
    uint64_t key, value;
    int64_t last, first, sum, published;
    uint32_t times;
    int8_t min, max;
} seen_t;
typedef struct {
    survey_t survey;
    monitor_ap_t aps[256];
    uint64_t ap_keys[256];
    fragment_t fragments[8];
    bool dirty_fragments;
    uint32_t ble_epoch;
    packet_t packet;
    short_packet_t short_packet;
    csi_packet_t sample;
    loss_t loss;
    bool have[4];
    uint32_t stale0, unassigned0, fragment_losses, csi_published, peak[3];
    probe_config_t config;
    int64_t until;
    ble_obs_t latest[SEEN];
    int8_t latest_rssi[SEEN];
    seen_t devices[SEEN], frames[SEEN];
    uint64_t ssid[SEEN], bssid[SEEN];
    monitor_stats_t window;
    monitor_counts_t totals[RF_COUNT];
    monitor_event_t event;
    monitor_channel_snapshot_t wifi_snap[178];
    monitor_channel_snapshot_t ieee_snap[16];
    uint64_t snap_window;
    int64_t snap_ts;

} pool_t;
static pool_t *pool;
ingress_t ingress;
static SemaphoreHandle_t mutex;
static atomic_bool available;
static uint32_t session, revision, csi_capacity;
static uint64_t boot_id;
static TaskHandle_t parser_task;
static bool drain(void);
static void advance_time(int64_t now);
static void rotate(int64_t now);
static uint64_t sequence, window_id=1;
static uint32_t capture_id;
static atomic_uint allocation_errors;
#define cfg (pool->config)
static uint8_t salt[16];

esp_err_t monitor_ble_record(unsigned index, ble_obs_t *out)
{
    if (!out || index >= SEEN) return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    bool found = index < cfg.ble_monitor.records && pool->devices[index].key;
    if (found && cfg.ble_monitor.retain_s &&
        esp_timer_get_time() - pool->devices[index].last > cfg.ble_monitor.retain_s * 1000000LL)
        found = false;
    if (found) *out = pool->latest[index];
    xSemaphoreGive(mutex);
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t monitor_ap_record(unsigned i, monitor_ap_t *out)
{
    if(!out || i>=256) return ESP_ERR_INVALID_ARG;
    if(!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex,portMAX_DELAY);
    monitor_ap_t *a=&pool->aps[i];
    bool found=a->last_us && esp_timer_get_time()-a->last_us<=cfg.scheduler.ap_ttl_s*1000000LL;
    if(found) *out=*a;
    xSemaphoreGive(mutex);
    return found?ESP_OK:ESP_ERR_NOT_FOUND;
}
// pipeline_begin resets both tables under this mutex whenever provenance changes.
esp_err_t monitor_snapshot(unsigned type, unsigned i, monitor_event_t *e)
{
    if (!e || i >= SEEN || (type != OBS_AP && type != OBS_BLE))
        return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    memset(e, 0, sizeof(*e));
    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    if (type == OBS_AP) {
        monitor_ap_t *a = &pool->aps[i];
        if (i >= cfg.scheduler.ap_slots || !a->last_us ||
            now - a->last_us > cfg.scheduler.ap_ttl_s * 1000000LL) goto missing;
        e->meta.timestamp_us = a->last_us;
        e->wifi = a->latest;
        e->rssi = a->last_rssi;
        e->channel = a->channel;
        e->attribution_uncertain = true;
        e->partial = a->latest.truncated;
        e->payload_bytes = sizeof(e->wifi);
    } else {
        if (i >= cfg.ble_monitor.records || !pool->devices[i].key ||
            (cfg.ble_monitor.retain_s &&
             now - pool->devices[i].last > cfg.ble_monitor.retain_s * 1000000LL)) goto missing;
        e->ble = pool->latest[i];
        e->meta.timestamp_us = e->ble.last_us;
        e->rssi = pool->latest_rssi[i];
        e->partial = e->ble.status || e->ble.truncated;
        e->payload_bytes = sizeof(e->ble);
    }
    e->meta.type = type;
    e->meta.schema = 3;
    e->meta.boot_id = boot_id;
    e->meta.session = session;
    e->meta.revision = revision;
    e->detail = 1;
    xSemaphoreGive(mutex);
    return ESP_OK;
missing:
    xSemaphoreGive(mutex);
    return ESP_ERR_NOT_FOUND;
}
// Cache positive declarations. Missing IEs in a response or prefix do not
// establish withdrawal. TTL, eviction and privacy changes reset this history.
bool ap_merge(wifi_obs_t *f, const wifi_obs_t *old)
{
    if ((!f->has_ssid || f->hidden) && old->has_ssid && !old->hidden) {
        memcpy(f->ssid, old->ssid, old->ssid_len);
        f->has_ssid = true;
        f->ssid_len = old->ssid_len;
        f->hidden = false;
    }
    if (!f->primary) f->primary = old->primary;
    if (!f->width_mhz) f->width_mhz = old->width_mhz;
    if (!f->center0 && !f->vht_op && !f->he_op) {
        f->center0 = old->center0;
        f->center1 = old->center1;
    }
    f->ht |= old->ht;
    f->vht |= old->vht;
    f->he |= old->he;
    f->cap40 |= old->cap40;
    f->cap80 |= old->cap80;
    f->cap160 |= old->cap160;
    f->wpa |= old->wpa;
    if (!f->rsn && old->rsn) {
        f->rsn = true;
        f->sae = old->sae;
        f->owe = old->owe;
        f->pmf = old->pmf;
        f->pmf_required = old->pmf_required;
        f->group_cipher = old->group_cipher;
        f->pairwise = old->pairwise;
        f->akm = old->akm;
        f->pair_count = old->pair_count;
        f->akm_count = old->akm_count;
        f->suites_clipped = old->suites_clipped;
        memcpy(f->ciphers,old->ciphers,sizeof(f->ciphers));
        memcpy(f->akms,old->akms,sizeof(f->akms));
    }
    return f->ssid_len != old->ssid_len || memcmp(f->ssid,old->ssid,f->ssid_len) ||
        f->primary != old->primary || f->width_mhz != old->width_mhz ||
        f->center0 != old->center0 || f->center1 != old->center1 ||
        f->ht != old->ht || f->vht != old->vht || f->he != old->he ||
        f->cap40 != old->cap40 || f->cap80 != old->cap80 || f->cap160 != old->cap160 ||
        f->privacy != old->privacy || f->wpa != old->wpa || f->rsn != old->rsn ||
        f->sae != old->sae || f->owe != old->owe || f->pmf != old->pmf ||
        f->pmf_required != old->pmf_required || f->group_cipher != old->group_cipher ||
        f->pair_count != old->pair_count || f->akm_count != old->akm_count ||
        memcmp(f->ciphers,old->ciphers,sizeof(f->ciphers)) ||
        memcmp(f->akms,old->akms,sizeof(f->akms));
}

static void update_ap(uint64_t key,const monitor_event_t *e)
{
    if(!cfg.scheduler.ap_slots) return;
    int64_t now=e->meta.timestamp_us;
    unsigned k=0;
    for(unsigned i=0;i<cfg.scheduler.ap_slots;i++) {
        if(pool->aps[i].last_us && pool->ap_keys[i]==key) { k=i; break; }
        if(pool->aps[i].last_us<pool->aps[k].last_us) k=i;
    }
    monitor_ap_t *a=&pool->aps[k];
    if(!a->last_us || pool->ap_keys[k]!=key || now-a->last_us>cfg.scheduler.ap_ttl_s*1000000LL) {
        memset(a,0,sizeof(*a));
        pool->ap_keys[k]=key;
        a->first_us=now;
    }
    wifi_obs_t f=e->wifi;
    if (!a->last_us || ap_merge(&f,&a->latest)) a->changed_us=now;
    a->latest=f;
    a->last_us=now;
    a->channel=e->channel;
    a->last_rssi=e->rssi;
    if(f.has_load) { a->load_us=now; a->stations=f.stations; a->utilization=f.utilization; }
    if(f.subtype==8) a->beacons++; else a->responses++;
    if(!a->signal.samples || e->rssi<a->signal.min) a->signal.min=e->rssi;
    if(!a->signal.samples || e->rssi>a->signal.max) a->signal.max=e->rssi;
    a->signal.samples++;
    a->signal.sum+=e->rssi;
}

static void emit(monitor_event_t *e)
{
    if (e->meta.type < OBS_STATS && cfg.scheduler.summary_only) return;
    e->sequence = ++sequence;
    e->meta.schema = 3;
    e->window_id = window_id;
    e->capture_id = e->meta.type < OBS_STATS ? capture_id : 0;
    e->attribution_uncertain = e->meta.type < OBS_STATS && e->meta.type != OBS_BLE && e->meta.type != OBS_ED;
    e->detail = e->meta.type == OBS_CSI ? (e->csi.raw ? 3 : 2) : e->meta.type >= OBS_STATS ? 2 : 1;
    e->partial = e->meta.type<=OBS_AP ? e->wifi.truncated :
        e->meta.type==OBS_BLE ? e->ble.status || e->ble.truncated : false;
    e->meta.boot_id = boot_id;
    if (e->meta.type != OBS_STATE || e->state.phase < MON_LAB_START) {
        e->meta.session = session;
        e->meta.revision = revision;
    } else e->window_id = 0;
#if !defined(PROBE_TEST) && !defined(PROBE_HISTORY_TEST)
    extern void wall_stamp(probe_record_meta_t *);
    wall_stamp(&e->meta);
#endif
    readers_send(e);
}
esp_err_t monitor_channel(unsigned ch, monitor_plan_entry_t *out)
{
    if (!ch || ch > 177 || (ch > 14 && !channel_bit(ch)) || !out) return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    *out = pool->survey.plan[ch];
    xSemaphoreGive(mutex);
    return ESP_OK;
}
size_t monitor_channel_snapshots(monitor_channel_snapshot_t *out, size_t max, uint64_t *window_out,
                                 int64_t *ts_out)
{
    if (window_out) *window_out = 0;
    if (ts_out) *ts_out = 0;
    if (!atomic_load(&available)) return 0;
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (window_out) *window_out = pool->snap_window;
    if (ts_out) *ts_out = pool->snap_ts;
    size_t n = 0;
    for (unsigned ch = 1; ch <= 177 && n < max; ch++) {
        if (pool->wifi_snap[ch].valid) {
            if (out) out[n] = pool->wifi_snap[ch];
            n++;
        }
    }
    for (unsigned i = 0; i < 16 && n < max; i++) {
        if (pool->ieee_snap[i].valid) {
            if (out) out[n] = pool->ieee_snap[i];
            n++;
        }
    }
    xSemaphoreGive(mutex);
    return n;
}
void pipeline_channels(const monitor_plan_entry_t *entries)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (entries)
        memcpy(pool->survey.plan, entries, sizeof(pool->survey.plan));
    else
        memset(pool->survey.plan, 0, sizeof(pool->survey.plan));
    xSemaphoreGive(mutex);
}
static void flush(int64_t now)
{
    while (drain()) {
    }
    advance_time(now);
}
void pipeline_extend(unsigned ch, unsigned us)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    pool->survey.channels[RF_WIFI][ch].planned_us += us;
    xSemaphoreGive(mutex);
}
void pipeline_plan(rf_id_t id, unsigned ch, unsigned planned, int64_t wait)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    flush(esp_timer_get_time());
    monitor_channel_stats_t *a = &pool->survey.channels[id][ch];
    a->visits++;
    a->planned_us += planned;
    a->wait_us += wait;
    xSemaphoreGive(mutex);
}
void pipeline_result(rf_id_t id, unsigned ch, esp_err_t err)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    monitor_channel_stats_t *a = &pool->survey.channels[id][ch];
    if (err)
        a->failures++;
    else {
        a->successes++;
        a->last_success_us = now;
    }
    if (id == RF_WIFI) {
        monitor_plan_entry_t *p = &pool->survey.plan[ch];
        p->state = err ? CH_FAILED : CH_TUNED;
        p->error = err;
        if (err)
            p->failure_us = now;
        else {
            p->success_us = now;
            p->allowed = true;
        }
    }
    xSemaphoreGive(mutex);
}
void pipeline_confirm(int64_t now)
{
    // Never delay a radio poll behind reporting. A missed watermark only
    // makes an intervening publication more conservative.
    if (!xSemaphoreTake(mutex,0)) return;
    pool->survey.confirmed = now;
    xSemaphoreGive(mutex);
}
void pipeline_uncertain(rf_id_t id,unsigned ch,int64_t since,int64_t now)
{
    xSemaphoreTake(mutex,portMAX_DELAY);
    survey_t *v = &pool->survey;
    if (v->owner == id && v->channel == ch) {
        v->confirmed = since;
        v->uncertain_end = now;
    }
    xSemaphoreGive(mutex);
}
void pipeline_state(const monitor_status_t *s)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    survey_t *v = &pool->survey;
    if(s->phase==MON_STARTING) {
        if(!++capture_id) capture_id++;
        atomic_store(&ingress.capture,capture_id);
    }
    if (s->phase == MON_ACTIVE) {
        if (s->owner == RF_WIFI) atomic_store(&ingress.wifi_channel, s->channel);
        if (s->owner == RF_154) atomic_store(&ingress.active_channel, s->channel);
        v->until = 0;
        v->owner = s->owner;
        v->channel = s->channel;
        v->confirmed = v->since = s->active_since;
        v->uncertain_end = 0;
    } else if (s->phase == MON_STOPPING) {
        atomic_store(&ingress.wifi_channel, 0);
        atomic_store(&ingress.ble_epoch, 0);
        atomic_store(&ingress.active_channel, 0);
        // Seal the interval before calling the SDK, drain after acknowledgement.
        v->until = s->active_until;
        if (v->owner && v->until <= 0) v->uncertain_end = esp_timer_get_time();
    } else if (v->owner && (s->phase == MON_READY || s->phase == MON_FAULT)) {
        while (drain()) {
        }
        int64_t end = v->uncertain_end ? v->uncertain_end : v->until;
        advance_time(end);
        survey_settle(v, &pool->window, end);
        if (v->owner == RF_BLE) {
            for (unsigned i = 0; i < 8; i++)
                if (pool->fragments[i].n) {
                    pool->fragment_losses++;
                    pool->fragments[i].n = 0;
                    pool->survey.channels[RF_BLE][0].incomplete = true;
                }
        }
        v->owner = RF_NONE;
    }
    if(s->phase==MON_READY || s->phase==MON_FAULT) atomic_store(&ingress.capture,0);
    if (s->phase == MON_FAULT) pool->window.incomplete = true;
    monitor_event_t *e = &pool->event;
    memset(e, 0, sizeof(*e));
    e->meta.type = OBS_STATE;
    e->meta.timestamp_us = esp_timer_get_time();
    e->channel = s->channel;
    e->state.phase = s->phase;
    e->state.owner = s->owner;
    e->state.error = s->owner           ? s->radio[s->owner].error
                     : s->restore_error ? s->restore_error
                                        : s->plan_error;
    emit(e);
    xSemaphoreGive(mutex);
}
// The control task owns the idle RF grant. History readers can exist before
// the first observation session, so don't require or start the parser here.
void monitor_lab_event(monitor_phase_t phase, unsigned run, unsigned rev, uint8_t channel, esp_err_t error)
{
    bool ready = atomic_load(&available);
    if (!readers_init()) return;
    if (ready) xSemaphoreTake(mutex,portMAX_DELAY);
    monitor_event_t *e = ready ? &pool->event :
        heap_caps_malloc(sizeof(*e),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (e) {
        if (!boot_id) esp_fill_random(&boot_id,sizeof boot_id);
        memset(e,0,sizeof(*e));
        e->meta.type = OBS_STATE;
        e->meta.timestamp_us = esp_timer_get_time();
        e->meta.session = run;
        e->meta.revision = rev;
        e->channel = channel;
        e->state.phase = phase;
        e->state.error = error;
        emit(e);
    } else atomic_fetch_add(&allocation_errors,1);
    if (ready) xSemaphoreGive(mutex);
    else free(e);
}

void enqueue(rf_id_t id, const packet_t *p)
{
    atomic_fetch_add(&ingress.rx[id], 1);
    if (!xQueueSend(ingress.frames, p, 0)) {
        atomic_fetch_add(&ingress.drops[id], 1);
        loss_t lost = {p->us, p->capture, id, p->channel, p->epoch};
        if (!xQueueSend(ingress.loss, &lost, 0)) atomic_fetch_add(&ingress.unassigned, 1);
    }
}
void pipeline_status(monitor_status_t *s)
{
    s->allocation_failures = atomic_load(&allocation_errors);
    if (!atomic_load(&available)) {
        if (s->allocation_failures) {
            if (!ingress.frames || !pool) {
                s->counts[RF_WIFI].allocation_failures = s->allocation_failures;
                s->counts[RF_BLE].allocation_failures = s->allocation_failures;
            }
            if (!ingress.short_frames || !pool) {
                s->counts[RF_154].allocation_failures = s->allocation_failures;
                s->counts[RF_ED].allocation_failures = s->allocation_failures;
            }
        }
        return;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    memcpy(s->counts, pool->totals, sizeof(s->counts));
    readers_status(s);
    s->revision = revision;
    s->session = session;
    s->initialized_mask = driver_initialized();
    s->parser_stack = uxTaskGetStackHighWaterMark(parser_task);
    s->pool_bytes = sizeof(*pool);
    s->queue_capacity[0] = 24;
    s->queue_capacity[1] = 16;
    s->queue_capacity[2] = csi_capacity;
    memcpy(s->queue_peak, pool->peak, sizeof(s->queue_peak));
    s->stale = atomic_load(&ingress.stale);
    s->unassigned = atomic_load(&ingress.unassigned);
    s->fragment_losses = pool->fragment_losses;
    s->csi_filtered = atomic_load(&ingress.filtered);
    s->csi_published = pool->csi_published;
    s->backlog = uxQueueMessagesWaiting(ingress.frames) + uxQueueMessagesWaiting(ingress.short_frames) +
                 (ingress.csi ? uxQueueMessagesWaiting(ingress.csi) : 0);
    xSemaphoreGive(mutex);
    for (int i = 1; i < RF_COUNT; i++) {
        s->counts[i].received = atomic_load(&ingress.rx[i]);
        s->counts[i].dropped = atomic_load(&ingress.drops[i]);
    }
    s->release_errors = atomic_load(&ingress.release_errors);
    s->csi_valid = atomic_load(&ingress.valid);
    s->csi_invalid = atomic_load(&ingress.invalid);
    s->csi_dropped = atomic_load(&ingress.lost);
    s->csi_limited = atomic_load(&ingress.limited);
}
static uint64_t fingerprint(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint64_t h = 14695981039346656037ULL;
    while (n--)
        h = (h ^ *p++) * 1099511628211ULL;
    return h ? h : 1;
}
static void protect(uint8_t *p, unsigned n)
{
    if (!cfg.privacy.address || !n) return;
    uint8_t key[24], result[32];
    memcpy(key, salt, 16);
    memcpy(key + 16, p, n);
    if (cfg.privacy.address == 2 || mbedtls_sha256(key, 16 + n, result, 0))
        memset(p, 0, n);
    else
        memcpy(p, result, n);
}
static void unique(uint64_t *keys, uint32_t *count, uint64_t value)
{
    for (int i = 0; i < *count; i++)
        if (keys[i] == value) return;
    if (*count == SEEN)
        pool->window.overflow++;
    else
        keys[(*count)++] = value;
}
static bool repeat(seen_t *table, unsigned capacity, uint64_t key, uint64_t value, monitor_event_t *e)
{
    seen_t *slot = table;
    for (int i = 0; i < capacity; i++) {
        if (table[i].key == key || !table[i].key) {
            slot = &table[i];
            break;
        }
        if (slot->last > table[i].last) slot = &table[i];
    }
    bool known = slot->key == key, same = known && slot->value == value;
    if (e->meta.type == OBS_BLE && cfg.ble_monitor.retain_s &&
        e->meta.timestamp_us - slot->last > cfg.ble_monitor.retain_s * 1000000LL)
        known = same = false;
    if (!known)
        *slot = (seen_t){.key = key, .first = e->meta.timestamp_us, .min = e->rssi, .max = e->rssi};
    slot->last = e->meta.timestamp_us;
    slot->value = value;
    slot->times++;
    slot->sum += e->rssi;
    if (slot->min > e->rssi) slot->min = e->rssi;
    if (slot->max < e->rssi) slot->max = e->rssi;
    if (e->meta.type == OBS_BLE) {
        ble_obs_t *b = &e->ble;
        b->changed = known && !same;
        b->first_us = slot->first;
        if (cfg.ble_monitor.duplicate_ms &&
            slot->last - slot->published >= cfg.ble_monitor.duplicate_ms * 1000LL)
            same = false;
        if (!same) slot->published = slot->last;
        b->appearances = slot->times;
        b->last_us = slot->last;
        b->min = slot->min;
        b->max = slot->max;
        b->rssi_sum = slot->sum;
        pool->latest[slot - table] = *b;
        pool->latest_rssi[slot - table] = e->rssi;
    }
    return same;
}
static void sample(monitor_counts_t *c, const monitor_event_t *e)
{
    if (!c->accepted || e->rssi < c->min) c->min = e->rssi;
    if (!c->accepted || e->rssi > c->max) c->max = e->rssi;
    c->accepted++;
    c->sum += e->rssi;
    c->last_us = e->meta.timestamp_us;
}
static void process(rf_id_t id, bool ok, uint64_t value)
{
    monitor_stats_t *w = &pool->window;
    monitor_counts_t *a = &pool->totals[id], *b = &w->counts[id];
    monitor_event_t *e = &pool->event;
    monitor_channel_stats_t *ch = &pool->survey.channels[id][e->channel];
    survey_observe(&pool->survey, ch, e, ok, &cfg, id == RF_WIFI ? fingerprint(e->wifi.bssid, 6) : 0);
    if (!ok) {
        a->invalid++;
        b->invalid++;
        return;
    }
    a->parsed++;
    b->parsed++;
    if (!passes(&cfg, e)) {
        ch->filtered++;
        a->filtered++;
        b->filtered++;
        return;
    }
    sample(a, e);
    sample(b, e);
    bool duplicate = false;
    if (id == RF_WIFI) {
        wifi_obs_t *f = &e->wifi;
        w->wifi_type[f->type]++;
        w->wifi_channel[e->channel]++;
        if (f->has_bssid) unique(pool->bssid, &w->unique_bssid, fingerprint(f->bssid, 6));
        if (f->has_ssid && !f->hidden)
            unique(pool->ssid, &w->unique_ssid, fingerprint(f->ssid, f->ssid_len));
        if (cfg.wifi_monitor.deduplicate) {
            // Variable receiver noise is not part of the advertised identity.
            int8_t noise = f->noise;
            f->noise = 0;
            duplicate = repeat(pool->frames, SEEN, fingerprint(f, sizeof(*f)), e->channel, e);
            f->noise = noise;
        }
        if (!cfg.privacy.ssid) {
            memset(f->ssid, 0, sizeof(f->ssid));
            f->has_ssid = false;
            f->ssid_len = 0;
        }
        uint64_t key=fingerprint(f->bssid,6);
        if (f->has_src) protect(f->src, 6);
        if (f->has_dst) protect(f->dst, 6);
        if (f->has_bssid) protect(f->bssid, 6);
        if(!f->type && (f->subtype==5 || f->subtype==8) && f->has_bssid)
            update_ap(key,e);
    } else if (id == RF_BLE) {
        ble_obs_t *f = &e->ble;
        uint8_t key[9] = {0};
        memcpy(key, f->addr, 6);
        key[6] = f->addr_type;
        key[7] = f->sid;
        key[8] = f->response;
        protect(f->addr, 6);
        if (!cfg.privacy.name) {
            memset(f->name, 0, sizeof(f->name));
            f->name_len = 0;
            f->complete_name = false;
        }
        if (!cfg.privacy.manufacturer) {
            memset(f->manufacturer, 0, sizeof(f->manufacturer));
            f->manufacturer_len = 0;
            f->company = 0;
            f->has_company = false;
        }
        if (!cfg.privacy.service) {
            memset(f->service, 0, sizeof(f->service));
            memset(f->services, 0, sizeof(f->services));
            memset(f->service_sizes, 0, sizeof(f->service_sizes));
            f->service_len = f->service_count = 0;
        }
        if (f->addr_type != 255)
            duplicate = repeat(pool->devices, cfg.ble_monitor.records, fingerprint(key, sizeof(key)),
                               value, e) &&
                        cfg.ble_monitor.deduplicate;
    } else if (id == RF_154) {
        protect(e->mac.src, e->mac.src_mode == 3 ? 8 : e->mac.src_mode);
        protect(e->mac.dst, e->mac.dst_mode == 3 ? 8 : e->mac.dst_mode);
    } else {
        energy_stats_t *s = &w->ed[e->channel - 11];
        if (!s->samples || e->dbm < s->min) s->min = e->dbm;
        if (!s->samples || e->dbm > s->max) s->max = e->dbm;
        s->samples++;
        s->sum += e->dbm;
    }
    if (duplicate) {
        ch->duplicates++;
        a->duplicates++;
        b->duplicates++;
        return;
    }
    emit(e);
    if (id == RF_WIFI && !e->wifi.type && (e->wifi.subtype == 8 || e->wifi.subtype == 5)) {
        e->meta.type = OBS_AP;
        emit(e);
    }
}
static void rotate(int64_t now)
{
    monitor_stats_t *w = &pool->window;
    survey_t *v = &pool->survey;
    monitor_event_t *e = &pool->event;
    if (!w->from_us || now <= w->from_us) return;
    survey_settle(v, w, now);
    w->to_us = now;
    unsigned lost = atomic_load(&ingress.unassigned);
    w->unassigned += lost - pool->unassigned0;
    pool->unassigned0 = lost;
    unsigned stale=atomic_load(&ingress.stale);
    w->stale_callbacks=stale-pool->stale0;
    pool->stale0=stale;
    w->incomplete |= w->unassigned != 0 || w->stale_callbacks!=0;
    bool emit_window = cfg.scheduler.empty || w->incomplete;
    for (unsigned i = 1; i < RF_COUNT; i++)
        emit_window |= w->listening_us[i] || w->counts[i].received;
    uint8_t groups[5]={0};
    uint16_t generated=1;
    static bool selected[RF_COUNT][178];
    memset(selected,0,sizeof(selected));
    bool member_loss = false;
    for (unsigned id=1;id<RF_COUNT;id++)
        for(unsigned ch=0;ch<178;ch++) {
            monitor_channel_stats_t *a=&v->channels[id][ch];
            emit_window |= a->incomplete || a->uncertain_us || a->visits || a->failures || a->frames || a->dropped || a->ed.samples;
        }
    bool report_plan = emit_window;
    const typeof(cfg.ieee802154) *mac = &cfg.ieee802154;
    const char *ed_list = *mac->ed_channels ? mac->ed_channels : mac->channels;
    for (unsigned id = 1; id < RF_COUNT; id++) {
        for (unsigned ch = 0; ch < 178; ch++) {
            monitor_channel_stats_t *a = &v->channels[id][ch];
            bool requested = id == RF_WIFI && (w->mask & MON_WIFI) && v->plan[ch].requested;
            if (id == RF_BLE) requested = (w->mask & MON_BLE) && ch == 0;
            if ((w->mask & MON_154) && ch >= 11 && ch <= 26) {
                if (id == RF_154 && mac->receive_enabled)
                    requested = *mac->channels ? listed_channel(mac->channels, ch) : ch == mac->channel;
                if (id == RF_ED && mac->energy)
                    requested = *ed_list ? listed_channel(ed_list, ch) : ch == mac->channel;
            }
            bool measured =
                a->incomplete || a->uncertain_us || a->visits || a->listen_us || a->frames || a->ed.samples || a->dropped || a->failures;
            if (!measured && !requested) continue;
            if (measured) emit_window = true;
            bool unavailable = id == RF_WIFI && requested && !v->plan[ch].scheduled;
            if (id==RF_WIFI) {
                for (unsigned i=0;i<a->unique_bssid;i++) {
                    unsigned load=v->loads[ch][i];
                    if(!load) continue;
                    load--;
                    energy_stats_t *r=&a->bss_by_ap;
                    if(!r->samples || (int)load<r->min) r->min=load;
                    if(!r->samples || (int)load>r->max) r->max=load;
                    r->sum+=load;
                    r->samples++;
                }
            }
            survey_close(a, id, ch, w, &cfg, unavailable);
            member_loss |= a->incomplete;
            if (measured || (report_plan && requested)) {
                selected[id][ch]=true;
                groups[id==RF_WIFI ? (ch>14) : id]++;
                generated++;
            }
        }
    }
    w->incomplete |= member_loss;
    if (emit_window) readers_batch(window_id,groups);
    for(unsigned id=1;id<RF_COUNT;id++) {
        for(unsigned ch=0;ch<178;ch++) {
            monitor_channel_stats_t *a=&v->channels[id][ch];
            if(selected[id][ch]) {
                memset(e, 0, sizeof(*e));
                e->meta.type = OBS_CHANNEL;
                e->meta.timestamp_us = now;
                e->channel = ch;
                e->generated=generated;
                e->channel_stats = *a;
                if (id == RF_WIFI && ch >= 1 && ch <= 177) {
                    pool->wifi_snap[ch] = (monitor_channel_snapshot_t){
                        .valid = true,
                        .ts_us = now,
                        .protocol = a->protocol,
                        .state = a->state,
                        .channel = (uint8_t)ch,
                        .frames = a->frames,
                        .listen_us = a->listen_us,
                        .wait_us = a->wait_us,
                        .coverage = a->coverage,
                        .estimate_coverage = a->estimate_coverage,
                        .airtime_fraction = a->airtime_fraction,
                        .estimated = a->estimated,
                        .ed_samples = a->ed.samples,
                        .unique_bssid = a->unique_bssid,
                        .bss_load = a->bss_load.samples
                                        ? (int16_t)(a->bss_load.sum / a->bss_load.samples)
                                        : -1,
                        .dbm = a->ed.samples ? (double)a->ed.sum / a->ed.samples : 0.0,
                    };
                } else if (id == RF_ED && ch >= 11 && ch <= 26) {
                    pool->ieee_snap[ch - 11] = (monitor_channel_snapshot_t){
                        .valid = true,
                        .ts_us = now,
                        .protocol = a->protocol,
                        .state = a->state,
                        .channel = (uint8_t)ch,
                        .frames = a->frames,
                        .listen_us = a->listen_us,
                        .wait_us = a->wait_us,
                        .coverage = a->coverage,
                        .estimate_coverage = a->estimate_coverage,
                        .airtime_fraction = a->airtime_fraction,
                        .estimated = a->estimated,
                        .ed_samples = a->ed.samples,
                        .unique_bssid = a->unique_bssid,
                        .bss_load = a->bss_load.samples
                                        ? (int16_t)(a->bss_load.sum / a->bss_load.samples)
                                        : -1,
                        .dbm = a->ed.samples ? (double)a->ed.sum / a->ed.samples : 0.0,
                    };
                }
                emit(e);
            }
            memset(a, 0, sizeof(*a));
        }
    }
    for (unsigned i = 1; i < RF_COUNT; i++)
        if (w->counts[i].dropped) w->incomplete = true;
    if (emit_window) {
        memset(e, 0, sizeof(*e));
        e->meta.type = OBS_STATS;
        e->meta.timestamp_us = now;
        e->generated=generated;
        e->stats = *w;
        pool->snap_window = window_id;
        pool->snap_ts = now;
        emit(e);
        window_id++;
    }
    unsigned mask = w->mask, phase = w->phase;
    memset(w, 0, sizeof(*w));
    w->mask = mask;
    w->phase = phase;
    w->from_us = now;
    memset(pool->frames, 0, sizeof(pool->frames));
    if (!cfg.ble_monitor.retain_s) memset(pool->devices, 0, sizeof(pool->devices));
}
static void advance_time(int64_t now)
{
    while (pool->until && now >= pool->until) {
        rotate(pool->until);
        pool->until += cfg.scheduler.stats_s * 1000000LL;
    }
}
static void ble_report(packet_t *p)
{
    monitor_event_t *e = &pool->event;
    ble_obs_t *b = &e->ble;
    memcpy(b->addr, p->addr, 6);
    b->addr_type = p->addr_type;
    b->props = p->props;
    b->adv_type = p->adv_type;
    b->response = p->response;
    b->status = p->status;
    b->sid = p->sid;
    b->extended = p->extended;
    b->tx = p->tx;
    b->has_tx = p->tx != 127;
    b->primary_phy = p->primary_phy;
    b->secondary_phy = p->secondary_phy;
    const uint8_t *data = p->bytes;
    e->length = p->n;
    if (p->extended) {
        if (pool->ble_epoch != p->epoch) {
            for (unsigned i = 0; i < 8; i++)
                if (pool->fragments[i].n) pool->fragment_losses++;
            memset(pool->fragments, 0, sizeof(pool->fragments));
            pool->dirty_fragments = false;
            pool->ble_epoch = p->epoch;
        }
        fragment_t *slot = NULL, *empty = NULL;
        for (unsigned i = 0; i < 8; i++) {
            if(i>=cfg.scheduler.fragment_slots) break;
            fragment_t *f = pool->fragments + i;
            if(f->n && p->us-f->start > cfg.ble_monitor.fragment_ms*1000LL) {
                pool->dirty_fragments=true;
                pool->survey.channels[RF_BLE][0].incomplete=true;
                pool->fragment_losses++;
                f->n=0;
            }
            if (!f->n) {
                empty = f;
                continue;
            }
            if (f->type == p->addr_type && f->sid == p->sid && f->props == p->props &&
                !memcmp(f->addr, p->addr, 6))
                slot = f;
        }
        if (slot && p->us - slot->start > cfg.ble_monitor.fragment_ms * 1000LL) slot->n = UINT16_MAX;
        if (p->status == 1 && !slot) {
            if (empty) {
                slot = empty;
                slot->start = p->us;
                slot->type = p->addr_type;
                slot->sid = p->sid;
                slot->props = p->props;
                memcpy(slot->addr, p->addr, 6);
            } else
                pool->dirty_fragments = true;
        }
        if (slot) {
            if (slot->n + p->n > cfg.scheduler.fragment_bytes || !p->n || p->addr_type == 255 || p->sid > 15)
                slot->n = UINT16_MAX;
            else {
                memcpy(slot->bytes + slot->n, p->bytes, p->n);
                slot->n += p->n;
            }
            if (!p->status) {
                if (slot->n == UINT16_MAX)
                    b->status = 2;
                else {
                    data = slot->bytes;
                    e->length = slot->n;
                }
            }
            if (p->status != 1) slot->n = 0;
        }
        if (pool->dirty_fragments) { b->status = 2; pool->survey.channels[RF_BLE][0].incomplete=true; }
        if (b->status) {
            if (b->status != 1) {
                pool->fragment_losses++;
                pool->survey.channels[RF_BLE][0].incomplete = true;
            }
            // Count HCI fragments, but never parse or deduplicate a continuation.
            pool->totals[RF_BLE].fragments++;
            pool->window.counts[RF_BLE].fragments++;
            return;
        }
    }
    process(RF_BLE, parse_ble(b, data, e->length), fingerprint(data, e->length));
}
// One look-ahead slot per FIFO. Finish older observations before moving a window.
static bool drain(void)
{
    QueueHandle_t q[] = {ingress.frames, ingress.short_frames, ingress.csi, ingress.loss};
    void *heads[] = {&pool->packet, &pool->short_packet, &pool->sample, &pool->loss};
    int pick = -1;
    int64_t stamp = INT64_MAX;
    for (int i = 0; i < 4; i++) {
        if (!q[i]) continue;
        if (!pool->have[i]) {
            unsigned n = uxQueueMessagesWaiting(q[i]);
            if (i < 3 && n > pool->peak[i]) pool->peak[i] = n;
            pool->have[i] = xQueueReceive(q[i], heads[i], 0);
        }
        if (pool->have[i] && *(int64_t *)heads[i] < stamp) {
            pick = i;
            stamp = *(int64_t *)heads[i];
        }
    }
    if (pick < 0) return false;
    pool->have[pick] = false;
    monitor_stats_t *w = &pool->window;
    unsigned tag=pick==0 ? pool->packet.capture : pick==1 ? pool->short_packet.capture :
                 pick==2 ? pool->sample.capture : pool->loss.capture;
    if (!tag || tag!=atomic_load(&ingress.capture) || stamp < w->from_us) {
        w->unassigned++;
        atomic_fetch_add(&ingress.stale, 1);
        return true;
    }
    advance_time(stamp);
    monitor_event_t *e = &pool->event;
    memset(e, 0, sizeof(*e));
    e->meta.timestamp_us = stamp;
    if (pick == 3) {
        loss_t *l = &pool->loss;
        w->counts[l->id].received++;
        w->counts[l->id].dropped++;
        if (l->ch < 178)
            pool->survey.channels[l->id][l->ch].dropped++;
        else
            w->unassigned++;
        if (l->id == RF_BLE) {
            pool->ble_epoch = l->epoch;
            pool->dirty_fragments = true;
        }
    } else if (pick == 0) {
        packet_t *p = &pool->packet;
        w->counts[p->wifi ? RF_WIFI : RF_BLE].received++;
        e->channel = p->channel < 178 ? p->channel : 0;
        e->rssi = p->rssi;
        e->length = p->length;
        if (p->wifi) {
            e->meta.type = OBS_WIFI;
            e->dumped=p->dumped;
            e->copied=p->n;
            e->wifi.phy = p->phy;
            e->wifi.rate = p->rate;
            e->wifi.noise = p->noise;
            e->wifi.secondary = p->secondary;
            e->wifi.signal1 = p->signal1;
            e->wifi.signal2 = p->signal2;
            e->wifi.truncated = p->truncated;
            process(RF_WIFI, e->channel && parse_wifi(&e->wifi, p->bytes, p->n), 0);
        } else {
            e->meta.type = OBS_BLE;
            ble_report(p);
        }
    } else if (pick == 1) {
        short_packet_t *m = &pool->short_packet;
        w->counts[m->ed ? RF_ED : RF_154].received++;
        bool valid = m->channel >= 11 && m->channel <= 26;
        e->channel = valid ? m->channel : 0;
        e->length = m->length;
        e->rssi = m->rssi;
        if (m->ed) {
            e->meta.type = OBS_ED;
            e->dbm = m->rssi;
            process(RF_ED, valid, 0);
        } else {
            e->meta.type = OBS_154;
            e->mac.lqi = m->lqi;
            process(RF_154,
                    valid && m->length >= 4 && m->length <= 127 &&
                        parse_mac(&e->mac, m->bytes, m->length - 2),
                    0);
        }
    } else {
        csi_packet_t *c = &pool->sample;
        e->meta.type = OBS_CSI;
        e->rssi = c->rssi;
        e->channel = c->channel;
        e->length = c->size;
        e->csi.first_word_invalid = c->invalid_word;
        e->csi.phy = c->phy;
        e->csi.rate = c->rate;
        memcpy(e->csi.src, c->src, 6);
        protect(e->csi.src, 6);
        if (cfg.wifi_monitor.csi_raw) {
            e->csi.raw = true;
            e->csi.size = c->size;
            memcpy(e->csi.iq, c->bytes, c->size);
        }
        if (cfg.wifi_monitor.csi_summary) {
            e->csi.summary = true;
            for (unsigned i = 0; i < c->size; i++)
                e->csi.sum_squares += c->bytes[i] * c->bytes[i];
        }
        if (!cfg.scheduler.summary_only) pool->csi_published++;
        emit(e);
    }
    return true;
}
#include "freertos/idf_additions.h"
esp_err_t pipeline_prepare(const probe_config_t *c, unsigned mask)
{
    unsigned n = (mask & MON_WIFI) && c->wifi_monitor.csi ? c->wifi_monitor.csi_depth : 0;
    if (n == csi_capacity) return ESP_OK;
    QueueHandle_t next =
        n ? xQueueCreateWithCaps(n, sizeof(csi_packet_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (n && !next) {
        atomic_fetch_add(&allocation_errors, 1);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    flush(esp_timer_get_time());
    if (ingress.csi) vQueueDeleteWithCaps(ingress.csi);
    ingress.csi = next;
    csi_capacity = n;
    xSemaphoreGive(mutex);
    return ESP_OK;
}
void pipeline_finish(monitor_phase_t phase)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    flush(now);
    pool->window.phase = phase;
    if (phase == MON_FAULT) pool->window.incomplete = true;
    rotate(now);
    pool->window.mask = 0;
    pool->until = cfg.scheduler.empty ? now + cfg.scheduler.stats_s * 1000000LL : 0;
    xSemaphoreGive(mutex);
}
void pipeline_begin(const probe_config_t *c, unsigned mask, bool paused, bool fresh, bool revised)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    flush(now);
    rotate(now);
    if (memcmp(&cfg.privacy, &c->privacy, sizeof(c->privacy))) readers_purge();
    if (revised && !fresh) readers_history_boundary();
    if (fresh) session++;
    if (revised || !revision) revision++;
    cfg = *c;
    memset(pool->aps,0,sizeof(pool->aps));
    memset(pool->fragments, 0, sizeof(pool->fragments));
    pool->dirty_fragments = false;
    memset(pool->devices, 0, sizeof(pool->devices));
    memset(pool->latest, 0, sizeof(pool->latest));
    pool->window.from_us = now;
    pool->window.mask = mask;
    pool->window.phase = paused ? MON_PAUSED : mask ? MON_ACTIVE : MON_IDLE;
    pool->until =
        ((mask && !paused) || cfg.scheduler.empty) ? now + cfg.scheduler.stats_s * 1000000LL : 0;
    xSemaphoreGive(mutex);
}
static void parser(void *arg)
{
    unsigned burst = 0;
    for (;;) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        bool work = drain();
        if (!work && (!pool->survey.owner || (pool->survey.owner != RF_ED && !pool->survey.until)))
            advance_time(now);
        unsigned batch = cfg.scheduler.batch;
        xSemaphoreGive(mutex);
        if (!work || ++burst >= batch) {
            burst = 0;
            vTaskDelay(1);
        }
    }
}
esp_err_t monitor_estimate(const probe_config_t *c,monitor_estimate_t *out)
{
    if(!c || !out) return ESP_ERR_INVALID_ARG;
    TRY(probe_validate(c));
    *out=(monitor_estimate_t){.pool_bytes=sizeof(pool_t),.records=1};
    if(c->wifi_monitor.enabled) {
        for(unsigned ch=1;ch<=177;ch++) {
            if(ch>14 && !channel_bit(ch)) continue;
            monitor_plan_entry_t p;
            TRY(monitor_preview(c,ch,&p));
            if(p.requested) out->records++;
            if(p.state==CH_PENDING) out->planned_us[RF_WIFI]+=p.dwell_ms*1000ULL;
        }
    }
    if(c->ble_monitor.enabled) {
        out->records++;
        out->planned_us[RF_BLE]=1000ULL*c->ble_monitor.scan_duration_ms;
    }
    const typeof(c->ieee802154) *m=&c->ieee802154;
    uint8_t tmp[MAX_CHANNELS];
    if(m->enabled) {
        unsigned n=*m->channels?channels(m->channels,tmp,false,0,0):1;
        if(m->receive_enabled) {
            out->records+=n;
            out->planned_us[RF_154]=n*1000ULL*m->dwell_ms;
        }
        if(m->energy) {
            if(*m->ed_channels) n=channels(m->ed_channels,tmp,false,0,0);
            out->records+=n;
            out->planned_us[RF_ED]=(uint64_t)n*m->ed_us;
        }
    }
    unsigned period[]={0,c->wifi_monitor.scan_s,c->ble_monitor.scan_s,m->scan_s,m->ed_s};
    double duty=0;
    for(unsigned i=1;i<RF_COUNT;i++) {
        out->total_us+=out->planned_us[i];
        duty+=out->planned_us[i]/(1e6*(period[i]?:c->scheduler.scan_s));
    }
    out->cycle_risk=duty>=1 || (c->wifi_monitor.enabled && c->wifi_monitor.order==2);
    out->stats_queue_bytes=out->records*sizeof(monitor_event_t);
    return ESP_OK;
}

esp_err_t pipeline_init(void)
{
    if (atomic_load(&available)) return ESP_OK;
    if (!pool) pool = heap_caps_calloc(1, sizeof(*pool), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ingress.frames)
        ingress.frames = xQueueCreateWithCaps(24, sizeof(packet_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ingress.short_frames) ingress.short_frames = xQueueCreate(16, sizeof(short_packet_t));
    if (!ingress.loss) ingress.loss = xQueueCreate(32, sizeof(loss_t));
    if (pool && ingress.frames && ingress.short_frames && ingress.loss && readers_init()) {
        esp_fill_random(salt, sizeof(salt));
        if (!boot_id) esp_fill_random(&boot_id, sizeof(boot_id));
        cfg = probe_defaults();
        mutex = xSemaphoreCreateMutex();
        if (mutex) {
            if (xTaskCreate(parser, "observations", 5120, NULL, 5, &parser_task) == pdPASS) {
                atomic_store(&available, true);
                return ESP_OK;
            }
            vSemaphoreDelete(mutex);
            mutex = NULL;
        }
    }
    atomic_fetch_add(&allocation_errors, 1);
    return ESP_ERR_NO_MEM;
}
