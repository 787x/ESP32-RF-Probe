#include "parse.h"
#include <string.h>
static unsigned le(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t suite(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static bool rsn(wifi_obs_t *a, const uint8_t *p, size_t n)
{
    if (n < 8 || le(p) != 1) return false;
    a->group_cipher = suite(p + 2);
    unsigned k = le(p + 6);
    if (!k || 8 + 4 * k + 2 > n) return false;
    a->pairwise = suite(p + 8);
    p += 8 + 4 * k;
    n -= 8 + 4 * k;
    k = le(p);
    if (!k || 2 + 4 * k > n) return false;
    a->akm = suite(p + 2);
    a->rsn = true;
    return true;
}
bool parse_wifi(wifi_obs_t *a, const uint8_t *p, size_t n)
{
    if (n < 10 || (p[0] & 3)) return false;
    a->type = (p[0] >> 2) & 3;
    unsigned t = a->subtype = p[0] >> 4;
    unsigned ds = p[1] & 3;
    if (a->type == 3) return false;
    if (a->type == 1) {
        memcpy(a->dst, p + 4, 6);
        a->has_dst = true;
        if (t == 12 || t == 13) return true;
        if (n < 16) return false;
        if (t != 7) {
            memcpy(a->src, p + 10, 6);
            a->has_src = true;
        }
        return true;
    }
    if (n < 24 || (a->type == 0 && ds) || (ds == 3 && n < 30)) return false;
    memcpy(a->src, p + (ds == 3 ? 24 : ds == 2 ? 16 : 10), 6);
    memcpy(a->dst, p + (ds & 1 ? 16 : 4), 6);
    a->has_src = a->has_dst = true;
    if (ds != 3) {
        memcpy(a->bssid, p + (ds == 1 ? 4 : ds == 2 ? 10 : 16), 6);
        a->has_bssid = true;
    }
    if (a->type == 2 || (p[1] & 64)) return true;
    size_t off = 24 + ((p[1] & 128) ? 4 : 0);
    if (n < off) return false;
    p += off;
    n -= off;
    switch (t) {
    case 8:
    case 5:
        if (n < 12) return false;
        a->beacon_interval = le(p + 8);
        a->capabilities = le(p + 10);
        off = 12;
        break;
    case 0:
        off = 4;
        break;
    case 2:
        off = 10;
        break;
    case 1:
    case 3:
        off = 6;
        break;
    case 4:
        off = 0;
        break;
    case 10:
    case 12:
        return n >= 2;
    case 11:
        return n >= 6;
    default:
        return true;
    }
    if (n < off) return false;
    if (t < 4) a->capabilities = le(p);
    a->privacy = !!(a->capabilities & 16);
    p += off;
    n -= off;
    while (n) {
        if (n < 2 || p[1] > n - 2) return false;
        unsigned tag = *p, len = p[1];
        p += 2;
        n -= 2;
        switch (tag) {
        case 0:
            if (len > 32) return false;
            if (!a->has_ssid) {
                a->has_ssid = true;
                a->ssid_len = len;
                memcpy(a->ssid, p, len);
                a->hidden = true;
                for (unsigned i = 0; i < len; i++)
                    if (p[i]) a->hidden = false;
            }
            break;
        case 1:
        case 50: {
            unsigned k = sizeof(a->rates) - a->rates_len;
            if (k > len) k = len;
            memcpy(a->rates + a->rates_len, p, k);
            a->rates_len += k;
            break;
        }
        case 7:
            if (len < 3) return false;
            memcpy(a->country, p, 3);
            break;
        case 48:
            if (!rsn(a, p, len)) return false;
            break;
        case 221:
            if (!a->vendor_len) {
                a->vendor_len = len > 16 ? 16 : len;
                memcpy(a->vendor, p, a->vendor_len);
            }
            break;
        }
        p += len;
        n -= len;
    }
    return true;
}
static void uuid(ble_obs_t *a, const uint8_t *p, unsigned size)
{
    if (a->uuid_count == 8) {
        a->truncated = true;
        return;
    }
    memcpy(a->uuid[a->uuid_count], p, size);
    a->uuid_size[a->uuid_count++] = size;
}
static uint8_t copy_ad(ble_obs_t *a, uint8_t *dst, const uint8_t *p, unsigned n)
{
    if (n > 64) {
        n = 64;
        a->truncated = true;
    }
    memcpy(dst, p, n);
    return n;
}
bool parse_ble(ble_obs_t *a, const uint8_t *p, size_t n)
{
    // A continuation may begin inside an AD field. Never interpret it as a new list.
    if (a->status) {
        a->truncated = true;
        return a->status <= 2;
    }
    while (n) {
        unsigned l = *p++;
        n--;
        if (!l) return true;
        if (l > n) return false;
        unsigned t = *p++, k = l - 1;
        n -= l;
        if (t == 1) {
            if (k != 1) return false;
            a->flags = *p;
            a->has_flags = true;
        }
        if (t == 8 || t == 9) {
            if (!a->complete_name) {
                a->name_len = copy_ad(a, a->name, p, k);
                a->complete_name = t == 9;
            }
        }
        if (t == 10) {
            if (k != 1) return false;
            a->tx = (int8_t)*p;
            a->has_tx = true;
        }
        if (t >= 2 && t <= 7) {
            unsigned size = t < 4 ? 2 : t < 6 ? 4 : 16;
            if (k % size) return false;
            for (unsigned i = 0; i < k; i += size)
                uuid(a, p + i, size);
        }
        if (t == 0xff) {
            if (k < 2) return false;
            a->company = le(p);
            a->has_company = true;
            a->manufacturer_len = copy_ad(a, a->manufacturer, p + 2, k - 2);
        }
        if (t == 0x16 || t == 0x20 || t == 0x21) {
            unsigned size = t == 0x16 ? 2 : t == 0x20 ? 4 : 16;
            if (k < size) return false;
            uuid(a, p, size);
            a->service_len = copy_ad(a, a->service, p, k);
        }
        p += k;
    }
    return true;
}
bool parse_mac(mac_obs_t *a, const uint8_t *p, size_t n)
{
    if (n < 2) return false;
    unsigned f = le(p), i = 2;
    a->type = f & 7;
    a->version = f >> 12 & 3;
    a->security = f & 8;
    a->ack = f & 32;
    a->compressed = f & 64;
    unsigned d = a->dst_mode = f >> 10 & 3, s = a->src_mode = f >> 14;
    if (s == 1 || d == 1 || a->version == 3 || a->type == 4 || a->type == 5) return false;
    if (a->version < 2 && ((f & 0x300) || (a->compressed && (!s || !d)))) return false;
    if (!(f & 256)) {
        if (n < 3) return false;
        a->seq = p[i++];
        a->has_seq = true;
    }
    bool dp = d != 0, sp = s && !a->compressed;
    // Table 7-2 (2015), including the two extended address exception.
    if (a->version == 2) {
        if (!s && !d)
            dp = a->compressed;
        else if (!s || (s == 3 && d == 3)) {
            dp = !a->compressed;
            sp = false;
        }
    }
    if (dp) {
        if (i + 2 > n) return false;
        a->has_dst_pan = true;
        a->dst_pan = le(p + i);
        i += 2;
    }
    unsigned len = d == 3 ? 8 : d;
    if (i + len > n) return false;
    memcpy(a->dst, p + i, len);
    i += len;
    if (sp) {
        if (i + 2 > n) return false;
        a->has_src_pan = true;
        a->src_pan = le(p + i);
        i += 2;
    } else if (s && dp && a->compressed) {
        a->has_src_pan = true;
        a->src_pan = a->dst_pan;
    }
    len = s == 3 ? 8 : s;
    if (i + len > n) return false;
    memcpy(a->src, p + i, len);
    i += len;
    if (a->security) {
        if (i >= n || !a->version) return false;
        unsigned sc = a->security_control = p[i++];
        if ((sc & 128) || (a->version < 2 && (sc & 96))) return false;
        static const unsigned key[] = {0, 1, 5, 9}, mic[] = {0, 4, 8, 16};
        i += ((sc & 32) ? 0 : 4) + key[(sc >> 3) & 3];
        if (i + mic[sc & 3] > n) return false;
        n -= mic[sc & 3];
    }
    if (f & 512) {
        if (i == n) return false;
        while (i < n) {
            if (i + 2 > n) return false;
            unsigned h = le(p + i);
            i += 2;
            if (h & 0x8000) return false;
            i += h & 127;
            if (i > n) return false;
            unsigned element = (h >> 7) & 255;
            if (element == 126 || element == 127) {
                if (h & 127) return false;
                break;
            }
        }
    }
    return true;
}
