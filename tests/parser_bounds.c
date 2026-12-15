#include "parse.h"
#include "survey.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t seed = 0xcca541u;
static uint8_t next_byte(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed >> 24;
}
int main(void)
{
    static const uint8_t services[] = {3, 3, 0xd, 0x18, 4, 0x16, 0xf1, 0xff, 5, 4, 0x16, 1, 2, 6};
    ble_obs_t b = {0};
    assert(parse_ble(&b, services, sizeof(services)) && b.uuid_count == 3 && b.service_count == 2);
    assert(b.service_sizes[0] == 3 && b.services[1][2] == 6);
    static const uint8_t header[] = {0x80, 0, [36] = 45, 26, 2, [64] = 61, 22, 6, 4,
        [88] = 191, 12, 4, [102] = 192, 5, 1, 42, 50, 0, 0, 255, 22, 35, [118] = 12,
        [133] = 255, 7, 36, 0, 0, 0, 0, 0, 0};
    wifi_obs_t f = {0};
    assert(parse_wifi(&f, header, sizeof(header)) && f.ht && f.ht_op && f.vht && f.vht_op);
    assert(f.he && f.he_op && f.cap40 && f.cap80 && f.cap160 && f.width_mhz == 160);
    assert(f.primary == 6 && f.center0 == 42 && f.center1 == 50);
    assert(airtime_us(&f, 100, 1) == 992);
    f.rate = 5;
    assert(airtime_us(&f, 100, 1) == 496);
    f.phy = 2;
    assert(!airtime_us(&f, 100, 1));
    // Exact heap extents give ASan a red zone immediately after the available prefix.
    for (unsigned i = 0; i < 100000; i++) {
        size_t len = i < sizeof(header) ? i : (i % 1651);
        uint8_t *p = malloc(len ? len : 1);
        assert(p);
        if (i < sizeof(header)) memcpy(p, header, len);
        else for (size_t j = 0; j < len; j++) p[j] = next_byte();
        wifi_obs_t wifi = {0};
        ble_obs_t ble = {0};
        mac_obs_t mac = {0};
        wifi.truncated = i & 1;
        if (parse_wifi(&wifi, p, len)) assert(wifi.type < 3 && wifi.subtype < 16);
        if (parse_ble(&ble, p, len)) assert(ble.uuid_count <= 8 && ble.service_count <= 4);
        if (parse_mac(&mac, p, len)) assert(mac.src_mode != 1 && mac.dst_mode != 1);
        free(p);
    }
    puts("PASS ASan: 100000 exact-length inputs per parser, multi-service BLE, PHY IEs and legacy airtime");
    return 0;
}
