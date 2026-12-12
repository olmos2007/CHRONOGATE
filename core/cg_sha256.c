/* SHA-256 (FIPS 180-4), small portable implementation for run manifests and config hashes. */
#include "cg_sha256.h"

#include <stdio.h>
#include <string.h>

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void block(cg_sha256_t *s, const uint8_t *p)
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    }
    for (unsigned i = 16; i < 64u; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void cg_sha256_init(cg_sha256_t *s)
{
    static const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->fill = 0;
}

void cg_sha256_update(cg_sha256_t *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)n;
    while (n > 0u) {
        size_t take = 64u - s->fill;
        if (take > n) take = n;
        memcpy(s->buf + s->fill, p, take);
        s->fill += take;
        p += take;
        n -= take;
        if (s->fill == 64u) {
            block(s, s->buf);
            s->fill = 0;
        }
    }
}

void cg_sha256_final(cg_sha256_t *s, uint8_t out[CG_SHA256_BYTES])
{
    const uint64_t bits = s->len * 8u;
    const uint8_t pad = 0x80u;
    const uint8_t zero = 0u;
    uint8_t lenbuf[8];
    cg_sha256_update(s, &pad, 1u);
    while (s->fill != 56u) cg_sha256_update(s, &zero, 1u);
    for (unsigned i = 0; i < 8u; ++i) lenbuf[i] = (uint8_t)(bits >> (56u - 8u * i));
    cg_sha256_update(s, lenbuf, 8u);
    for (unsigned i = 0; i < 8u; ++i) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

void cg_sha256_hex(const uint8_t digest[CG_SHA256_BYTES], char hex[CG_SHA256_HEX])
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < CG_SHA256_BYTES; ++i) {
        hex[2 * i] = digits[digest[i] >> 4];
        hex[2 * i + 1] = digits[digest[i] & 0x0fu];
    }
    hex[2 * CG_SHA256_BYTES] = '\0';
}

int cg_sha256_file(const char *path, char hex[CG_SHA256_HEX], uint64_t *bytes)
{
    uint8_t buf[8192];
    uint8_t digest[CG_SHA256_BYTES];
    cg_sha256_t s;
    size_t n;
    uint64_t total = 0;
    int err;
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return -1;
    cg_sha256_init(&s);
    while ((n = fread(buf, 1u, sizeof(buf), fp)) > 0u) {
        cg_sha256_update(&s, buf, n);
        total += n;
    }
    err = ferror(fp);
    if (fclose(fp) != 0 || err) return -1;
    cg_sha256_final(&s, digest);   /* final() pads s: read the length before, not from s */
    cg_sha256_hex(digest, hex);
    if (bytes != NULL) *bytes = total;
    return 0;
}
