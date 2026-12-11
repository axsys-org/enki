#include "store_internal.h"

#ifdef ENKI_WASM

#include <stdlib.h>
#include <string.h>

#include "store_silo_backend.h"

#define WASM_SILO_SIZE_ERROR UINT64_MAX

__attribute__((import_module("enki"),
               import_name("silo_begin"))) extern uint32_t
js_silo_begin(void);
__attribute__((import_module("enki"),
               import_name("silo_index_get"))) extern int32_t
js_silo_index_get(uint32_t txn, const uint8_t hash[32],
                  uint8_t value[PL_SILO_INDEX_BYTES]);
__attribute__((import_module("enki"),
               import_name("silo_index_put"))) extern int32_t
js_silo_index_put(uint32_t txn, const uint8_t hash[32],
                  const uint8_t value[PL_SILO_INDEX_BYTES]);
__attribute__((import_module("enki"),
               import_name("silo_root_get"))) extern int32_t
js_silo_root_get(uint32_t txn, uint8_t hash[32]);
__attribute__((import_module("enki"),
               import_name("silo_root_put"))) extern int32_t
js_silo_root_put(uint32_t txn, const uint8_t hash[32]);
__attribute__((import_module("enki"),
               import_name("silo_commit"))) extern int32_t
js_silo_commit(uint32_t txn);
__attribute__((import_module("enki"), import_name("silo_abort"))) extern void
js_silo_abort(uint32_t txn);
__attribute__((import_module("enki"),
               import_name("silo_pack_size"))) extern uint64_t
js_silo_pack_size(uint32_t txn);
__attribute__((import_module("enki"),
               import_name("silo_pack_append"))) extern int32_t
js_silo_pack_append(uint32_t txn, uint64_t offset, const uint8_t* bytes,
                    size_t len);
__attribute__((import_module("enki"),
               import_name("silo_pack_read"))) extern int32_t
js_silo_pack_read(uint64_t offset, uint8_t* bytes, size_t len);
__attribute__((import_module("enki"),
               import_name("silo_pack_flush"))) extern int32_t
js_silo_pack_flush(uint32_t txn);
__attribute__((import_module("enki"),
               import_name("silo_pack_truncate"))) extern int32_t
js_silo_pack_truncate(uint32_t txn, uint64_t length);
__attribute__((import_module("enki"), import_name("silo_close"))) extern void
js_silo_close(void);

typedef struct wasm_backend {
  pl_silo_backend_ops ops;
} wasm_backend;

typedef struct wasm_reader {
  uint8_t* bytes;
  size_t length;
  size_t position;
} wasm_reader;

static bool wasm_error(char* err, size_t cap, const char* message) {
  if (err != NULL && cap != 0) {
    size_t len = strlen(message);
    if (len >= cap)
      len = cap - 1;
    memcpy(err, message, len);
    err[len] = '\0';
  }
  return false;
}

static bool wasm_index_begin(void* ctx, pl_silo_transaction* out) {
  (void)ctx;
  uint32_t txn = js_silo_begin();
  *out = txn;
  return txn != 0;
}

static int wasm_index_get(void* ctx, pl_silo_transaction txn,
                          const uint8_t hash[32],
                          uint8_t value[PL_SILO_INDEX_BYTES]) {
  (void)ctx;
  return js_silo_index_get((uint32_t)txn, hash, value);
}

static bool wasm_index_put(void* ctx, pl_silo_transaction txn,
                           const uint8_t hash[32],
                           const uint8_t value[PL_SILO_INDEX_BYTES]) {
  (void)ctx;
  return js_silo_index_put((uint32_t)txn, hash, value) != 0;
}

static int wasm_root_get(void* ctx, pl_silo_transaction txn, uint8_t hash[32]) {
  (void)ctx;
  return js_silo_root_get((uint32_t)txn, hash);
}

static bool wasm_root_put(void* ctx, pl_silo_transaction txn,
                          const uint8_t hash[32]) {
  (void)ctx;
  return js_silo_root_put((uint32_t)txn, hash) != 0;
}

static bool wasm_index_commit(void* ctx, pl_silo_transaction txn) {
  (void)ctx;
  return js_silo_commit((uint32_t)txn) != 0;
}

