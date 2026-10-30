#pragma once
#include <stddef.h>
#include <stdint.h>

/* MD5 (RFC 1321), only for RTSP Digest authentication (RFC 2617), which
 * mandates it. Not for anything that needs a secure hash. */
typedef struct {
    uint32_t state[4];
    uint64_t len;       /* total bytes hashed */
    uint8_t  buf[64];
} md5_ctx;

void md5_init(md5_ctx *c);
void md5_update(md5_ctx *c, const void *data, size_t n);
void md5_final(md5_ctx *c, uint8_t out[16]);

/* Lower-case hex of md5(data), as Digest uses it. out needs 33 bytes. */
void md5_hex(const void *data, size_t n, char out[33]);
void md5_to_hex(const uint8_t digest[16], char out[33]);
