#include "test.h"

#include <stdlib.h>
#include <string.h>

#include "../../pkg/plan/src/store_internal.h"

#define FAKE_ENTRIES 4u
#define FAKE_PACK    256u

typedef struct fake_entry {
  uint8_t hash[32];
  uint8_t value[PL_SILO_INDEX_BYTES];
} fake_entry;

typedef struct fake_backend {
  pl_silo_backend_ops ops;
  fake_entry committed[FAKE_ENTRIES];
  size_t committed_count;
  fake_entry staged[FAKE_ENTRIES];
  size_t staged_count;
  uint8_t root[32];
  uint8_t staged_root[32];
  bool has_root;
  bool has_staged_root;
  uint8_t pack[FAKE_PACK];
  size_t pack_len;
  size_t transaction_start;
  bool transaction_active;
  bool fail_index_put;
  bool pack_flushed;
  bool closed;
  unsigned clock;
  unsigned append_order;
  unsigned flush_order;
  unsigned index_order;
  unsigned root_order;
  unsigned commit_order;
  unsigned abort_count;
  unsigned truncate_count;
  unsigned reader_close_count;
} fake_backend;

typedef struct fake_reader {
  fake_backend* backend;
  const uint8_t* bytes;
  size_t length;
  size_t position;
} fake_reader;

static fake_entry* fake_find(fake_entry* entries, size_t count,
                             const uint8_t hash[32]) {
  for (size_t i = 0; i < count; i++)
    if (memcmp(entries[i].hash, hash, 32) == 0)
      return &entries[i];
  return NULL;
}

static bool fake_index_begin(void* ctx, pl_silo_transaction* out) {
  fake_backend* backend = ctx;
  if (backend->transaction_active)
    return false;
  backend->transaction_active = true;
  backend->transaction_start = backend->pack_len;
  backend->staged_count = 0;
  backend->has_staged_root = false;
  backend->pack_flushed = false;
  *out = 1;
  return true;
}

static int fake_index_get(void* ctx, pl_silo_transaction txn,
                          const uint8_t hash[32],
                          uint8_t value[PL_SILO_INDEX_BYTES]) {
  fake_backend* backend = ctx;
  fake_entry* entry = NULL;
  if (txn != 0) {
    if (txn != 1 || !backend->transaction_active)
      return -1;
    entry = fake_find(backend->staged, backend->staged_count, hash);
  }
  if (entry == NULL)
    entry = fake_find(backend->committed, backend->committed_count, hash);
  if (entry == NULL)
    return 0;
  memcpy(value, entry->value, PL_SILO_INDEX_BYTES);
  return 1;
}

static bool fake_index_put(void* ctx, pl_silo_transaction txn,
                           const uint8_t hash[32],
                           const uint8_t value[PL_SILO_INDEX_BYTES]) {
  fake_backend* backend = ctx;
  pl_silo_extent extent;
  backend->index_order = ++backend->clock;
  if (backend->fail_index_put || txn != 1 || !backend->transaction_active ||
      !backend->pack_flushed || backend->staged_count == FAKE_ENTRIES ||
      !pl_silo_index_decode(value, &extent) ||
      extent.offset > backend->pack_len ||
      extent.length > backend->pack_len - extent.offset)
    return false;
  fake_entry* entry = &backend->staged[backend->staged_count++];
  memcpy(entry->hash, hash, 32);
  memcpy(entry->value, value, PL_SILO_INDEX_BYTES);
  return true;
}

static int fake_root_get(void* ctx, pl_silo_transaction txn, uint8_t hash[32]) {
  fake_backend* backend = ctx;
  if (txn != 0 && (txn != 1 || !backend->transaction_active))
    return -1;
  if (txn != 0 && backend->has_staged_root) {
    memcpy(hash, backend->staged_root, 32);
    return 1;
  }
  if (!backend->has_root)
    return 0;
  memcpy(hash, backend->root, 32);
  return 1;
}

static bool fake_root_put(void* ctx, pl_silo_transaction txn,
                          const uint8_t hash[32]) {
  fake_backend* backend = ctx;
  backend->root_order = ++backend->clock;
  if (txn != 1 || !backend->transaction_active)
    return false;
  memcpy(backend->staged_root, hash, 32);
  backend->has_staged_root = true;
  return true;
}

