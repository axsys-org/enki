#include "store_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "axsys/ds.h"

#define PACK_BUFFER_BYTES (64u * 1024u)

typedef struct batch_extent_entry {
  pl_hash key;
  pl_silo_extent value;
} batch_extent_entry;

typedef struct pl_silo_common_batch {
  bool is_common;
  pl_silo_backend_ops* backend;
  pl_silo_transaction txn;
  uint64_t pack_start;
  uint64_t pack_flushed;
  uint64_t pack_end;
  size_t buffered;
  bool changed;
  bool pack_dirty;
  batch_extent_entry* pending;
  uint8_t buffer[PACK_BUFFER_BYTES];
} pl_silo_common_batch;

static bool silo_error(char* err, size_t cap, const char* fmt, ...) {
  if (err != NULL && cap != 0) {
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, cap, fmt, ap);
    va_end(ap);
  }
  return false;
}

static bool extent_within(const pl_silo_extent* extent, uint64_t limit) {
  return extent->offset <= limit && extent->length <= limit - extent->offset;
}

static bool silo_unused_get(void* ctx, const uint8_t hash[32], uint8_t** out,
                            size_t* len) {
  (void)ctx;
  (void)hash;
  (void)out;
  (void)len;
  return false;
}

static bool silo_unused_put(void* ctx, const uint8_t hash[32],
                            const uint8_t* bytes, size_t len) {
  (void)ctx;
  (void)hash;
  (void)bytes;
  (void)len;
  return false;
}

static bool silo_has(void* ctx, const uint8_t hash[32]) {
  pl_silo_backend_ops* backend = ctx;
  uint8_t value[PL_SILO_INDEX_BYTES];
  pl_silo_extent extent;
  uint64_t pack_size;
  return hash != NULL && backend->index.get(backend->ctx, 0, hash, value) > 0 &&
         pl_silo_index_decode(value, &extent) &&
         backend->pack.size(backend->ctx, 0, &pack_size) &&
         extent_within(&extent, pack_size);
}

static bool silo_put_root(void* ctx, const uint8_t hash[32]) {
  pl_silo_backend_ops* backend = ctx;
  pl_silo_transaction txn = 0;
  if (hash == NULL || !backend->index.begin(backend->ctx, &txn) || txn == 0)
    return false;
  if (!backend->index.root_put(backend->ctx, txn, hash)) {
    backend->index.abort(backend->ctx, txn);
    return false;
  }
  /* commit consumes the transaction handle on success and failure. */
  return backend->index.commit(backend->ctx, txn);
}

static bool silo_get_root(void* ctx, uint8_t hash[32]) {
  pl_silo_backend_ops* backend = ctx;
  return hash != NULL && backend->index.root_get(backend->ctx, 0, hash) > 0;
}

static void silo_close(void* ctx) {
  pl_silo_backend_ops* backend = ctx;
  if (backend->close != NULL)
    backend->close(backend->ctx);
}

pl_store* pl_store_new_silo_backend(pl_silo_backend_ops* backend) {
  if (backend == NULL || backend->index.begin == NULL ||
      backend->index.get == NULL || backend->index.put == NULL ||
      backend->index.root_get == NULL || backend->index.root_put == NULL ||
      backend->index.commit == NULL || backend->index.abort == NULL ||
      backend->pack.size == NULL || backend->pack.append == NULL ||
      backend->pack.read == NULL || backend->pack.flush == NULL ||
      backend->pack.truncate == NULL || backend->open_reader == NULL)
    return NULL;
  pl_store* store = pl_store_new((pl_store_backend){
      .ctx = backend,
      .get = silo_unused_get,
      .put = silo_unused_put,
      .has = silo_has,
      .put_root = silo_put_root,
      .get_root = silo_get_root,
      .close = silo_close,
  });
  store->silo = backend;
  store->format = PL_STORE_FORMAT_SILO_V1;
  return store;
}

