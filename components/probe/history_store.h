#pragma once
#include "history_codec.h"
#include "history_policy.h"
#define PAGE 4096u
#define CONTROL 16u
#define PAGES (PROBE_HISTORY_BYTES / PAGE)
#define SLOTS 32
#define LOCKS 8
#define H_ROWS 32u
#define H_INPUT 16384u
#define H_BLOCKS (PAGE / 64u) // minimum physical HR4 span, including bitmap
typedef struct {
    history_record_t rows[H_ROWS];
    uint8_t input[H_INPUT], wire[PAGE], trial[PAGE], migration[PAGE], pending_wire[PAGE];
    unsigned key, length, count;
} h_block_t;
#define RECENT 1024
typedef struct {
    // RAM only. The persisted directory never depends on compiler bitfield layout.
    uint64_t boot, first;
    union {
        uint64_t legacy[SLOTS];
        uint32_t delta[H_BLOCKS];
    } id;
    uint32_t mask[H_BLOCKS];
    struct {
        uint16_t start_word : 10;
        uint16_t rows : 6;
    } unit[H_BLOCKS];
    // Independent 10-bit spans (words minus one) for partial salvage.
    uint8_t length_low[H_BLOCKS], length_high[H_BLOCKS / 4];
    int64_t first_us, last_us, min_stamp;
    uint16_t used, live;
    uint8_t count, type, channel, protocol;
    bool hr4, sealed, rolled, mixed, incompatible, mixed_radio;
} h_page_t;

// Only the forward summary cursor can see retired images. Protected by the store mutex.
typedef struct {
    h_page_t index;
    uint8_t data[PAGE];
} h_image_t;
typedef struct {
    uint64_t id;
    uint16_t page, slot;
} h_front_t;
typedef struct {
    uint64_t after, high;
    h_front_t heap[PAGES];
    uint16_t source[PAGES];
    unsigned size;
    bool initialized;
    unsigned count, capacity;
    bool stale;
    h_image_t images[];
} h_view_t;
typedef struct {
    bool (*read)(unsigned, void *, unsigned);
    bool (*write)(unsigned, const void *, unsigned);
    bool (*erase)(unsigned);
} h_io_t;
typedef struct {
    history_status_t status;
    storage_config_t config;
    history_rule_t rules[STORAGE_TYPES];
    history_range_t locks[LOCKS];
    uint64_t serial, boot, checkpoint, removals, deletions;
    h_view_t *view;
    int64_t now;
    uint32_t plan, marker;
    unsigned retire, slot, head, free_pages, maintenance, sweep;
    // Zero is not a valid hint because the control area precedes the data pages.
    uint32_t recent[RECENT];
    uint16_t by_first[PAGES], sorted_count;
    uint16_t occupied[PAGES], used_pages;
    bool initial_torn, allocated[PAGES], under_pressure, legacy_only;
    h_page_t pages[PAGES];
    h_io_t io;
    h_block_t block;
    history_codec_t codec;
    h_encode_meta_t last_encode;
    uint8_t buf[PAGE];
    history_record_t single, work, aggregate, next;
} h_store_t;
unsigned h_block_span(unsigned n);
unsigned h_pack(h_store_t *s, history_record_t **rows, unsigned count, unsigned mode,
                unsigned target, uint64_t first);
bool h_unpack(h_store_t *s, uint8_t *p, unsigned n, unsigned key);
bool h_cursor(const history_filter_t *f, history_cursor_t *cur);
void h_open_view(h_store_t *s);
bool h_mount(h_store_t *s, h_io_t io, uint64_t generation);
bool h_format(h_store_t *s, uint64_t generation);
void h_configure(h_store_t *s, const storage_config_t *c);
unsigned h_append_batch(h_store_t *s, history_record_t **rows, unsigned count);
bool h_append(h_store_t *s, history_record_t *r);
bool h_ack(h_store_t *s, unsigned client, uint64_t through);
bool h_protect(h_store_t *s, history_range_t range, bool enable);
bool h_victim(h_store_t *s, unsigned t, history_victim_t *out);
bool h_maintain(h_store_t *s);
bool h_erase_record(h_store_t *s, uint64_t id);
void h_space(h_store_t *s);
// Synchronous visitor under the caller's lock. The row is borrowed only for
// this call. The visitor must not re-enter the store or retain the pointer.
typedef void (*h_visit_fn)(void *, const history_record_t *);
history_result_t h_visit(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                         history_range_t *gap, h_visit_fn visit, void *context);
history_result_t h_next(h_store_t *s, const history_filter_t *f, history_cursor_t *c,
                        history_record_t *r, history_range_t *gap);
