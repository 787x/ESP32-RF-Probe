#include "filters.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

// SDK wifi_5g_channel_bit_t uses one-based bit positions.
unsigned channel_bit(unsigned c)
{
    if (c >= 36 && c <= 64 && !(c % 4)) return 1 + (c - 36) / 4;
    if (c >= 100 && c <= 144 && !(c % 4)) return 9 + (c - 100) / 4;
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
bool listed_channel(const char *s, unsigned ch)
{
    uint8_t list[MAX_CHANNELS];
    return memchr(list, ch, channels(s, list, true, true, true)) != NULL;
}
bool region_candidate(const char *cc, unsigned ch)
{
    static const struct {
        char cc[3];
        uint16_t low;
        uint32_t high;
    } rules[] = {
#include "regulatory.inc"
    };
    for (unsigned i = 0; i < sizeof(rules) / sizeof(*rules); i++)
        if (!strcmp(rules[i].cc, cc))
            return ch <= 14 ? (rules[i].low & (1u << ch)) : (rules[i].high & (1u << channel_bit(ch)));
    return false;
}
static int overrides(const probe_config_t *c, unsigned ch)
{
    const char *s = c->wifi_monitor.dwell;
    uint8_t used[178] = {0};
    int result = 0;
    while (*s) {
        char *end;
        if (*s < '1' || *s > '9') return -1;
        unsigned long v = strtoul(s, &end, 10);
        if (v > 177 || used[v] || (v > 14 && !channel_bit(v)) || *end != ':') return -1;
        used[v] = 1;
        s = end + 1;
        if (*s < '1' || *s > '9') return -1;
        unsigned long ms = strtoul(s, &end, 10);
        if (ms < 10 || ms > 1000) return -1;
        if (ch == v) result = ms;
        if (!*end) break;
        if (*end != ',' || !end[1]) return -1;
        s = end + 1;
    }
    return result;
}
unsigned wifi_dwell(const probe_config_t *c, unsigned ch)
{
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    int ms = overrides(c, ch);
    unsigned band = ch <= 14 ? w->dwell24_ms : w->dwell5_ms;
    return ms > 0 ? (unsigned)ms : band ? band : w->dwell_ms;
}
bool filters_valid(const probe_config_t *c)
{
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    const typeof(c->ble_monitor) *b = &c->ble_monitor;
    const typeof(c->ieee802154) *m = &c->ieee802154;
    uint8_t tmp[MAX_CHANNELS];
    if ((w->dwell24_ms && w->dwell24_ms < 10) || (w->dwell5_ms && w->dwell5_ms < 10) ||
        overrides(c, 0) < 0 || (*w->exclude && !channels(w->exclude, tmp, true, true, true)) ||
        (*w->csi_channels && !channels(w->csi_channels, tmp, true, w->band24, w->band5)) ||
        !valid(w->csi_sources, 12, 0, 0) || (w->csi && !w->csi_raw && !w->csi_summary))
        return false;
    unsigned count = channels(w->channels, tmp, true, w->band24, w->band5);
    if (w->order == 2 && count != 1) return false;
    unsigned usable = 0;
    for (unsigned ch = 1; ch <= 177; ch++) {
        if (ch <= 14 ? !w->band24 : !w->band5 || !channel_bit(ch)) continue;
        if (count && !memchr(tmp, ch, count)) continue;
        if (listed_channel(w->exclude, ch)) continue;
        if (!w->dfs && ch >= 52 && ch <= 144) {
            if (count) return false;
            continue;
        }
        if (region_candidate(c->region.country, ch)) usable++;
        else if (count) return false;
    }
    if ((w->enabled || count) && !usable) return false;
    return (!w->enabled || w->management || w->control || w->data) &&
           (!*w->channels || channels(w->channels, tmp, true, w->band24, w->band5)) &&
           valid(w->ssids, 0, 0, 0) && valid(w->bssids, 12, 0, 0) && valid(b->addresses, 12, 0, 0) &&
           valid(b->uuids, 4, 8, 32) && valid(b->manufacturers, 4, 0, 0) &&
           (!m->enabled || m->energy || m->receive_enabled) && !(m->ed_us % 16) &&
           (!*m->channels || channels(m->channels, tmp, false, 0, 0)) &&
           (!*m->ed_channels || channels(m->ed_channels, tmp, false, 0, 0)) && valid(m->pans, 4, 0, 0) &&
           valid(m->addresses, 4, 16, 0);
}
esp_err_t monitor_preview(const probe_config_t *c, unsigned ch, monitor_plan_entry_t *out)
{
    if (!c || !out || !ch || ch > 177 || (ch > 14 && !channel_bit(ch))) return ESP_ERR_INVALID_ARG;
    esp_err_t err = probe_validate(c);
    if (err) return err;
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    *out = (monitor_plan_entry_t){.dwell_ms = wifi_dwell(c, ch), .dfs = ch >= 52 && ch <= 144};
    out->requested = *w->channels ? listed_channel(w->channels, ch) : (ch <= 14 ? w->band24 : w->band5);
    out->state = !w->enabled || !out->requested             ? CH_DISABLED
                 : listed_channel(w->exclude, ch)           ? CH_EXCLUDED
                 : !region_candidate(c->region.country, ch) ? CH_REGULATORY
                 : out->dfs && !w->dfs                      ? CH_DFS_OFF
                                                            : CH_PENDING;
    return ESP_OK;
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
               (id16(m->pans, a->src_pan, a->has_src_pan) ||
                id16(m->pans, a->dst_pan, a->has_dst_pan)) &&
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

bool csi_pass(const probe_config_t *c, unsigned ch, unsigned phy, int rssi, const uint8_t *src)
{
    const typeof(c->wifi_monitor) *w = &c->wifi_monitor;
    return w->csi && ch && ch <= 177 && phy < 16 && (ch <= 14 ? w->band24 : w->band5) &&
           (w->csi_phy & (1u << phy)) && rssi >= -(int)w->csi_floor &&
           (!*w->csi_channels || listed_channel(w->csi_channels, ch)) &&
           match(w->csi_sources, src, 6, true, false);
}
