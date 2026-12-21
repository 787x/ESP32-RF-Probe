#pragma once
#include "history.h"
#define SUMMARY_CODES 4
#define SUMMARY_MAX 1024
typedef struct {
    uint64_t boot;
    int64_t bucket;
    uint32_t revision, session;
    uint8_t type, protocol, band, channel, addr_type, primary, center, width;
    char identity[65];
} summary_key_t;
typedef struct {
    double sum;
    uint64_t n;
    int min, max;
} summary_metric_t;
typedef struct {
    summary_key_t key;
    uint16_t index;
    int64_t first, last;
    uint64_t listen, planned, frames, air, dropped, missing, windows, valid, estimated, unknown;
    uint64_t stats_listen[RF_COUNT], received[RF_COUNT], losses[RF_COUNT];
    uint64_t types[8], phy[16], subtypes[48], rate_us[12];
    uint64_t unknown_windows;
    uint16_t scopes;
    uint32_t stats_rows, stats_incomplete, storage_peak, records, rejected, rolled, snapshots, changes, unsynced, crossings;
    summary_metric_t signal, noise, ed, load, stations;
    char ssid[65], country[4], codes[SUMMARY_CODES][4];
    uint8_t country_count;
    bool codes_truncated, country_missing;
    uint8_t primary, center, width, sec, gen;
} summary_group_t;
typedef struct {
    history_filter_t filter;
    uint32_t seconds, capacity;
    bool device, ssid, channel, protocol, band, type, combined, split;
    char identity[65];
    char country[5];
} summary_options_t;
typedef struct {
    summary_options_t options;
    uint16_t slots[SUMMARY_MAX * 2], last_ap[SUMMARY_MAX * 2];
    unsigned count, skipped, overflow;
    bool allocation_failed;
    summary_group_t *blocks[SUMMARY_MAX / 16];
} summary_table_t;
static inline summary_group_t *summary_group(summary_table_t *t, unsigned i)
{
    return &t->blocks[i / 16][i % 16];
}
void summary_reset(summary_table_t *table);
void summary_add(summary_table_t *table, const history_record_t *record);
