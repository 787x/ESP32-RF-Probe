#pragma once
#include "monitor.h"
enum { HIST_LOSS = OBS_COUNT, HIST_ARCHIVE, HIST_DIAGNOSTIC };
typedef enum {
    H_UNINITIALIZED,
    H_BLANK,
    H_READY,
    H_INCOMPATIBLE,
    H_CORRUPT,
    H_IO,
    H_NO_HW
} history_state_t;
typedef struct {
    uint64_t first, last;
} history_range_t;
typedef struct {
    monitor_event_t event;
    uint64_t generation, token, first_window, first_sequence;
    uint32_t reader, windows, delivery_missing, storage_missing;
    uint16_t raw_bytes, encoded_bytes;
    uint8_t codec, protocol, band;
    bool persistent, pending, protected_record, archived, rolled;
    // System events: reason, affected type/reader, count/range.
    uint32_t reason, subject;
    uint64_t value, end;
} history_record_t;
typedef struct {
    history_state_t state;
    bool enabled, stopped, full, warning, write_limited, readonly, degraded;
    esp_err_t error, stop_result;
    uint32_t stop_ticket, unsettled_batches;
    uint64_t generation, high_id, oldest, newest, ack[4], written, erased, logical, generated;
    uint32_t total, quota, live, writable, reclaimable, protected_bytes, overhead, occupied,
        blank_bytes;
    uint32_t internal_free, internal_min, external_free, external_min, cache_capacity;
    uint32_t subscription_capacity[2], subscription_peak[2], undersized, last_expected;
    uint64_t lost_window, closed_window;
    history_range_t protected_ranges[8];
    uint32_t count[STORAGE_TYPES], bytes[STORAGE_TYPES], delivery[OBS_COUNT],
        cache_loss[STORAGE_TYPES], write_loss[STORAGE_TYPES], filtered[STORAGE_TYPES], purged,
        partial_batches, missing_batches;
    uint32_t cache, peak, pending, records, sub_bytes, stack, allocated, compressed, saved_bytes,
        flushed, last_eviction, last_evicted_type, write_errors, rollups, evicted[6], io_errors,
        erase_errors, recovery_errors, reads, exports, rate, peak_rate;
    int64_t last_commit_us;
    uint64_t forecast_s;
} history_status_t;
typedef struct {
    uint64_t from, to, boot;
    int64_t since_us, until_us;
    uint32_t types, session, revision;
    uint8_t protocol, band, channel;
    bool utc, reverse, cache;
} history_filter_t;
typedef struct {
    uint64_t generation, after, limit, epoch;
    uint32_t filter_hash;
    bool started, done;
} history_cursor_t;
typedef enum { H_RECORD, H_GAP, H_END, H_STALE, H_ERROR, H_MORE } history_result_t;
// All public operations use internal task stacks. Filter bounds are inclusive for IDs,
// [since, until) for time. A zero selector is unrestricted. Reuse an unchanged filter.
// Start with a zero cursor, or generation + after for forward incremental reads.
// RAM records (token != 0, id == 0) are provisional, including RAM-only aggregates.
// Use generation + epoch + after to resume RAM. Reverse after is inclusive.
// A call returns at most one item. Continue on H_GAP and H_MORE. H_END ends this snapshot.
esp_err_t history_status(history_status_t *out);
history_result_t history_next(const history_filter_t *filter, history_cursor_t *cursor,
                              history_record_t *out, history_range_t *gap);
esp_err_t history_flush(void);
esp_err_t history_format(void);
esp_err_t history_protect(uint64_t generation, history_range_t range, bool enable);
// Explicit cumulative durable ACK for ALL IDs through this point, including skipped types.
// Never derive it from a filtered read. Slots 0..3 are stable across boots.
esp_err_t history_ack(uint64_t generation, unsigned client, uint64_t through);
esp_err_t history_clear(uint64_t generation, const history_filter_t *filter, bool preview,
                        unsigned *removed);
typedef struct {
    history_range_t ids;
    unsigned type, reason, bytes;
} history_victim_t;
esp_err_t history_preview(unsigned type, history_victim_t *out);
typedef enum { H_BINARY, H_CBOR, H_JSONL, H_CSV } history_format_t;
typedef bool (*history_sink_t)(void *context, const void *data, size_t bytes);
// One record per call. False from sink aborts without advancing the cursor.
// Discard any partial output for that call before retrying.
history_result_t history_export(const history_filter_t *filter, history_cursor_t *cursor,
                                history_format_t format, unsigned chunk, history_sink_t sink,
                                void *context);
