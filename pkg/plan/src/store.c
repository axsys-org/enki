#include "plan/store.h"

#include <inttypes.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <assert.h>
#include <errno.h>
#ifndef ENKI_WASM
#include <lmdb.h>
#include <pthread.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#ifndef ENKI_WASM
#include <sys/file.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include "axsys/arena.h"
#include "axsys/assume.h"
#include "axsys/sha256.h"
#include "axsys/ds.h"
#include "axsys/profile.h"
#include "axsys/util.h"
#include "internal.h"
#include "plan/build.h"
#include "plan/nat.h"
#include "plan/plangrm.h"
#include "store_internal.h"
#include "gc2_internal.h"

/* Default reserved (overcommitted) size of the store region. */
#ifndef PL_STORE_REGION_BYTES
#ifdef ENKI_WASM
#define PL_STORE_REGION_BYTES (((size_t)1) << 26)
#else
#define PL_STORE_REGION_BYTES (((size_t)1) << 38)
#endif
#endif

/* Store spans use the active logical PLAN lane when called by an executor.
 * Host-side work gets a stable lane per native thread so concurrent
 * backend calls never produce crossed B/E pairs on one Chrome Trace lane. */
static const uint8_t pl_store_profile_category[] = "splan.store";
static _Atomic uint64_t pl_store_profile_next_span = 1;
static _Atomic uint64_t pl_store_profile_next_host_lane = UINT32_MAX;
static _Thread_local uint64_t pl_store_profile_host_lane;

static uint64_t pl_store_profile_lane(void) {
  uint64_t lane = pl_profile_current_lane();
  bool host = lane == 0;
  if (host) {
    if (pl_store_profile_host_lane == 0) {
      pl_store_profile_host_lane = atomic_fetch_sub_explicit(
          &pl_store_profile_next_host_lane, 1, memory_order_relaxed);
      ax_assume(pl_store_profile_host_lane != 0,
                "store profile lane id exhausted");
    }
    lane = pl_store_profile_host_lane;
  }

  char name[64];
  int n;
  if (host) {
    uint64_t ordinal = UINT32_MAX - lane + 1;
    n = snprintf(name, sizeof(name), "Store thread %" PRIu64, ordinal);
  } else {
    n = snprintf(name, sizeof(name), "PLAN thread %" PRIu64, lane);
  }
  if (n >= 0) {
    size_t name_n = (size_t)n < sizeof(name) ? (size_t)n : sizeof(name) - 1;
    ax_profile_json_thread_name(lane, name, name_n);
  }
  return lane;
}

pl_store_profile_scope pl_store_profile_begin(const char* name, size_t name_n) {
  if (!ax_profile_json_enabled())
    return (pl_store_profile_scope){0};
  pl_store_profile_scope scope = {
      .lane = pl_store_profile_lane(),
      .span = atomic_fetch_add_explicit(&pl_store_profile_next_span, 1,
                                        memory_order_relaxed),
      .name = (const uint8_t*)name,
      .name_n = name_n,
      .active = true,
  };
  ax_assume(scope.span != 0, "store profile span id exhausted");
  ax_profile_json_span_begin(scope.lane, scope.span, pl_store_profile_category,
                             sizeof(pl_store_profile_category) - 1, scope.name,
                             scope.name_n);
  return scope;
}

void pl_store_profile_end(pl_store_profile_scope* scope) {
  if (!scope->active)
    return;
  ax_profile_json_span_end(scope->lane, scope->span, pl_store_profile_category,
                           sizeof(pl_store_profile_category) - 1, scope->name,
                           scope->name_n);
  scope->active = false;
}

#define PL_STORE_PROFILE(name)                                                 \
  __attribute__((cleanup(pl_store_profile_end))) pl_store_profile_scope        \
      pl_store_profile_scope_ = pl_store_profile_begin(name, sizeof(name) - 1)

bool pl_staged_put(pl_staged_blob** staged, const uint8_t hash[32],
                   const uint8_t* bytes, size_t len) {
  uint8_t* copy = malloc(len != 0 ? len : 1);
  if (copy == NULL)
    return false;
  memcpy(copy, bytes, len);
  pl_staged_blob entry = {.value = {.bytes = copy, .len = len}};
  memcpy(entry.key.b, hash, sizeof(entry.key.b));
  ptrdiff_t at = ax_hmgeti(*staged, entry.key);
  if (at >= 0)
    free((*staged)[at].value.bytes);
  ax_hmput(*staged, entry.key, entry.value);
  return true;
}

bool pl_staged_get(pl_staged_blob* staged, const uint8_t hash[32],
                   uint8_t** out, size_t* len) {
  /* stb_ds lookup allocates a default entry for NULL. This pointer is passed
   * by value, so an empty lookup must not create an unowned table. */
  if (staged == NULL)
    return false;
  pl_hash key;
  memcpy(key.b, hash, sizeof(key.b));
  ptrdiff_t at = ax_hmgeti(staged, key);
  if (at < 0)
    return false;
  size_t n = staged[at].value.len;
  uint8_t* copy = malloc(n != 0 ? n : 1);
  ax_assume(copy != NULL, "oom");
  memcpy(copy, staged[at].value.bytes, n);
  *out = copy;
  *len = n;
  return true;
}

void pl_staged_clear(pl_staged_blob** staged) {
  for (ptrdiff_t i = 0; i < ax_hmlen(*staged); i++)
    free((*staged)[i].value.bytes);
  ax_hmfree(*staged);
  *staged = NULL;
}

/* ── LMDB reader slots ─────────────────────────────────────────────────── */

#ifndef ENKI_WASM
void pl_lmdb_reap(MDB_env* env) {
  int dead = 0;
  (void)mdb_reader_check(env, &dead);
}

int pl_lmdb_read_begin(MDB_env* env, MDB_txn** txn) {
  int rc = mdb_txn_begin(env, NULL, MDB_RDONLY, txn);
  if (rc == MDB_READERS_FULL) {
    pl_lmdb_reap(env);
    rc = mdb_txn_begin(env, NULL, MDB_RDONLY, txn);
  }
  return rc;
}
#endif

/* ── Global compile cache ──────────────────────────────────────────────
 *
 * A machine-wide LMDB at PL_CODECACHE_DIR mapping the same
 * (compiler, law) keys as the per-snap cache to the encoded Silo
 * stream of the code-row pin.  Because streams carry their subpin
 * hashes and rebuilds are content-verified, a fresh snap can adopt
 * rows compiled by any earlier snap — `rm -rf snap` no longer means a
 * cold compiler. Writes remain in memory until Save. An unset dir
 * (library users, tests) disables it; an unopenable path is a cache miss.
 * PL_CODECACHE=0 forces it off.
 *
 * Locking.  LMDB's own locks are POSIX semaphores on macOS, which are not
 * robust: a process that dies inside a write transaction holds the write
 * lock forever, so every later writer (every wisp's next Save) blocks for
 * good, and one that dies attached keeps a reader slot until something
 * reaps it.  Every wisp on the machine shares this cache and killed servers
 * are routine, so it runs with MDB_NOLOCK and serializes through flock on a
 * side file instead: readers share the lock, a writer holds it exclusively
 * (the discipline MDB_NOLOCK requires: no reader active while a writer
 * runs), and the kernel drops a dead process's lock.  Waits are bounded: a
 * busy lock is a miss for a reader and a deferred flush for a writer, never
 * a hang.  The data lives in plgc.mdb beside the LMDB-locked data.mdb that
 * older binaries use, so the two protocols never share a file. */
#ifdef ENKI_WASM
static pl_staged_blob* plgc_staged;

static bool plgc_get(const uint8_t key[32], uint8_t** out_b, size_t* out_n) {
  return pl_staged_get(plgc_staged, key, out_b, out_n);
}

static void plgc_put(const uint8_t key[32], const uint8_t* b, size_t n) {
  (void)pl_staged_put(&plgc_staged, key, b, n);
}

static bool plgc_configured(void) {
  return false;
}

static bool pl_code_stats_on(void) {
  return false;
}

static uint64_t plgc_min_ns(void) {
  return 0;
}

static _Atomic uint64_t code_compiled, code_compile_ns, code_from_snap,
    code_from_machine;
static int code_compile_depth;

void pl_store_cache_checkpoint(void) {}

bool pl_codecache_get(const uint8_t key[32], uint8_t** out_b, size_t* out_n) {
  return plgc_get(key, out_b, out_n);
}

void pl_codecache_put(const uint8_t key[32], const uint8_t* b, size_t n) {
  plgc_put(key, b, n);
}

void pl_codecache_reset(void) {
  pl_staged_clear(&plgc_staged);
}
#else
static pthread_mutex_t plgc_mu = PTHREAD_MUTEX_INITIALIZER;
static MDB_env* plgc_env;
static MDB_dbi plgc_dbi;
static int plgc_state; /* 0 unopened, 1 open, -1 disabled */
static bool plgc_writable;
static int plgc_lock_fd = -1; /* PL_CODECACHE_DIR/plgc.lock */
static pl_staged_blob* plgc_staged;

static bool plgc_configured(void) {
  const char* flag = getenv("PL_CODECACHE");
  if (flag != NULL && strcmp(flag, "0") == 0)
    return false;
  const char* dir = getenv("PL_CODECACHE_DIR");
  return dir != NULL && dir[0] != '\0';
}

/* Take the cache lock (LOCK_SH or LOCK_EX), waiting at most ~250 ms. */
#define PLGC_LOCK_TRIES  250
static bool plgc_lock(int op) {
  for (int i = 0; i < PLGC_LOCK_TRIES; i++) {
    if (flock(plgc_lock_fd, op | LOCK_NB) == 0)
      return true;
    if (errno != EWOULDBLOCK && errno != EINTR)
      return false;
    struct timespec ms = {0, 1000000};
    (void)nanosleep(&ms, NULL);
  }
  return false;
}

static void plgc_unlock(void) {
  (void)flock(plgc_lock_fd, LOCK_UN);
}

static void plgc_close(void) {
  if (plgc_env != NULL)
    mdb_env_close(plgc_env);
  plgc_env = NULL;
  if (plgc_lock_fd >= 0)
    close(plgc_lock_fd);
  plgc_lock_fd = -1;
  plgc_state = 0;
  plgc_writable = false;
}