static bool batch_flush(pl_silo_common_batch* batch, char* err,
                        size_t err_cap) {
  if (batch->buffered == 0)
    return true;
  if (!batch->backend->pack.append(batch->backend->ctx, batch->txn,
                                   batch->pack_flushed, batch->buffer,
                                   batch->buffered))
    return silo_error(err, err_cap, "cannot append pins.pack");
  batch->pack_flushed += batch->buffered;
  batch->buffered = 0;
  batch->pack_dirty = true;
  return true;
}

static bool batch_append(pl_silo_common_batch* batch, const uint8_t* bytes,
                         size_t len, char* err, size_t err_cap) {
  if (len > UINT64_MAX - batch->pack_end)
    return silo_error(err, err_cap, "pins.pack length overflow");
  size_t left = len;
  while (left != 0) {
    size_t room = sizeof(batch->buffer) - batch->buffered;
    if (room == 0) {
      if (!batch_flush(batch, err, err_cap))
        return false;
      room = sizeof(batch->buffer);
    }
    size_t take = left < room ? left : room;
    memcpy(batch->buffer + batch->buffered, bytes + (len - left), take);
    batch->buffered += take;
    batch->pack_end += take;
    left -= take;
  }
  return true;
}

bool pl_silo_common_batch_begin(pl_store* store, pl_silo_batch** out, char* err,
                                size_t err_cap) {
  if (out == NULL)
    return silo_error(err, err_cap, "invalid Silo batch output");
  *out = NULL;
  if (store == NULL || store->format != PL_STORE_FORMAT_SILO_V1 ||
      store->silo == NULL)
    return silo_error(err, err_cap, "store is not a Silo backend");
  pl_silo_common_batch* batch = calloc(1, sizeof(*batch));
  if (batch == NULL)
    return silo_error(err, err_cap, "out of memory for Silo batch");
  batch->is_common = true;
  batch->backend = store->silo;
  if (!batch->backend->index.begin(batch->backend->ctx, &batch->txn) ||
      batch->txn == 0) {
    free(batch);
    return silo_error(err, err_cap, "cannot begin Silo save transaction");
  }

  /* The write transaction also owns the append lease.  Hold it before
   * choosing the first pack offset. */
  uint64_t size;
  if (!batch->backend->pack.size(batch->backend->ctx, batch->txn, &size)) {
    batch->backend->index.abort(batch->backend->ctx, batch->txn);
    free(batch);
    return silo_error(err, err_cap, "cannot determine pins.pack length");
  }
  batch->pack_start = size;
  batch->pack_flushed = size;
  batch->pack_end = size;
  *out = (pl_silo_batch*)batch;
  return true;
}

bool pl_silo_common_batch_contains(pl_silo_batch* opaque,
                                   const uint8_t hash[32], bool* out, char* err,
                                   size_t err_cap) {
  pl_silo_common_batch* batch = (pl_silo_common_batch*)opaque;
  if (batch == NULL || batch->txn == 0 || hash == NULL || out == NULL)
    return silo_error(err, err_cap, "invalid Silo batch query");
  pl_hash key;
  memcpy(key.b, hash, sizeof(key.b));
  ptrdiff_t pending = ax_hmgeti(batch->pending, key);
  if (pending >= 0) {
    if (!extent_within(&batch->pending[pending].value, batch->pack_end))
      return silo_error(err, err_cap, "pending Silo object index is invalid");
    *out = true;
    return true;
  }

  uint8_t value[PL_SILO_INDEX_BYTES];
  int found =
      batch->backend->index.get(batch->backend->ctx, batch->txn, hash, value);
  if (found == 0) {
    *out = false;
    return true;
  }
  if (found < 0)
    return silo_error(err, err_cap, "cannot query Silo object index");
  pl_silo_extent extent;
  if (!pl_silo_index_decode(value, &extent) ||
      !extent_within(&extent, batch->pack_start))
    return silo_error(err, err_cap, "existing Silo object index is invalid");
  *out = true;
  return true;
}

