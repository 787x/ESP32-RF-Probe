#include "monitor_internal.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"
#include <string.h>

#define READERS 4
#define MAX_RECORDS 256
typedef struct {
    monitor_subscription_t id;
    monitor_options_t options;
    monitor_queue_t queue;
    uint16_t order[MAX_RECORDS], stride;
    uint16_t index, expected;
    uint8_t *data;
} reader_t;
static reader_t readers[READERS];
static uint32_t generation;
static atomic_uint drops;
static SemaphoreHandle_t guard;
bool readers_init(void)
{
    if (!guard) guard = xSemaphoreCreateMutex();
    return guard != NULL;
}
static reader_t *find_reader(uint32_t id)
{
    for (unsigned i = 0; i < READERS; i++)
        if (readers[i].id == id) return readers + i;
    return NULL;
}
static unsigned size_of(unsigned t, bool brief)
{
    static const uint16_t sizes[] = {sizeof(wifi_obs_t),
                                     sizeof(wifi_obs_t),
                                     sizeof(((monitor_event_t *)0)->csi),
                                     sizeof(ble_obs_t),
                                     sizeof(mac_obs_t),
                                     1,
                                     sizeof(monitor_stats_t),
                                     sizeof(((monitor_event_t *)0)->state),
                                     sizeof(monitor_channel_stats_t)};
    return offsetof(monitor_event_t, wifi) + (brief && t < OBS_STATS ? 0 : sizes[t]);
}
esp_err_t monitor_subscribe_ex(const monitor_options_t *o, monitor_subscription_t *id)
{
    if (!guard) return ESP_ERR_INVALID_STATE;
    if (!o || !id || !o->capacity || o->capacity > MAX_RECORDS || o->types >> OBS_COUNT ||
        o->protocols > 7 || o->bands > 3 || (unsigned)o->overflow > DROP_LOW)
        return ESP_ERR_INVALID_ARG;
    unsigned stride = 0;
    for (unsigned t = 0; t < OBS_COUNT; t++)
        if (!o->types || (o->types & (1u << t))) {
            unsigned n = size_of(t, o->metadata_only);
            if (n > stride) stride = n;
        }
    stride = (stride + 7) & ~7u;
    unsigned bytes = stride * o->capacity;
    if (o->budget && bytes > o->budget) return ESP_ERR_NO_MEM;
    uint8_t *data = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) return ESP_ERR_NO_MEM;
    xSemaphoreTake(guard, portMAX_DELAY);
    reader_t *r = find_reader(0);
    if (r) {
        do {
            generation++;
        } while (!generation || find_reader(generation));
        *id = r->id = generation;
        r->data = data;
        r->stride = stride;
        r->options = *o;
        r->queue = (monitor_queue_t){.capacity = o->capacity, .bytes = bytes};
        for (unsigned i = 0; i < o->capacity; i++)
            r->order[i] = i;
    }
    xSemaphoreGive(guard);
    if (!r) free(data);
    return r ? ESP_OK : ESP_ERR_NO_MEM;
}
esp_err_t monitor_subscribe(monitor_subscription_t *id)
{
    return monitor_subscribe_ex(&(monitor_options_t){.capacity = 96, .overflow = DROP_LOW}, id);
}
static monitor_event_t *at(reader_t *r, unsigned i)
{
    return (monitor_event_t *)(r->data + r->stride * r->order[i]);
}
static void remove_entry(reader_t *r, unsigned i, bool lost)
{
    if (lost) {
        if (at(r,i)->meta.type == OBS_STATS || at(r,i)->meta.type == OBS_CHANNEL)
            r->queue.lost_window = at(r,i)->window_id;
        r->queue.by_type[at(r, i)->meta.type]++;
        r->queue.dropped++;
        atomic_fetch_add(&drops, 1);
    }
    unsigned k = r->order[i], n = --r->queue.queued;
    memmove(&r->order[i], &r->order[i + 1], (n - i) * sizeof(*r->order));
    r->order[n] = k;
}
static esp_err_t access_reader(uint32_t id, monitor_event_t *e, monitor_queue_t *q)
{
    if (!guard || !id) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(guard, portMAX_DELAY);
    reader_t *r = find_reader(id);
    esp_err_t err = r ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (r) {
        if (q)
            *q = r->queue;
        else if (!e) {
            free(r->data);
            r->id = 0;
        } else if (!r->queue.queued)
            err = ESP_ERR_TIMEOUT;
        else {
            monitor_event_t *src = at(r, 0);
            memset(e, 0, sizeof(*e));
            memcpy(e, src, size_of(src->meta.type, r->options.metadata_only));
            remove_entry(r, 0, false);
        }
    }
    xSemaphoreGive(guard);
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
esp_err_t monitor_unsubscribe(uint32_t id)
{
    return access_reader(id, NULL, NULL);
}
static unsigned priority(const monitor_event_t *e)
{
    if (e->meta.type == OBS_STATS) return 4;
    if (e->meta.type == OBS_CHANNEL) return 3;
    if (e->meta.type == OBS_STATE) return e->state.error || e->state.phase == MON_FAULT ? 4 : 1;
    return 0;
}
// Five disjoint groups: Wi-Fi low/high, BLE, MAC, ED. Freeze membership
// until the trailer is queued, so a new subscriber never joins mid-batch.
void readers_batch(uint64_t window, const uint8_t counts[5])
{
    xSemaphoreTake(guard,portMAX_DELAY);
    for (reader_t *r=readers;r<readers+READERS;r++) {
        if (!r->id) continue;
        monitor_options_t *o=&r->options;
        unsigned n=!o->types || (o->types & (1u<<OBS_STATS));
        if (!o->types || (o->types & (1u<<OBS_CHANNEL))) {
            for (unsigned i=0;i<5;i++) {
                unsigned protocol=i<2?1:i==2?2:4;
                if (o->protocols && !(o->protocols & protocol)) continue;
                if (i<2 && o->bands && !(o->bands & (1u<<i))) continue;
                n+=counts[i];
            }
        }
        r->index=0;
        r->expected=n;
        if (n) {
            r->queue.closed_window=window;
            r->queue.windows_expected++;
            r->queue.last_expected=n;
            if(n>r->options.capacity) r->queue.undersized++;
        }
    }
}
void readers_send(const monitor_event_t *e)
{
    unsigned t = e->meta.type;
    rf_id_t id = t == OBS_CHANNEL ? e->channel_stats.protocol
                 : t == OBS_STATE ? e->state.owner
                 : t == OBS_STATS ? RF_NONE
                 : t <= OBS_CSI   ? RF_WIFI
                 : t == OBS_BLE   ? RF_BLE
                                  : RF_154;
    unsigned mask = id == RF_WIFI ? 1 : id == RF_BLE ? 2 : id ? 4 : 0;
    bool batch = e->generated && (t==OBS_CHANNEL || t==OBS_STATS);
    if (!batch) xSemaphoreTake(guard, portMAX_DELAY);
    for (reader_t *r = readers; r < readers + READERS; r++) {
        monitor_options_t *o = &r->options;
        if (!r->id || (o->types && !(o->types & (1u << t))) ||
            (mask && o->protocols && !(mask & o->protocols)) ||
            (id == RF_WIFI && o->bands && !(o->bands & (e->channel > 14 ? 2 : 1))))
            continue;
        monitor_queue_t *q = &r->queue;
        if (batch) r->index++;
        if (q->queued == q->capacity) {
            unsigned victim = q->capacity, level = priority(e);
            if(o->overflow==DROP_OLD) victim=0;
            for (unsigned i = 0; o->overflow==DROP_LOW && i < q->queued; i++) {
                unsigned p = priority(at(r, i));
                if (p < level || (p == level && victim == q->capacity &&
                                  (o->overflow == DROP_OLD || (o->overflow == DROP_LOW && level)))) {
                    victim = i;
                    level = p;
                    if (!p) break;
                }
            }
            if (victim == q->capacity) {
                if (batch) q->lost_window=e->window_id;
                q->by_type[t]++;
                q->dropped++;
                atomic_fetch_add(&drops, 1);
                continue;
            }
            remove_entry(r, victim, true);
        }
        monitor_event_t *dst=at(r,q->queued++);
        unsigned bytes=size_of(t,o->metadata_only);
        memcpy(dst,e,bytes);
        dst->payload_bytes=bytes - offsetof(monitor_event_t,wifi);
        if(!dst->payload_bytes) dst->detail=0;
        if(batch) {
            dst->delivery_window=q->windows_expected;
            dst->batch_index=r->index;
            dst->batch_count=r->expected;
        }
        if (q->queued > q->peak) q->peak = q->queued;
    }
    if (!batch || t==OBS_STATS)     xSemaphoreGive(guard);
}
void readers_purge(void)
{
    xSemaphoreTake(guard, portMAX_DELAY);
    for (reader_t *r = readers; r < readers + READERS; r++)
        if (r->id) {
            r->queue.privacy_purged += r->queue.queued;
            while (r->queue.queued)
                remove_entry(r, r->queue.queued - 1, true);
            memset(r->data, 0, r->queue.bytes);
        }
    xSemaphoreGive(guard);
}
void readers_status(monitor_status_t *s)
{
    xSemaphoreTake(guard, portMAX_DELAY);
    for (reader_t *r = readers; r < readers + READERS; r++)
        if (r->id) s->reader_bytes += r->queue.bytes;
    s->subscriber_drops = atomic_load(&drops);
    xSemaphoreGive(guard);
}