static bool plgc_open(bool writable) {
  if (plgc_state < 0)
    return false;
  if (plgc_env != NULL && (!writable || plgc_writable))
    return true;
  if (!plgc_configured()) {
    plgc_state = -1;
    return false;
  }
  /* Reads (including compiler lookups during Ice) must not create the
   * cache or perform a write transaction.  Upgrade only at a Save. */
  plgc_close();
  const char* dir = getenv("PL_CODECACHE_DIR");
  char path[PATH_MAX], lock_path[PATH_MAX];
  if ((size_t)snprintf(path, sizeof(path), "%s/plgc.mdb", dir) >=
          sizeof(path) ||
      (size_t)snprintf(lock_path, sizeof(lock_path), "%s/plgc.lock", dir) >=
          sizeof(lock_path))
    return false;
  if (writable)
    (void)mkdir(dir, 0755);
  /* O_CLOEXEC: a child that inherited the descriptor would share, and keep
   * alive, whatever lock this process holds on it. */
  plgc_lock_fd = open(
      lock_path, (writable ? O_RDWR | O_CREAT : O_RDONLY) | O_CLOEXEC, 0664);
  if (plgc_lock_fd < 0)
    return false;
  if (!plgc_lock(writable ? LOCK_EX : LOCK_SH)) {
    plgc_close();
    return false;
  }
  MDB_env* env = NULL;
  MDB_txn* txn = NULL;
  bool ok =
      mdb_env_create(&env) == 0 && mdb_env_set_maxdbs(env, 1) == 0 &&
      mdb_env_set_mapsize(env, (size_t)1 << 33) == 0 &&
      mdb_env_open(env, path,
                   MDB_NOSUBDIR | MDB_NOLOCK | (writable ? 0 : MDB_RDONLY),
                   0664) == 0 &&
      mdb_txn_begin(env, NULL, writable ? 0 : MDB_RDONLY, &txn) == 0 &&
      mdb_dbi_open(txn, "cache", writable ? MDB_CREATE : 0, &plgc_dbi) == 0;
  if (ok) {
    ok = mdb_txn_commit(txn) == 0;
    txn = NULL;
  }
  if (txn != NULL)
    mdb_txn_abort(txn);
  plgc_unlock();
  if (!ok) {
    if (env != NULL)
      mdb_env_close(env);
    plgc_close();
    return false;
  }
  plgc_env = env;
  plgc_state = 1;
  plgc_writable = writable;
  return true;
}

static bool plgc_get(const uint8_t key[32], uint8_t** out_b, size_t* out_n) {
  pthread_mutex_lock(&plgc_mu);
  bool ok = pl_staged_get(plgc_staged, key, out_b, out_n);
  if (!ok && plgc_open(false) && plgc_lock(LOCK_SH)) {
    MDB_txn* txn;
    if (mdb_txn_begin(plgc_env, NULL, MDB_RDONLY, &txn) == 0) {
      MDB_val k = {32, (void*)key};
      MDB_val v;
      if (mdb_get(txn, plgc_dbi, &k, &v) == 0) {
        *out_b = malloc(v.mv_size);
        if (*out_b != NULL) {
          memcpy(*out_b, v.mv_data, v.mv_size);
          *out_n = v.mv_size;
          ok = true;
        }
      }
      mdb_txn_abort(txn);
    }
    plgc_unlock();
  }
  pthread_mutex_unlock(&plgc_mu);
  return ok;
}

/* Lazily compiled rows arrive between Saves (a server's request paths
 * compile on first use); bound what a process that never Saves again and
 * is killed by a signal can lose.  P5/P6 rows cost tens of milliseconds
 * each to make, so a write transaction per few dozen is cheap by comparison. */
#define PLGC_STAGE_FLUSH 32

static void plgc_put(const uint8_t key[32], const uint8_t* b, size_t n) {
  pthread_mutex_lock(&plgc_mu);
  bool flush = false;
  if (plgc_configured()) {
    (void)pl_staged_put(&plgc_staged, key, b, n);
    flush = ax_hmlen(plgc_staged) >= PLGC_STAGE_FLUSH;
  }
  pthread_mutex_unlock(&plgc_mu);
  if (flush)
    pl_store_cache_checkpoint();
}

/* Rows whose compile took less than this are recompiled rather than cached
 * (PL_CODECACHE_MIN_MS, default 1 ms). */
static uint64_t plgc_min_ns(void) {
  static _Atomic uint64_t cached = UINT64_MAX;
  uint64_t v = atomic_load_explicit(&cached, memory_order_relaxed);
  if (v == UINT64_MAX) {
    const char* e = getenv("PL_CODECACHE_MIN_MS");
    double ms = e != NULL && e[0] != '\0' ? strtod(e, NULL) : 1.0;
    v = ms > 0 ? (uint64_t)(ms * 1000000.0) : 0;
    atomic_store_explicit(&cached, v, memory_order_relaxed);
  }
  return v;
}

/* What the code tier cost this process (PL_CODE_STATS, written at each
 * Save): laws compiled and the time that took, and laws whose code came from
 * this snapshot's cache or the machine's. */
static _Atomic uint64_t code_compiled, code_compile_ns, code_from_snap,
    code_from_machine;
/* Decoding a law's code can demand a callee's: only the outermost compile
 * on a thread is timed, so the total is not counted twice. */
static _Thread_local int code_compile_depth;
static bool pl_code_stats_on(void) {
  static int on = -1;
  if (on < 0)
    on = getenv("PL_CODE_STATS") != NULL;
  return on;
}
static void pl_code_stats_report(void) {
  if (pl_code_stats_on())
    fprintf(stderr,
            "code tier: compiled %" PRIu64 " laws in %" PRIu64
            " ms; served %" PRIu64 " from the snapshot, %" PRIu64
            " from the machine cache\n",
            atomic_load(&code_compiled),
            atomic_load(&code_compile_ns) / 1000000u,
            atomic_load(&code_from_snap), atomic_load(&code_from_machine));
}

/* Derived cache persistence is best-effort, but may only sync at Save. */
void pl_store_cache_checkpoint(void) {
  pl_code_stats_report();
  pthread_mutex_lock(&plgc_mu);
  /* A lock that stays busy defers the flush; the rows stay staged. */
  if (ax_hmlen(plgc_staged) != 0 && plgc_open(true) && plgc_lock(LOCK_EX)) {
    MDB_txn* txn;
    if (mdb_txn_begin(plgc_env, NULL, 0, &txn) == 0) {
      bool ok = true;
      for (ptrdiff_t i = 0; i < ax_hmlen(plgc_staged); i++) {
        MDB_val k = {32, plgc_staged[i].key.b};
        MDB_val v = {plgc_staged[i].value.len, plgc_staged[i].value.bytes};
        if (mdb_put(txn, plgc_dbi, &k, &v, 0) != 0) {
          ok = false;
          break;
        }
      }
      if (!ok)
        mdb_txn_abort(txn);
      else if (mdb_txn_commit(txn) == 0)
        pl_staged_clear(&plgc_staged);
    }
    plgc_unlock();
  }
  pthread_mutex_unlock(&plgc_mu);
}

bool pl_codecache_get(const uint8_t key[32], uint8_t** out_b, size_t* out_n) {
  return plgc_get(key, out_b, out_n);
}

void pl_codecache_put(const uint8_t key[32], const uint8_t* b, size_t n) {
  plgc_put(key, b, n);
}

void pl_codecache_reset(void) {
  pthread_mutex_lock(&plgc_mu);
  plgc_close();
  pl_staged_clear(&plgc_staged);
  pthread_mutex_unlock(&plgc_mu);
}
#endif

/* ── Memoised-application cache (op 66 Memo) ───────────────────────────
 *
 * (Memo f x) ≡ (f x); when f and x are canonical hashed pins and the
 * result is a nat63 computed without initiating any effect, the pair
 * may be served from this machine-global cache (spec:
 * doc/sigoflaw-memo-spec.md).  Two layers: an in-process map (always
 * on) and the same LMDB environment as the code cache under a "plgm"
 * key tag (subject to the PL_CODECACHE knobs via plgc_open).  A
 * persistent value that fails to parse as a nat63 is a miss. */

typedef struct {
  uint8_t b[64]; /* f_hash ‖ x_hash: the in-process map needs no hashing */
} pl_memo_key;

typedef struct {
  pl_memo_key key;
  uint64_t value;
} pl_memo_ent;

#ifdef ENKI_WASM
#define MEMO_LOCK()   ((void)0)
#define MEMO_UNLOCK() ((void)0)
#else
static pthread_mutex_t memo_mu = PTHREAD_MUTEX_INITIALIZER;
#define MEMO_LOCK()   pthread_mutex_lock(&memo_mu)
#define MEMO_UNLOCK() pthread_mutex_unlock(&memo_mu)
#endif
static pl_memo_ent* memo_map; /* stb_ds hashmap, keyed on the 32 bytes */
static uint64_t memo_probes, memo_hits, memo_recorded;

static pl_memo_key memo_raw_key(const uint8_t f_hash[32],
                                const uint8_t x_hash[32]) {
  pl_memo_key k;
  memcpy(k.b, f_hash, 32);
  memcpy(k.b + 32, x_hash, 32);
  return k;
}

/* The persistent layer keys on sha256("plgm" ‖ f ‖ x).  Compute it only
 * when the in-process map misses, so a warm hit is one hashmap lookup. */
static void memo_key(const uint8_t f_hash[32], const uint8_t x_hash[32],
                     uint8_t out[32]) {
  uint8_t pre[68];
  memcpy(pre, "plgm", 4);
  memcpy(pre + 4, f_hash, 32);
  memcpy(pre + 36, x_hash, 32);
  ax_sha256(pre, sizeof(pre), out);
}

static void memo_stats_print(void) {
  fprintf(stderr,
          "plan: memo probes=%" PRIu64 " hits=%" PRIu64 " records=%" PRIu64
          "\n",
          memo_probes, memo_hits, memo_recorded);
}

static bool memo_stats_wanted(void) {
  static int wanted = -1;
  if (wanted < 0) {
    const char* flag = getenv("PL_MEMO_STATS");
    wanted = flag != NULL && strcmp(flag, "1") == 0;
    if (wanted)
      atexit(memo_stats_print);
  }
  return wanted > 0;
}

