#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Reusable buffer-to-buffer compression backend (PR9 single-record & PR10 block reusable).
// On ESP32-C5, Raw DEFLATE uses silicon ROM miniz (tdefl/tinfl) with zero Flash .text cost
// and a single persistent PSRAM workspace (no per-record malloc/free).

typedef struct h_comp_ctx h_comp_ctx_t;

h_comp_ctx_t *h_comp_ctx_alloc(void);
void h_comp_ctx_free(h_comp_ctx_t *ctx);
size_t h_comp_ctx_bytes(void);

// LZ4 raw block format (RFC/LZ4 block). Returns compressed size, or 0 on overflow/error.
unsigned h_lz4_compress(const uint8_t *src, unsigned src_len, uint8_t *dst, unsigned dst_cap);
// Exact-length LZ4 block decompression. Returns true iff decompressed length == dst_len and
// all src_len input bytes were consumed cleanly without out-of-bounds access.
bool h_lz4_decompress(const uint8_t *src, unsigned src_len, uint8_t *dst, unsigned dst_len);

// RFC 1951 Raw DEFLATE (no zlib header, no Adler-32 trailer).
// level: 1..9. Returns compressed size, or 0 if ctx is NULL or output would exceed dst_cap.
unsigned h_deflate_compress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                            uint8_t *dst, unsigned dst_cap, unsigned level);
// Exact-length RFC 1951 Raw DEFLATE decompression.
// Returns true iff status == DONE, all src_len bytes consumed (ignoring trailing pad bits in last
// byte), and decompressed output length == dst_len exactly.
bool h_deflate_decompress(h_comp_ctx_t *ctx, const uint8_t *src, unsigned src_len,
                          uint8_t *dst, unsigned dst_len);
