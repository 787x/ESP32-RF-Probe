#include "history_compress.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "miniz.h"
#endif

// ---------------------------------------------------------------------------
// LZ4 raw block compressor & decompressor (bounds-checked, zero dynamic alloc)
// ---------------------------------------------------------------------------

#define LZ4_HASH_BITS 8
#define LZ4_HASH_SIZE (1u << LZ4_HASH_BITS)

static inline uint32_t lz4_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline unsigned lz4_hash(uint32_t v)
{
    return (v * 2654435761u) >> (32 - LZ4_HASH_BITS);
}

unsigned h_lz4_compress(const uint8_t *src, unsigned src_len, uint8_t *dst, unsigned dst_cap)
{
    if (!src || !dst || !src_len || !dst_cap)
        return 0;
    uint16_t ht[LZ4_HASH_SIZE];
    memset(ht, 0, sizeof(ht));

    unsigned ip = 0, anchor = 0, op = 0;
    unsigned limit = src_len > 12 ? src_len - 12 : 0;
    unsigned mlimit = src_len > 5 ? src_len - 5 : 0;

    while (ip < limit) {
        uint32_t seq = lz4_rd32(src + ip);
        unsigned h = lz4_hash(seq);
        unsigned ref = ht[h];
        ht[h] = (uint16_t)ip;
        if (ref == ip || ip - ref > 65535u || lz4_rd32(src + ref) != seq) {
            ip++;
            continue;
        }
        unsigned mlen = 4;
        while (ip + mlen < mlimit && src[ref + mlen] == src[ip + mlen])
            mlen++;
        unsigned lit = ip - anchor;
        unsigned mext = mlen - 4;
        unsigned need = 1 + (lit >= 15 ? (lit - 15) / 255 + 1 : 0) + lit + 2 +
                        (mext >= 15 ? (mext - 15) / 255 + 1 : 0);
        if (op + need > dst_cap)
            return 0;
        dst[op++] = (uint8_t)(((lit < 15 ? lit : 15) << 4) | (mext < 15 ? mext : 15));
        if (lit >= 15) {
            unsigned rem = lit - 15;
            while (rem >= 255) {
                dst[op++] = 255;
                rem -= 255;
            }
            dst[op++] = (uint8_t)rem;
        }
        if (lit) {
            memcpy(dst + op, src + anchor, lit);
            op += lit;
        }
        unsigned off = ip - ref;
        dst[op++] = (uint8_t)(off & 0xFF);
        dst[op++] = (uint8_t)((off >> 8) & 0xFF);
        if (mext >= 15) {
            unsigned rem = mext - 15;
            while (rem >= 255) {
                dst[op++] = 255;
                rem -= 255;
            }
            dst[op++] = (uint8_t)rem;
        }
        ip += mlen;
        anchor = ip;
        if (ip < limit && ip >= 2)
            ht[lz4_hash(lz4_rd32(src + ip - 2))] = (uint16_t)(ip - 2);
    }

    unsigned lit = src_len - anchor;
    unsigned need = 1 + (lit >= 15 ? (lit - 15) / 255 + 1 : 0) + lit;
    if (op + need > dst_cap)
        return 0;
    dst[op++] = (uint8_t)((lit < 15 ? lit : 15) << 4);
    if (lit >= 15) {
        unsigned rem = lit - 15;
        while (rem >= 255) {
            dst[op++] = 255;
            rem -= 255;
        }
        dst[op++] = (uint8_t)rem;
    }
    if (lit) {
        memcpy(dst + op, src + anchor, lit);
        op += lit;
    }
    return op;
}

bool h_lz4_decompress(const uint8_t *src, unsigned src_len, uint8_t *dst, unsigned dst_len)
{
    if (!src || !dst || !src_len || !dst_len)
        return false;
    unsigned ip = 0, op = 0;
    while (ip < src_len) {
        uint8_t tok = src[ip++];
        unsigned lit = tok >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= src_len)
                    return false;
                b = src[ip++];
                if (lit > dst_len - op)
                    return false;
                lit += b;
            } while (b == 255);
        }
        if (lit > src_len - ip || lit > dst_len - op)
            return false;
        if (lit) {
            memcpy(dst + op, src + ip, lit);
            ip += lit;
            op += lit;
        }
        if (ip == src_len)
            return op == dst_len;
        if (src_len - ip < 2)
            return false;
        unsigned off = (unsigned)src[ip] | ((unsigned)src[ip + 1] << 8);
        ip += 2;
        if (!off || off > op)
            return false;
        unsigned mlen = (tok & 15) + 4;
        if ((tok & 15) == 15) {
            unsigned b;
            do {
                if (ip >= src_len)
                    return false;
                b = src[ip++];
                if (mlen > dst_len - op)
                    return false;
                mlen += b;
            } while (b == 255);
        }
        if (mlen > dst_len - op)
            return false;
        unsigned ref = op - off;
        for (unsigned k = 0; k < mlen; k++)
            dst[op++] = dst[ref++];
    }
    return op == dst_len;
}