bool pl_memo_probe(const uint8_t f_hash[32], const uint8_t x_hash[32],
                   uint64_t* out) {
  pl_memo_key key = memo_raw_key(f_hash, x_hash);
  bool ok = false;
  MEMO_LOCK();
  (void)memo_stats_wanted();
  memo_probes++;
  ptrdiff_t at = ax_hmgeti(memo_map, key);
  if (at >= 0) {
    *out = memo_map[at].value;
    memo_hits++;
    ok = true;
  }
  MEMO_UNLOCK();
  if (ok)
    return true;
  uint8_t pkey[32];
  memo_key(f_hash, x_hash, pkey);
  uint8_t* b = NULL;
  size_t n = 0;
  if (!plgc_get(pkey, &b, &n))
    return false;
  if (n == 8) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
      v = (v << 8) | b[i];
    if (pl_is_nat63(v)) {
      *out = v;
      ok = true;
      MEMO_LOCK();
      memo_hits++;
      if (ax_hmgeti(memo_map, key) < 0)
        ax_hmput(memo_map, key, v); /* backfill: later probes skip LMDB */
      MEMO_UNLOCK();
    }
  }
  free(b);
  return ok;
}

void pl_memo_record(const uint8_t f_hash[32], const uint8_t x_hash[32],
                    uint64_t value) {
  if (!pl_is_nat63(value))
    return;
  pl_memo_key key = memo_raw_key(f_hash, x_hash);
  MEMO_LOCK();
  memo_recorded++;
  if (ax_hmgeti(memo_map, key) < 0)
    ax_hmput(memo_map, key, value);
  MEMO_UNLOCK();
  uint8_t b[8];
  for (int i = 0; i < 8; i++)
    b[i] = (uint8_t)(value >> (8 * i));
  uint8_t pkey[32];
  memo_key(f_hash, x_hash, pkey);
  plgc_put(pkey, b, sizeof(b));
}

void pl_memo_stats(uint64_t* probes, uint64_t* hits, uint64_t* records) {
  MEMO_LOCK();
  if (probes != NULL)
    *probes = memo_probes;
  if (hits != NULL)
    *hits = memo_hits;
  if (records != NULL)
    *records = memo_recorded;
  MEMO_UNLOCK();
}

/* Lock order is save_mu -> mu.  save_mu serializes persistence operations and
 * the compiler machine; mu protects the arena and in-memory registries. */

void pl_store_lock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  ax_assume(pthread_mutex_lock(&s->mu) == 0, "pthread_mutex_lock");
#endif
}

void pl_store_unlock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  ax_assume(pthread_mutex_unlock(&s->mu) == 0, "pthread_mutex_unlock");
#endif
}

void pl_store_save_lock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  ax_assume(pthread_mutex_lock(&s->save_mu) == 0, "save pthread_mutex_lock");
#endif
}

void pl_store_save_unlock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  ax_assume(pthread_mutex_unlock(&s->save_mu) == 0,
            "save pthread_mutex_unlock");
#endif
}

/* ── Region allocation ─────────────────────────────────────────────────── */

pl_cell* pl_store_try_alloc(pl_store* s, size_t cells) {
  pl_cell* p = pl_gc2_take(s, cells);
  if (p)
    return p;
  pl_store_lock(s);
  p = pl_gc2_alloc(s, cells);
  pl_store_unlock(s);
  return p;
}

pl_cell* pl_store_alloc(pl_store* s, size_t cells) {
  pl_cell* p = pl_store_try_alloc(s, cells);
  ax_assume(p != NULL, "gc2 exhausted (request collection at a safe boundary)");
  return p;
}

/* Opaque rollback tokens, not byte offsets. Callers retain mu across the
 * transaction, so rollback cannot invalidate another builder's allocations. */
size_t pl_store_mark(pl_store* s) {
  pl_store_lock(s);
  size_t mark = pl_gc2_checkpoint(s);
  pl_store_unlock(s);
  return mark;
}

void pl_store_release(pl_store* s, size_t mark) {
  pl_store_lock(s);
  pl_gc2_rollback(s, mark);
  pl_store_unlock(s);
}

/* ── Intern table ──────────────────────────────────────────────────────── */

static pl_cell* pl_store_require_canonical_pin(pl_store* s, pl_val pin,
                                               const char* caller) {
  /* Check the original value before using the proxy-transparent accessors:
   * a resolved moving proxy has a canonical hash and body, but retaining the
   * proxy itself in a store registry would leave a dangling heap pointer. */
  ax_assume(pl_tag(pin) == PL_TAG_PIN && pl_store_owns(s, pin),
            "%s: PIN is not store-owned", caller);
  pl_cell* p = pl_ptr(pin);
  ax_assume(pl_hdr_kind(p[0]) == PL_K_PIN && !pl_pin_is_proxy(p) &&
                (pl_hdr_flags(p[0]) & PL_F_PIN_HASHED) != 0 &&
                pl_hdr_cells(p[0]) == PL_PIN_CELLS(pl_hdr_meta(p[0])),
            "%s: PIN is not canonical", caller);
  ax_assume(pl_is_nat63((pl_val)p[5]) || pl_store_owns(s, (pl_val)p[5]),
            "%s: PIN body is not a closed store graph", caller);
  return p;
}

static void pl_store_index_hashed_law_locked(pl_store* s, pl_val pin) {
  pl_cell* p = pl_store_require_canonical_pin(s, pin, "index_hashed_law");
  pl_val body = (pl_val)p[5];
  ax_assume(pl_tag(body) == PL_TAG_LAW &&
                pl_hdr_kind(pl_ptr(body)[0]) == PL_K_LAW,
            "index_hashed_law: non-LAW PIN");
  pl_hash key;
  memcpy(key.b, pl_pin_hash_bytes(p), sizeof(key.b));
  ptrdiff_t at = ax_hmgeti(s->code_targets, key);
  if (at < 0) {
    pl_val* targets = NULL;
    ax_arrpush(targets, pin);
    ax_hmput(s->code_targets, key, targets);
  } else {
    ax_arrpush(s->code_targets[at].value, pin);
  }
  ptrdiff_t code_at = ax_hmgeti(s->code_cache, key);
  if (code_at >= 0)
    pl_pin_set_code(p, s->code_cache[code_at].value);
}

void pl_store_index_hashed_law(pl_store* s, pl_val pin) {
  pl_store_lock(s);
  pl_store_index_hashed_law_locked(s, pin);
  pl_store_unlock(s);
}

pl_val pl_store_intern_get(pl_store* s, const uint8_t hash[32]) {
  pl_store_lock(s);
  pl_hash k;
  memcpy(k.b, hash, 32);
  ptrdiff_t i = ax_hmgeti(s->intern, k);
  pl_val value = i < 0 ? 0 : s->intern[i].value;
  if (value)
    pl_gc2_promote(s, value);
  pl_store_unlock(s);
  return value;
}

void pl_store_intern_put(pl_store* s, const uint8_t hash[32], pl_val pin) {
  ax_assume(hash != NULL, "intern_put: NULL hash");
  pl_cell* p = pl_store_require_canonical_pin(s, pin, "intern_put");
  ax_assume(memcmp(hash, pl_pin_hash_bytes(p), 32) == 0,
            "intern_put: hash does not match canonical PIN");
  /* Registration keeps every canonical-PIN index in sync and rejects a
   * second representative for an existing hash. */
  pl_store_register_canonical(s, pin);
}

bool pl_store_backend_put(pl_store* s, const uint8_t hash[32], const uint8_t* b,
                          size_t n) {
  PL_STORE_PROFILE("store.backend.put");
  pl_store_save_lock(s);
  bool ok = s->be.put(s->be.ctx, hash, b, n);
  pl_store_save_unlock(s);
  return ok;
}

bool pl_store_backend_get(pl_store* s, const uint8_t hash[32], uint8_t** out_b,
                          size_t* out_s) {
  PL_STORE_PROFILE("store.backend.get");
  pl_store_save_lock(s);
  bool ok = s->be.get(s->be.ctx, hash, out_b, out_s);
  pl_store_save_unlock(s);
  return ok;
}

bool pl_store_put_root(pl_store* s, const uint8_t hash[32]) {
  PL_STORE_PROFILE("store.root.put");
  pl_store_save_lock(s);
  bool ok = s->be.put_root(s->be.ctx, hash);
  pl_store_save_unlock(s);
  if (ok)
    pl_store_cache_checkpoint();
  return ok;
}

bool pl_store_get_root(pl_store* s, uint8_t hash[32]) {
  PL_STORE_PROFILE("store.root.get");
  pl_store_save_lock(s);
  bool ok = s->be.get_root(s->be.ctx, hash);
  pl_store_save_unlock(s);
  return ok;
}

/* ── Explicit non-persistent lifetime boundary ────────────────────────── */

typedef struct pl_snapshot_entry {
  pl_val key;
  pl_val value;
} pl_snapshot_entry;

