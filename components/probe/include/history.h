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
    uint64_t generation, token;
    // HR3 AP/BLE with sequence=reader=0: snapshot_us is creation time.
    // Zero denotes a legacy snapshot with unverified source and RSSI.
    union { uint64_t first_window, snapshot_us; };
    uint64_t first_sequence;
    uint32_t reader, windows, delivery_missing, storage_missing;
    uint16_t raw_bytes, encoded_bytes;
    uint8_t codec, protocol, band;
    bool persistent, pending, protected_record, archived, rolled;
    bool compensated; // RAM bookkeeping only, never part of HR3.
    // System events: reason, affected type/reader, count/range.
    uint32_t reason, subject;
    uint64_t value, end;
} history_record_t;
static inline bool history_snapshot(const history_record_t *r)
{
    unsigned t = r->event.meta.type;
    return (t == OBS_AP || t == OBS_BLE) && !r->reader && !r->event.sequence;
}
static inline bool history_source_valid(const history_record_t *r)
{
    return r->event.meta.boot_id && (!history_snapshot(r) || r->snapshot_us);
}
// Instantaneous dBm only, including CSI with or without IQ. Zero is valid.
// ED uses event.dbm. Aggregated signal and noise belong to the stats payload.
static inline bool history_rssi_valid(const history_record_t *r)
{
    unsigned t = r->event.meta.type;
    return (t == OBS_AP || t == OBS_BLE || t == OBS_WIFI || t == OBS_CSI || t == OBS_154) &&
           history_source_valid(r) && r->event.rssi != 127;
}
typedef enum { H_INDEX_NONE, H_INDEX_SCANNING, H_INDEX_PARTIAL, H_INDEX_COMPLETE } history_index_t;
typedef enum {
    H_STOP_IDLE, H_STOP_PENDING, H_STOP_RETRY, H_STOP_SUBMITTING, H_STOP_RUNNING,
    H_STOP_DONE, H_STOP_EXPIRED, H_STOP_CANCELLED, H_STOP_FAILED
} history_stop_t;
typedef struct {
    history_state_t state;
    // Boot-local saturating counters. Arrays are [AP, BLE]. Misses are
    // completed searches without a match, not confirmed permanent loss.
    uint32_t retry_pending, retry_accepted, retry_committed, retry_expired,
        retry_replaced, retry_missed, retry_deferred, retry_cancelled;
    uint32_t snapshot_accepted[2], snapshot_committed[2], snapshot_skipped[2],
        snapshot_rounds[2], snapshot_overruns[2], snapshot_position[2];
    history_index_t index_state;
    history_stop_t stop_state;
    uint32_t stop_attempts, stop_plan;
    // Successful partition operations since mount. Subsets overlap the totals.
    uint64_t control_program, data_program, retirement_program, rotation_program;
    uint32_t control_erases, data_erases;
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
    uint32_t cache, peak, pending, records, sub_bytes, stack, allocated, compressed,
        flushed, last_eviction, last_evicted_type, write_errors, rollups, evicted[6], io_errors,
        erase_errors, recovery_errors, reads, exports, rate, peak_rate;
    uint64_t saved_bytes, comp_raw_bytes, comp_enc_bytes, comp_span_bytes, comp_encode_us, comp_decode_us;
    uint32_t block_target, data_sectors;
    uint32_t block_count, block_rows, block_span, block_cache_hits, index_bytes, block_cache_bytes;
    uint64_t migration_program, delete_program;
    uint32_t comp_budget_fallbacks, comp_memory_fallbacks;
    uint32_t comp_codec_count[6], comp_fallbacks, comp_pressure_fallbacks, comp_errors;
    uint64_t comp_type_raw[STORAGE_TYPES], comp_type_enc[STORAGE_TYPES],
        comp_type_span[STORAGE_TYPES];
    uint8_t comp_mode_active;
    bool comp_legacy_locked;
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
// Only COMPLETE supports sync. PARTIAL permits verified single-ID salvage only.
// H_ERROR never advances the Flash cursor. Do not ACK unknown ranges.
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
