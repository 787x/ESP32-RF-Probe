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
    uint32_t retry_keys[128];
    int64_t retry_until[128];
    unsigned retry_count;
    bool compensating;
    unsigned capacity, ap_slots, ble_slots, snapshot_index, allocated;
    int64_t stop_at, retry_at, snapshot_at, deadline, last[STORAGE_TYPES];
    uint64_t serial, flush_to;
    bool stop_sent, draining, flushing, stop_requested;
    history_record_t incoming, trial;
    probe_record_meta_t source;
    struct {
        uint32_t key, value;
    } changes[128];
    history_record_t records[];
} h_cache_t;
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