static pl_val snapshot_copy(pl_store* s, pl_snapshot_entry** map, pl_val v) {
  if (pl_is_nat63(v))
    return v;

  ptrdiff_t hit = ax_hmgeti(*map, v);
  if (hit >= 0)
    return (*map)[hit].value;

  pl_cell* p = pl_ptr(v);
  if (pl_tag(v) == PL_TAG_PIN && pl_pin_is_proxy(p)) {
    pl_val target = pl_pin_proxy_target(p);
    if (target != 0) {
      ax_assume(pl_tag(target) == PL_TAG_PIN && pl_store_owns(s, target),
                "snapshot: proxy target is not a canonical store PIN");
      ax_hmput(*map, v, target);
      return target;
    }
    if (pl_store_owns(s, v))
      return v; /* an unresolved store proxy is already a closed graph */

    ax_assume(pl_hdr_cells(p[0]) == PL_PIN_CELLS(0),
              "snapshot: heap proxy has an inline PIN table");
    pl_val proxy = pl_store_mk_proxy(s, 0);
    ax_hmput(*map, v, proxy); /* before the body: preserve graph sharing */
    pl_ptr(proxy)[0] = pl_hdr_set_flag(pl_ptr(proxy)[0], PL_F_SNAPSHOT_OPAQUE);
    pl_ptr(proxy)[5] = snapshot_copy(s, map, (pl_val)p[5]);
    if (pl_store_is_data(pl_ptr(proxy)[5]))
      pl_ptr(proxy)[0] = pl_hdr_make(PL_K_PIN, PL_F_NORMAL | PL_F_PIN_PROXY, 0,
                                     PL_PIN_CELLS(0));
    return proxy;
  }

  if (pl_store_owns(s, v))
    return v; /* all store graphs are closed by construction */

  pl_val out;
  switch (pl_tag(v)) {
  case PL_TAG_NAT: {
    uint32_t used = pl_nat_limbs(p);
    pl_cell* np = pl_store_alloc(s, PL_NAT_CELLS(used));
    np[0] = pl_hdr_make(PL_K_NAT, PL_F_NORMAL, used, PL_NAT_CELLS(used));
    memcpy(np + 1, pl_nat_limb_ptr(p), (size_t)used * sizeof(pl_cell));
    out = pl_make(PL_TAG_NAT, np);
    ax_hmput(*map, v, out);
    return out;
  }
  case PL_TAG_LAW: {
    pl_cell* np = pl_store_alloc(s, PL_LAW_CELLS);
    np[0] = pl_hdr_make(PL_K_LAW, PL_F_NORMAL | PL_F_SNAPSHOT_OPAQUE, 0,
                        PL_LAW_CELLS);
    np[1] = pl_law_arity(p);
    out = pl_make(PL_TAG_LAW, np);
    ax_hmput(*map, v, out);
    np[2] = snapshot_copy(s, map, pl_law_name(p));
    np[3] = snapshot_copy(s, map, pl_law_body(p));
    if (pl_store_is_data(np[2]) && pl_store_is_data(np[3]))
      np[0] = pl_hdr_make(PL_K_LAW, PL_F_NORMAL, 0, PL_LAW_CELLS);
    return out;
  }
  case PL_TAG_APP: {
    uint32_t n = pl_app_n(p);
    pl_cell* np = pl_store_alloc(s, PL_APP_CELLS(n));
    /* A back edge to an unfinished node must fail closed. Fold the bit
     * into the existing copy so re-sending a large snapshot stays O(1). */
    np[0] = pl_hdr_make(PL_K_APP, PL_F_NORMAL | PL_F_SNAPSHOT_OPAQUE,
                        pl_app_need(p), PL_APP_CELLS(n));
    out = pl_make(PL_TAG_APP, np);
    ax_hmput(*map, v, out);
    np[1] = snapshot_copy(s, map, pl_app_head(p));
    bool data = pl_store_is_data(np[1]);
    for (uint32_t i = 0; i < n; i++) {
      np[2 + i] = snapshot_copy(s, map, pl_app_args(p)[i]);
      data &= pl_store_is_data(np[2 + i]);
    }
    if (data)
      np[0] =
          pl_hdr_make(PL_K_APP, PL_F_NORMAL, pl_app_need(p), PL_APP_CELLS(n));
    return out;
  }
  case PL_TAG_PIN:
    ax_abort("snapshot: non-proxy PIN outside the store");
  default:
    ax_abort("snapshot: non-normal value (tag 0x%llx)",
             (unsigned long long)pl_tag(v));
  }
}

pl_val pl_store_snapshot_normal(pl_thread* t, pl_val v) {
  pl_store* s = pl_heap_store(t->heap);
  ax_assume(s != NULL, "snapshot requires a store");
  ax_assume(pl_is_normal(v), "snapshot requires a normal value");
  if (pl_is_nat63(v))
    return v;
  if (pl_tag(v) != PL_TAG_PIN && pl_store_owns(s, v))
    return v;

  pl_snapshot_entry* map = NULL;
  pl_val out = snapshot_copy(s, &map, v);
  ax_hmfree(map);
  ax_assume(pl_is_nat63(out) || pl_store_owns(s, out),
            "snapshot produced a non-store value");
  return out;
}

/* ── unpinned law -> block table ─────────────────────────────────────── */

typedef struct pl_lawblk_table {
  size_t cap, count;
  pl_lawblk slots[];
} pl_lawblk_table;

static size_t pl_lawblk_slot(pl_val law, size_t cap) {
  return (size_t)(((uint64_t)law >> 3) * 0x9E3779B97F4A7C15ull >> 17) &
         (cap - 1);
}

/* The law is written last (release), so a reader that sees it sees the
 * entry; an existing entry is never rewritten (first code wins). */
static void pl_lawblk_put(pl_lawblk_table* tb, const pl_lawblk* e) {
  for (size_t h = pl_lawblk_slot(e->law, tb->cap);;
       h = (h + 1) & (tb->cap - 1)) {
    pl_lawblk* slot = &tb->slots[h];
    if (slot->law == e->law)
      return;
    if (slot->law == 0) {
      slot->code = e->code;
      slot->target = e->target;
      slot->arity = e->arity;
      __atomic_store_n(&slot->law, e->law, __ATOMIC_RELEASE);
      tb->count++;
      return;
    }
  }
}

const pl_lawblk* pl_store_lawblk(pl_store* s, pl_val law) {
  pl_lawblk_table* tb = __atomic_load_n(&s->lawblk, __ATOMIC_ACQUIRE);
  if (tb == NULL)
    return NULL;
  for (size_t h = pl_lawblk_slot(law, tb->cap);; h = (h + 1) & (tb->cap - 1)) {
    pl_val k = __atomic_load_n(&tb->slots[h].law, __ATOMIC_ACQUIRE);
    if (k == law)
      return &tb->slots[h];
    if (k == 0)
      return NULL;
  }
}

static void pl_store_lawblk_register_locked(pl_store* s, const pl_code* code) {
  for (uint32_t k = 0; k < code->nlawblks; k++) {
    const pl_lawblk* e = &code->lawblks[k];
    if (!pl_store_owns(s, e->law))
      continue; /* only store objects have stable addresses */
    pl_lawblk_table* tb = s->lawblk;
    if (tb == NULL || (tb->count + 1) * 2 > tb->cap) {
      size_t cap = tb == NULL ? 1024 : tb->cap * 2;
      pl_lawblk_table* nt =
          calloc(1, sizeof(pl_lawblk_table) + cap * sizeof(pl_lawblk));
      if (nt == NULL)
        return; /* the laws stay interpreted */
      nt->cap = cap;
      if (tb != NULL) {
        for (size_t i = 0; i < tb->cap; i++)
          if (tb->slots[i].law != 0)
            pl_lawblk_put(nt, &tb->slots[i]);
        ax_arrpush(s->lawblk_retired, tb);
      }
      __atomic_store_n(&s->lawblk, nt, __ATOMIC_RELEASE);
      tb = nt;
    }
    pl_lawblk_put(tb, e);
  }
}

void pl_store_register_lawblks(pl_store* s, const pl_code* code) {
  pl_store_lock(s);
  pl_store_lawblk_register_locked(s, code);
  pl_store_unlock(s);
}

/* Record the arity of the law behind key on code about to be published.
 * Every target registered under one law hash is the same law, so the first
 * one answers for all. */
static void pl_store_code_set_arity_locked(pl_store* s, pl_hash key,
                                           pl_code* code) {
  ptrdiff_t at = ax_hmgeti(s->code_targets, key);
  if (at < 0 || ax_arrlen(s->code_targets[at].value) == 0)
    return;
  pl_cell* pin = pl_ptr(s->code_targets[at].value[0]);
  uint64_t arity = pl_law_arity(pl_ptr((pl_val)pin[5]));
  code->arity = arity <= UINT32_MAX ? (uint32_t)arity : 0; /* 0: unknown */
}

/* The machine-wide cache retains its portable Silo boundary even when the
 * store itself is native. No process addresses enter that shared cache. */
static void pl_store_global_native_row(pl_store* s, const uint8_t key[32],
                                       const uint8_t hash[32]) {
  if (!plgc_configured())
    return;
  uint8_t* existing = NULL;
  size_t existing_len = 0;
  if (plgc_get(key, &existing, &existing_len)) {
    free(existing);
    return;
  }
  pl_val pin;
  if (!pl_native_load(s, hash, &pin, NULL, 0))
    return;
  pl_cell* p = pl_ptr(pin);
  uint8_t* bytes = NULL;
  size_t len = 0;
  uint8_t actual[32];
  if (pl_silo_encode_buffer(pl_pin_body(p), pl_pin_subpins(p), pl_pin_npins(p),
                            NULL, NULL, &bytes, &len, actual, NULL, 0))
    plgc_put(key, bytes, len);
  ax_arrfree(bytes);
}