// ---------------------------------------------------------------------------
// RFC 1951 Raw DEFLATE backend
// ---------------------------------------------------------------------------

#ifdef ESP_PLATFORM

struct h_comp_ctx {
    tdefl_compressor def;
    tinfl_decompressor inf;
};

h_comp_ctx_t *h_comp_ctx_alloc(void)
{
    h_comp_ctx_t *ctx = heap_caps_calloc(1, sizeof(*ctx), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx)
        ctx = calloc(1, sizeof(*ctx));
    return ctx;
}

void h_comp_ctx_free(h_comp_ctx_t *ctx)
{
    free(ctx);
}

size_t h_comp_ctx_bytes(void)
{
    return sizeof(struct h_comp_ctx);
}

unsigned h_deflate_compress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                            uint8_t *dst, unsigned dst_cap, unsigned level)
{
    if (!ctx || !src || !dst || !src_len || !dst_cap)
        return 0;
    int flags;
    if (level <= 2)
        flags = 16 | TDEFL_GREEDY_PARSING_FLAG;
    else if (level <= 5)
        flags = 64;
    else if (level <= 7)
        flags = 128;
    else if (level == 8)
        flags = 256;
    else
        flags = 512;
    if (tdefl_init(&ctx->def, NULL, NULL, flags) != TDEFL_STATUS_OKAY)
        return 0;
    size_t in_sz = src_len;
    size_t out_sz = dst_cap;
    tdefl_status st = tdefl_compress(&ctx->def, src, &in_sz, dst, &out_sz, TDEFL_FINISH);
    if (st != TDEFL_STATUS_DONE || in_sz != src_len || !out_sz || out_sz > dst_cap)
        return 0;
    return (unsigned)out_sz;
}

bool h_deflate_decompress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                          uint8_t *dst, unsigned dst_len)
{
    if (!ctx || !src || !dst || !src_len || !dst_len)
        return false;
    tinfl_init(&ctx->inf);
    size_t in_sz = src_len;
    size_t out_sz = dst_len;
    tinfl_status st = tinfl_decompress(&ctx->inf, src, &in_sz, dst, dst, &out_sz,
                                       TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    return st == TINFL_STATUS_DONE && in_sz == src_len && out_sz == dst_len;
}

#else
// Self-contained RFC 1951 Raw DEFLATE encoder (LZ77 + Fixed Huffman) and full
// RFC 1951 Inflate decoder (stored + fixed + dynamic Huffman) for host builds.

struct h_comp_ctx {
    uint16_t head[2048];
    uint16_t prev[2048];
};

h_comp_ctx_t *h_comp_ctx_alloc(void)
{
    return calloc(1, sizeof(struct h_comp_ctx));
}

void h_comp_ctx_free(h_comp_ctx_t *ctx)
{
    free(ctx);
}

size_t h_comp_ctx_bytes(void)
{
    return sizeof(struct h_comp_ctx);
}

typedef struct {
    uint8_t *dst;
    unsigned cap, pos;
    uint32_t bits;
    unsigned nbits;
    bool overflow;
} bw_t;

static void bw_put(bw_t *w, uint32_t val, unsigned n)
{
    if (w->overflow)
        return;
    w->bits |= val << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->pos >= w->cap) {
            w->overflow = true;
            return;
        }
        w->dst[w->pos++] = (uint8_t)(w->bits & 0xFF);
        w->bits >>= 8;
        w->nbits -= 8;
    }
}

static uint32_t rev_bits(uint32_t v, unsigned n)
{
    uint32_t r = 0;
    while (n--) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}

static void bw_put_fixed_lit(bw_t *w, unsigned sym)
{
    if (sym <= 143)
        bw_put(w, rev_bits(0x30u + sym, 8), 8);
    else if (sym <= 255)
        bw_put(w, rev_bits(0x190u + (sym - 144), 9), 9);
    else if (sym <= 279)
        bw_put(w, rev_bits(sym - 256, 7), 7);
    else
        bw_put(w, rev_bits(0xC0u + (sym - 280), 8), 8);
}

