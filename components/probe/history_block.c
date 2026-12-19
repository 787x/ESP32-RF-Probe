#include "history_store.h"
#include <string.h>
#include <stddef.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#endif

unsigned h_block_span(unsigned n)
{
    return n < 56 ? 64 : ((n + 3u) & ~3u) + 8;
}

static uint64_t micros(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#else
    return 0;
#endif
}

// Input is already in token order. Never consume or assign IDs to a suffix.
unsigned h_pack(h_store_t *s, history_record_t **rows, unsigned count, unsigned mode,
                unsigned target, uint64_t first)
{
    if (!count || !first || target < 8 || target > H_INPUT)
        return 0;
    h_block_t *b = &s->block;
    uint64_t start = micros();
    unsigned type = rows[0]->event.meta.type;
    h_predict_t pred = {.boot = rows[0]->event.meta.boot_id};
    unsigned pos = 8, raw_cost = 0;
    h_put(b->input, pred.boot, 8);
    unsigned k = 0;
    for (; k < count && k < H_ROWS && pos + 2 < target; k++) {
        history_record_t *r = rows[k];
        if (r->event.meta.type != type || r->event.meta.boot_id != pred.boot || r->rolled ||
            first > UINT64_MAX - k)
            break;
        if (k && s->config.rollup_s && type == OBS_STATS) {
            if (rows[k - 1]->event.meta.timestamp_us != r->event.stats.from_us ||
                (uint64_t)r->event.meta.timestamp_us - (uint64_t)rows[0]->event.stats.from_us >
                    s->config.rollup_s * 1000000ULL)
                break;
        }
        s->work = *r;
        s->work.pending = false;
        s->work.token = 0;
        unsigned cap = target - pos - 2;
        unsigned len = h_delta_encode(&s->work, b->input + pos + 2,
                                      cap < H_MAX - H_HEADER ? cap : H_MAX - H_HEADER, &pred);
        unsigned raw = h_raw_length(&s->codec, &s->work);
        if (!len || !raw)
            break;
        raw_cost += ((raw + 3) & ~3u) + H_HEADER + 8;
        h_put(b->input + pos, len, 2);
        pos += len + 2;
    }
    if (!k || (k == 1 && count > 1)) {
        s->status.comp_encode_us += micros() - start;
        return 0;
    }
    unsigned algo = s->config.comp_algo, best = pos, method = 0;
    uint8_t *p = b->wire;
    unsigned cap = PAGE - H_HEADER - 8;
    if (pos <= cap)
        memcpy(p + H_HEADER, b->input, pos);
    if (algo == HALGO_AUTO || algo == HALGO_LZ4) {
        unsigned n = h_lz4_compress(b->input, pos, b->trial, cap);
        if (n && n < best) {
            memcpy(p + H_HEADER, b->trial, n);
            best = n;
            method = 1;
        }
    }
    if (mode >= HCOMP_BALANCED && (algo == HALGO_AUTO || algo == HALGO_DEFLATE)) {
        if (!s->codec.comp)
            s->status.comp_memory_fallbacks++;
        else if (s->config.comp_budget_us && micros() - start >= s->config.comp_budget_us)
            s->status.comp_budget_fallbacks++;
        else {
            unsigned n = h_deflate_compress(s->codec.comp, b->input, pos, b->trial, cap,
                                            s->config.comp_level);
            if (n && n < best) {
                memcpy(p + H_HEADER, b->trial, n);
                best = n;
                method = 2;
            }
        }
    }
    s->status.comp_encode_us += micros() - start;
    if (best > cap || (count > 1 && h_block_span(best + H_HEADER) >= raw_cost))
        return 0;
    memcpy(p, "HR4\1", 4);
    h_put(p + 4, s->status.generation, 8);
    h_put(p + 12, first, 8);
    h_put(p + 20, best, 2);
    h_put(p + 22, pos, 2);
    p[24] = type;
    p[25] = method;
    p[26] = k;
    p[27] = 1;
    memset(p + 28, 0, 4);
    b->length = H_HEADER + best;
    h_put(p + 28, h_crc(p, b->length), 4);
    return k;
}

// Only publish a cache key after the entire directory and every row validate.
bool h_unpack(h_store_t *s, uint8_t *p, unsigned n, unsigned key)
{
    h_block_t *b = &s->block;
    uint64_t start = micros();
    b->key = 0;
    if (n <= H_HEADER || n > PAGE - 8 || memcmp(p, "HR4\1", 4) ||
        h_get(p + 4, 8) != s->status.generation || h_get(p + 20, 2) != n - H_HEADER ||
        p[24] >= STORAGE_TYPES || p[25] > 2 || !p[26] || p[26] > H_ROWS || p[27] != 1)
        return false;
    uint64_t first = h_get(p + 12, 8);
    unsigned len = h_get(p + 22, 2);
    if (!first || first > UINT64_MAX - (p[26] - 1u) || len < 8 || len > H_INPUT)
        return false;
    uint32_t crc = h_get(p + 28, 4);
    memset(p + 28, 0, 4);
    bool valid = h_crc(p, n) == crc;
    h_put(p + 28, crc, 4);
    if (!valid)
        return false;
    uint8_t *src = p + H_HEADER;
    unsigned bytes = n - H_HEADER;
    if (!p[25]) {
        if (len != bytes)
            return false;
    } else {
        if (!(p[25] == 1 ? h_lz4_decompress(src, bytes, b->input, len)
                         : h_deflate_decompress(s->codec.comp, src, bytes, b->input, len)))
            return false;
        src = b->input;
    }
    h_predict_t pred = {.boot = h_get(src, 8)};
    unsigned pos = 8;
    for (unsigned j = 0; j < p[26]; j++) {
        if (len - pos < 2)
            return false;
        unsigned size = h_get(src + pos, 2);
        pos += 2;
        history_record_t *r = &b->rows[j];
        // ED only touches the first byte of the union. On consecutive ED blocks
        // the rest is already zero (only this decoder writes the block cache).
        if (p[24] == OBS_ED && r->event.meta.type == OBS_ED) {
            memset(r, 0, offsetof(monitor_event_t, dbm) + sizeof(r->event.dbm));
            memset(&r->generation, 0, sizeof(*r) - offsetof(history_record_t, generation));
        } else
            memset(r, 0, sizeof(*r));
        if (!size || size > H_MAX - H_HEADER || size > len - pos ||
            !h_delta_decode(src + pos, size, p[24], r, &pred) || r->pending || r->token ||
            r->rolled || !(r->raw_bytes = h_raw_length(&s->codec, r)))
            return false;
        r->event.meta.id = first + j;
        r->generation = s->status.generation;
        r->persistent = true;
        r->encoded_bytes = bytes / p[26] + (j < bytes % p[26]);
        r->codec = HCODEC_CFE + p[25];
        h_source(r);
        pos += size;
    }
    if (pos != len)
        return false;
    b->count = p[26];
    b->key = key;
    s->status.comp_decode_us += micros() - start;
    return true;
}
