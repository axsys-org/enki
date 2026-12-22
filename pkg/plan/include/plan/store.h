#ifndef PL_STORE_H
#define PL_STORE_H

/*
 * Pins and the content-addressed store.
 *
 * Two tiers behind one interface:
 *   - the store region: a collected, non-moving heap holding pinned closures in
 *     object format, directly traversable by the evaluator.  Store-region
 *     objects reference only store-region or native-image objects (the
 *     closure invariant); GC1 treats store addresses as terminal.
 *   - the persistence backend: content-addressed byte storage keyed by
 *     pin hash. The native backend maps persistent objects directly; Silo,
 *     LMDB and memory backends remain available for regression coverage.
 */

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "plan/heap.h"
#include "plan/value.h"
#include "plan/bytecode.h"

typedef struct pl_hash {
  uint8_t b[32];
} pl_hash;

typedef enum pl_store_format {
  PL_STORE_FORMAT_LEGACY_V1 = 0,
  PL_STORE_FORMAT_SILO_V1 = 1,
  PL_STORE_FORMAT_NATIVE_V1 = 2,
  PL_STORE_FORMAT_BUNDLE_V1 = 3,
} pl_store_format;

typedef struct pl_store_backend {
  void* ctx;
  /* get returns a malloc'd buffer the caller frees; false if missing.
   * Native byte entries are compiler-cache mappings; load PINs through
   * pl_store_load instead of interpreting these entries as object streams. */
  bool (*get)(void* ctx, const uint8_t hash[32], uint8_t** out_b,
              size_t* out_s);
  bool (*put)(void* ctx, const uint8_t hash[32], const uint8_t* b, size_t s);
  bool (*has)(void* ctx, const uint8_t hash[32]);
  bool (*put_root)(void* ctx, const uint8_t hash[32]);
  bool (*get_root)(void* ctx, uint8_t hash[32]);
  void (*close)(void* ctx);
  void (*get_code)(void* ctx, const uint8_t hash[32], pl_code** out);
  void (*put_code)(void* ctx, const uint8_t hash[32], pl_code* out);
} pl_store_backend;

typedef struct pl_intern_entry {
  pl_hash key;
  pl_val value;
} pl_intern_entry;

/* Canonical store LAW PINs grouped by finalized hash.  This lets a decoded
 * compiler result be attached to every registered target for that hash. */
typedef struct pl_code_targets_entry {
  pl_hash key;
  pl_val* value;
} pl_code_targets_entry;

/* Decoded code for the active compiler generation.  The pointed-to code is
 * owned by pl_store.codes, including after this generation is retired. */
typedef struct pl_code_cache_entry {
  pl_hash key;
  pl_code* value;
} pl_code_cache_entry;

typedef struct pl_store {
#ifndef ENKI_WASM
  /* Serializes persistence transactions and Save publication.  Always acquire
   * this before `mu` on paths that need both locks. */
  pthread_mutex_t save_mu;
  pthread_mutex_t mu;
#endif
  struct pl_gc2* gc2;
  pl_heap** heaps; /* dense GC1 registry, protected by mu */
  uint8_t* lo;
  uint8_t* hi;
  uintptr_t native_lo, native_hi;
  size_t native_code_count; /* highest registered dense PIN id plus one */
  pl_intern_entry* intern;  /* stb_ds hashmap: hash -> PIN val */
  pl_code_targets_entry* code_targets; /* law hash -> all runtime PINs */
  pl_code_cache_entry* code_cache;     /* active generation: hash -> code */
  pl_val* pins;                        /* canonical hashed store PINs only */
  /* All decoded code owned by the store.  Replaced compiler generations are
   * retained until store teardown because suspended evaluator frames can
   * still hold raw pointers into an old generation. */
  pl_code** codes;
  /* Unpinned law -> the block implementing it (pl_code.lawblks of the
   * active generation).  Insert-only under `mu`, read lock-free: a full
   * table is replaced, never modified in place, and replaced tables are
   * retired until teardown like old code. */
  struct pl_lawblk_table* lawblk;
  struct pl_lawblk_table** lawblk_retired;
  pl_hash* loading; /* active Silo loads; cycle detection */
  pl_store_backend be;
  struct pl_silo_backend_ops* silo;
  pl_store_format format;
  pl_val ix0_expr, ix1_expr;
  uint8_t compiler[32];
  pl_thread* compiler_t;
  pl_heap* compiler_h;
  bool compiler_f;
  bool compiler_native;
} pl_store;

