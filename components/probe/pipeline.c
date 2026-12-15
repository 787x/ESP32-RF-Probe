#include "monitor_internal.h"
#include "parse.h"
#include "filters.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include <string.h>

#define READERS 4
#define DEPTH 16
#define SEEN 256
typedef struct {
    monitor_subscription_t id;
    unsigned head, count, drops;
    monitor_event_t ring[DEPTH];
} reader_t;
typedef struct {
    uint64_t key, value;
    int64_t last, sum;
    uint32_t times;
    int8_t min, max;
} seen_t;
typedef struct {
    reader_t readers[READERS];
    ble_obs_t latest[SEEN];
    seen_t devices[SEEN], frames[SEEN];
    uint64_t ssid[SEEN], bssid[SEEN];
    monitor_stats_t window;
    monitor_counts_t totals[RF_COUNT];
    monitor_event_t event;
    uint32_t rx0[RF_COUNT], loss0[RF_COUNT];
} pool_t;
static pool_t *pool;
ingress_t ingress;
static SemaphoreHandle_t mutex;
static atomic_bool available;
static uint32_t generation, subscriber_losses;
static uint64_t sequence;
static atomic_uint allocation_errors;
static probe_config_t cfg;
static uint8_t salt[16];

esp_err_t monitor_ble_record(unsigned index, ble_obs_t *out)
{
    if (!out || index >= SEEN) return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    bool found = index < cfg.ble_monitor.records && pool->devices[index].key;
    if (found) *out = pool->latest[index];
    xSemaphoreGive(mutex);
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static reader_t *find_reader(uint32_t id)
{
    for (unsigned i = 0; i < READERS; i++)
        if (pool->readers[i].id == id) return &pool->readers[i];
    return NULL;
}
esp_err_t monitor_subscribe(monitor_subscription_t *id)
{
    if (!id) return ESP_ERR_INVALID_ARG;
    if (!atomic_load(&available)) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    reader_t *r = find_reader(0);
    if (r) {
        do {
            generation++;
        } while (!generation || find_reader(generation));
        *id = r->id = generation;
        r->head = r->count = r->drops = 0;
    }
    xSemaphoreGive(mutex);
    return r ? ESP_OK : ESP_ERR_NO_MEM;
}
static esp_err_t access_reader(uint32_t id, monitor_event_t *e, monitor_queue_t *q)
{
    if (!atomic_load(&available) || !id) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex, portMAX_DELAY);
    reader_t *r = find_reader(id);
    esp_err_t err = r ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (r) {
        if (q)
            *q = (monitor_queue_t){r->count, DEPTH, r->drops};
        else if (!e)
            r->id = 0;
        else if (!r->count)
            err = ESP_ERR_TIMEOUT;
        else {
            *e = r->ring[r->head];
            r->head = (r->head + 1) % DEPTH;
            r->count--;
        }
    }
    xSemaphoreGive(mutex);
    return err;
}
esp_err_t monitor_read(uint32_t id, monitor_event_t *e)
{
    return e ? access_reader(id, e, NULL) : ESP_ERR_INVALID_ARG;
}
esp_err_t monitor_queue(uint32_t id, monitor_queue_t *q)
{
    return q ? access_reader(id, NULL, q) : ESP_ERR_INVALID_ARG;
}
esp_err_t monitor_unsubscribe(uint32_t id) { return access_reader(id, NULL, NULL); }

