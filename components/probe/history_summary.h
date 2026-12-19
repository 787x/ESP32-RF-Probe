#pragma once
#include "history.h"
#define SUMMARY_MAX 1024
typedef struct {
    uint64_t boot;
    int64_t bucket;
    uint32_t revision, session;
    uint8_t type, protocol, band, channel, addr_type;
    char identity[65];
} summary_key_t;
typedef struct {
    double sum;
    uint64_t n;
    int min, max;
} summary_metric_t;
typedef struct {
    summary_key_t key;
    int64_t first, last;
    uint64_t listen, planned, frames, air, dropped, missing, windows, valid, estimated, unknown;
    uint64_t stats_listen[RF_COUNT], received[RF_COUNT], losses[RF_COUNT];
    uint64_t types[8], phy[16], subtypes[48], rate_us[12];
    uint32_t stats_rows, stats_incomplete, storage_peak, records, rejected, rolled, snapshots, changes, unsynced, crossings;
    summary_metric_t signal, noise, ed, load, stations;
    char ssid[65], country[4];
    uint8_t primary, center, width, sec, gen;
} summary_group_t;
typedef struct {
    history_filter_t filter;
    uint32_t seconds, capacity;
    bool device, ssid, channel, protocol, band, type, combined, split;
    char identity[65];
} summary_options_t;
typedef struct {
    summary_options_t options;
    uint16_t slots[SUMMARY_MAX * 2];
    unsigned count, skipped, overflow;
    summary_group_t groups[];
} summary_table_t;
void summary_add(summary_table_t *table, const history_record_t *record);
