#pragma once
#include <stddef.h>
#include <stdint.h>
#define LAB_MAX 32
#define LAB_FRAME 128
typedef struct {
    char name[17], ssid[33], country[4], note[33];
    uint8_t enabled, hidden, rsn, channel;
    uint8_t seconds;
} lab_profile_t;
size_t lab_frame(const lab_profile_t *p, const uint8_t mac[6], uint64_t us, uint8_t out[LAB_FRAME]);