pl_store* pl_store_new(pl_store_backend backend);
/* The block implementing an unpinned store LAW, or NULL (lock-free). */
const pl_lawblk* pl_store_lawblk(pl_store* s, pl_val law);
/* Register the unpinned laws `code` implements as blocks.  The store does
 * this whenever it publishes code; exposed for code attached by hand. */
void pl_store_register_lawblks(pl_store* s, const pl_code* code);
pl_store* pl_store_new_mem(void);
/* A bundle is a canonical Silo row of bars, each containing a canonical
 * pin stream in dependency order (entry last). Output uses malloc/free.
 * Import validates the complete closure before publishing a read-only store. */
bool pl_store_bundle_encode(pl_val entry, uint8_t** bytes, size_t* len,
                            char* err, size_t err_cap);
pl_store* pl_store_new_bundle(const uint8_t* bytes, size_t len,
                              const uint8_t entry_hash[32], pl_val* entry,
                              char* err, size_t err_cap);
/* Load a trusted bundle before starting workers, without replacing the
 * destination's backend or durable root. A failure can leave interned PINs. */
bool pl_store_import_bundle(pl_store* s, const uint8_t* bytes, size_t len,
                            const uint8_t entry_hash[32], pl_val* entry,
                            char* err, size_t err_cap);
/* NULL on failure (path must be an existing directory). */
pl_store* pl_store_new_lmdb(const char* path, size_t map_size);
/* Canonical Silo streams in pins.pack. Ice stages index entries locally;
 * Save publishes them in LMDB. Unsaved entries are lost on store close. */
pl_store* pl_store_new_silo(const char* path, size_t map_size);
#ifdef ENKI_WASM
pl_store* pl_store_new_silo_wasm(void);
#endif
pl_store_format pl_store_get_format(const pl_store* s);
/* Inspector open: MDB_RDONLY environment, pins.pack O_RDONLY.  Coexists
 * with a live writer; every mutating store operation fails cleanly. */
pl_store* pl_store_new_silo_ro(const char* path, size_t map_size);
/* Native images require an existing, fresh directory and their fixed address
 * window. One writer per directory, one native store per process. */
pl_store* pl_store_new_native(const char* path, char* err, size_t err_cap);
pl_store* pl_store_new_native_ro(const char* path, char* err, size_t err_cap);
bool pl_store_verify(pl_store* s, char* err, size_t err_cap);
typedef struct pl_store_usage {
  uint64_t committed_bytes, object_bytes, index_bytes, journal_bytes;
  uint64_t overhead_bytes; /* headers, padding, and obsolete COW metadata */
} pl_store_usage;
bool pl_store_get_usage(pl_store* s, pl_store_usage* out, char* err,
                        size_t cap);
void pl_store_free(pl_store* s);

/* GC2: non-moving, root handshake / concurrent trace and sweep. Heap root
 * sources are included automatically. Register host values that survive a
 * collection; intern/code-target registries are weak, not lifetime handles.
 *
 * Any host accessing a store shared with running executors must bracket the
 * WHOLE operation (including construction and publication of its roots) in
 * enter/leave. Scopes nest per store. Call mutator_blocking before waiting
 * for another mutator; never call collect/poll inside a scope. The actor
 * executors supply their own scopes.
 * No collection occurs merely because an allocator was called. poll is a
 * safe-boundary operation; collect requests a synchronous root handshake.
 * Root callbacks run stopped and must not allocate, enter, or modify roots.
 * All attached heaps must be idle outside a scope. Registration and teardown
 * must also occur within a scope when another thread can collect. */
void pl_store_mutator_enter(pl_store* s);
void pl_store_mutator_leave(pl_store* s);
/* Before a potentially blocking host effect: defer collection until this
 * outermost scope exits. Existing waiters reopen the gate so other actors
 * can finish the effect. No-op when there is no enclosing scope. */