void pl_store_put_code(pl_store* s, const uint8_t hash[32]) {
  pl_store_save_lock(s);
  if (s->format == PL_STORE_FORMAT_NATIVE_V1) {
    pl_val pin;
    if (!pl_native_load(s, hash, &pin, NULL, 0)) {
      pl_store_save_unlock(s);
      return;
    }
    pl_store_register_canonical(s, pin);
  }
  pl_store_lock(s);
  if (!s->compiler_f) {
    pl_store_unlock(s);
    pl_store_save_unlock(s);
    return;
  }
  /* The default native compiler needs no machine until the first demand. */
  if (s->compiler_t == NULL) {
    s->compiler_h = pl_heap_new(((size_t)1 << 22), s);
    s->compiler_t = pl_thread_new(s->compiler_h);
  }
  pl_hash key;
  memcpy(key.b, hash, sizeof(key.b));
  ptrdiff_t targets_at = ax_hmgeti(s->code_targets, key);
  if (targets_at < 0) {
    pl_store_unlock(s); /* only canonical LAW PINs execute bytecode */
    pl_store_save_unlock(s);
    return;
  }
  ptrdiff_t cached_at = ax_hmgeti(s->code_cache, key);
  if (cached_at >= 0) {
    pl_code* code = s->code_cache[cached_at].value;
    for (ptrdiff_t i = 0; i < ax_arrlen(s->code_targets[targets_at].value); i++)
      pl_pin_set_code(pl_ptr(s->code_targets[targets_at].value[i]), code);
    pl_store_unlock(s);
    pl_store_save_unlock(s);
    return;
  }
  pl_thread* t = s->compiler_t;
  bool native = s->compiler_native;
  uint8_t compiler_hash[32];
  memcpy(compiler_hash, s->compiler, 32);
  /* save_mu serializes this single PLAN machine and prevents replacement.
   * The machine's loads and snapshots take mu only around their own arena and
   * registry accesses, so do not retain the general lock while PLAN runs. */
  pl_store_unlock(s);
  PL_STORE_PROFILE("store.compile.law");
  /* Persistent (compiler, law) -> code-row cache.  The compiler is a
   * pure function, so a row computed by any earlier process (or an
   * earlier Install of the same compiler in this one) is THE answer:
   * a hit skips the compiler entirely.  Rows are persisted as ordinary
   * anonymous root pins; the mapping entry stores the row pin's hash
   * under a tagged key, so keys can never dangle across snapshots.
   * Keyed by compiler hash, a new compiler simply opens a fresh
   * keyspace — no invalidation.  save_mu is recursive, so the save /
   * load / backend re-entry below is safe. */
  uint8_t codecache_key[32];
  bool codecache = s->be.get != NULL && s->be.put != NULL;
  if (codecache) {
    uint8_t pre[68];
    memcpy(pre, native ? "plgn" : "plgc", 4);
    memcpy(pre + 4, compiler_hash, 32);
    memcpy(pre + 36, hash, 32);
    ax_sha256(pre, sizeof(pre), codecache_key);
    uint8_t* got = NULL;
    size_t gn = 0;
    if (pl_store_backend_get(s, codecache_key, &got, &gn)) {
      volatile bool served = false;
      if (gn == 32 && (s->be.has == NULL || s->be.has(s->be.ctx, got))) {
        pl_catch cc;
        pl_catch_init(t, &cc);
        if (pl_setjmp(cc.jb) != 0) {
          /* stale or unreadable cache row: recompile below */
          pl_catch_unwind(t, &cc);
        } else {
          pl_val rowpin = pl_store_load(t, got);
          pl_catch_pop(t, &cc);
          pl_cell* rp = pl_as(PL_TAG_PIN, rowpin);
          if (rp != NULL) {
            pl_code* code = pl_bytecode_from_val_in(s, pl_pin_body(rp));
            if (code != NULL) {
              pl_store_lock(s);
              ptrdiff_t hit_at = ax_hmgeti(s->code_cache, key);
              if (hit_at >= 0) {
                pl_bytecode_free(code);
                code = s->code_cache[hit_at].value;
              } else {
                pl_store_code_set_arity_locked(s, key, code);
                ax_arrpush(s->codes, code);
                ax_hmput(s->code_cache, key, code);
                pl_store_lawblk_register_locked(s, code);
              }
              targets_at = ax_hmgeti(s->code_targets, key);
              if (targets_at >= 0)
                for (ptrdiff_t i = 0;
                     i < ax_arrlen(s->code_targets[targets_at].value); i++)
                  pl_pin_set_code(pl_ptr(s->code_targets[targets_at].value[i]),
                                  code);
              pl_store_unlock(s);
            }
            /* an undecodable cached row (unknown-op wrapper) also
             * counts: the compile would reproduce it exactly */
            served = true;
            atomic_fetch_add(&code_from_snap, 1);
            /* migrate snap-local entries machine-wide so older snaps'
             * work survives their deletion */
            if (s->format == PL_STORE_FORMAT_NATIVE_V1)
              pl_store_global_native_row(s, codecache_key, got);
            if (s->format == PL_STORE_FORMAT_SILO_V1) {
              uint8_t* have = NULL;
              size_t have_n = 0;
              if (plgc_get(codecache_key, &have, &have_n)) {
                free(have);
              } else {
                pl_silo_reader rd = {0};
                char rerr[192] = {0};
                if (pl_store_silo_open(s, got, &rd, rerr, sizeof(rerr))) {
                  uint8_t* buf = malloc(rd.len);
                  if (buf != NULL && rd.rewind(rd.ctx) &&
                      rd.read(rd.ctx, buf, rd.len))
                    plgc_put(codecache_key, buf, rd.len);
                  free(buf);
                  pl_store_silo_close_reader(&rd);
                }
              }
            }
          }
        }
      }
      free(got);
      if (served) {
        pl_store_save_unlock(s);
        return;
      }
    }
    /* global (snap-independent) layer: an encoded row stream from any
     * earlier snap; subpin resolution against this store validates it */
    uint8_t* gb = NULL;
    size_t gbn = 0;
    if ((s->format == PL_STORE_FORMAT_SILO_V1 ||
         s->format == PL_STORE_FORMAT_NATIVE_V1) &&
        plgc_get(codecache_key, &gb, &gbn)) {
      volatile bool served = false;
      pl_catch cc;
      pl_catch_init(t, &cc);
      if (pl_setjmp(cc.jb) != 0) {
        pl_catch_unwind(t, &cc);
      } else {
        char lerr[192] = {0};
        pl_val rowpin = 0;
        bool loaded = pl_store_load_silo_stream(t, s, gb, gbn, &rowpin, lerr,
                                                sizeof(lerr));
        pl_catch_pop(t, &cc);
        pl_cell* rp = loaded ? pl_as(PL_TAG_PIN, rowpin) : NULL;
        if (rp != NULL) {
          /* The imported row is now store-owned. Include its local mapping
           * in the next Save so later restarts need no global cache. */
          if (s->format == PL_STORE_FORMAT_NATIVE_V1)
            (void)pl_store_backend_put(s, codecache_key, pl_pin_hash(rowpin),
                                       32);
          pl_code* code = pl_bytecode_from_val_in(s, pl_pin_body(rp));
          if (code != NULL) {
            pl_store_lock(s);
            ptrdiff_t hit_at = ax_hmgeti(s->code_cache, key);
            if (hit_at >= 0) {
              pl_bytecode_free(code);
              code = s->code_cache[hit_at].value;
            } else {
              pl_store_code_set_arity_locked(s, key, code);
              ax_arrpush(s->codes, code);
              ax_hmput(s->code_cache, key, code);
              pl_store_lawblk_register_locked(s, code);
            }
            targets_at = ax_hmgeti(s->code_targets, key);
            if (targets_at >= 0)
              for (ptrdiff_t i = 0;
                   i < ax_arrlen(s->code_targets[targets_at].value); i++)
                pl_pin_set_code(pl_ptr(s->code_targets[targets_at].value[i]),
                                code);
            pl_store_unlock(s);
          }
          served = true;
          atomic_fetch_add(&code_from_machine, 1);
        }
      }
      free(gb);
      if (served) {
        pl_store_save_unlock(s);
        return;
      }
    }
  }
  /* Failures in loading, compilation, or normalization leave the law
   * interpreted. PLAN compilers can also raise during evaluation. */
  pl_catch c;
  pl_catch_init(t, &c);
  if (pl_setjmp(c.jb) != 0) {
    pl_catch_unwind(t, &c);
    fprintf(stderr, "bytecode compile raised: %s\n",
            t->exn_msg != NULL ? t->exn_msg : "PLAN exn");
    code_compile_depth--;
    pl_store_save_unlock(s);
    return;
  }
  struct timespec compile_t0;
  clock_gettime(CLOCK_MONOTONIC, &compile_t0);
  code_compile_depth++;
  pl_val compiler = native ? 0 : pl_store_load(t, compiler_hash);
  pl_val fun = pl_store_load(t, hash);
  /* the law's name, for PL_CODE_STATS to say which laws the tier is slow on */
  char law_name[48] = {0};
  if (pl_code_stats_on()) {
    pl_cell* fp = pl_as(PL_TAG_PIN, fun);
    pl_val body = fp != NULL ? pl_pin_body(fp) : 0;
    pl_val name = !pl_is_nat63(body) && pl_tag(body) == PL_TAG_LAW
                      ? pl_law_name(pl_ptr(body))
                      : 0;
    size_t n = pl_is_nat(name) ? pl_nat_byte_len(name) : 0;
    for (size_t i = 0; i < n && i + 1 < sizeof(law_name); i++) {
      uint8_t b = pl_nat_byte_at(name, i);
      law_name[i] = b >= 0x20 && b <= 0x7e ? (char)b : '?';
    }
  }
  pl_val res;
  if (native) {
    pl_plangrm_status status = pl_plangrm_compile_p6(t, fun, &res);
    if (status != PL_PLANGRM_OK) {
      /* Resource limits or unsupported inputs leave this law interpreted. */
      pl_catch_pop(t, &c);
      code_compile_depth--;
      pl_store_save_unlock(s);
      return;
    }
  } else {
    res = pl_apply(t, compiler, fun);
  }
  /* Decoded OP_PUSH_LIT operands are retained in malloc-owned bytecode after
   * this compiler heap moves or is replaced.  Normalize and cross the explicit
   * store-lifetime boundary before the decoder borrows any pl_val pointers. */
  size_t result_at = t->vsp;
  pl_vpush(t, res);
  t->vstack[result_at] = pl_nf(t, t->vstack[result_at]);
  pl_val stable = pl_store_snapshot_normal(t, t->vstack[result_at]);
  t->vsp = result_at;
  pl_catch_pop(t, &c);
  pl_code* code = pl_bytecode_from_val_in(s, stable);
  if (code != NULL) {
    /* Attach the cached code to every canonical LAW registered for this hash.
     */
    pl_store_lock(s);
    cached_at = ax_hmgeti(s->code_cache, key);
    if (cached_at >= 0) {
      pl_bytecode_free(code); /* a re-entrant compile won the generation */
      code = s->code_cache[cached_at].value;
    } else {
      pl_store_code_set_arity_locked(s, key, code);
      ax_arrpush(s->codes, code);
      ax_hmput(s->code_cache, key, code);
      pl_store_lawblk_register_locked(s, code);
    }
    targets_at = ax_hmgeti(s->code_targets, key);
    ax_assume(targets_at >= 0, "compiled law left the hash index");
    for (ptrdiff_t i = 0; i < ax_arrlen(s->code_targets[targets_at].value); i++)
      pl_pin_set_code(pl_ptr(s->code_targets[targets_at].value[i]), code);
    pl_store_unlock(s);
  }
  struct timespec compile_t1;
  clock_gettime(CLOCK_MONOTONIC, &compile_t1);
  uint64_t compile_ns =
      (uint64_t)(compile_t1.tv_sec - compile_t0.tv_sec) * 1000000000u +
      (uint64_t)(compile_t1.tv_nsec - compile_t0.tv_nsec);
  atomic_fetch_add(&code_compiled, 1);
  if (--code_compile_depth == 0) {
    atomic_fetch_add(&code_compile_ns, compile_ns);
    if (pl_code_stats_on() && compile_ns >= 500000000u)
      fprintf(stderr, "code tier: %" PRIu64 " ms on law %s\n",
              compile_ns / 1000000u, law_name);
  }
  /* Admission threshold: caching also serializes a row pin, retains
   * staging memory, and adds work to the next Save, so rows that
   * recompile faster than PL_CODECACHE_MIN_MS (default 1 ms) are not
   * worth it. */
  if (codecache && compile_ns < plgc_min_ns())
    codecache = false;
  if (codecache) {
    /* persist the row as a pin and record the (compiler, law) -> row
     * mapping; cached regardless of whether the row decoded
     * (undecodable rows still skip future compiles).  The save may
     * queue compiles for law literals inside the row — the recursive
     * save_mu and the code_cache early-return make the re-entry
     * safe. */
    size_t rb = t->vsp;
    pl_vpush(t, stable);
    pl_catch cc;
    pl_catch_init(t, &cc);
    if (pl_setjmp(cc.jb) != 0) {
      pl_catch_unwind(t, &cc); /* cache write is best-effort */
    } else {
      t->vstack[rb] = pl_pin(t, t->vstack[rb]);
      pl_catch_pop(t, &cc);
      uint8_t rowhash[32];
      char err[192] = {0};
      if (pl_store_save_pin(s, t->vstack[rb], rowhash, err, sizeof(err))) {
        (void)pl_store_backend_put(s, codecache_key, rowhash, 32);
        if (s->format == PL_STORE_FORMAT_NATIVE_V1)
          pl_store_global_native_row(s, codecache_key, rowhash);
        if (s->format == PL_STORE_FORMAT_SILO_V1) {
          /* publish the encoded stream machine-wide: read the bytes
           * the save just wrote back out of the pack */
          pl_silo_reader rd = {0};
          char rerr[192] = {0};
          if (pl_store_silo_open(s, rowhash, &rd, rerr, sizeof(rerr))) {
            uint8_t* buf = malloc(rd.len);
            if (buf != NULL && rd.rewind(rd.ctx) &&
                rd.read(rd.ctx, buf, rd.len))
              plgc_put(codecache_key, buf, rd.len);
            free(buf);
            pl_store_silo_close_reader(&rd);
          }
        }
      }
    }
    t->vsp = rb;
  }
  pl_store_save_unlock(s);
}

