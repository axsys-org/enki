#include "test.h"

#include <stdint.h>
#include <string.h>

#include "../../pkg/plan/src/store_silo_backend.h"

TEST(silo_index, fixed_little_endian_record_round_trips_u64_offsets) {
  uint8_t value[PL_SILO_INDEX_BYTES];
  const uint64_t offset = (UINT64_C(1) << 53) + UINT64_C(0x102030405);
  const uint64_t length = UINT64_C(0x8877665544332211);

  pl_silo_index_encode(value, offset, length);
  ASSERT_EQ(value[8], 0x05);
  ASSERT_EQ(value[9], 0x04);

  pl_silo_extent extent = {0};
  ASSERT(pl_silo_index_decode(value, &extent));
  ASSERT_EQ(extent.offset, offset);
  ASSERT_EQ(extent.length, length);
}

TEST(silo_index, rejects_bad_magic_zero_length_and_overflow) {
  uint8_t value[PL_SILO_INDEX_BYTES];
  pl_silo_extent extent;

  pl_silo_index_encode(value, 4, 8);
  value[0] ^= 1;
  ASSERT_FALSE(pl_silo_index_decode(value, &extent));

  pl_silo_index_encode(value, 4, 0);
  ASSERT_FALSE(pl_silo_index_decode(value, &extent));

  pl_silo_index_encode(value, UINT64_MAX - 2, 4);
  ASSERT_FALSE(pl_silo_index_decode(value, &extent));
}
