#pragma once
#include "probe_config.h"
typedef struct {
    unsigned dest, detail, priority, hz, days, quota, min;
} history_rule_t;
bool history_rule(const char *s, history_rule_t *out);
bool history_valid(const storage_config_t *s);
void history_field(probe_field_t *f);
