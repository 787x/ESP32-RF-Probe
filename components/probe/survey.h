#pragma once
#include "monitor.h"
typedef struct {
    monitor_channel_stats_t channels[RF_COUNT][178];
    monitor_plan_entry_t plan[178];
    uint16_t loads[178][128];
    uint64_t keys[178][128];
    int64_t since, until, confirmed, uncertain_end;
    rf_id_t owner;
    unsigned channel;
} survey_t;
unsigned airtime_us(const wifi_obs_t *f, unsigned length, unsigned channel);
void survey_observe(survey_t *s, monitor_channel_stats_t *a, const monitor_event_t *e, bool valid,
                    const probe_config_t *c, uint64_t key);
void survey_close(monitor_channel_stats_t *a, rf_id_t id, unsigned ch, const monitor_stats_t *w,
                  const probe_config_t *c, bool unavailable);
void survey_settle(survey_t *s, monitor_stats_t *w, int64_t boundary);
void survey_charge(survey_t *s, monitor_stats_t *w, int64_t end);