bool pl_silo_common_batch_put(pl_silo_batch* opaque, const uint8_t hash[32],
                              const uint8_t* bytes, size_t len, char* err,
                              size_t err_cap) {
  pl_silo_common_batch* batch = (pl_silo_common_batch*)opaque;
  if (batch == NULL || batch->txn == 0 || hash == NULL || bytes == NULL ||
      len == 0)
    return silo_error(err, err_cap, "invalid Silo batch object");
  bool present = false;
  if (!pl_silo_common_batch_contains(opaque, hash, &present, err, err_cap))
    return false;
  if (present)
    return true;

  pl_silo_extent extent = {.offset = batch->pack_end, .length = len};
  if (!batch_append(batch, bytes, len, err, err_cap))
    return false;
  pl_hash key;
  memcpy(key.b, hash, sizeof(key.b));
  ax_hmput(batch->pending, key, extent);
  batch->changed = true;
  return true;
}

void pl_silo_common_batch_abort(pl_silo_batch* opaque) {
  pl_silo_common_batch* batch = (pl_silo_common_batch*)opaque;
  if (batch == NULL)
    return;
  if (batch->txn != 0) {
    /* The transaction still owns the append lease.  Truncating even when the
     * last append reported failure also cleans up a possible short write. */
    if (batch->pack_end > batch->pack_start)
      (void)batch->backend->pack.truncate(batch->backend->ctx, batch->txn,
                                          batch->pack_start);
    batch->backend->index.abort(batch->backend->ctx, batch->txn);
  }
  ax_hmfree(batch->pending);
  free(batch);
}

bool pl_silo_common_batch_commit(pl_silo_batch* opaque,
                                 const uint8_t root_hash[32], char* err,
                                 size_t err_cap) {
  pl_silo_common_batch* batch = (pl_silo_common_batch*)opaque;
  if (batch == NULL || batch->txn == 0) {
    pl_silo_common_batch_abort(opaque);
    return silo_error(err, err_cap, "invalid Silo batch commit");
  }
  bool root_changed = false;
  if (root_hash != NULL) {
    bool root_present = false;
    if (!pl_silo_common_batch_contains(opaque, root_hash, &root_present, err,
                                       err_cap)) {
      pl_silo_common_batch_abort(opaque);
      return false;
    }
    if (!root_present) {
      pl_silo_common_batch_abort(opaque);
      return silo_error(err, err_cap, "Silo root object is not indexed");
    }

    uint8_t old_root[32];
    int root_result = batch->backend->index.root_get(batch->backend->ctx,
                                                     batch->txn, old_root);
    if (root_result < 0) {
      pl_silo_common_batch_abort(opaque);
      return silo_error(err, err_cap, "cannot query Silo root");
    }
    root_changed =
        root_result == 0 || memcmp(old_root, root_hash, sizeof(old_root)) != 0;
  }
  if (!batch->changed && !root_changed) {
    pl_silo_common_batch_abort(opaque);
    return true;
  }

  /* Make pack bytes durable before staging any index or root publication. */
  if (!batch_flush(batch, err, err_cap)) {
    pl_silo_common_batch_abort(opaque);
    return false;
  }
  if (batch->pack_dirty &&
      !batch->backend->pack.flush(batch->backend->ctx, batch->txn)) {
    pl_silo_common_batch_abort(opaque);
    return silo_error(err, err_cap, "cannot sync pins.pack");
  }
  for (ptrdiff_t i = 0; i < ax_hmlen(batch->pending); i++) {
    uint8_t value[PL_SILO_INDEX_BYTES];
    pl_silo_index_encode(value, batch->pending[i].value.offset,
                         batch->pending[i].value.length);
    if (!batch->backend->index.put(batch->backend->ctx, batch->txn,
                                   batch->pending[i].key.b, value)) {
      pl_silo_common_batch_abort(opaque);
      return silo_error(err, err_cap, "cannot publish Silo object index");
    }
  }
  if (root_changed && !batch->backend->index.root_put(batch->backend->ctx,
                                                      batch->txn, root_hash)) {
    pl_silo_common_batch_abort(opaque);
    return silo_error(err, err_cap, "cannot publish Silo root");
  }

  pl_silo_transaction txn = batch->txn;
  batch->txn = 0; /* commit consumes the handle on every result. */
  bool committed = batch->backend->index.commit(batch->backend->ctx, txn);
  ax_hmfree(batch->pending);
  free(batch);
  return committed
             ? true
             : silo_error(err, err_cap, "cannot commit Silo save transaction");
}

