#include "beacon_frame.h"
#include <string.h>

static uint8_t *ie(uint8_t *w, uint8_t type, const void *data, size_t n) {
    *w++ = type;
    *w++ = n;
    memcpy(w, data, n);
    return w + n;
}

// Management header and fixed fields. No radiotap or FCS. Driver assigns
// sequence.
size_t lab_frame(const lab_profile_t *p, const uint8_t mac[6], uint64_t us,
                 uint8_t out[LAB_FRAME]) {
    static const uint8_t rates[] = {0x82, 0x84, 0x8b, 0x96};
    // Legacy OFDM: 6, 12 and 24 Mb/s are basic rates.
    static const uint8_t ofdm[] = {0x8c,0x12,0x98,0x24,0xb0,0x48,0x60,0x6c};
    static const uint8_t tim[] = {0, 1, 0, 0};
    static const uint8_t rsn[] = {1,   0, 0, 15, 172, 4,  1,   0, 0, 15,
                                  172, 4, 1, 0,  0,   15, 172, 2, 0, 0};
    if (!memchr(p->ssid, 0, sizeof p->ssid) || !p->ssid[0] || !lab_channel(p->channel))
        return 0;
    memset(out, 0, 36);
    out[0] = 0x80;
    memset(out + 4, 255, 6);
    memcpy(out + 10, mac, 6);
    memcpy(out + 16, mac, 6);
    for (int i = 0; i < 8; i++)
        out[24 + i] = us >> (8 * i);
    out[32] = 100;
    out[34] = p->rsn ? 17 : 1;
    uint8_t *w = ie(out + 36, 0, p->ssid, p->hidden ? 0 : strlen(p->ssid));
    if (p->channel > 14) {
        w = ie(w, 1, ofdm, sizeof ofdm);
    } else {
        w = ie(w, 1, rates, sizeof rates);
        w = ie(w, 3, &p->channel, 1);
    }
    w = ie(w, 5, tim, sizeof tim);
    uint8_t country[] = {p->country[0], p->country[1], p->country[2], p->channel, 1, 0};
    w = ie(w, 7, country, sizeof country);
    if (p->rsn)
        w = ie(w, 48, rsn, sizeof rsn);
    return w - out;
}