static bool fake_index_commit(void* ctx, pl_silo_transaction txn) {
  fake_backend* backend = ctx;
  backend->commit_order = ++backend->clock;
  if (txn != 1 || !backend->transaction_active)
    return false;
  for (size_t i = 0; i < backend->staged_count; i++)
    backend->committed[backend->committed_count++] = backend->staged[i];
  if (backend->has_staged_root) {
    memcpy(backend->root, backend->staged_root, 32);
    backend->has_root = true;
  }
  backend->transaction_active = false;
  return true;
}

static void fake_index_abort(void* ctx, pl_silo_transaction txn) {
  fake_backend* backend = ctx;
  if (txn == 1 && backend->transaction_active) {
    backend->transaction_active = false;
    backend->abort_count++;
  }
}

static bool fake_pack_size(void* ctx, pl_silo_transaction txn, uint64_t* out) {
  fake_backend* backend = ctx;
  if (txn != 0 && (txn != 1 || !backend->transaction_active))
    return false;
  *out = backend->pack_len;
  return true;
}

static bool fake_pack_append(void* ctx, pl_silo_transaction txn,
                             uint64_t offset, const uint8_t* bytes,
                             size_t len) {
  fake_backend* backend = ctx;
  backend->append_order = ++backend->clock;
  if (txn != 1 || !backend->transaction_active || offset != backend->pack_len ||
      len > FAKE_PACK - backend->pack_len)
    return false;
  memcpy(backend->pack + backend->pack_len, bytes, len);
  backend->pack_len += len;
  return true;
}

static bool fake_pack_read(void* ctx, uint64_t offset, uint8_t* bytes,
                           size_t len) {
  fake_backend* backend = ctx;
  if (offset > backend->pack_len || len > backend->pack_len - offset)
    return false;
  memcpy(bytes, backend->pack + (size_t)offset, len);
  return true;
}

static bool fake_pack_flush(void* ctx, pl_silo_transaction txn) {
  fake_backend* backend = ctx;
  backend->flush_order = ++backend->clock;
  if (txn != 1 || !backend->transaction_active)
    return false;
  backend->pack_flushed = true;
  return true;
}

static bool fake_pack_truncate(void* ctx, pl_silo_transaction txn,
                               uint64_t length) {
  fake_backend* backend = ctx;
  if (txn != 1 || !backend->transaction_active ||
      length != backend->transaction_start || length > backend->pack_len)
    return false;
  backend->pack_len = (size_t)length;
  backend->truncate_count++;
  return true;
}

static bool fake_reader_read(void* ctx, uint8_t* bytes, size_t len) {
  fake_reader* reader = ctx;
  if (reader->position > reader->length ||
      len > reader->length - reader->position)
    return false;
  memcpy(bytes, reader->bytes + reader->position, len);
  reader->position += len;
  return true;
}

static bool fake_reader_rewind(void* ctx) {
  ((fake_reader*)ctx)->position = 0;
  return true;
}

static void fake_reader_close(void* ctx) {
  fake_reader* reader = ctx;
  reader->backend->reader_close_count++;
  free(reader);
}

static bool fake_open_reader(void* ctx, uint64_t offset, uint64_t length,
                             pl_silo_reader* out, char* err, size_t err_cap) {
  (void)err;
  (void)err_cap;
  fake_backend* backend = ctx;
  if (offset > backend->pack_len || length > backend->pack_len - offset ||
      length > SIZE_MAX)
    return false;
  fake_reader* reader = calloc(1, sizeof(*reader));
  if (reader == NULL)
    return false;
  *reader = (fake_reader){
      .backend = backend,
      .bytes = backend->pack + (size_t)offset,
      .length = (size_t)length,
  };
  *out = (pl_silo_reader){
      .ctx = reader,
      .read = fake_reader_read,
      .rewind = fake_reader_rewind,
      .close = fake_reader_close,
      .len = length,
  };
  return true;
}

static void fake_close(void* ctx) {
  ((fake_backend*)ctx)->closed = true;
}

static pl_store* fake_store(fake_backend** out) {
  fake_backend* backend = calloc(1, sizeof(*backend));
  ASSERT_NOT_NULL(backend);
  backend->ops = (pl_silo_backend_ops){
      .ctx = backend,
      .index =
          {
              .begin = fake_index_begin,
              .get = fake_index_get,
              .put = fake_index_put,
              .root_get = fake_root_get,
              .root_put = fake_root_put,
              .commit = fake_index_commit,
              .abort = fake_index_abort,
          },
      .pack =
          {
              .size = fake_pack_size,
              .append = fake_pack_append,
              .read = fake_pack_read,
              .flush = fake_pack_flush,
              .truncate = fake_pack_truncate,
          },
      .open_reader = fake_open_reader,
      .close = fake_close,
  };
  *out = backend;
  return pl_store_new_silo_backend(&backend->ops);
}