void pl_store_mutator_blocking(pl_store* s);
/* Around the syscall alone of a blocking host effect (accept, read into a
 * malloc buffer, write from rooted bytes, sleep, curl's poll): nothing in the
 * heap or the store is touched until unpark, so the collector may mark
 * without this mutator, and unpark waits out a mark in progress.  A blocking
 * scope that is parked no longer defers collection: without this a server,
 * always parked in Accept somewhere, never collected the store again.
 * No-op outside a scope. */
void pl_store_mutator_park(pl_store* s);
void pl_store_mutator_unpark(pl_store* s);
void pl_store_gc_add_roots(pl_store* s, pl_root_source fn, void* ctx);
void pl_store_gc_del_roots(pl_store* s, pl_root_source fn, void* ctx);
void pl_store_gc_request(pl_store* s);
bool pl_store_gc_poll(pl_store* s);
void pl_store_gc_collect(pl_store* s);
/* Finalizers run outside allocator locks, on the calling thread. They must
 * release native resources only: no PLAN access, callbacks, or resurrection.
 * poll/wait and store teardown drain the queue; explicit draining is allowed.
 */
void pl_store_gc_run_finalizers(pl_store* s);
/* Update estimated foreign bytes retained by a resource wormhole. */
void pl_store_gc_charge(pl_store* s, pl_val resource, size_t bytes);
void pl_store_gc_wait(pl_store* s); /* wait for trace and sweep */

#ifndef ENKI_WASM
/* Transfer a detached resource batch to the existing sweep thread. The
 * callback runs outside allocator locks and owns its node. It must bound
 * its work, bracket heap access with a mutator scope, and never wait for
 * a collection. The submitter must fence completion before store teardown. */
typedef struct pl_retirement {
  struct pl_retirement* next;
  void (*dispose)(struct pl_retirement*);
} pl_retirement;
void pl_store_retire(pl_store* s, pl_retirement* batch);
#endif
/* On-demand full epoch. A bucket counts allocator bytes once, indexed by
 * the OR of all paths to the object: heap A/B (1/2), mail or result A/B
 * (4/8), and every other root including late promotions (16). Owner tokens
 * are opaque and must be stable for the duration of the call. */
typedef struct pl_retention {
  size_t bytes[32];
  /* For A shared outside B, a disjoint breakdown by all remaining paths.
   * OR of other actors (1), host (2), programs (4), reply (8), current
   * publication (16), queued publication (32) and late promotion (64). */
  size_t sources[128];
} pl_retention;
typedef enum pl_delivery_root {
  PL_ROOT_REPLY,
  PL_ROOT_CURRENT,
  PL_ROOT_QUEUED,
} pl_delivery_root;
void pl_visit_delivery(pl_root_visit visit, void* ctx, pl_delivery_root kind,
                       pl_val* slot);
bool pl_store_retention(pl_store* s, const void* a, const void* b,
                        pl_retention* out);
void pl_visit_owned(pl_root_visit visit, void* ctx, const void* owner,
                    pl_val* slot);
/* Allocation budget between cycles; 0 disables automatic requests. Explicit
 * requests still work. Default: 64 MiB, or the last live size if larger. */
void pl_store_gc_set_threshold(pl_store* s, size_t bytes);
typedef struct pl_gc2_stats {
  size_t capacity_bytes, allocated_bytes, live_bytes, span_bytes;
  size_t external_bytes; /* includes pending native finalizers */
  uint64_t collections, reclaimed_bytes;
  uint64_t allocated_total, pause_start_ns, pause_ns, max_pause_ns, trace_ns,
      cycle_ns;
  uint64_t verified, excess_bytes, remembered_hits, reserve_hits,
      young_collections;
  uint64_t deferred, max_deferred_ns;
  size_t pending_spans;
  bool sweeping;
} pl_gc2_stats;
pl_gc2_stats pl_store_gc_stats(pl_store* s);

