/* SHA-256 for run manifests and configuration hashes (not used for security decisions). */
#ifndef CG_SHA256_H
#define CG_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define CG_SHA256_BYTES 32u
#define CG_SHA256_HEX   65u /* 64 hex digits + NUL */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   fill;
} cg_sha256_t;

void cg_sha256_init(cg_sha256_t *s);
void cg_sha256_update(cg_sha256_t *s, const void *data, size_t n);
void cg_sha256_final(cg_sha256_t *s, uint8_t out[CG_SHA256_BYTES]);
void cg_sha256_hex(const uint8_t digest[CG_SHA256_BYTES], char hex[CG_SHA256_HEX]);
/* Returns 0 and the hex digest (and byte count if bytes != NULL), -1 on any I/O error. */
int  cg_sha256_file(const char *path, char hex[CG_SHA256_HEX], uint64_t *bytes);

#endif /* CG_SHA256_H */
