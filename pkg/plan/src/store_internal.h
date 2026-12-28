#ifndef PL_STORE_INTERNAL_H
#define PL_STORE_INTERNAL_H

/* Shared between store.c (region, backends) and pin.c (canonize, copy). */

#ifndef ENKI_WASM
#include <lmdb.h>
#endif

#include "plan/store.h"
#include "plan/value.h"
#include "silo_internal.h"
#include "store_silo_backend.h"

pl_store* pl_store_new_bundle_region(pl_store_backend backend, size_t len,
                                     bool inventory);

typedef struct pl_store_profile_scope {
  uint64_t lane;
  uint64_t span;
  const uint8_t* name;
  size_t name_n;
  bool active;
} pl_store_profile_scope;

/* Chrome Trace span shared by store.c and the serializer in pin.c. */
pl_store_profile_scope pl_store_profile_begin(const char* name, size_t name_n);
void pl_store_profile_end(pl_store_profile_scope* scope);

/* LMDB reader-slot hygiene.  A process that exits or is killed without
 * closing its environment leaves its reader slot taken until some process
 * runs mdb_reader_check; once the table is full (126 slots by default) every
 * read transaction on that environment fails with MDB_READERS_FULL.  A
 * long-lived shared environment such as the machine-wide code cache fills
 * up with dead servers and test runs this way.  pl_lmdb_reap clears the
 * slots of dead processes (call it after every mdb_env_open);
 * pl_lmdb_read_begin begins a read-only transaction, reaping and retrying
 * once when the table is full. */
#ifndef ENKI_WASM
void pl_lmdb_reap(MDB_env* env);
int pl_lmdb_read_begin(MDB_env* env, MDB_txn** txn);
#endif

typedef struct pl_silo_batch pl_silo_batch;

pl_store* pl_store_new_silo_backend(pl_silo_backend_ops* backend);
bool pl_silo_common_batch_begin(pl_store* s, pl_silo_batch** out, char* err,
                                size_t err_cap);
bool pl_silo_common_batch_contains(pl_silo_batch* batch, const uint8_t hash[32],
                                   bool* out, char* err, size_t err_cap);
bool pl_silo_common_batch_put(pl_silo_batch* batch, const uint8_t hash[32],
                              const uint8_t* bytes, size_t len, char* err,
                              size_t err_cap);
bool pl_silo_common_batch_commit(pl_silo_batch* batch,
                                 const uint8_t root_hash[32], char* err,
                                 size_t err_cap);
void pl_silo_common_batch_abort(pl_silo_batch* batch);
bool pl_silo_common_open(pl_store* s, const uint8_t hash[32],
                         pl_silo_reader* out, char* err, size_t err_cap);

/* The machine-wide code cache's key/value layer (PL_CODECACHE_DIR), exposed
 * for tests: a lookup (staged rows first), a staged write (flushed with
 * pl_store_cache_checkpoint), and a reset that forgets this process's open
 * environment, lock and staged rows. */
bool pl_codecache_get(const uint8_t key[32], uint8_t** out_b, size_t* out_n);
void pl_codecache_put(const uint8_t key[32], const uint8_t* b, size_t n);
void pl_codecache_reset(void);

pl_cell* pl_store_alloc(pl_store* s, size_t cells);
pl_cell* pl_store_try_alloc(pl_store* s, size_t cells);
/* Opaque allocation checkpoint. Hold store.mu from mark through commit or
 * release; never retain a checkpoint across a gc2 collection. */
size_t pl_store_mark(pl_store* s);
void pl_store_release(pl_store* s, size_t mark);

void pl_store_lock(pl_store* s);
void pl_store_unlock(pl_store* s);
void pl_store_save_lock(pl_store* s);
void pl_store_save_unlock(pl_store* s);

pl_val pl_store_intern_get(pl_store* s, const uint8_t hash[32]);
void pl_store_intern_put(pl_store* s, const uint8_t hash[32], pl_val pin);

bool pl_store_backend_put(pl_store* s, const uint8_t hash[32], const uint8_t* b,
                          size_t n);
