#pragma once
#include "monitor.h"
// Callers zero the destination. Length excludes FCS.
bool parse_wifi(wifi_obs_t *a, const uint8_t *p, size_t n);
bool parse_ble(ble_obs_t *a, const uint8_t *p, size_t n);
bool parse_mac(mac_obs_t *a, const uint8_t *p, size_t n);