static void pl_store_invalidate_code_locked(pl_store* s) {
  for (ptrdiff_t i = 0; i < ax_arrlen(s->pins); i++)
    pl_pin_set_code(pl_ptr(s->pins[i]), NULL);
  if (s->lawblk != NULL) {
    ax_arrpush(s->lawblk_retired, s->lawblk);
    __atomic_store_n(&s->lawblk, NULL, __ATOMIC_RELEASE);
  }
  ax_hmfree(s->code_cache);
  s->code_cache = NULL;
}

static void pl_store_free_code(pl_store* s) {
  for (ptrdiff_t i = 0; i < ax_arrlen(s->codes); i++)
    pl_bytecode_free(s->codes[i]);
  ax_arrfree(s->codes);
  s->codes = NULL;
}

static bool pl_store_set_compiler(pl_store* s, const uint8_t hash[32],
                                  bool native) {
  PL_STORE_PROFILE("store.compiler.install");
  pl_store_save_lock(s);
  pl_store_lock(s);
  bool enabled = native || (hash[0] ? memcmp(hash, hash + 1, 31) != 0 : true);
  if (s->compiler_f == enabled && s->compiler_native == native &&
      memcmp(s->compiler, hash, sizeof(s->compiler)) == 0) {
    pl_store_unlock(s);
    pl_store_save_unlock(s);
    return false;
  }

  pl_store_invalidate_code_locked(s);
  if (s->compiler_t != NULL) {
    pl_thread_free(s->compiler_t);
    s->compiler_t = NULL;
  }
  if (s->compiler_h != NULL) {
    pl_heap_free(s->compiler_h);
    s->compiler_h = NULL;
  }
  __atomic_store_n(&s->compiler_f, enabled, __ATOMIC_RELEASE);
  s->compiler_native = native;
  memcpy(s->compiler, hash, 32);
  bool install = s->compiler_f;
  if (install && !native) {
    /* 32 MiB semispaces: compiles are short-lived allocations, and the
     * heap grows on demand; 512 MiB here was over half of a boot's RSS. */
    s->compiler_h = pl_heap_new(((size_t)1 << 22), s);
    s->compiler_t = pl_thread_new(s->compiler_h);
  }
  pl_store_unlock(s);
  pl_store_save_unlock(s);
  /* No sweep of the interned laws: code attaches on each law's first entry
   * (pl_store_code_demand), so an Install costs nothing for laws that never
   * run, and a warm code cache is decoded only for the laws that do. */
  if (install)
    fprintf(stderr, "store: installing %s bytecode compiler\r\n",
            native ? "native P6" : "PLAN");
  return true;
}

bool pl_store_put_compiler(pl_store* s, const uint8_t hash[32]) {
  return pl_store_set_compiler(s, hash, false);
}

bool pl_store_use_native_compiler(pl_store* s) {
  return pl_store_set_compiler(s, pl_plangrm_p6_identity(), true);
}

bool pl_store_disable_compiler(pl_store* s) {
  uint8_t disabled[32];
  memset(disabled, 0xff, sizeof(disabled));
  return pl_store_set_compiler(s, disabled, false);
}

/* How many times a law is entered before it is compiled (PL_CODE_WARMUP,
 * default 1: on its first entry). Compilation can cost more than interpreting
 * a law that runs only a handful of times. A law below the count runs
 * interpreted, which is the reference semantics, and its entries are counted
 * in its code slot. */
static uintptr_t pl_code_warmup(void) {
  static _Atomic uintptr_t cached = 0;
  uintptr_t v = atomic_load_explicit(&cached, memory_order_relaxed);
  if (v == 0) {
    const char* e = getenv("PL_CODE_WARMUP");
    unsigned long n = e != NULL && e[0] != '\0' ? strtoul(e, NULL, 10) : 1;
    uintptr_t most = (uintptr_t)PL_CODE_WARM_MAX - (uintptr_t)PL_CODE_PENDING;
    v = n < 1 ? 1 : n > most ? most : (uintptr_t)n;
    atomic_store_explicit(&cached, v, memory_order_relaxed);
  }
  return v;
}

