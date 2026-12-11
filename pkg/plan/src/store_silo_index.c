#include "store_silo_backend.h"

#include <string.h>

static const uint8_t index_magic[8] = {'p', 'i', 'n', 'p', 'a', 'c', 'k', 1};

static void put64le(uint8_t out[8], uint64_t value) {
  for (unsigned i = 0; i < 8; i++)
    out[i] = (uint8_t)(value >> (8u * i));
}

static uint64_t get64le(const uint8_t in[8]) {
  uint64_t value = 0;
  for (unsigned i = 0; i < 8; i++)
    value |= (uint64_t)in[i] << (8u * i);
  return value;
}

void pl_silo_index_encode(uint8_t out[PL_SILO_INDEX_BYTES], uint64_t offset,
                          uint64_t length) {
  memcpy(out, index_magic, sizeof(index_magic));
  put64le(out + 8, offset);
  put64le(out + 16, length);
}

bool pl_silo_index_decode(const uint8_t value[PL_SILO_INDEX_BYTES],
                          pl_silo_extent* out) {
  if (memcmp(value, index_magic, sizeof(index_magic)) != 0)
    return false;
  out->offset = get64le(value + 8);
  out->length = get64le(value + 16);
  return out->length != 0 && out->offset <= UINT64_MAX - out->length;
}