static void emit(monitor_event_t *e)
{
    e->sequence = ++sequence;
    e->meta.schema = 1;
    for (int i = 0; i < READERS; i++) {
        reader_t *r = &pool->readers[i];
        if (!r->id) continue;
        if (r->count == DEPTH) {
            r->drops++;
            subscriber_losses++;
            continue;
        }
        r->ring[(r->head + r->count++) % DEPTH] = *e;
    }
}
void pipeline_state(const monitor_status_t *s)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    monitor_event_t *e = &pool->event;
    memset(e, 0, sizeof(*e));
    e->meta.type = OBS_STATE;
    e->meta.timestamp_us = esp_timer_get_time();
    e->channel = s->channel;
    e->state.phase = s->phase;
    e->state.owner = s->owner;
    e->state.error = s->radio[s->owner].error;
    emit(e);
    xSemaphoreGive(mutex);
}
void enqueue(rf_id_t id, const packet_t *p)
{
    atomic_fetch_add(&ingress.rx[id], 1);
    if (!xQueueSend(ingress.frames, p, 0)) atomic_fetch_add(&ingress.drops[id], 1);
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
    s->subscriber_drops = subscriber_losses;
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
    s->backlog = uxQueueMessagesWaiting(ingress.frames) + uxQueueMessagesWaiting(ingress.short_frames) +
                 uxQueueMessagesWaiting(ingress.csi);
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
    if (!known) *slot = (seen_t){.key = key, .min = e->rssi, .max = e->rssi};
    slot->last = e->meta.timestamp_us;
    slot->value = value;
    slot->times++;
    slot->sum += e->rssi;
    if (slot->min > e->rssi) slot->min = e->rssi;
    if (slot->max < e->rssi) slot->max = e->rssi;
    if (e->meta.type == OBS_BLE) {
        ble_obs_t *b = &e->ble;
        b->changed = known && !same;
        b->appearances = slot->times;
        b->last_us = slot->last;
        b->min = slot->min;
        b->max = slot->max;
        b->rssi_sum = slot->sum;
        pool->latest[slot - table] = *b;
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
    if (!ok) {
        a->invalid++;
        b->invalid++;
        return;
    }
    a->parsed++;
    b->parsed++;
    if (!passes(&cfg, e)) {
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
        if (cfg.wifi_monitor.deduplicate)
            duplicate = repeat(pool->frames, SEEN, fingerprint(f, sizeof(*f)), e->channel, e);
        if (f->has_src) protect(f->src, 6);
        if (f->has_dst) protect(f->dst, 6);
        if (f->has_bssid) protect(f->bssid, 6);
    } else if (id == RF_BLE) {
        ble_obs_t *f = &e->ble;
        uint8_t key[9] = {0};
        memcpy(key, f->addr, 6);
        key[6] = f->addr_type;
        key[7] = f->sid;
        key[8] = f->response;
        protect(f->addr, 6);
        if (f->addr_type != 255)
            duplicate =
                repeat(pool->devices, cfg.ble_monitor.records, fingerprint(key, sizeof(key)), value, e) &&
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
static bool drain(void)
{
    packet_t p;
    short_packet_t m;
    csi_packet_t c;
    monitor_event_t *e = &pool->event;
    bool work = false;
    if (xQueueReceive(ingress.frames, &p, 0)) {
        work = true;
        memset(e, 0, sizeof(*e));
        e->rssi = p.rssi;
        e->channel = p.channel;
        e->length = p.length;
        e->meta.timestamp_us = p.us;
        if (p.wifi) {
            e->meta.type = OBS_WIFI;
            e->wifi.phy = p.phy;
            e->wifi.rate = p.rate;
            process(RF_WIFI, p.channel && p.channel < 178 && parse_wifi(&e->wifi, p.bytes, p.n), 0);
        } else {
            e->meta.type = OBS_BLE;
            ble_obs_t *b = &e->ble;
            memcpy(b->addr, p.addr, 6);
            b->addr_type = p.addr_type;
            b->props = p.props;
            b->adv_type = p.adv_type;
            b->response = p.response;
            b->status = p.status;
            b->sid = p.sid;
            b->extended = p.extended;
            b->tx = p.tx;
            b->has_tx = p.tx != 127;
            process(RF_BLE, parse_ble(b, p.bytes, p.n), fingerprint(p.bytes, p.n));
        }
    }
    if (xQueueReceive(ingress.short_frames, &m, 0)) {
        work = true;
        memset(e, 0, sizeof(*e));
        e->meta.timestamp_us = m.us;
        e->channel = m.channel;
        e->length = m.length;
        e->rssi = m.rssi;
        bool valid = m.channel >= 11 && m.channel <= 26;
        if (m.ed) {
            e->meta.type = OBS_ED;
            e->dbm = m.rssi;
            process(RF_ED, valid, 0);
        } else {
            e->meta.type = OBS_154;
            e->mac.lqi = m.lqi;
            process(RF_154,
                    valid && m.length >= 4 && m.length <= 127 &&
                        parse_mac(&e->mac, m.bytes, m.length - 2),
                    0);
        }
    }
    if (xQueueReceive(ingress.csi, &c, 0)) {
        work = true;
        memset(e, 0, sizeof(*e));
        e->meta.timestamp_us = c.us;
        e->meta.type = OBS_CSI;
        e->rssi = c.rssi;
        e->channel = c.channel;
        e->length = e->csi.size = c.size;
        e->csi.first_word_invalid = c.invalid_word;
        e->csi.phy = c.phy;
        e->csi.rate = c.rate;
        memcpy(e->csi.src, c.src, 6);
        protect(e->csi.src, 6);
        memcpy(e->csi.iq, c.bytes, c.size);
        emit(e);
    }
    return work;
}
static void rotate(int64_t now)
{
    monitor_event_t *e = &pool->event;
    if (pool->window.from_us) {
        memset(e, 0, sizeof(*e));
        e->meta.timestamp_us = now;
        e->meta.type = OBS_STATS;
        e->stats = pool->window;
    }
    for (int i = 1; i < RF_COUNT; i++) {
        unsigned rx = atomic_load(&ingress.rx[i]), loss = atomic_load(&ingress.drops[i]);
        e->stats.counts[i].received = rx - pool->rx0[i];
        e->stats.counts[i].dropped = loss - pool->loss0[i];
        pool->rx0[i] = rx;
        pool->loss0[i] = loss;
    }
    if (pool->window.from_us) emit(e);
    memset(&pool->window, 0, sizeof(pool->window));
    pool->window.from_us = now;
    memset(pool->frames, 0, sizeof(pool->frames));
    memset(pool->devices, 0, sizeof(pool->devices));
}
void pipeline_config(const probe_config_t *c)
{
    xSemaphoreTake(mutex, portMAX_DELAY);
    // Only called after stop confirmation. Finish old packets with old filters.
    while (drain()) {
    }
    rotate(esp_timer_get_time());
    cfg = *c;
    xSemaphoreGive(mutex);
}
static void parser(void *arg)
{
    unsigned burst = 0;
    for (;;) {
        xSemaphoreTake(mutex, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (cfg.scheduler.stats_s && now - pool->window.from_us >= cfg.scheduler.stats_s * 1000000LL)
            rotate(now);
        bool work = drain();
        xSemaphoreGive(mutex);
        if (!work || ++burst == 64) {
            burst = 0;
            vTaskDelay(1);
        }
    }
}
esp_err_t pipeline_init(void)
{
    if (atomic_load(&available)) return ESP_OK;
    if (!pool) pool = heap_caps_calloc(1, sizeof(*pool), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ingress.frames) ingress.frames = xQueueCreate(24, sizeof(packet_t));
    if (!ingress.short_frames) ingress.short_frames = xQueueCreate(16, sizeof(short_packet_t));
    if (!ingress.csi) ingress.csi = xQueueCreate(4, sizeof(csi_packet_t));
    if (pool && ingress.frames && ingress.short_frames && ingress.csi) {
        esp_fill_random(salt, sizeof(salt));
        mutex = xSemaphoreCreateMutex();
        if (mutex) {
            if (xTaskCreate(parser, "observations", 6144, NULL, 5, NULL) == pdPASS) {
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
