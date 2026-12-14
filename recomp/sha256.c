#include "sha256.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define dmc_lseek64 _lseeki64
#define dmc_read_fd _read
#else
#include <unistd.h>
#define dmc_lseek64 lseek
#define dmc_read_fd read
#endif

static const uint32_t K_SHA256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static inline void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static void sha256_transform(dmc_sha256_ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = read_be32(block + i * 4);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + K_SHA256[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

void dmc_sha256_init(dmc_sha256_ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0;
    ctx->buffer_len = 0;
}

void dmc_sha256_update(dmc_sha256_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->bitcount += (uint64_t)len * 8u;

    if (ctx->buffer_len > 0) {
        size_t need = 64u - ctx->buffer_len;
        size_t take = len < need ? len : need;
        memcpy(ctx->buffer + ctx->buffer_len, p, take);
        ctx->buffer_len += take;
        p += take;
        len -= take;
        if (ctx->buffer_len == 64u) {
            sha256_transform(ctx, ctx->buffer);
            ctx->buffer_len = 0;
        }
    }

    while (len >= 64u) {
        sha256_transform(ctx, p);
        p += 64u;
        len -= 64u;
    }

    if (len > 0) {
        memcpy(ctx->buffer, p, len);
        ctx->buffer_len = len;
    }
}

void dmc_sha256_final(dmc_sha256_ctx *ctx, uint8_t digest[DMC_SHA256_DIGEST_SIZE]) {
    uint64_t bits = ctx->bitcount;
    ctx->buffer[ctx->buffer_len++] = 0x80u;

    if (ctx->buffer_len > 56u) {
        memset(ctx->buffer + ctx->buffer_len, 0, 64u - ctx->buffer_len);
        sha256_transform(ctx, ctx->buffer);
        ctx->buffer_len = 0;
    }
    memset(ctx->buffer + ctx->buffer_len, 0, 56u - ctx->buffer_len);

    write_be32(ctx->buffer + 56, (uint32_t)(bits >> 32));
    write_be32(ctx->buffer + 60, (uint32_t)(bits & 0xFFFFFFFFu));
    sha256_transform(ctx, ctx->buffer);

    for (int i = 0; i < 8; ++i) {
        write_be32(digest + i * 4, ctx->state[i]);
    }
    ctx->buffer_len = 0;
}

void dmc_sha256_to_hex(const uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                       char hex_out[DMC_SHA256_HEX_SIZE]) {
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < DMC_SHA256_DIGEST_SIZE; ++i) {
        hex_out[i * 2]     = HEX[(digest[i] >> 4) & 0xFu];
        hex_out[i * 2 + 1] = HEX[digest[i] & 0xFu];
    }
    hex_out[64] = '\0';
}

int dmc_sha256_file(const char *path,
                    uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                    uint64_t *out_size) {
    if (!path || !digest) return -1;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    dmc_sha256_ctx ctx;
    dmc_sha256_init(&ctx);

    uint8_t buf[65536];
    uint64_t total = 0;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        if (n > 0) {
            dmc_sha256_update(&ctx, buf, n);
            total += (uint64_t)n;
        }
        if (n < sizeof(buf)) {
            if (ferror(fp)) {
                fclose(fp);
                return -1;
            }
            break;
        }
    }
    fclose(fp);
    dmc_sha256_final(&ctx, digest);
    if (out_size) *out_size = total;
    return 0;
}

int dmc_sha256_fd(int fd,
                  uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                  uint64_t *out_size) {
    if (fd < 0 || !digest) return -1;
    if (dmc_lseek64(fd, 0, SEEK_SET) < 0) return -1;

    dmc_sha256_ctx ctx;
    dmc_sha256_init(&ctx);

    uint8_t buf[65536];
    uint64_t total = 0;
    for (;;) {
        int n = (int)dmc_read_fd(fd, buf, sizeof(buf));
        if (n < 0) return -1;
        if (n == 0) break;
        dmc_sha256_update(&ctx, buf, (size_t)n);
        total += (uint64_t)n;
    }
    dmc_sha256_final(&ctx, digest);
    if (out_size) *out_size = total;
    return 0;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

int dmc_sha256_matches_hex(const uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                           const char *expected_hex) {
    if (!digest || !expected_hex) return 0;
    if (strlen(expected_hex) != 64u) return 0;
    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) {
        int hi = hex_nibble(expected_hex[i * 2]);
        int lo = hex_nibble(expected_hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return 0;
        uint8_t b = (uint8_t)((hi << 4) | lo);
        diff |= (uint8_t)(digest[i] ^ b);
    }
    return diff == 0;
}