/* Address-range test used by GC1 (store vals are terminal to GC1). The
 * region bounds are immutable after construction, and this runs for every
 * non-immediate edge visited by GC. */
static inline bool pl_store_owns(const pl_store* s, pl_val v) {
  uintptr_t p = pl_addr(v);
  return (p >= (uintptr_t)s->lo && p < (uintptr_t)s->hi) ||
         (p >= s->native_lo && p < s->native_hi);
}

/*
 * Force a value to WHNF and wrap it in a fixed-size moving-heap PIN proxy.
 * Nested fields remain lazy.  This is deliberately cheap and non-persistent:
 * the PLAN Save/Ice operations deep-normalize and promote the reachable PIN
 * closure into canonical store objects, then resolve each proxy in place.
 */
pl_val pl_pin(pl_thread* t, pl_val v);

/*
 * Copy a normal value owned by `t` into the non-moving store region.  The
 * returned graph is closed over that region and may therefore outlive or be
 * shared independently of the caller's heap.  This is a lifetime boundary,
 * not a persistence boundary: it does not hash, intern, compile, or publish a
 * root.  `v` must be reachable from a registered root for the duration of the
 * call.
 */
pl_val pl_store_snapshot_normal(pl_thread* t, pl_val v);

/* Only for closed snapshots. Opaque handles are normal values inside an
 * actor, but must not escape through a data-only host mailbox. Flag 2 is
 * otherwise used by thunks, which cannot occur in a normal snapshot. */
#define PL_F_SNAPSHOT_OPAQUE 0x2u
static inline bool pl_store_is_data(pl_val v) {
  return pl_is_nat63(v) || (!pl_is_handle(v) && !(pl_hdr_flags(pl_ptr(v)[0]) &
                                                  PL_F_SNAPSHOT_OPAQUE));
}

/* True when a PIN has a finalized content hash (possibly still staged). */
bool pl_pin_is_hashed(pl_val pin);

/* Hash bytes of a PIN value (32 bytes, borrowed), or NULL while unresolved. */
const uint8_t* pl_pin_hash(pl_val pin);

/* Finalize a PIN closure and resolve its proxies. The built-in disk backends
 * stage objects locally without an LMDB commit or sync, leaving the store
 * root/journal unchanged. Staged pins are loadable in this store, but become
 * durable and visible to other store instances only after a successful Save.
 * Unresolved PIN bodies must already be deeply normal; the PLAN Save/Ice
 * primops establish this before calling the store layer.
 * An unresolved moving proxy must belong to a heap whose store is `s`; this
 * keeps its eventual canonical target within the collector's store-lifetime
 * domain.  Store-owned and already-canonical PINs must likewise belong to
 * `s`. */
bool pl_store_save_pin(pl_store* s, pl_val pin, uint8_t out_hash[32], char* err,
                       size_t err_cap);
/* Finalize the PIN, durably checkpoint all staged writes, and publish the
 * store root. An unchanged root still checkpoints intervening staged writes.
 * Closing a store discards uncheckpointed staging; it does not save. */
bool pl_store_save_root(pl_store* s, pl_val pin, uint8_t out_hash[32],
                        char* err, size_t err_cap);

/* Intern-or-load a pin by hash; raises if the backend lacks it. */
pl_val pl_store_load(pl_thread* t, const uint8_t hash[32]);

/* op-66 Memo nat cache (doc/sigoflaw-memo-spec.md): machine-global
 * memoisation of (f x) keyed by the two pin hashes.  Values are nat63
 * only; the persistent layer shares the code cache's LMDB and knobs.
 * Cache writes stay in memory until a successful Save checkpoints them. */
bool pl_memo_probe(const uint8_t f_hash[32], const uint8_t x_hash[32],
                   uint64_t* out);
void pl_memo_record(const uint8_t f_hash[32], const uint8_t x_hash[32],
                    uint64_t value);
void pl_memo_stats(uint64_t* probes, uint64_t* hits, uint64_t* records);

/* Checkpoint staging and publish / fetch the root (event-log replay seam). */
bool pl_store_put_root(pl_store* s, const uint8_t hash[32]);
bool pl_store_get_root(pl_store* s, uint8_t hash[32]);