static const uint16_t len_base[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t dist_base[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
static const uint8_t dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static inline unsigned d3_hash(const uint8_t *p)
{
    return (((unsigned)p[0] << 8) ^ ((unsigned)p[1] << 4) ^ p[2]) & 2047u;
}

unsigned h_deflate_compress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                            uint8_t *dst, unsigned dst_cap, unsigned level)
{
    if (!ctx || !src || !dst || !src_len || !dst_cap)
        return 0;
    unsigned max_chain = level <= 2 ? 8 : (level <= 5 ? 32 : 128);
    memset(ctx->head, 0xFF, sizeof(ctx->head));

    bw_t w = {.dst = dst, .cap = dst_cap};
    bw_put(&w, 1, 1); // BFINAL = 1
    bw_put(&w, 1, 2); // BTYPE = 01 (fixed Huffman)

    unsigned pos = 0;
    while (pos < src_len && !w.overflow) {
        unsigned best_len = 0, best_dist = 0;
        if (pos + 3 <= src_len) {
            unsigned h = d3_hash(src + pos);
            uint16_t cur = ctx->head[h];
            ctx->prev[pos & 2047u] = cur;
            ctx->head[h] = (uint16_t)pos;
            unsigned steps = 0;
            while (cur != 0xFFFF && steps++ < max_chain && pos > cur && pos - cur <= 2048u) {
                if (src[cur] == src[pos] && src[cur + 1] == src[pos + 1] &&
                    src[cur + 2] == src[pos + 2]) {
                    unsigned maxl = src_len - pos;
                    if (maxl > 258)
                        maxl = 258;
                    unsigned l = 3;
                    while (l < maxl && src[cur + l] == src[pos + l])
                        l++;
                    if (l > best_len) {
                        best_len = l;
                        best_dist = pos - cur;
                        if (l == maxl)
                            break;
                    }
                }
                uint16_t nxt = ctx->prev[cur & 2047u];
                if (nxt >= cur)
                    break;
                cur = nxt;
            }
        }
        if (best_len >= 3) {
            unsigned lc = 0;
            while (lc + 1 < 29 && len_base[lc + 1] <= best_len)
                lc++;
            bw_put_fixed_lit(&w, 257 + lc);
            if (len_extra[lc])
                bw_put(&w, best_len - len_base[lc], len_extra[lc]);
            unsigned dc = 0;
            while (dc + 1 < 30 && dist_base[dc + 1] <= best_dist)
                dc++;
            bw_put(&w, rev_bits(dc, 5), 5);
            if (dist_extra[dc])
                bw_put(&w, best_dist - dist_base[dc], dist_extra[dc]);
            for (unsigned k = 1; k < best_len && pos + k + 3 <= src_len; k++) {
                unsigned h = d3_hash(src + pos + k);
                ctx->prev[(pos + k) & 2047u] = ctx->head[h];
                ctx->head[h] = (uint16_t)(pos + k);
            }
            pos += best_len;
        } else {
            bw_put_fixed_lit(&w, src[pos++]);
        }
    }
    bw_put_fixed_lit(&w, 256); // EOB
    if (w.nbits)
        bw_put(&w, 0, 8 - w.nbits);
    return w.overflow ? 0 : w.pos;
}

typedef struct {
    const uint8_t *src;
    unsigned len, pos;
    uint32_t bits;
    unsigned nbits;
} br_t;

static bool br_need(br_t *r, unsigned n)
{
    while (r->nbits < n) {
        if (r->pos >= r->len)
            return false;
        r->bits |= (uint32_t)r->src[r->pos++] << r->nbits;
        r->nbits += 8;
    }
    return true;
}

static bool br_get(br_t *r, unsigned n, unsigned *out)
{
    if (!br_need(r, n))
        return false;
    *out = r->bits & ((1u << n) - 1u);
    r->bits >>= n;
    r->nbits -= n;
    return true;
}

typedef struct {
    uint16_t count[16];
    uint16_t sym[288];
} huff_t;

static bool huff_build(huff_t *h, const uint8_t *lens, unsigned n)
{
    memset(h->count, 0, sizeof(h->count));
    for (unsigned i = 0; i < n; i++) {
        if (lens[i] > 15)
            return false;
        h->count[lens[i]]++;
    }
    if (h->count[0] == n)
        return true;
    int left = 1;
    for (unsigned i = 1; i <= 15; i++) {
        left <<= 1;
        left -= h->count[i];
        if (left < 0)
            return false;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (unsigned i = 1; i < 15; i++)
        offs[i + 1] = offs[i] + h->count[i];
    for (unsigned i = 0; i < n; i++)
        if (lens[i])
            h->sym[offs[lens[i]]++] = (uint16_t)i;
    return true;
}

static bool huff_dec(br_t *r, const huff_t *h, unsigned *out)
{
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len <= 15; len++) {
        unsigned bit;
        if (!br_get(r, 1, &bit))
            return false;
        code |= (int)bit;
        int cnt = h->count[len];
        if (code - cnt < first) {
            *out = h->sym[index + (code - first)];
            return true;
        }
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return false;
}

bool h_deflate_decompress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                          uint8_t *dst, unsigned dst_len)
{
    (void)ctx;
    if (!src || !dst || !src_len || !dst_len)
        return false;
    br_t r = {.src = src, .len = src_len};
    unsigned op = 0, bfinal = 0;
    do {
        unsigned btype;
        if (!br_get(&r, 1, &bfinal) || !br_get(&r, 2, &btype))
            return false;
        if (btype == 0) {
            r.bits = 0;
            r.nbits = 0;
            if (r.len - r.pos < 4)
                return false;
            unsigned len = r.src[r.pos] | ((unsigned)r.src[r.pos + 1] << 8);
            unsigned nlen = r.src[r.pos + 2] | ((unsigned)r.src[r.pos + 3] << 8);
            r.pos += 4;
            if ((len ^ nlen) != 0xFFFF || r.len - r.pos < len || dst_len - op < len)
                return false;
            memcpy(dst + op, r.src + r.pos, len);
            r.pos += len;
            op += len;
        } else if (btype == 1 || btype == 2) {
            huff_t lit_h, dist_h;
            uint8_t lens[288 + 32];
            if (btype == 1) {
                unsigned i = 0;
                for (; i < 144; i++) lens[i] = 8;
                for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7;
                for (; i < 288; i++) lens[i] = 8;
                if (!huff_build(&lit_h, lens, 288))
                    return false;
                memset(lens, 5, 32);
                if (!huff_build(&dist_h, lens, 32))
                    return false;
            } else {
                static const uint8_t order[19] = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
                };
                unsigned hlit, hdist, hclen;
                if (!br_get(&r, 5, &hlit) || !br_get(&r, 5, &hdist) || !br_get(&r, 4, &hclen))
                    return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30)
                    return false;
                uint8_t clens[19] = {0};
                for (unsigned i = 0; i < hclen; i++) {
                    unsigned v;
                    if (!br_get(&r, 3, &v))
                        return false;
                    clens[order[i]] = (uint8_t)v;
                }
                huff_t code_h;
                if (!huff_build(&code_h, clens, 19))
                    return false;
                unsigned total = hlit + hdist, idx = 0;
                while (idx < total) {
                    unsigned sym;
                    if (!huff_dec(&r, &code_h, &sym))
                        return false;
                    if (sym < 16) {
                        lens[idx++] = (uint8_t)sym;
                    } else {
                        unsigned rep = 0, val = 0, extra = 0;
                        if (sym == 16) {
                            if (!idx || !br_get(&r, 2, &extra))
                                return false;
                            val = lens[idx - 1];
                            rep = 3 + extra;
                        } else if (sym == 17) {
                            if (!br_get(&r, 3, &extra))
                                return false;
                            rep = 3 + extra;
                        } else if (sym == 18) {
                            if (!br_get(&r, 7, &extra))
                                return false;
                            rep = 11 + extra;
                        } else {
                            return false;
                        }
                        if (idx + rep > total)
                            return false;
                        while (rep--)
                            lens[idx++] = (uint8_t)val;
                    }
                }
                if (!lens[256] || !huff_build(&lit_h, lens, hlit) ||
                    !huff_build(&dist_h, lens + hlit, hdist))
                    return false;
            }
            for (;;) {
                unsigned sym;
                if (!huff_dec(&r, &lit_h, &sym))
                    return false;
                if (sym < 256) {
                    if (op >= dst_len)
                        return false;
                    dst[op++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    unsigned lc = sym - 257;
                    if (lc >= 29)
                        return false;
                    unsigned ex = 0;
                    if (len_extra[lc] && !br_get(&r, len_extra[lc], &ex))
                        return false;
                    unsigned mlen = len_base[lc] + ex;
                    unsigned dc;
                    if (!huff_dec(&r, &dist_h, &dc) || dc >= 30)
                        return false;
                    ex = 0;
                    if (dist_extra[dc] && !br_get(&r, dist_extra[dc], &ex))
                        return false;
                    unsigned dist = dist_base[dc] + ex;
                    if (!dist || dist > op || mlen > dst_len - op)
                        return false;
                    unsigned ref = op - dist;
                    while (mlen--)
                        dst[op++] = dst[ref++];
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);
    return op == dst_len && r.pos == r.len && r.nbits < 8;
}

#endif
