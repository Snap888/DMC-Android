#ifndef DMC_SHA256_H
#define DMC_SHA256_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DMC_SHA256_DIGEST_SIZE 32
#define DMC_SHA256_HEX_SIZE    65

typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t  buffer[64];
    size_t   buffer_len;
} dmc_sha256_ctx;

void dmc_sha256_init(dmc_sha256_ctx *ctx);
void dmc_sha256_update(dmc_sha256_ctx *ctx, const void *data, size_t len);
void dmc_sha256_final(dmc_sha256_ctx *ctx, uint8_t digest[DMC_SHA256_DIGEST_SIZE]);

void dmc_sha256_to_hex(const uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                       char hex_out[DMC_SHA256_HEX_SIZE]);

/* Compute SHA-256 of an entire file by path.
 * Returns 0 on success, -1 on I/O error. Optionally writes file size to out_size. */
int dmc_sha256_file(const char *path,
                    uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                    uint64_t *out_size);

/* Compute SHA-256 from an open POSIX/CRT file descriptor starting at offset 0.
 * Seeks back to 0 before reading. Returns 0 on success, -1 on error. */
int dmc_sha256_fd(int fd,
                  uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                  uint64_t *out_size);

/* Constant-time case-insensitive hex string comparison against a 32-byte digest.
 * Returns 1 if equal, 0 otherwise. */
int dmc_sha256_matches_hex(const uint8_t digest[DMC_SHA256_DIGEST_SIZE],
                           const char *expected_hex);

#ifdef __cplusplus
}
#endif

#endif /* DMC_SHA256_H */
