#pragma once
#include "history.h"
#define H_MAX 2048
#define H_HEADER 32
typedef struct {
    uint8_t raw[H_MAX], wire[H_MAX];
} history_codec_t;
uint32_t h_crc(const void *p, size_t n);
uint64_t h_get(const uint8_t *p, unsigned n);
void h_put(uint8_t *p, uint64_t v, unsigned n);
unsigned h_encode(history_codec_t *c, history_record_t *r, bool compress);
bool h_decode(history_codec_t *c, history_record_t *r, unsigned n);
bool h_merge(history_record_t *a, const history_record_t *b);
void h_source(history_record_t *r);
bool h_match(const history_record_t *r, const history_filter_t *f);
