#pragma once
#include "monitor.h"
bool filters_valid(const probe_config_t *c);
bool passes(const probe_config_t *c, const monitor_event_t *e);
unsigned channels(const char *list, uint8_t *out, bool wifi, bool low, bool high);
unsigned channel_bit(unsigned ch);