/*
 * Root journal (Silo only).  Every root publication appends an entry in
 * the transaction that commits it: the root hash, the wall clock, and
 * the pins.pack size at publication — consecutive pack sizes give the
 * bytes each snapshot appended.  Pre-journal stores read as empty.
 */
typedef struct pl_store_root_entry {
  uint64_t seq; /* 1-based, ascending */
  uint8_t hash[32];
  uint64_t unix_ns;
  uint64_t pack_bytes;
} pl_store_root_entry;

/* Highest journal sequence number, or 0 when the journal is empty. */
uint64_t pl_store_root_log_head(pl_store* s);
/* Fill `out` with up to `cap` entries ascending from seq >= from;
 * returns the count written. */
size_t pl_store_root_log(pl_store* s, uint64_t from, pl_store_root_entry* out,
                         size_t cap);

/* Inspector access to the stored object graph (Silo only): these read
 * index entries and stream headers, never the evaluator heap. */

/* Visit every committed object (hash order) with its pack placement.
 * Store-local staged objects are excluded. */
typedef void (*pl_store_object_fn)(void* ctx, const uint8_t hash[32],
                                   uint64_t off, uint64_t len);
typedef pl_store_object_fn pl_store_silo_object_fn;
size_t pl_store_silo_objects(pl_store* s, pl_store_silo_object_fn fn,
                             void* ctx);

/* Stream length and direct subpin hashes of one stored or staged object. On
 * success *out_subpins is malloc'd (NULL when *out_nsub == 0); the
 * caller frees it. */
bool pl_store_silo_object_info(pl_store* s, const uint8_t hash[32],
                               uint64_t* out_len, pl_hash** out_subpins,
                               size_t* out_nsub, char* err, size_t err_cap);
/* Backend-neutral inspector interfaces. Native lengths are object extents,
 * not serialized stream sizes; journal pack_bytes is the committed file end. */
size_t pl_store_objects(pl_store* s, pl_store_object_fn fn, void* ctx);
bool pl_store_object_info(pl_store* s, const uint8_t hash[32],
                          uint64_t* out_len, pl_hash** out_subpins,
                          size_t* out_nsub, char* err, size_t err_cap);

/* Runtime singletons used by lazy Row construction (see op.c). */
pl_val pl_store_ix0_expr(pl_store* s);
pl_val pl_store_ix1_expr(pl_store* s);

/* Compile the law pin `hash` with the installed compiler and cache the
 * result on the pin itself (read back via pl_pin_code). */
void pl_store_put_code(pl_store* s, const uint8_t hash[32]);

/*
 * Lazy attach: called by the evaluator when it enters a pinned law that has
 * no code yet.  For a canonical hashed LAW PIN under an installed compiler
 * this runs pl_store_put_code once (serving the code cache or compiling),
 * marks the PIN PL_CODE_NONE when nothing could be attached so later
 * entries do not retry until a new compiler generation resets it, and
 * returns the attached code or NULL.  Concurrent demands on one law leave
 * the compile to whoever won the PL_CODE_PENDING claim; the others run the
 * law interpreted meanwhile.  Unsaved laws (heap proxies) return NULL.
 */
void* pl_store_code_demand(pl_store* s, pl_val pin);
/* The same, asked while another law's code is being decoded and wants this
 * one's strictness: nothing is counted, and under a warm-up (PL_CODE_WARMUP
 * above 1) a law that has never been entered is left alone. */
void* pl_store_code_demand_callee(pl_store* s, pl_val pin);

/* Install a compiler generation.  Returns false when the same hash is already
 * installed and no work was performed. */
bool pl_store_put_compiler(pl_store* s, const uint8_t hash[32]);
/* Native P6 is the default on new/reopened stores. Explicit PLAN compiler
 * installation remains supported; these restore native P6 or disable code. */
bool pl_store_use_native_compiler(pl_store* s);
bool pl_store_disable_compiler(pl_store* s);

/* Register a LAW PIN after its finalized hash becomes visible. */
void pl_store_index_hashed_law(pl_store* s, pl_val pin);
#endif
