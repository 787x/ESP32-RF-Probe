#include "filters.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

// SDK wifi_5g_channel_bit_t uses one-based bit positions. Exclude DFS.
unsigned channel_bit(unsigned c)
{
    if (c >= 36 && c <= 48 && !(c % 4)) return 1 + (c - 36) / 4;
    if (c >= 149 && c <= 177 && !((c - 149) % 4)) return 21 + (c - 149) / 4;
    return 0;
}
unsigned channels(const char *s, uint8_t *out, bool wifi, bool low, bool high)
{
    unsigned n = 0;
    while (*s) {
        if (!isdigit((unsigned char)*s) || *s == '0') return 0;
        char *end;
        unsigned long v = strtoul(s, &end, 10);
        if (v > 177 || (wifi ? !(v <= 14 ? low : high && channel_bit(v)) : v < 11 || v > 26)) return 0;
        if (memchr(out, v, n)) return 0;
        out[n++] = v;
        if (!*end) break;
        if (*end != ',' || !end[1]) return 0;
        s = end + 1;
    }
    return n;
}
static bool valid(const char *s, unsigned a, unsigned b, unsigned d)
{
    while (*s) {
        unsigned n = strcspn(s, ",");
        if (!n || (a ? n != a && n != b && n != d : n > 32)) return false;
        if (a && strspn(s, "0123456789abcdefABCDEF") != n) return false;
        s += n;
        if (*s && !*++s) return false;
    }
    return true;
}
bool filters_valid(const probe_config_t *c)
{
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    const typeof(c->ble_monitor) *b = &c->ble_monitor;
    const typeof(c->ieee802154) *m = &c->ieee802154;
    uint8_t tmp[32];
    if (*w->channels && !strcmp(c->region.country, "00")) {
        unsigned count = channels(w->channels, tmp, true, w->band24, w->band5);
        for (unsigned i = 0; i < count; i++)
            if (tmp[i] > 11 && (tmp[i] < 36 || tmp[i] > 48)) return false;
    }
    return (!w->enabled || w->management || w->control || w->data) &&
           (!*w->channels || channels(w->channels, tmp, true, w->band24, w->band5)) &&
           valid(w->ssids, 0, 0, 0) && valid(w->bssids, 12, 0, 0) && valid(b->addresses, 12, 0, 0) &&
           valid(b->uuids, 4, 8, 32) && valid(b->manufacturers, 4, 0, 0) &&
           (!m->enabled || m->energy || m->receive_enabled) && !(m->ed_us % 16) &&
           (!*m->channels || channels(m->channels, tmp, false, 0, 0)) &&
           (!*m->ed_channels || channels(m->ed_channels, tmp, false, 0, 0)) && valid(m->pans, 4, 0, 0) &&
           valid(m->addresses, 4, 16, 0);
}
static bool match(const char *s, const uint8_t *v, unsigned n, bool hex, bool reverse)
{
    if (!*s) return true;
    if (!n) return false;
    char buf[32];
    if (hex) {
        static const char digits[] = "0123456789ABCDEF";
        for (unsigned i = 0; i < n; i++) {
            uint8_t x = v[reverse ? n - 1 - i : i];
            buf[2 * i] = digits[x >> 4];
            buf[2 * i + 1] = digits[x & 15];
        }
        v = (uint8_t *)buf;
        n *= 2;
    }
    while (*s) {
        size_t len = strcspn(s, ",");
        if (len == n && !(hex ? strncasecmp(s, (const char *)v, n) : memcmp(s, v, n))) return true;
        s += len;
        if (*s) s++;
    }
    return false;
}
static bool id16(const char *s, uint16_t id, bool present)
{
    return match(s, (const uint8_t *)&id, present ? 2 : 0, true, true);
}
bool passes(const probe_config_t *c, const monitor_event_t *e)
{
    if (e->meta.type == OBS_ED) return true;
    if (e->meta.type == OBS_BLE) {
        const ble_obs_t *a = &e->ble;
        const typeof(c->ble_monitor) *b = &c->ble_monitor;
        if (e->rssi < -(int)b->rssi_floor || !match(b->addresses, a->addr, 6, true, true) ||
            !id16(b->manufacturers, a->company, a->has_company))
            return false;
        if (!*b->uuids) return true;
        for (int i = 0; i < a->uuid_count; i++)
            if (match(b->uuids, a->uuid[i], a->uuid_size[i], true, true)) return true;
        return false;
    }
    if (e->meta.type == OBS_154) {
        const mac_obs_t *a = &e->mac;
        const typeof(c->ieee802154) *m = &c->ieee802154;
        return e->rssi >= -(int)m->rssi_floor && (m->frame_types & (1u << a->type)) &&
               (id16(m->pans, a->src_pan, a->has_src_pan) || id16(m->pans, a->dst_pan, a->has_dst_pan)) &&
               (match(m->addresses, a->src, a->src_mode == 3 ? 8 : a->src_mode, true, true) ||
                match(m->addresses, a->dst, a->dst_mode == 3 ? 8 : a->dst_mode, true, true));
    }
    const wifi_obs_t *a = &e->wifi;
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    return e->rssi >= -(int)w->rssi_floor && (w->subtypes & (1u << a->subtype)) &&
           (a->type == 0   ? w->management
            : a->type == 1 ? w->control
                           : w->data) &&
           match(w->ssids, a->ssid, a->ssid_len, false, false) &&
           match(w->bssids, a->bssid, a->has_bssid ? 6 : 0, true, false);
}
