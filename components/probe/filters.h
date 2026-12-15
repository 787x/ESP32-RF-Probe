#pragma once
#include "monitor.h"
bool filters_valid(const probe_config_t *c);
bool passes(const probe_config_t *c, const monitor_event_t *e);
unsigned channels(const char *list, uint8_t *out, bool wifi, bool low, bool high);
#define MAX_CHANNELS 42
unsigned wifi_dwell(const probe_config_t *c, unsigned ch);
bool listed_channel(const char *s, unsigned ch);
bool region_candidate(const char *cc, unsigned ch);
bool csi_pass(const probe_config_t *c, unsigned ch, unsigned phy, int rssi, const uint8_t *src);
unsigned channel_bit(unsigned ch);
