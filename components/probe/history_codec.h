#pragma once
#include "history.h"
#include "history_compress.h"
#define H_MAX 2048
#define H_HEADER 32

typedef enum {
    HCODEC_RAW = 0,
    HCODEC_ZERO_RLE = 1,
    HCODEC_CFE = 2,
    HCODEC_CFE_LZ4 = 3,
    HCODEC_CFE_DEFLATE = 4,
    HCODEC_RAW_DEFLATE = 5,
    HCODEC_COUNT = 6
} h_codec_id_t;

typedef enum {
    HCOMP_OFF = 0,
    HCOMP_LEGACY = 1,
    HCOMP_FAST = 2,
    HCOMP_BALANCED = 3,
    HCOMP_MAX = 4
} h_comp_mode_t;

typedef enum {
    HALGO_AUTO = 0,
    HALGO_CFE = 1,
    HALGO_LZ4 = 2,
    HALGO_DEFLATE = 3
} h_comp_algo_t;

typedef struct {
    uint8_t mode;
    uint8_t algo;
    uint8_t level;
    bool under_pressure;
    bool legacy_only;
    uint32_t budget_us;
} h_comp_policy_t;

typedef struct {
    uint32_t encode_us;
    bool fallback_no_gain;
    bool fallback_pressure;
    bool fallback_budget, fallback_memory;
} h_encode_meta_t;

typedef struct {
    uint8_t raw[H_MAX], wire[H_MAX], cfe[H_MAX], trial[H_MAX];
    h_comp_ctx_t *comp;
} history_codec_t;

void h_codec_init(history_codec_t *c, bool alloc_deflate);
void h_codec_deinit(history_codec_t *c);

uint32_t h_crc(const void *p, size_t n);
uint64_t h_get(const uint8_t *p, unsigned n);
void h_put(uint8_t *p, uint64_t v, unsigned n);

// Standalone PR10-reusable Compact Field Encoding (independent of HR3 framing).
unsigned h_cfe_encode(const history_record_t *r, uint8_t *dst, unsigned cap);
bool h_cfe_decode(const uint8_t *src, unsigned len, uint8_t type, history_record_t *r);

typedef struct {
    uint64_t boot, sequence, window;
    int64_t timestamp, interval;
} h_predict_t;
unsigned h_delta_encode(const history_record_t *r, uint8_t *dst, unsigned cap, h_predict_t *pred);
bool h_delta_decode(const uint8_t *src, unsigned len, uint8_t type, history_record_t *r,
                    h_predict_t *pred);
unsigned h_raw_length(history_codec_t *c, history_record_t *r);

// Legacy compatibility wrapper (compress=false -> HCOMP_OFF, compress=true -> HCOMP_LEGACY).
unsigned h_encode(history_codec_t *c, history_record_t *r, bool compress);
// Full adaptive PR9 encoder.
unsigned h_encode_ex(history_codec_t *c, history_record_t *r, const h_comp_policy_t *policy,
                     h_encode_meta_t *meta);
bool h_decode(history_codec_t *c, history_record_t *r, unsigned n);

// Parse per-type override string like "2:4,6:4,8:3". Returns -1 if no override for type.
int h_comp_type_override(const char *overrides, unsigned type);
bool h_comp_overrides_valid(const char *overrides);

bool h_merge(history_record_t *a, const history_record_t *b);
void h_source(history_record_t *r);
bool h_match(const history_record_t *r, const history_filter_t *f);