bool pl_store_backend_get(pl_store* s, const uint8_t hash[32], uint8_t** out_b,
                          size_t* out_s);

/* Store-local (or separately locked global-cache) writes awaiting Save. */
typedef struct pl_staged_blob {
  pl_hash key;
  struct {
    uint8_t* bytes;
    size_t len;
  } value;
} pl_staged_blob;

bool pl_staged_put(pl_staged_blob** staged, const uint8_t hash[32],
                   const uint8_t* bytes, size_t len);
bool pl_staged_get(pl_staged_blob* staged, const uint8_t hash[32],
                   uint8_t** out, size_t* len);
void pl_staged_clear(pl_staged_blob** staged);
void pl_store_cache_checkpoint(void);

bool pl_store_silo_batch_begin(pl_store* s, pl_silo_batch** out, char* err,
                               size_t err_cap);
bool pl_store_silo_batch_contains(pl_silo_batch* batch, const uint8_t hash[32],
                                  bool* out, char* err, size_t err_cap);
bool pl_store_silo_batch_put(pl_silo_batch* batch, const uint8_t hash[32],
                             const uint8_t* bytes, size_t len, char* err,
                             size_t err_cap);
/* With no root, stage the batch locally without committing LMDB or syncing.
 * With a root, commit all staged objects/cache entries and the root together.
 * Consumes batch on both success and failure. */
bool pl_store_silo_batch_commit(pl_silo_batch* batch,
                                const uint8_t root_hash[32], char* err,
                                size_t err_cap);
void pl_store_silo_batch_abort(pl_silo_batch* batch);
bool pl_store_silo_open(pl_store* s, const uint8_t hash[32],
                        pl_silo_reader* out, char* err, size_t err_cap);
void pl_store_silo_close_reader(pl_silo_reader* r);
bool pl_store_load_silo_stream(pl_thread* t, pl_store* s, const uint8_t* bytes,
                               size_t len, pl_val* out, char* err,
                               size_t err_cap);

pl_val pl_store_try_mk_pin(pl_store* s, const uint8_t* hash, pl_val body,
                           uint32_t npins, const pl_val* subpins);
pl_val pl_store_mk_pin(pl_store* s, const uint8_t* hash, pl_val body,
                       uint32_t npins, const pl_val* subpins);

/* Fixed-size, closed, non-persistent PIN proxy.  Store proxies are deliberately
 * absent from the intern table, canonical PIN list, and code indexes. */
pl_val pl_store_mk_proxy(pl_store* s, pl_val body);

/* Publish a fully initialized canonical store PIN in the runtime indexes. */
void pl_store_register_canonical(pl_store* s, pl_val pin);

/* Intern the pin of a small nat (used for the op-66 row exprs). */
pl_val pl_store_pin_of_nat(pl_store* s, uint64_t n);

bool pl_store_publish_silo(pl_val entry, pl_store* silo, char* err, size_t cap);

/* Native operations require save_mu. Stage creates an immutable native
 * extent, but does not publish the durable root or register runtime aliases. */
bool pl_native_stage(pl_store* s, const uint8_t hash[32], pl_val body,
                     const pl_val* subpins, uint32_t nsub, pl_val* out,
                     char* err, size_t cap);
bool pl_native_load(pl_store* s, const uint8_t hash[32], pl_val* out, char* err,
                    size_t cap);
bool pl_native_checkpoint(pl_store* s, const uint8_t hash[32], char* err,
                          size_t cap);
bool pl_native_seal(pl_store* s, char* err, size_t cap);
uint64_t pl_native_log_head(pl_store* s);
size_t pl_native_log(pl_store* s, uint64_t from, pl_store_root_entry* out,
                     size_t cap);
/* Deterministic failure/crash seam for tests. Called while save_mu is held. */
typedef bool (*pl_native_fault_fn)(void* ctx, const char* point);
void pl_native_set_fault(pl_store* s, pl_native_fault_fn fn, void* ctx);

#endif