static void* pl_store_code_demand_as(pl_store* s, pl_val pin, bool entered) {
  if (s == NULL)
    return NULL;
  pl_cell* p = pl_pin_resolved(pl_ptr(pin));
  if (pl_pin_is_proxy(p) || (pl_hdr_flags(p[0]) & PL_F_PIN_HASHED) == 0)
    return NULL; /* unsaved: nothing to compile under */
  if (!__atomic_load_n(&s->compiler_f, __ATOMIC_ACQUIRE))
    return NULL;
  pl_cell* slot = pl_pin_code_slot(p);
  uintptr_t warmup = pl_code_warmup();
  pl_cell seen = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  for (;;) {
    if ((uintptr_t)seen > (uintptr_t)PL_CODE_WARM_MAX)
      return (void*)(uintptr_t)seen; /* attached */
    if (seen == (pl_cell)(uintptr_t)PL_CODE_NONE ||
        seen == (pl_cell)(uintptr_t)PL_CODE_PENDING)
      return NULL; /* known uncompilable, or pending on another thread */
    uintptr_t entries =
        seen == 0 ? 0 : (uintptr_t)seen - (uintptr_t)PL_CODE_PENDING;
    if (entered) {
      /* this entry counts; below the warm-up the law stays interpreted */
      if (entries + 1 < warmup) {
        if (__atomic_compare_exchange_n(
                slot, &seen,
                (pl_cell)((uintptr_t)PL_CODE_PENDING + entries + 1), false,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
          return NULL;
        continue;
      }
    } else if (warmup > 1 && entries == 0) {
      /* asked on behalf of a caller being compiled: a callee that has never
       * run is not compiled for it */
      return NULL;
    }
    if (__atomic_compare_exchange_n(slot, &seen,
                                    (pl_cell)(uintptr_t)PL_CODE_PENDING, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      break;
  }
  /* Native dependencies are traversed directly without a load/register
   * sweep. Register this law only when execution demands its code. */
  if (s->format == PL_STORE_FORMAT_NATIVE_V1)
    pl_store_register_canonical(s, pl_make(PL_TAG_PIN, p));
  pl_store_put_code(s, pl_pin_hash_bytes(p));
  pl_cell after = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (after == (pl_cell)(uintptr_t)PL_CODE_PENDING) {
    /* nothing attached: the compile raised, the row did not decode, or the
     * compiler went away.  A new generation resets the slot to NULL. */
    (void)__atomic_compare_exchange_n(slot, &after,
                                      (pl_cell)(uintptr_t)PL_CODE_NONE, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return NULL;
  }
  return (uintptr_t)after > (uintptr_t)PL_CODE_WARM_MAX
             ? (void*)(uintptr_t)after
             : NULL;
}

void* pl_store_code_demand(pl_store* s, pl_val pin) {
  return pl_store_code_demand_as(s, pin, true);
}

void* pl_store_code_demand_callee(pl_store* s, pl_val pin) {
  return pl_store_code_demand_as(s, pin, false);
}

/* ── Store-resident value construction (no GC interaction) ─────────────── */

static pl_val st_app(pl_store* s, pl_val head, uint32_t n, const pl_val* args) {
  pl_cell* p = pl_store_alloc(s, PL_APP_CELLS(n));
  uint64_t a = pl_arity(head);
  uint32_t need = (a == 0 || a <= n) ? 0 : (uint32_t)(a - n);
  p[0] = pl_hdr_make(PL_K_APP, PL_F_NORMAL, need, PL_APP_CELLS(n));
  p[1] = head;
  memcpy(p + 2, args, n * sizeof(pl_val));
  return pl_make(PL_TAG_APP, p);
}

pl_val pl_store_mk_proxy(pl_store* s, pl_val body) {
  ax_assume(pl_is_nat63(body) || pl_store_owns(s, body),
            "store proxy body is not closed");
  pl_cell* p = pl_store_alloc(s, PL_PIN_CELLS(0));
  p[0] =
      pl_hdr_make(PL_K_PIN, PL_F_NORMAL | PL_F_PIN_PROXY, 0, PL_PIN_CELLS(0));
  memset(p + 1, 0, 4 * sizeof(pl_cell));
  p[5] = body;
  __atomic_store_n(&p[6], (pl_cell)0, __ATOMIC_RELEASE);
  return pl_make(PL_TAG_PIN, p);
}

void pl_store_register_canonical(pl_store* s, pl_val pin) {
  pl_cell* p = pl_store_require_canonical_pin(s, pin, "register_canonical");

  pl_hash key;
  memcpy(key.b, pl_pin_hash_bytes(p), sizeof(key.b));
  pl_store_lock(s);
  ptrdiff_t at = ax_hmgeti(s->intern, key);
  if (at >= 0) {
    pl_val existing = s->intern[at].value;
    ax_assume(pl_store_owns(s, existing),
              "register_canonical: intern table retained a moving PIN");
    ax_assume(existing == pin,
              "register_canonical: duplicate canonical PIN for one hash");
    pl_store_unlock(s);
    return; /* idempotent registration of the same representative */
  }
  ax_hmput(s->intern, key, pin);
  ax_arrpush(s->pins, pin);
  if (pl_addr(pin) >= s->native_lo && pl_addr(pin) < s->native_hi &&
      p[6] >= s->native_code_count)
    s->native_code_count = p[6] + 1;
  if (pl_tag((pl_val)p[5]) == PL_TAG_LAW)
    pl_store_index_hashed_law_locked(s, pin);
  pl_store_unlock(s);
}

pl_val pl_store_try_mk_pin(pl_store* s, const uint8_t* hash, pl_val body,
                           uint32_t npins, const pl_val* subpins) {
  if (s->format == PL_STORE_FORMAT_NATIVE_V1) {
    pl_val pin = 0;
    char err[192];
    pl_store_save_lock(s);
    bool ok = pl_native_stage(s, hash, body, subpins, npins, &pin, err,
                              sizeof(err)) &&
              pl_native_seal(s, err, sizeof(err));
    if (ok)
      pl_store_register_canonical(s, pin);
    pl_store_save_unlock(s);
    ax_assume(ok, "native PIN construction: %s", err);
    return pin;
  }
  ax_assume(hash != NULL, "pl_store_mk_pin requires a canonical hash");
  ax_assume(npins <= PL_HDR_META_MAX,
            "canonical PIN exceeds the direct PIN-table limit");
  ax_assume(pl_is_nat63(body) || pl_store_owns(s, body),
            "canonical PIN body is not closed");
  pl_cell* p = pl_store_try_alloc(s, PL_PIN_CELLS(npins));
  if (p == NULL)
    return 0;
  p[0] = pl_hdr_make(PL_K_PIN, PL_F_NORMAL | PL_F_PIN_HASHED, npins,
                     PL_PIN_CELLS(npins));
  memcpy(p + 1, hash, 32);
  p[5] = body;
  pl_pin_set_code(p, NULL);
  if (npins > 0)
    memcpy(p + 7, subpins, npins * sizeof(pl_val));
  pl_val pin = pl_make(PL_TAG_PIN, p);
  for (uint32_t i = 0; i < npins; i++)
    ax_assume(pl_store_owns(s, subpins[i]),
              "canonical PIN table retained a moving PIN");
  pl_store_register_canonical(s, pin);
  return pin;
}

pl_val pl_store_mk_pin(pl_store* s, const uint8_t* hash, pl_val body,
                       uint32_t npins, const pl_val* subpins) {
  pl_val out = pl_store_try_mk_pin(s, hash, body, npins, subpins);
  ax_assume(out != 0, "gc2 exhausted constructing canonical PIN");
  return out;
}

bool pl_pin_is_hashed(pl_val pin) {
  pl_cell* p = pl_as(PL_TAG_PIN, pin);
  if (p == NULL)
    return false;
  if (pl_pin_is_proxy(p)) {
    pin = pl_pin_proxy_target(p);
    if (pin == 0)
      return false;
    p = pl_as(PL_TAG_PIN, pin);
    ax_assume(p != NULL && !pl_pin_is_proxy(p),
              "resolved PIN proxy does not target a canonical PIN");
  }
  return (pl_hdr_flags(p[0]) & PL_F_PIN_HASHED) != 0;
}

const uint8_t* pl_pin_hash(pl_val pin) {
  pl_cell* p = pl_as(PL_TAG_PIN, pin);
  ax_assume(p != NULL, "pl_pin_hash on a non-pin");
  if (pl_pin_is_proxy(p)) {
    pin = pl_pin_proxy_target(p);
    if (pin == 0)
      return NULL;
    p = pl_as(PL_TAG_PIN, pin);
    ax_assume(p != NULL && !pl_pin_is_proxy(p),
              "resolved PIN proxy does not target a canonical PIN");
  }
  if ((pl_hdr_flags(p[0]) & PL_F_PIN_HASHED) == 0)
    return NULL;
  return pl_pin_hash_bytes(p);
}

/* ── Lazy Row machinery (op_row): ix0/ix1 body expressions ─────────────── */

/*
 * Element k of a lazy row is the unforced `Ix0 (Ix1^k xs)`.  We encode
 * those redexes as thunks over a 2-slot env [_, prefix] whose body is
 * the law-body expression
 *
 *   (0 (0 P66) (0 (0 "IxK") 1))   ==  apply(P66, apply("IxK", slot1))
 *
 * where P66 is the interned pin of nat 66.  Both expressions are built
 * once, store-resident, at first use.
 */
static pl_val st_ix_expr(pl_store* s, pl_val p66, uint64_t name) {
  pl_val q66 = st_app(s, 0, 1, &p66);    /* (0 P66)        */
  pl_val qname = st_app(s, 0, 1, &name); /* (0 "IxK")      */
  pl_val inner[2] = {qname, 1};          /* (0 (0 n) 1)    */
  pl_val row = st_app(s, 0, 2, inner);
  pl_val outer[2] = {q66, row}; /* (0 (0 P66) ..) */
  return st_app(s, 0, 2, outer);
}

static void pl_store_init_ix(pl_store* s) {
  /* Publish both permanent GC2 roots once. Row evaluation must not
   * queue behind snapshots and weak-table cleanup on every access. */
  if (__atomic_load_n(&s->ix0_expr, __ATOMIC_ACQUIRE))
    return;
  pl_store_lock(s);
  if (s->ix0_expr != 0)
    goto done;
  pl_val p66 = pl_store_pin_of_nat(s, 66);
  pl_val ix0 = st_ix_expr(s, p66, ax_s3('I', 'x', '0'));
  s->ix1_expr = st_ix_expr(s, p66, ax_s3('I', 'x', '1'));
  __atomic_store_n(&s->ix0_expr, ix0, __ATOMIC_RELEASE);
done:
  pl_store_unlock(s);
}

pl_val pl_store_ix0_expr(pl_store* s) {
  pl_store_init_ix(s);
  return s->ix0_expr;
}

pl_val pl_store_ix1_expr(pl_store* s) {
  pl_store_init_ix(s);
  return s->ix1_expr;
}

/* Called while all mutators and the sweeper are stopped. Code generations and
 * their lock-free law tables retain their existing store lifetime for now.
 * Their literal graphs must survive even when their original PIN dies. */
void pl_store_gc_roots(pl_store* s, pl_root_visit visit,
                       void (*visit_code)(const pl_code*, void*), void* ctx) {
  visit(&s->ix0_expr, ctx);
  visit(&s->ix1_expr, ctx);
  for (ptrdiff_t i = 0; i < ax_arrlen(s->codes); i++)
    visit_code(s->codes[i], ctx);
  for (ptrdiff_t i = -1; i < ax_arrlen(s->lawblk_retired); i++) {
    pl_lawblk_table* tb = i < 0 ? s->lawblk : s->lawblk_retired[i];
    if (!tb)
      continue;
    for (size_t k = 0; k < tb->cap; k++) {
      if (!tb->slots[k].law)
        continue;
      visit(&tb->slots[k].law, ctx);
      visit_code(tb->slots[k].code, ctx);
    }
  }
  /* Native images are terminals, but their process-local code slots aren't. */
  if (!s->native_hi)
    return;
  for (ptrdiff_t i = 0; i < ax_arrlen(s->pins); i++) {
    uintptr_t p = pl_addr(s->pins[i]);
    if (p >= s->native_lo && p < s->native_hi)
      visit_code(pl_pin_code(pl_ptr(s->pins[i])), ctx);
  }
}

/* Take a stable view of the insert-only registries after the gate opens.
 * A law is published last. Its entry and the containing table stay live
 * across compiler replacement. The original STW traversal is the oracle. */
void pl_store_trace_programs(pl_store* s, pl_root_visit visit,
                             void (*visit_code)(const pl_code*, void*),
                             void* ctx) {
  pl_store_lock(s);
  size_t n = ax_arrlenu(s->codes), m = ax_arrlenu(s->lawblk_retired);
  pl_code** codes = n ? malloc(n * sizeof(*codes)) : NULL;
  pl_lawblk_table** tables = malloc((m + 1) * sizeof(*tables));
  ax_assume((!n || codes) && tables, "oom");
  if (n)
    memcpy(codes, s->codes, n * sizeof(*codes));
  if (m)
    memcpy(tables, s->lawblk_retired, m * sizeof(*tables));
  tables[m] = s->lawblk;
  pl_store_unlock(s);
  for (size_t i = 0; i < n; i++)
    visit_code(codes[i], ctx);
  for (size_t i = 0; i <= m; i++) {
    pl_lawblk_table* tb = tables[i];
    if (!tb)
      continue;
    for (size_t k = 0; k < tb->cap; k++) {
      pl_val law = __atomic_load_n(&tb->slots[k].law, __ATOMIC_ACQUIRE);
      if (law) {
        visit(&law, ctx);
        visit_code(tb->slots[k].code, ctx);
      }
    }
  }
  free(tables);
  free(codes);
}

void pl_store_gc_weak(pl_store* s) {
  for (ptrdiff_t i = ax_hmlen(s->intern); i-- > 0;)
    if (!pl_gc2_live(s, s->intern[i].value)) {
      pl_hash key = s->intern[i].key;
      (void)ax_hmdel(s->intern, key);
    }
  ptrdiff_t n = 0;
  for (ptrdiff_t i = 0; i < ax_arrlen(s->pins); i++)
    if (pl_gc2_live(s, s->pins[i]))
      s->pins[n++] = s->pins[i];
  if (s->pins)
    ax_arrsetlen(s->pins, n);
  for (ptrdiff_t i = ax_hmlen(s->code_targets); i-- > 0;) {
    pl_val* vals = s->code_targets[i].value;
    n = 0;
    for (ptrdiff_t k = 0; k < ax_arrlen(vals); k++)
      if (pl_gc2_live(s, vals[k]))
        vals[n++] = vals[k];
    if (n) {
      ax_arrsetlen(vals, n);
    } else {
      ax_arrfree(vals);
      pl_hash key = s->code_targets[i].key;
      (void)ax_hmdel(s->code_targets, key);
    }
  }
}

/* ── Store lifecycle ───────────────────────────────────────────────────── */

pl_store_format pl_store_get_format(const pl_store* s) {
  return s != NULL ? s->format : PL_STORE_FORMAT_LEGACY_V1;
}

pl_store* pl_store_new(pl_store_backend backend) {
  PL_STORE_PROFILE("store.open");
  pl_store* s = calloc(1, sizeof(*s));
  ax_assume(s != NULL, "oom");
#ifndef ENKI_WASM
  pthread_mutexattr_t attr;
  ax_assume(pthread_mutexattr_init(&attr) == 0, "pthread_mutexattr_init");
  ax_assume(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == 0,
            "pthread_mutexattr_settype");
  ax_assume(pthread_mutex_init(&s->save_mu, &attr) == 0,
            "save pthread_mutex_init");
  ax_assume(pthread_mutex_init(&s->mu, &attr) == 0, "pthread_mutex_init");
  pthread_mutexattr_destroy(&attr);
#endif
  pl_gc2_init(s, PL_STORE_REGION_BYTES);
  ax_assume(((uintptr_t)s->hi & ~PL_ADDR_MASK) == 0,
            "store address exceeds 56 bits");
  s->intern = NULL;
  s->be = backend;
  s->compiler_f = true;
  s->compiler_native = true;
  memcpy(s->compiler, pl_plangrm_p6_identity(), sizeof(s->compiler));
  return s;
}

void pl_store_free(pl_store* s) {
  if (s == NULL)
    return;
  PL_STORE_PROFILE("store.close");
  pl_store_gc_wait(s); /* The marker borrows store-owned code and tables. */
  pl_store_cache_checkpoint(); /* rows compiled since the last Save */
  if (s->compiler_t != NULL)
    pl_thread_free(s->compiler_t);
  if (s->compiler_h != NULL)
    pl_heap_free(s->compiler_h);
  pl_store_invalidate_code_locked(s);
  pl_store_free_code(s);
  for (ptrdiff_t i = 0; i < ax_arrlen(s->lawblk_retired); i++)
    free(s->lawblk_retired[i]);
  ax_arrfree(s->lawblk_retired);
  for (ptrdiff_t i = 0; i < ax_hmlen(s->code_targets); i++)
    ax_arrfree(s->code_targets[i].value);
  ax_hmfree(s->code_targets);
  ax_hmfree(s->intern);
  ax_arrfree(s->pins);
  ax_arrfree(s->loading);
  if (s->be.close != NULL)
    s->be.close(s->be.ctx);
  pl_gc2_destroy(s);
#ifndef ENKI_WASM
  pthread_mutex_destroy(&s->mu);
  pthread_mutex_destroy(&s->save_mu);
#endif
  free(s);
}

/* ── Memory backend ────────────────────────────────────────────────────── */

typedef struct mem_entry {
  pl_hash key;
  struct {
    uint8_t* b;
    size_t n;
  } value;
} mem_entry;

typedef struct mem_backend {
  mem_entry* map;
  uint8_t root[32];
  bool has_root;
} mem_backend;

static bool mem_get(void* ctx, const uint8_t hash[32], uint8_t** out_b,
                    size_t* out_s) {
  mem_backend* m = ctx;
  pl_hash k;
  memcpy(k.b, hash, 32);
  ptrdiff_t i = ax_hmgeti(m->map, k);
  if (i < 0)
    return false;
  *out_b = malloc(m->map[i].value.n);
  ax_assume(*out_b != NULL, "oom");
  memcpy(*out_b, m->map[i].value.b, m->map[i].value.n);
  *out_s = m->map[i].value.n;
  return true;
}

static bool mem_put(void* ctx, const uint8_t hash[32], const uint8_t* b,
                    size_t n) {
  mem_backend* m = ctx;
  pl_hash k;
  memcpy(k.b, hash, 32);
  if (ax_hmgeti(m->map, k) >= 0)
    return true;
  uint8_t* copy = malloc(n);
  ax_assume(copy != NULL, "oom");
  memcpy(copy, b, n);
  ax_hmput(m->map, k, ((typeof(m->map[0].value)){copy, n}));
  return true;
}

static bool mem_has(void* ctx, const uint8_t hash[32]) {
  mem_backend* m = ctx;
  pl_hash k;
  memcpy(k.b, hash, 32);
  return ax_hmgeti(m->map, k) >= 0;
}

static bool mem_put_root(void* ctx, const uint8_t hash[32]) {
  mem_backend* m = ctx;
  memcpy(m->root, hash, 32);
  m->has_root = true;
  return true;
}

static bool mem_get_root(void* ctx, uint8_t hash[32]) {
  mem_backend* m = ctx;
  if (!m->has_root)
    return false;
  memcpy(hash, m->root, 32);
  return true;
}

static void mem_close(void* ctx) {
  mem_backend* m = ctx;
  for (ptrdiff_t i = 0; i < ax_hmlen(m->map); i++)
    free(m->map[i].value.b);
  ax_hmfree(m->map);
  free(m);
}

pl_store* pl_store_new_mem(void) {
  mem_backend* m = calloc(1, sizeof(*m));
  ax_assume(m != NULL, "oom");
  return pl_store_new((pl_store_backend){
      .ctx = m,
      .get = mem_get,
      .put = mem_put,
      .has = mem_has,
      .put_root = mem_put_root,
      .get_root = mem_get_root,
      .close = mem_close,
  });
}

/* ── LMDB backend ──────────────────────────────────────────────────────── */

#ifdef ENKI_WASM
pl_store* pl_store_new_lmdb(const char* path, size_t map_size) {
  AX_UNUSED(path);
  AX_UNUSED(map_size);
  return NULL;
}
#else
typedef struct lmdb_backend {
  MDB_env* env;
  MDB_dbi dbi;
  pl_staged_blob* staged; /* protected by the owning store's save_mu */
} lmdb_backend;

static const uint8_t pl_root_key[32] = {'r', 'o', 'o', 't'};

static bool lmdb_put_kv(lmdb_backend* l, const uint8_t key[32],
                        const uint8_t* b, size_t n) {
  return pl_staged_put(&l->staged, key, b, n);
}

static bool lmdb_get_kv(lmdb_backend* l, const uint8_t key[32], uint8_t** out_b,
                        size_t* out_s) {
  if (pl_staged_get(l->staged, key, out_b, out_s))
    return true;
  MDB_txn* txn;
  if (mdb_txn_begin(l->env, NULL, MDB_RDONLY, &txn) != 0)
    return false;
  MDB_val k = {32, (void*)key};
  MDB_val v;
  if (mdb_get(txn, l->dbi, &k, &v) != 0) {
    mdb_txn_abort(txn);
    return false;
  }
  *out_b = malloc(v.mv_size);
  ax_assume(*out_b != NULL, "oom");
  memcpy(*out_b, v.mv_data, v.mv_size);
  *out_s = v.mv_size;
  mdb_txn_abort(txn);
  return true;
}

static bool lmdb_get(void* ctx, const uint8_t hash[32], uint8_t** out_b,
                     size_t* out_s) {
  return lmdb_get_kv(ctx, hash, out_b, out_s);
}

static bool lmdb_put(void* ctx, const uint8_t hash[32], const uint8_t* b,
                     size_t n) {
  return lmdb_put_kv(ctx, hash, b, n);
}

static bool lmdb_has(void* ctx, const uint8_t hash[32]) {
  uint8_t* b;
  size_t n;
  if (!lmdb_get_kv(ctx, hash, &b, &n))
    return false;
  free(b);
  return true;
}

static bool lmdb_put_root(void* ctx, const uint8_t hash[32]) {
  lmdb_backend* l = ctx;
  MDB_txn* txn;
  if (mdb_txn_begin(l->env, NULL, 0, &txn) != 0)
    return false;
  for (ptrdiff_t i = 0; i < ax_hmlen(l->staged); i++) {
    MDB_val k = {32, l->staged[i].key.b};
    MDB_val v = {l->staged[i].value.len, l->staged[i].value.bytes};
    if (mdb_put(txn, l->dbi, &k, &v, 0) != 0) {
      mdb_txn_abort(txn);
      return false;
    }
  }
  MDB_val k = {32, (void*)pl_root_key};
  MDB_val v = {32, (void*)hash};
  if (mdb_put(txn, l->dbi, &k, &v, 0) != 0) {
    mdb_txn_abort(txn);
    return false;
  }
  if (mdb_txn_commit(txn) != 0)
    return false;
  pl_staged_clear(&l->staged);
  return true;
}

static bool lmdb_get_root(void* ctx, uint8_t hash[32]) {
  uint8_t* b;
  size_t n;
  if (!lmdb_get_kv(ctx, pl_root_key, &b, &n))
    return false;
  bool ok = n == 32;
  if (ok)
    memcpy(hash, b, 32);
  free(b);
  return ok;
}

static void lmdb_close(void* ctx) {
  lmdb_backend* l = ctx;
  pl_staged_clear(&l->staged);
  mdb_dbi_close(l->env, l->dbi);
  mdb_env_close(l->env);
  free(l);
}

pl_store* pl_store_new_lmdb(const char* path, size_t map_size) {
  PL_STORE_PROFILE("store.lmdb.open");
  lmdb_backend* l = calloc(1, sizeof(*l));
  if (l == NULL)
    return NULL;
  if (mdb_env_create(&l->env) != 0) {
    free(l);
    return NULL;
  }
  if (mdb_env_set_mapsize(l->env, map_size) != 0 ||
      mdb_env_open(l->env, path, 0, 0664) != 0) {
    mdb_env_close(l->env);
    free(l);
    return NULL;
  }
  pl_lmdb_reap(l->env);
  MDB_txn* txn;
  if (mdb_txn_begin(l->env, NULL, 0, &txn) != 0 ||
      mdb_dbi_open(txn, NULL, MDB_CREATE, &l->dbi) != 0 ||
      mdb_txn_commit(txn) != 0) {
    mdb_env_close(l->env);
    free(l);
    return NULL;
  }
  return pl_store_new((pl_store_backend){
      .ctx = l,
      .get = lmdb_get,
      .put = lmdb_put,
      .has = lmdb_has,
      .put_root = lmdb_put_root,
      .get_root = lmdb_get_root,
      .close = lmdb_close,
  });
}
#endif
