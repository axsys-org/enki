#ifndef PL_STORE_SILO_BACKEND_H
#define PL_STORE_SILO_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Persistence is deliberately split at the object-index / pack boundary.
 * Index values are fixed 24-byte records (magic, little-endian u64 offset,
 * little-endian u64 length); pack offsets never pass through a floating-point
 * representation.  A write transaction owns the single-writer lease. */
#define PL_SILO_INDEX_BYTES 24u

typedef struct pl_silo_extent {
  uint64_t offset;
  uint64_t length;
} pl_silo_extent;

typedef uintptr_t pl_silo_transaction;

struct pl_silo_reader;

typedef struct pl_object_index_ops {
  /* A successful begin always returns a nonzero transaction handle. */
  bool (*begin)(void* ctx, pl_silo_transaction* txn);
  /* Transaction zero addresses the committed read-only view for get calls. */
  int (*get)(void* ctx, pl_silo_transaction txn, const uint8_t hash[32],
             uint8_t value[PL_SILO_INDEX_BYTES]);
  bool (*put)(void* ctx, pl_silo_transaction txn, const uint8_t hash[32],
              const uint8_t value[PL_SILO_INDEX_BYTES]);
  int (*root_get)(void* ctx, pl_silo_transaction txn, uint8_t hash[32]);
  bool (*root_put)(void* ctx, pl_silo_transaction txn, const uint8_t hash[32]);
  /* Commit consumes a nonzero transaction handle on every result. */
  bool (*commit)(void* ctx, pl_silo_transaction txn);
  void (*abort)(void* ctx, pl_silo_transaction txn);
} pl_object_index_ops;

typedef struct pl_pack_store_ops {
  bool (*size)(void* ctx, pl_silo_transaction txn, uint64_t* out);
  bool (*append)(void* ctx, pl_silo_transaction txn, uint64_t offset,
                 const uint8_t* bytes, size_t len);
  bool (*read)(void* ctx, uint64_t offset, uint8_t* bytes, size_t len);
  bool (*flush)(void* ctx, pl_silo_transaction txn);
  bool (*truncate)(void* ctx, pl_silo_transaction txn, uint64_t length);
} pl_pack_store_ops;

typedef struct pl_silo_backend_ops {
  void* ctx;
  pl_object_index_ops index;
  pl_pack_store_ops pack;
  bool (*open_reader)(void* ctx, uint64_t offset, uint64_t length,
                      struct pl_silo_reader* out, char* err, size_t err_cap);
  void (*close)(void* ctx);
} pl_silo_backend_ops;

void pl_silo_index_encode(uint8_t out[PL_SILO_INDEX_BYTES], uint64_t offset,
                          uint64_t length);
bool pl_silo_index_decode(const uint8_t value[PL_SILO_INDEX_BYTES],
                          pl_silo_extent* out);

#endif