static void wasm_index_abort(void* ctx, pl_silo_transaction txn) {
  (void)ctx;
  js_silo_abort((uint32_t)txn);
}

static bool wasm_pack_size(void* ctx, pl_silo_transaction txn, uint64_t* out) {
  (void)ctx;
  uint64_t size = js_silo_pack_size((uint32_t)txn);
  if (size == WASM_SILO_SIZE_ERROR)
    return false;
  *out = size;
  return true;
}

static bool wasm_pack_append(void* ctx, pl_silo_transaction txn,
                             uint64_t offset, const uint8_t* bytes,
                             size_t len) {
  (void)ctx;
  return js_silo_pack_append((uint32_t)txn, offset, bytes, len) != 0;
}

static bool wasm_pack_read(void* ctx, uint64_t offset, uint8_t* bytes,
                           size_t len) {
  (void)ctx;
  return js_silo_pack_read(offset, bytes, len) != 0;
}

static bool wasm_pack_flush(void* ctx, pl_silo_transaction txn) {
  (void)ctx;
  return js_silo_pack_flush((uint32_t)txn) != 0;
}

static bool wasm_pack_truncate(void* ctx, pl_silo_transaction txn,
                               uint64_t length) {
  (void)ctx;
  return js_silo_pack_truncate((uint32_t)txn, length) != 0;
}

static bool wasm_reader_read(void* ctx, uint8_t* bytes, size_t len) {
  wasm_reader* reader = ctx;
  if (reader->position > reader->length ||
      len > reader->length - reader->position)
    return false;
  memcpy(bytes, reader->bytes + reader->position, len);
  reader->position += len;
  return true;
}

static bool wasm_reader_rewind(void* ctx) {
  ((wasm_reader*)ctx)->position = 0;
  return true;
}

static void wasm_reader_close(void* ctx) {
  wasm_reader* reader = ctx;
  if (reader != NULL) {
    free(reader->bytes);
    free(reader);
  }
}

static bool wasm_open_reader(void* ctx, uint64_t offset, uint64_t length,
                             pl_silo_reader* out, char* err, size_t err_cap) {
  (void)ctx;
  if (length > SIZE_MAX)
    return wasm_error(err, err_cap, "Silo object is too large to read");
  wasm_reader* reader = calloc(1, sizeof(*reader));
  if (reader == NULL)
    return wasm_error(err, err_cap, "out of memory for Silo reader");
  reader->length = (size_t)length;
  reader->bytes = malloc(reader->length ? reader->length : 1);
  if (reader->bytes == NULL ||
      (reader->length != 0 &&
       js_silo_pack_read(offset, reader->bytes, reader->length) == 0)) {
    wasm_reader_close(reader);
    return wasm_error(err, err_cap, "cannot read browser pins.pack");
  }
  *out = (pl_silo_reader){
      .ctx = reader,
      .read = wasm_reader_read,
      .rewind = wasm_reader_rewind,
      .close = wasm_reader_close,
      .len = length,
  };
  return true;
}

static void wasm_close(void* ctx) {
  js_silo_close();
  free(ctx);
}

pl_store* pl_store_new_silo_wasm(void) {
  wasm_backend* backend = calloc(1, sizeof(*backend));
  if (backend == NULL)
    return NULL;
  backend->ops = (pl_silo_backend_ops){
      .ctx = backend,
      .index =
          {
              .begin = wasm_index_begin,
              .get = wasm_index_get,
              .put = wasm_index_put,
              .root_get = wasm_root_get,
              .root_put = wasm_root_put,
              .commit = wasm_index_commit,
              .abort = wasm_index_abort,
          },
      .pack =
          {
              .size = wasm_pack_size,
              .append = wasm_pack_append,
              .read = wasm_pack_read,
              .flush = wasm_pack_flush,
              .truncate = wasm_pack_truncate,
          },
      .open_reader = wasm_open_reader,
      .close = wasm_close,
  };
  pl_store* store = pl_store_new_silo_backend(&backend->ops);
  if (store == NULL)
    wasm_close(backend);
  return store;
}

pl_store* pl_store_new_silo(const char* path, size_t map_size) {
  (void)path;
  (void)map_size;
  return pl_store_new_silo_wasm();
}

#endif
