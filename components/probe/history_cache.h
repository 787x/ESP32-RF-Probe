#pragma once
#include "history_store.h"
typedef struct {
    uint32_t window, index, count, generated, lost;
} h_batch_t;
typedef struct {
    monitor_subscription_t sub[2];
    monitor_queue_t queue[2];
    h_batch_t batch;
    uint32_t stop_epoch;
    struct {
        uint32_t key;
        int64_t until;
        uint32_t session, revision;
        unsigned type;
    } requests[128];
    unsigned retry_count, pending_type[2], expire_cursor;
    bool compensating;
    struct {
        int64_t due, start;
        unsigned position, offset;
        bool matched, deferred;
    } walk[4]; // periodic AP/BLE, compensation AP/BLE
    bool prefer_retry[2];
    unsigned capacity, ap_slots, ble_slots, allocated;
    int64_t stop_at, deadline, last[STORAGE_TYPES];
    uint64_t serial, flush_to;
    bool stop_sent, draining, flushing, stop_requested;
    history_record_t incoming, trial;
    probe_record_meta_t source;
    struct {
        uint32_t key, value;
        uint64_t token;
        int64_t until;
    } changes[128];
    history_record_t records[];
} h_cache_t;
void h_snapshots(h_store_t *s, h_cache_t *c,
                 esp_err_t (*read_slot)(unsigned, unsigned, monitor_event_t *),
                 int64_t (*clock_us)(void));
void h_consume(h_store_t *s, h_cache_t *c, bool snapshot);
void h_queue(h_store_t *s, h_cache_t *c, unsigned ix, const monitor_queue_t *q);
bool h_drain(h_store_t *s, h_cache_t *c, unsigned budget, bool force);
void h_notice(h_store_t *s, h_cache_t *c, unsigned type, unsigned reason, unsigned subject,
              uint64_t value, uint64_t end);
history_result_t h_cached(h_store_t *s, h_cache_t *c, const history_filter_t *f,
                          history_cursor_t *cursor, history_record_t *r, history_range_t *gap);

// Loss counters are boot-local. Saturate rather than wrap a busy device to zero.
static inline void h_loss(uint32_t *counter, uint32_t delta)
{
    *counter = UINT32_MAX - *counter < delta ? UINT32_MAX : *counter + delta;
}
