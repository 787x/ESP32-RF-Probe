#pragma once
#include "probe.h"
#include "history.h"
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
