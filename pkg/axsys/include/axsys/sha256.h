#ifndef AX_SHA256_H
#define AX_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct ax_sha256_ctx {
  uint32_t state[8];
  uint64_t byte_count;
  uint8_t block[64];
  size_t block_len;
} ax_sha256_ctx;

/* Starts an incremental SHA-256 digest. */
void ax_sha256_init(ax_sha256_ctx* ctx);

/* Adds raw bytes to an incremental SHA-256 digest. */
void ax_sha256_update(ax_sha256_ctx* ctx, const uint8_t* data_b, size_t len_s);

/* Finishes an incremental SHA-256 digest. out_b must hold 32 bytes. */
void ax_sha256_final(ax_sha256_ctx* ctx, uint8_t out_b[32]);

/* SHA-256 over raw bytes. out_b must hold 32 bytes. */
void ax_sha256(const uint8_t* data_b, size_t len_s, uint8_t out_b[32]);

#endif