TEST(silo_backend, shared_batch_orders_pack_before_publication_and_reads_back) {
  fake_backend* backend;
  pl_store* store = fake_store(&backend);
  ASSERT_NOT_NULL(store);
  uint8_t hash[32];
  memset(hash, 0x42, sizeof(hash));
  const uint8_t bytes[] = {4, 8, 15, 16, 23, 42};
  char err[128] = {0};

  pl_silo_batch* batch = NULL;
  ASSERT(pl_store_silo_batch_begin(store, &batch, err, sizeof(err)), "%s", err);
  ASSERT(pl_store_silo_batch_put(batch, hash, bytes, sizeof(bytes), err,
                                 sizeof(err)),
         "%s", err);
  bool present = false;
  ASSERT(pl_store_silo_batch_contains(batch, hash, &present, err, sizeof(err)),
         "%s", err);
  ASSERT(present);
  ASSERT_EQ(backend->pack_len, 0);
  ASSERT(pl_store_silo_batch_commit(batch, hash, err, sizeof(err)), "%s", err);

  ASSERT_EQ(backend->pack_len, sizeof(bytes));
  ASSERT_LT(backend->append_order, backend->flush_order);
  ASSERT_LT(backend->flush_order, backend->index_order);
  ASSERT_LT(backend->index_order, backend->root_order);
  ASSERT_LT(backend->root_order, backend->commit_order);
  uint8_t root[32];
  ASSERT(pl_store_get_root(store, root));
  ASSERT_MEM_EQ(root, hash, sizeof(root));

  pl_silo_reader reader = {0};
  ASSERT(pl_store_silo_open(store, hash, &reader, err, sizeof(err)), "%s", err);
  uint8_t copy[sizeof(bytes)] = {0};
  ASSERT(reader.read(reader.ctx, copy, sizeof(copy)));
  ASSERT_MEM_EQ(copy, bytes, sizeof(bytes));
  ASSERT(reader.rewind(reader.ctx));
  pl_store_silo_close_reader(&reader);
  ASSERT_EQ(backend->reader_close_count, 1);
  ASSERT_NULL(reader.ctx);

  /* Committed metadata is never handed to a reader before the shared layer
   * proves that its complete extent is present in the pack. */
  pl_silo_index_encode(backend->committed[0].value, sizeof(bytes), 1);
  memset(&reader, 0xa5, sizeof(reader));
  ASSERT_FALSE(pl_store_silo_open(store, hash, &reader, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "outside pins.pack"));
  ASSERT_NULL(reader.ctx);
  ASSERT_EQ(backend->reader_close_count, 1);

  pl_store_free(store);
  ASSERT(backend->closed);
  free(backend);
}

TEST(silo_backend, failed_index_publication_aborts_and_truncates_pack) {
  fake_backend* backend;
  pl_store* store = fake_store(&backend);
  ASSERT_NOT_NULL(store);
  backend->fail_index_put = true;
  uint8_t hash[32];
  memset(hash, 0x7a, sizeof(hash));
  const uint8_t bytes[] = {1, 2, 3};
  char err[128] = {0};

  pl_silo_batch* batch = NULL;
  ASSERT(pl_store_silo_batch_begin(store, &batch, err, sizeof(err)), "%s", err);
  ASSERT(pl_store_silo_batch_put(batch, hash, bytes, sizeof(bytes), err,
                                 sizeof(err)),
         "%s", err);
  ASSERT_FALSE(pl_store_silo_batch_commit(batch, hash, err, sizeof(err)), "%s",
               err);
  ASSERT_NOT_NULL(strstr(err, "publish Silo object index"));
  ASSERT_EQ(backend->pack_len, 0);
  ASSERT_EQ(backend->truncate_count, 1);
  ASSERT_EQ(backend->abort_count, 1);
  ASSERT_EQ(backend->committed_count, 0);
  ASSERT_FALSE(backend->has_root);

  pl_store_free(store);
  free(backend);
}