bool pl_silo_common_open(pl_store* store, const uint8_t hash[32],
                         pl_silo_reader* out, char* err, size_t err_cap) {
  if (store == NULL || store->format != PL_STORE_FORMAT_SILO_V1 ||
      store->silo == NULL || hash == NULL || out == NULL)
    return silo_error(err, err_cap, "store is not a Silo backend");
  memset(out, 0, sizeof(*out));
  uint8_t value[PL_SILO_INDEX_BYTES];
  int found = store->silo->index.get(store->silo->ctx, 0, hash, value);
  if (found == 0)
    return silo_error(err, err_cap, "missing Silo pin");
  if (found < 0)
    return silo_error(err, err_cap, "cannot query Silo object index");
  pl_silo_extent extent;
  if (!pl_silo_index_decode(value, &extent))
    return silo_error(err, err_cap, "invalid Silo object index");
  uint64_t pack_size;
  if (!store->silo->pack.size(store->silo->ctx, 0, &pack_size) ||
      !extent_within(&extent, pack_size))
    return silo_error(err, err_cap, "Silo object index is outside pins.pack");
  return store->silo->open_reader(store->silo->ctx, extent.offset,
                                  extent.length, out, err, err_cap);
}

#ifdef ENKI_WASM

bool pl_store_silo_batch_begin(pl_store* store, pl_silo_batch** out, char* err,
                               size_t err_cap) {
  return pl_silo_common_batch_begin(store, out, err, err_cap);
}

bool pl_store_silo_batch_contains(pl_silo_batch* batch, const uint8_t hash[32],
                                  bool* out, char* err, size_t err_cap) {
  return pl_silo_common_batch_contains(batch, hash, out, err, err_cap);
}

bool pl_store_silo_batch_put(pl_silo_batch* batch, const uint8_t hash[32],
                             const uint8_t* bytes, size_t len, char* err,
                             size_t err_cap) {
  return pl_silo_common_batch_put(batch, hash, bytes, len, err, err_cap);
}

void pl_store_silo_batch_abort(pl_silo_batch* batch) {
  pl_silo_common_batch_abort(batch);
}

bool pl_store_silo_batch_commit(pl_silo_batch* batch,
                                const uint8_t root_hash[32], char* err,
                                size_t err_cap) {
  return pl_silo_common_batch_commit(batch, root_hash, err, err_cap);
}

bool pl_store_silo_open(pl_store* store, const uint8_t hash[32],
                        pl_silo_reader* out, char* err, size_t err_cap) {
  return pl_silo_common_open(store, hash, out, err, err_cap);
}

void pl_store_silo_close_reader(pl_silo_reader* reader) {
  if (reader == NULL)
    return;
  if (reader->close != NULL)
    reader->close(reader->ctx);
  memset(reader, 0, sizeof(*reader));
}

pl_store* pl_store_new_silo_ro(const char* path, size_t map_size) {
  (void)path;
  (void)map_size;
  return NULL;
}

uint64_t pl_store_root_log_head(pl_store* store) {
  (void)store;
  return 0;
}

size_t pl_store_root_log(pl_store* store, uint64_t from,
                         pl_store_root_entry* out, size_t cap) {
  (void)store;
  (void)from;
  (void)out;
  (void)cap;
  return 0;
}

size_t pl_store_silo_objects(pl_store* store, pl_store_silo_object_fn fn,
                             void* ctx) {
  (void)store;
  (void)fn;
  (void)ctx;
  return 0;
}

bool pl_store_silo_object_info(pl_store* store, const uint8_t hash[32],
                               uint64_t* out_len, pl_hash** out_subpins,
                               size_t* out_nsub, char* err, size_t err_cap) {
  (void)store;
  (void)hash;
  (void)out_len;
  (void)out_subpins;
  (void)out_nsub;
  return silo_error(err, err_cap, "Silo inspector is unavailable in WASM");
}

#endif
