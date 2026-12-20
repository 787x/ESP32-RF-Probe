#pragma once
#include "probe.h"
#include "history.h"
#include "history_summary.h"
typedef struct {
    uint64_t generation, high, epoch, removals, deletions, serial;
    unsigned count;
    history_record_t *ram;
} summary_snapshot_t;
esp_err_t summary_snapshot(summary_snapshot_t *snap, const summary_options_t *options);
unsigned summary_detach(void);
history_result_t summary_step(const summary_snapshot_t *snap, summary_table_t *table,
                              const history_filter_t *filter, history_cursor_t *cur, uint64_t *gaps);
void history_start(const probe_config_t *cfg);
esp_err_t history_stage(const probe_config_t *cfg);
void history_finish(const probe_config_t *adopted);
void history_suspend(void);
probe_cap_t history_capability(probe_feature_t feature);
unsigned history_export_limit(void);
void history_exported(void);
void readers_history_boundary(void);
esp_err_t readers_history_prepare(const monitor_options_t *o, monitor_subscription_t *id,
                                  unsigned ix, monitor_subscription_t previous);
uint32_t monitor_plan_epoch(void);
esp_err_t monitor_stop_epoch(uint32_t expected, uint32_t *ticket);
