#include "test.h"

#include <stdlib.h>
#include <string.h>

#include "axsys/sha256.h"

static void assert_digest(const uint8_t actual[32],
                          const uint8_t expected[32]) {
  ASSERT_MEM_EQ(actual, expected, 32);
}

TEST(sha256, known_vectors) {
  static const uint8_t empty[32] = {
      0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4,
      0xc8, 0x99, 0x6f, 0xb9, 0x24, 0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b,
      0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55,
  };
  static const uint8_t abc[32] = {
      0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
      0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
      0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
  };
  uint8_t actual[32];
  ax_sha256(NULL, 0, actual);
  assert_digest(actual, empty);
  ax_sha256((const uint8_t*)"abc", 3, actual);
  assert_digest(actual, abc);
}

TEST(sha256, incremental_chunk_boundaries) {
  uint8_t input[257];
  for (size_t i = 0; i < sizeof(input); i++)
    input[i] = (uint8_t)(i * 29u + 7u);

  uint8_t expected[32];
  ax_sha256(input, sizeof(input), expected);
  for (size_t split = 0; split <= sizeof(input); split++) {
    ax_sha256_ctx ctx;
    uint8_t actual[32];
    ax_sha256_init(&ctx);
    ax_sha256_update(&ctx, input, split);
    ax_sha256_update(&ctx, NULL, 0);
    ax_sha256_update(&ctx, input + split, sizeof(input) - split);
    ax_sha256_final(&ctx, actual);
    assert_digest(actual, expected);
  }
}

TEST(sha256, million_byte_incremental_vector) {
  static const uint8_t expected[32] = {
      0xcd, 0xc7, 0x6e, 0x5c, 0x99, 0x14, 0xfb, 0x92, 0x81, 0xa1, 0xc7,
      0xe2, 0x84, 0xd7, 0x3e, 0x67, 0xf1, 0x80, 0x9a, 0x48, 0xa4, 0x97,
      0x20, 0x0e, 0x04, 0x6d, 0x39, 0xcc, 0xc7, 0x11, 0x2c, 0xd0,
  };
  uint8_t chunk[1000];
  memset(chunk, 'a', sizeof(chunk));
  ax_sha256_ctx ctx;
  ax_sha256_init(&ctx);
  for (size_t i = 0; i < 1000; i++)
    ax_sha256_update(&ctx, chunk, sizeof(chunk));
  uint8_t actual[32];
  ax_sha256_final(&ctx, actual);
  assert_digest(actual, expected);
}
