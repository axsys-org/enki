#include "gc2_internal.h"
#include "axsys/assume.h"
#include "axsys/buddy.h"
#include "axsys/ds.h"
#include "batch.h"
#include "store_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef ENKI_WASM
#include <sys/mman.h>
#endif

#ifdef ENKI_WASM
#define GC2_LOCK(m)      ((void)0)
#define GC2_UNLOCK(m)    ((void)0)
#define GC2_SIGNAL(c)    ((void)0)
#define GC2_BROADCAST(c) ((void)0)
#define GC2_WAIT(c, m)   ax_abort("gc2 cond wait on single-threaded WASM")
#else
#define GC2_LOCK(m)      pthread_mutex_lock(m)
#define GC2_UNLOCK(m)    pthread_mutex_unlock(m)
#define GC2_SIGNAL(c)    pthread_cond_signal(c)
#define GC2_BROADCAST(c) pthread_cond_broadcast(c)
#define GC2_WAIT(c, m)   pthread_cond_wait(c, m)
#endif

/* Buddy blocks are page multiples on both 4 KiB and 16 KiB hosts. Small
 * objects share 64 KiB slabs; larger objects own a rounded buddy extent. */
#define GC2_PAGE ((size_t)65536)
#define GC2_NONE UINT32_MAX
static const size_t classes[] = {16,  32,  48,  64,   96,   128,  192, 256,
                                 384, 512, 768, 1024, 1536, 2048, 4096};
#define GC2_CLASSES (sizeof(classes) / sizeof(classes[0]))

typedef struct gc2_finalizer {
  struct gc2_finalizer* next;
  void (*drop)(void*);
  void* context;
  size_t bytes;
} gc2_finalizer;

typedef struct gc2_slot {
  size_t serial;
  gc2_finalizer* finalizer;
  uint32_t next;
  bool oracle;
  uint16_t paths;
} gc2_slot;

typedef struct gc2_span {
  struct gc2_span *next, *prev, *avail_next, *avail_prev;
  size_t offset, bytes, stride, klass;
  uint32_t count, used, free_head;
  bool available, sealed;
  uint32_t marked;
  struct gc2_summary** summaries;
  gc2_slot* slots;
  uint64_t marks[];
} gc2_span;

static bool marked(const gc2_span* sp, uint32_t i) {
  return (sp->marks[i / 64] >> (i % 64)) & 1;
}

static void clear_marks(gc2_span* sp) {
  memset(sp->marks, 0, ((sp->count + 63) / 64) * sizeof(uint64_t));
  sp->marked = 0;
}

/* A job belongs to the store until the next handshake. Either the marker
 * or the heap's owner takes the snapshot, whichever needs it first. */
typedef struct gc2_job {
  pl_heap* heap;
  pl_val* edges;
  bool host, done, waiting;
  uint8_t source;
} gc2_job;

/* Never queue more than 4 MiB of inactive actor pages per store. */
enum { DISCARD_SLOTS = 128 };

struct pl_gc2 {
  gc2_job* jobs;
  size_t njobs, capacity;
  pl_cell* native_codes;
  uint64_t code_revision;
#ifndef ENKI_WASM
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t sweeper;
  pl_retirement *retire_head, *retire_tail;
  size_t discard_head, discard_n;
#ifdef __linux__
  pl_cell *discard[DISCARD_SLOTS], *discarding;
#endif
#endif
  bool shutdown, sweeping;
  ax_buddy buddy;
  gc2_span** pages;
  gc2_span* spans;
  gc2_span* available[GC2_CLASSES];
  gc2_span* work;
  size_t span_count, work_n, cut;
  /* One sealed generation for large stable stores. Only PINs have
   * mutable outgoing edges (proxy targets and code attachments). */
  size_t old_cut, old_bytes;
  pl_val* old_pins;
  unsigned age;
  bool young;
  /* Only old objects can be traced. New allocations go into fresh or
   * already swept slabs. escaped is protected by store.mu. */
  struct gc2_trace* trace;
  pl_val* escaped;
  bool classic, verify;
  uint64_t* bits;
  size_t bit_words;
  uint64_t started;
  size_t serial, allocated_since, threshold, budget;
  pl_gc2_stats stats;
  gc2_finalizer* finalizers;
#ifndef ENKI_WASM
  pthread_mutex_t world_mu;
  pthread_cond_t world_cv;
#endif
  size_t active, blocking;
  bool stopped;
  uint64_t pending_since, deferred, max_deferred_ns;
  bool requested; /* atomic via __atomic builtins */
  pl_root_entry* roots;
};

typedef struct gc2_scope {
  pl_store* store;
  size_t depth;
  bool blocking;
  bool parked; /* inside a syscall that touches neither heap nor store */
  /* A worker can take a short run from one size class without either
   * allocator lock. The lease cannot cross a park, rollback or root cut. */
  gc2_span* slab;
  size_t last_cells;
  uint32_t slots[16];
  unsigned used, count;
  struct gc2_scope* next;
} gc2_scope;
#ifdef ENKI_WASM
static gc2_scope* scopes;
static gc2_scope primary;
#else
static _Thread_local gc2_scope* scopes;
static _Thread_local gc2_scope primary;
#endif

static gc2_scope* scope_for(pl_store* s) {
  for (gc2_scope* sc = scopes; sc; sc = sc->next)
    if (sc->store == s)
      return sc;
  return NULL;
}

void pl_store_mutator_enter(pl_store* s) {
  if (!s)
    return;
  gc2_scope* sc = scope_for(s);
  if (sc) {
    sc->depth++;
    return;
  }
  sc = primary.store ? malloc(sizeof(*sc)) : &primary;
  ax_assume(sc != NULL, "oom");
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->world_mu);
  while (g->stopped)
    GC2_WAIT(&g->world_cv, &g->world_mu);
  g->active++;
  GC2_UNLOCK(&g->world_mu);
  *sc = (gc2_scope){.store = s, .depth = 1, .next = scopes};
  scopes = sc;
}

static void flush_reserve(struct pl_gc2* g, gc2_scope* sc);
void pl_store_mutator_leave(pl_store* s) {
  if (!s)
    return;
  gc2_scope** at = &scopes;
  while (*at && (*at)->store != s)
    at = &(*at)->next;
  ax_assume(*at != NULL, "gc2 leave without enter");
  gc2_scope* sc = *at;
  if (--sc->depth)
    return;
  *at = sc->next;
  flush_reserve(s->gc2, sc);
  bool blocking = sc->blocking;
  if (sc == &primary)
    primary.store = NULL;
  else
    free(sc);
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->world_mu);
  ax_assume(g->active != 0, "gc2 active count underflow");
  g->active--;
  if (blocking)
    g->blocking--;
  GC2_BROADCAST(&g->world_cv);
  GC2_UNLOCK(&g->world_mu);
}

void pl_store_mutator_blocking(pl_store* s) {
  if (!s)
    return;
  gc2_scope* sc = scope_for(s);
  if (!sc || sc->blocking)
    return;
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->world_mu);
  sc->blocking = true;
  g->blocking++;
  /* A collector already waiting for active scopes must reopen the gate:
   * another actor may be needed to complete this operation. */
  GC2_BROADCAST(&g->world_cv);
  GC2_UNLOCK(&g->world_mu);
}

void pl_store_mutator_park(pl_store* s) {
  if (!s)
    return;
  gc2_scope* sc = scope_for(s);
  if (!sc || sc->parked)
    return;
  struct pl_gc2* g = s->gc2;
  flush_reserve(g, sc);
  GC2_LOCK(&g->world_mu);
  sc->parked = true;
  ax_assume(g->active != 0, "gc2 park without an active scope");
  g->active--;
  if (sc->blocking)
    g->blocking--;
  GC2_BROADCAST(&g->world_cv);
  GC2_UNLOCK(&g->world_mu);
}

void pl_store_mutator_unpark(pl_store* s) {
  if (!s)
    return;
  gc2_scope* sc = scope_for(s);
  if (!sc || !sc->parked)
    return;
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->world_mu);
  while (g->stopped)
    GC2_WAIT(&g->world_cv, &g->world_mu);
  g->active++;
  if (sc->blocking)
    g->blocking++;
  sc->parked = false;
  GC2_UNLOCK(&g->world_mu);
}

void pl_store_gc_add_roots(pl_store* s, pl_root_source fn, void* ctx) {
  pl_store_mutator_enter(s);
  pl_store_lock(s);
  ax_arrpush(s->gc2->roots, ((pl_root_entry){fn, ctx}));
  pl_store_unlock(s);
  pl_store_mutator_leave(s);
}

void pl_store_gc_del_roots(pl_store* s, pl_root_source fn, void* ctx) {
  pl_store_mutator_enter(s);
  pl_store_lock(s);
  ptrdiff_t i;
  for (i = 0; i < ax_arrlen(s->gc2->roots); i++)
    if (s->gc2->roots[i].fn == fn && s->gc2->roots[i].ctx == ctx)
      break;
  ax_assume(i < ax_arrlen(s->gc2->roots), "unknown gc2 root source");
  ax_arrdelswap(s->gc2->roots, i);
  pl_store_unlock(s);
  pl_store_mutator_leave(s);
}

static void unavailable(struct pl_gc2* g, gc2_span* sp) {
  if (!sp->available)
    return;
  if (sp->avail_prev)
    sp->avail_prev->avail_next = sp->avail_next;
  else
    g->available[sp->klass] = sp->avail_next;
  if (sp->avail_next)
    sp->avail_next->avail_prev = sp->avail_prev;
  sp->avail_next = sp->avail_prev = NULL;
  sp->available = false;
}

static void available(struct pl_gc2* g, gc2_span* sp) {
  if (sp->klass == GC2_CLASSES || sp->available || sp->free_head == GC2_NONE)
    return;
  sp->avail_prev = NULL;
  sp->avail_next = g->available[sp->klass];
  if (sp->avail_next)
    sp->avail_next->avail_prev = sp;
  g->available[sp->klass] = sp;
  sp->available = true;
}

static void span_free(pl_store* s, gc2_span* sp, bool sweeping) {
  struct pl_gc2* g = s->gc2;
  unavailable(g, sp);
  if (sp->prev)
    sp->prev->next = sp->next;
  else
    g->spans = sp->next;
  if (sp->next)
    sp->next->prev = sp->prev;
  for (size_t p = sp->offset / GC2_PAGE;
       p < (sp->offset + sp->bytes) / GC2_PAGE; p++)
    g->pages[p] = NULL;
#ifndef ENKI_WASM
  /* Detached but still reserved in the buddy. Let allocators proceed
   * during page discard. Rollback walks the span list under this lock. */
  if (sweeping)
    GC2_UNLOCK(&g->mu);
  (void)madvise(s->lo + sp->offset, sp->bytes, MADV_DONTNEED);
  if (sweeping)
    GC2_LOCK(&g->mu);
#else
  AX_UNUSED(sweeping);
#endif
  ax_buddy_free(&g->buddy, sp->offset, sp->bytes);
  g->span_count--;
  g->stats.span_bytes -= sp->bytes;
  free(sp->summaries);
  free(sp);
}

static void slot_free(struct pl_gc2* g, gc2_span* sp, uint32_t i) {
  gc2_finalizer* f = sp->slots[i].finalizer;
  if (f) {
    f->next = g->finalizers;
    g->finalizers = f;
    sp->slots[i].finalizer = NULL;
  }
  sp->slots[i].serial = 0;
  if (sp->summaries) {
    free(sp->summaries[i]);
    sp->summaries[i] = NULL;
  }
  sp->slots[i].next = sp->free_head;
  sp->free_head = i;
  sp->used--;
  g->stats.allocated_bytes -= sp->stride;
}

static uint64_t gc2_now(void) {
#ifdef ENKI_WASM
  return 0;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
#endif
}

static void sweep_span(pl_store* s, gc2_span* sp) {
  struct pl_gc2* g = s->gc2;
  /* The old availability lists were detached at the epoch boundary. */
  sp->available = false;
  sp->avail_prev = sp->avail_next = NULL;
  /* A full sweep seals every survivor. Any refill, including a worker
   * reservation, breaks the seal. The oracle still checks every slot. */
  if (g->young && sp->sealed && !g->verify) {
    available(g, sp);
    return;
  }
  if (g->verify || sp->marked != sp->used) {
    for (uint32_t i = 0; i < sp->count; i++) {
      gc2_slot* slot = &sp->slots[i];
      if (!slot->serial)
        continue;
      bool live = marked(sp, i) || (g->young && slot->serial <= g->old_cut);
      if (g->verify) {
        ax_assume(!slot->oracle || live, "gc2 missed reachable object");
        if (!slot->oracle && live)
          g->stats.excess_bytes += sp->stride;
        slot->oracle = false;
      }
      if (!live) {
        slot_free(g, sp, i);
        g->stats.reclaimed_bytes += sp->stride;
      }
    }
  }
  clear_marks(sp);
  if (!g->young)
    sp->sealed = true;
  if (!sp->used)
    span_free(s, sp, true);
  else
    available(g, sp);
}

#ifndef ENKI_WASM
static void trace_epoch(pl_store* s);
void pl_store_retire(pl_store* s, pl_retirement* batch) {
  struct pl_gc2* g = s->gc2;
  batch->next = NULL;
  pthread_mutex_lock(&g->mu);
  if (g->retire_tail)
    g->retire_tail->next = batch;
  else
    g->retire_head = batch;
  g->retire_tail = batch;
  pthread_cond_broadcast(&g->cv);
  pthread_mutex_unlock(&g->mu);
}

#ifdef __linux__
/* Only the owner changes h->discard_slot or reuses its space. The
 * sweeper receives just an address. Keep the front slot reserved until
 * madvise returns so a reused mapping cannot be discarded by mistake. */
bool pl_gc2_discard_later(pl_heap* h) {
  struct pl_gc2* g = h->store->gc2;
  pthread_mutex_lock(&g->mu);
  if (g->discard_n == DISCARD_SLOTS) {
    pthread_mutex_unlock(&g->mu);
    return false;
  }
  size_t i = (g->discard_head + g->discard_n) % DISCARD_SLOTS;
  g->discard[i] = h->to;
  h->discard_slot = (uint16_t)(i + 1);
  if (++g->discard_n == 1)
    pthread_cond_broadcast(&g->cv);
  pthread_mutex_unlock(&g->mu);
  return true;
}

void pl_gc2_reclaim_space(pl_heap* h) {
  struct pl_gc2* g = h->store->gc2;
  size_t i = (size_t)h->discard_slot - 1;
  pthread_mutex_lock(&g->mu);
  /* A recycled queue position may now refer to a different heap. */
  while (g->discarding == h->to)
    pthread_cond_wait(&g->cv, &g->mu);
  if (g->discard[i] == h->to)
    g->discard[i] = NULL;
  h->discard_slot = 0;
  pthread_mutex_unlock(&g->mu);
}
#endif

static void* sweep_main(void* arg) {
  pl_store* s = arg;
  struct pl_gc2* g = s->gc2;
  pthread_mutex_lock(&g->mu);
  for (;;) {
    while (!g->sweeping && !g->retire_head && !g->discard_n && !g->shutdown)
      pthread_cond_wait(&g->cv, &g->mu);
    if (g->shutdown)
      break;
#ifdef __linux__
    if (!g->sweeping && !g->retire_head && g->discard_n) {
      size_t i = g->discard_head;
      pl_cell* space = g->discard[i];
      if (space) {
        g->discarding = space;
        pthread_mutex_unlock(&g->mu);
        (void)madvise(space, PL_HEAP_MIN_CELLS * sizeof(pl_cell),
                      MADV_DONTNEED);
        pthread_mutex_lock(&g->mu);
        g->discarding = NULL;
        g->discard[i] = NULL;
        pthread_cond_broadcast(&g->cv);
      }
      g->discard_head = (i + 1) % DISCARD_SLOTS;
      g->discard_n--;
      continue;
    }
#endif
    /* Always finish a pending GC epoch before taking another batch. */
    if (!g->sweeping) {
      pl_retirement* batch = g->retire_head;
      g->retire_head = batch->next;
      if (!g->retire_head)
        g->retire_tail = NULL;
      pthread_mutex_unlock(&g->mu);
      batch->dispose(batch);
      pthread_mutex_lock(&g->mu);
      continue;
    }
    if (g->trace) {
      pthread_mutex_unlock(&g->mu);
      trace_epoch(s);
      pthread_mutex_lock(&g->mu);
    }
    while (g->work) {
      gc2_span* sp = g->work;
      g->work = sp->next;
      g->work_n--;
      sweep_span(s, sp);
      pthread_mutex_unlock(&g->mu);
      pthread_mutex_lock(&g->mu);
    }
    if (g->verify)
      g->stats.verified++;
    g->stats.cycle_ns = gc2_now() - g->started;
    __atomic_store_n(&g->sweeping, false, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g->cv);
  }
  pthread_mutex_unlock(&g->mu);
  return NULL;
}
#endif

void pl_gc2_init(pl_store* s, size_t capacity) {
  struct pl_gc2* g = calloc(1, sizeof(*g));
  ax_assume(g != NULL, "oom");
  s->gc2 = g;
  ax_assume(ax_buddy_init(&g->buddy, capacity, GC2_PAGE), "gc2 buddy init");
#ifdef ENKI_WASM
  s->lo = calloc(1, capacity);
  ax_assume(s->lo != NULL, "gc2 wasm allocation of %zu bytes failed", capacity);
#else
  /* Reserve address space without charging the entire (normally 256 GiB)
   * window against Linux's commit limit, as the previous arena did. */
  s->lo = mmap(NULL, capacity, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  ax_assume(s->lo != MAP_FAILED,
            "gc2 address reservation of %zu bytes failed: %s", capacity,
            strerror(errno));
#endif
  s->hi = s->lo + capacity;
  g->pages = calloc(capacity / GC2_PAGE, sizeof(*g->pages));
  ax_assume(g->pages != NULL, "oom");
  g->stats.capacity_bytes = capacity;
#ifdef ENKI_WASM
  g->classic = true;
  g->threshold = g->budget = (size_t)8 << 20;
#else
  const char* mode = getenv("ENKI_GC2");
  g->classic = mode && !strcmp(mode, "classic");
  g->verify = mode && !strcmp(mode, "verify");
  g->threshold = g->budget = (size_t)64 << 20;
  const char* floor = getenv("ENKI_GC2_BYTES");
  if (floor && *floor)
    g->threshold = g->budget = strtoull(floor, NULL, 10);
  ax_assume(pthread_mutex_init(&g->mu, NULL) == 0, "gc2 mutex");
  ax_assume(pthread_cond_init(&g->cv, NULL) == 0, "gc2 cond");
  ax_assume(pthread_mutex_init(&g->world_mu, NULL) == 0, "gc2 world mutex");
  ax_assume(pthread_cond_init(&g->world_cv, NULL) == 0, "gc2 world cond");
  ax_assume(pthread_create(&g->sweeper, NULL, sweep_main, s) == 0,
            "gc2 sweeper creation");
#endif
}

void pl_store_gc_run_finalizers(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  gc2_finalizer* list = g->finalizers;
  g->finalizers = NULL;
  GC2_UNLOCK(&g->mu);
  while (list) {
    gc2_finalizer* f = list;
    list = f->next;
    f->drop(f->context);
    GC2_LOCK(&g->mu);
    g->stats.external_bytes -= f->bytes;
    GC2_UNLOCK(&g->mu);
    free(f);
  }
}

void pl_store_gc_wait(pl_store* s) {
#ifndef ENKI_WASM
  struct pl_gc2* g = s->gc2;
  pthread_mutex_lock(&g->mu);
  while (g->sweeping)
    pthread_cond_wait(&g->cv, &g->mu);
  pthread_mutex_unlock(&g->mu);
#endif
  pl_store_gc_run_finalizers(s);
}

void pl_gc2_destroy(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_gc_wait(s);
  ax_assume(!g->active && !g->stopped && !ax_arrlen(s->heaps) &&
                !ax_arrlen(g->roots),
            "gc2 teardown with live participants");
#ifndef ENKI_WASM
  pthread_mutex_lock(&g->mu);
  g->shutdown = true;
  pthread_cond_signal(&g->cv);
  pthread_mutex_unlock(&g->mu);
  ax_assume(pthread_join(g->sweeper, NULL) == 0, "gc2 sweeper join");
#endif
  while (g->spans) {
    gc2_span* next = g->spans->next;
    for (uint32_t i = 0; i < g->spans->count; i++)
      if (g->spans->slots[i].serial)
        slot_free(g, g->spans, i);
    free(g->spans->summaries);
    free(g->spans);
    g->spans = next;
  }
  pl_store_gc_run_finalizers(s);
#ifdef ENKI_WASM
  free(s->lo);
#else
  (void)munmap(s->lo, g->buddy.capacity);
#endif
  ax_buddy_destroy(&g->buddy);
  free(g->pages);
  free(g->bits);
  ax_arrfree(s->heaps);
  free(g->jobs);
  ax_arrfree(g->native_codes);
  ax_arrfree(g->old_pins);
  ax_arrfree(g->roots);
#ifndef ENKI_WASM
  pthread_cond_destroy(&g->cv);
  pthread_mutex_destroy(&g->mu);
  pthread_cond_destroy(&g->world_cv);
  pthread_mutex_destroy(&g->world_mu);
#endif
  free(g);
}

static void charge(struct pl_gc2* g, size_t bytes) {
  g->stats.allocated_total += bytes;
  g->stats.allocated_bytes += bytes;
  g->allocated_since = bytes > SIZE_MAX - g->allocated_since
                           ? SIZE_MAX
                           : g->allocated_since + bytes;
  if (g->threshold && g->allocated_since >= g->budget)
    __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
}

static void flush_reserve(struct pl_gc2* g, gc2_scope* sc) {
  if (!sc || !sc->slab)
    return;
  gc2_span* sp = sc->slab;
  GC2_LOCK(&g->mu);
  charge(g, sc->used * sp->stride);
  g->stats.reserve_hits += sc->used;
  while (sc->count > sc->used) {
    gc2_slot* slot = &sp->slots[sc->slots[--sc->count]];
    slot->serial = 0;
    slot->next = sp->free_head;
    sp->free_head = (uint32_t)(slot - sp->slots);
    sp->used--;
  }
  available(g, sp);
  sc->slab = NULL;
  sc->used = sc->count = 0;
  GC2_UNLOCK(&g->mu);
}

pl_cell* pl_gc2_take(pl_store* s, size_t cells) {
  gc2_scope* sc = scope_for(s);
  if (!sc || !sc->slab || !cells ||
      cells > sc->slab->stride / sizeof(pl_cell) || cells != sc->last_cells)
    return NULL;
  gc2_span* sp = sc->slab;
  uint32_t i = sc->slots[sc->used++];
  if (sc->used == sc->count)
    flush_reserve(s->gc2, sc);
  return (pl_cell*)(s->lo + sp->offset + i * sp->stride);
}

pl_cell* pl_gc2_alloc(pl_store* s, size_t cells) {
  struct pl_gc2* g = s->gc2;
  if (!cells || cells > SIZE_MAX / sizeof(pl_cell))
    return NULL;
  gc2_scope* sc = scope_for(s);
  if (sc && sc->slab)
    flush_reserve(g, sc);
  size_t bytes = cells * sizeof(pl_cell), klass = 0;
  while (klass < GC2_CLASSES && classes[klass] < bytes)
    klass++;
  GC2_LOCK(&g->mu);
  gc2_span* sp = klass < GC2_CLASSES ? g->available[klass] : NULL;
  /* Do not drain unrelated size classes on the allocating thread. */
  if (!sp) {
    size_t actual;
    size_t offset =
        ax_buddy_alloc(&g->buddy, bytes < GC2_PAGE ? GC2_PAGE : bytes, &actual);
    if (offset == SIZE_MAX) {
      GC2_UNLOCK(&g->mu);
      return NULL;
    }
    size_t stride = klass < GC2_CLASSES ? classes[klass] : actual;
    uint32_t count = (uint32_t)(actual / stride);
    size_t words = (count + 63) / 64;
    sp = calloc(1, sizeof(*sp) + words * sizeof(uint64_t) +
                       count * sizeof(gc2_slot));
    ax_assume(sp != NULL, "oom");
    sp->slots = (gc2_slot*)(sp->marks + words);
    sp->offset = offset;
    sp->bytes = actual;
    sp->stride = stride;
    sp->klass = klass;
    sp->count = count;
    sp->next = g->spans;
    if (sp->next)
      sp->next->prev = sp;
    g->spans = sp;
    for (uint32_t i = 0; i < count; i++)
      sp->slots[i].next = i + 1 < count ? i + 1 : GC2_NONE;
    for (size_t p = offset / GC2_PAGE; p < (offset + actual) / GC2_PAGE; p++)
      g->pages[p] = sp;
    g->span_count++;
    g->stats.span_bytes += actual;
    available(g, sp);
  }
  uint32_t i = sp->free_head;
  ax_assume(i != GC2_NONE, "gc2 full slab in allocation list");
  sp->free_head = sp->slots[i].next;
  ax_assume(g->serial < SIZE_MAX, "gc2 allocation serial overflow");
  sp->slots[i].serial = ++g->serial;
  sp->sealed = false;
  sp->used++;
  if (sc && sc->last_cells == cells && klass < GC2_CLASSES) {
    /* Assign serials at refill under store.mu. A different worker's
     * rollback cannot invalidate this reservation. The owner flushes
     * before taking a checkpoint or discarding a transaction. */
    unsigned limit = sp->stride <= 256 ? 16 : 4;
    while (sc->count < limit && sp->free_head != GC2_NONE) {
      sc->slab = sp;
      uint32_t j = sc->slots[sc->count++] = sp->free_head;
      sp->free_head = sp->slots[j].next;
      ax_assume(g->serial < SIZE_MAX, "gc2 serial overflow");
      sp->slots[j].serial = ++g->serial;
      sp->used++;
    }
  }
  if (sc)
    sc->last_cells = cells;
  if (sp->free_head == GC2_NONE)
    unavailable(g, sp);
  charge(g, sp->stride);
  pl_cell* out = (pl_cell*)(s->lo + sp->offset + i * sp->stride);
  GC2_UNLOCK(&g->mu);
  return out;
}

size_t pl_gc2_checkpoint(pl_store* s) {
  flush_reserve(s->gc2, scope_for(s));
  GC2_LOCK(&s->gc2->mu);
  size_t serial = s->gc2->serial;
  GC2_UNLOCK(&s->gc2->mu);
  return serial;
}

void pl_gc2_rollback(pl_store* s, size_t checkpoint) {
  flush_reserve(s->gc2, scope_for(s));
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  ax_assume(checkpoint >= g->cut && checkpoint <= g->serial,
            "invalid gc2 checkpoint");
  /* Load transactions retain store.mu throughout. Other allocations take
   * that same lock; post-checkpoint objects are unpublished and swept/fresh. */
  for (gc2_span* sp = g->spans; sp;) {
    gc2_span* next = sp->next;
    bool changed = false;
    for (uint32_t i = 0; i < sp->count; i++)
      if (sp->slots[i].serial > checkpoint) {
        slot_free(g, sp, i);
        changed = true;
      }
    if (changed) {
      if (!sp->used)
        span_free(s, sp, false);
      else
        available(g, sp);
    }
    sp = next;
  }
  g->serial = checkpoint;
  GC2_UNLOCK(&g->mu);
}

static gc2_slot* find_slot(pl_store* s, pl_val v, gc2_span** span) {
  uintptr_t addr = pl_addr(v);
  if (addr < (uintptr_t)s->lo || addr >= (uintptr_t)s->hi)
    return NULL;
  size_t offset = addr - (uintptr_t)s->lo;
  gc2_span* sp = s->gc2->pages[offset / GC2_PAGE];
  if (!sp || (offset - sp->offset) % sp->stride ||
      (offset - sp->offset) / sp->stride >= sp->count)
    return NULL;
  gc2_slot* slot = &sp->slots[(offset - sp->offset) / sp->stride];
  if (!slot->serial)
    return NULL;
  if (span)
    *span = sp;
  return slot;
}

bool pl_gc2_live(pl_store* s, pl_val v) {
  if (pl_is_nat63(v))
    return true;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return true;
  gc2_span* sp = NULL;
  gc2_slot* slot = find_slot(s, v, &sp);
  return slot && (slot->serial > s->gc2->cut ||
                  marked(sp, (uint32_t)(slot - sp->slots)) ||
                  (s->gc2->young && slot->serial <= s->gc2->old_cut));
}

typedef struct gc2_seen {
  uintptr_t key;
  bool value;
} gc2_seen;
typedef struct gc2_range {
  uintptr_t lo, hi;
} gc2_range;
/* Only a requested inspection allocates these additional edge lists. */
enum { OTHER_ACTORS = 5, HOST_ROOTS, PROGRAMS, REPLIES, CURRENT, QUEUED, LATE };
typedef struct gc2_probe {
  const void* a;
  const void* b;
  pl_val* edges[QUEUED];
  pl_retention* out;
} gc2_probe;

static unsigned probe_source(gc2_probe* p, const void* owner) {
  return !owner ? 0 : owner == p->a ? 1 : owner == p->b ? 2 : 0;
}

/* Move the size between buckets as paths meet. The original five-bit
 * histogram stays compatible. Only shared bytes outside B need the detail. */
static void attribute(pl_retention* r, unsigned paths, size_t delta) {
  unsigned sources = paths >> 4;
  r->bytes[(paths & 15) | (sources ? 16 : 0)] += delta;
  if (sources && (paths & 5) && !(paths & 10))
    r->sources[sources] += delta;
}

typedef struct gc2_trace {
  gc2_probe* probe;
  unsigned source, color;
  pl_store* store;
  pl_val* todo;
  gc2_seen* seen;
  gc2_seen* codes;
  gc2_range* heaps;
  size_t nheaps, live, hits;
  gc2_range local;
  uint64_t* bits;
  pl_val* shared;
  bool capture, epoch, borrowed;
} gc2_trace;

static int range_cmp(const void* a, const void* b) {
  uintptr_t x = ((const gc2_range*)a)->lo, y = ((const gc2_range*)b)->lo;
  return x < y ? -1 : x > y;
}

static uintptr_t heap_end(gc2_trace* tr, uintptr_t addr) {
  if (addr >= tr->local.lo && addr < tr->local.hi)
    return tr->local.hi;
  /* Only arbitrary synchronous host roots can require another heap.
   * The concurrent marker never traverses the heap registry. */
  if (tr->capture && !tr->borrowed) {
    for (ptrdiff_t i = 0; i < ax_arrlen(tr->store->heaps); i++) {
      pl_heap* h = tr->store->heaps[i];
      if (addr >= (uintptr_t)h->from && addr < (uintptr_t)h->free)
        return (uintptr_t)h->free;
    }
  }
  size_t lo = 0, hi = tr->nheaps;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    gc2_range r = tr->heaps[mid];
    if (addr < r.lo)
      hi = mid;
    else if (addr >= r.hi)
      lo = mid + 1;
    else
      return r.hi;
  }
  return 0;
}

static void trace_visit(pl_val* slot, void* ctx) {
  gc2_trace* tr = ctx;
  pl_val v = *slot;
  if (pl_is_nat63(v))
    return;
  pl_store* s = tr->store;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return;
  if (addr >= (uintptr_t)s->lo && addr < (uintptr_t)s->hi) {
    if (tr->capture) {
      if (tr->source)
        ax_arrpush(tr->probe->edges[tr->source - 1], v);
      else
        ax_arrpush(tr->shared, v);
      return;
    }
    gc2_span* sp = NULL;
    gc2_slot* mark = find_slot(s, v, &sp);
    ax_assume(mark != NULL, "gc2 root points at a freed/non-object address");
    if (mark->serial > s->gc2->cut ||
        (tr->epoch && s->gc2->young && mark->serial <= s->gc2->old_cut))
      return;
    uint32_t i = (uint32_t)(mark - sp->slots);
    bool seen = marked(sp, i);
    if (tr->color) {
      unsigned old = seen ? mark->paths : 0;
      if (old & tr->color)
        return;
      if (old)
        attribute(tr->probe->out, old, 0 - sp->stride);
      mark->paths = (uint16_t)(old | tr->color);
      attribute(tr->probe->out, mark->paths, sp->stride);
    } else if (seen)
      return;
    if (!seen) {
      sp->marks[i / 64] |= UINT64_C(1) << (i % 64);
      sp->marked++;
      tr->live += sp->stride;
    }
  } else {
    ax_assume(!(addr & 7) && heap_end(tr, addr), "gc2 unregistered heap root");
    if (addr >= tr->local.lo && addr < tr->local.hi) {
      /* Lazily touch only heaps with live local objects. A producer can
       * leave many MiB of scratch behind a single store-resident root. */
      if (!tr->bits) {
        struct pl_gc2* g = s->gc2;
        size_t words =
            ((tr->local.hi - tr->local.lo) / sizeof(pl_cell) + 63) / 64;
        if (tr->borrowed) {
          tr->bits = calloc(words, sizeof(*tr->bits));
          ax_assume(tr->bits, "oom");
        } else {
          if (words > g->bit_words) {
            g->bits = realloc(g->bits, words * sizeof(*g->bits));
            ax_assume(g->bits, "oom");
            g->bit_words = words;
          }
          tr->bits = memset(g->bits, 0, words * sizeof(*g->bits));
        }
      }
      size_t bit = (addr - tr->local.lo) / sizeof(pl_cell);
      uint64_t mask = UINT64_C(1) << (bit % 64);
      uint64_t* word = tr->bits + bit / 64;
      if (*word & mask)
        return;
      *word |= mask;
      __builtin_prefetch((const void*)addr);
    } else {
      if (ax_hmgeti(tr->seen, addr) >= 0)
        return;
      ax_hmput(tr->seen, addr, true);
    }
  }
  ax_arrpush(tr->todo, v);
}

void pl_visit_owned(pl_root_visit visit, void* ctx, const void* owner,
                    pl_val* slot) {
  gc2_trace* tr = ctx;
  if (visit != trace_visit || !tr->probe) {
    visit(slot, ctx);
    return;
  }
  unsigned source = probe_source(tr->probe, owner);
  unsigned prev = tr->source;
  tr->source = source ? source + 2 : OTHER_ACTORS;
  visit(slot, ctx);
  tr->source = prev;
}

void pl_visit_delivery(pl_root_visit visit, void* ctx, pl_delivery_root kind,
                       pl_val* slot) {
  gc2_trace* tr = ctx;
  if (visit != trace_visit || !tr->probe) {
    visit(slot, ctx);
    return;
  }
  unsigned prev = tr->source;
  tr->source = REPLIES + (unsigned)kind;
  visit(slot, ctx);
  tr->source = prev;
}

void pl_gc2_set_finalizer(pl_store* s, pl_val v, void (*drop)(void*),
                          void* context) {
  struct pl_gc2* g = s->gc2;
  AX_UNUSED(g);
  gc2_finalizer* f = calloc(1, sizeof(*f));
  ax_assume(f && drop, "invalid finalizer");
  f->drop = drop;
  f->context = context;
  GC2_LOCK(&g->mu);
  gc2_slot* slot = find_slot(s, v, NULL);
  ax_assume(slot && slot->serial && !slot->finalizer,
            "invalid resource allocation");
  slot->finalizer = f;
  GC2_UNLOCK(&g->mu);
}

void pl_store_gc_charge(pl_store* s, pl_val v, size_t bytes) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  gc2_slot* slot = find_slot(s, v, NULL);
  ax_assume(slot && slot->serial && slot->finalizer, "charge without resource");
  size_t old = slot->finalizer->bytes;
  ax_assume(bytes <= SIZE_MAX - (g->stats.external_bytes - old),
            "foreign memory overflow");
  g->stats.external_bytes = g->stats.external_bytes - old + bytes;
  slot->finalizer->bytes = bytes;
  if (bytes > old) {
    size_t delta = bytes - old;
    g->allocated_since = delta > SIZE_MAX - g->allocated_since
                             ? SIZE_MAX
                             : g->allocated_since + delta;
    if (g->threshold && g->allocated_since >= g->budget)
      __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
  }
  GC2_UNLOCK(&g->mu);
}

void pl_gc2_visit_code(const pl_code* code, pl_root_visit visit, void* ctx) {
  if (!code)
    return;
  for (size_t i = 0; i < code->nops;) {
    size_t width = pl_bytecode_width(code->ops + i);
    ax_assume(width <= code->nops - i, "truncated code during gc2");
    if (code->ops[i] == OP_PUSH_LIT || code->ops[i] == OP_INTERP) {
      pl_val v = (pl_val)code->ops[i + 1];
      visit(&v, ctx);
    }
    i += width;
  }
  for (uint32_t i = 0; i < code->nlawblks; i++) {
    pl_val v = code->lawblks[i].law;
    visit(&v, ctx);
  }
}

static void trace_code(gc2_trace* tr, const pl_code* code) {
  if (!code || ax_hmgeti(tr->codes, (uintptr_t)code) >= 0)
    return;
  ax_hmput(tr->codes, (uintptr_t)code, true);
  pl_gc2_visit_code(code, trace_visit, tr);
}

static void trace_code_root(const pl_code* code, void* ctx) {
  trace_code(ctx, code);
}

static void trace_edge(gc2_trace* tr, pl_val v, bool shared) {
  ax_assume(!shared || pl_is_nat63(v) || pl_store_owns(tr->store, v),
            "gc2 object references an actor heap");
  trace_visit(&v, tr);
}

/* A normal APP containing only other normal APPs and NATs is immutable.
 * Its exact closure stays live with its root. Never cross a PIN, code,
 * resource or other mutable edge. Slot reuse frees the owner's summary.
 * Only the single concurrent marker builds or reads these masks, while
 * all pre-cut spans are detached from allocation. */
typedef struct gc2_mask {
  gc2_span* span;
  uint32_t word;
  uint64_t bits;
} gc2_mask;

typedef struct gc2_summary {
  size_t count;
  gc2_mask masks[];
} gc2_summary;

static gc2_summary* summarize(pl_store* s, pl_val root) {
  gc2_mask masks[64];
  pl_val stack[256];
  stack[0] = root;
  size_t n = 0, top = 1, nodes = 0, budget = 2048;
  while (top) {
    pl_val v = stack[--top];
    gc2_span* sp = NULL;
    gc2_slot* slot = find_slot(s, v, &sp);
    if (!slot || slot->serial > s->gc2->cut || slot->finalizer)
      return NULL;
    uint32_t i = (uint32_t)(slot - sp->slots);
    uint64_t bit = UINT64_C(1) << (i % 64);
    size_t k = n;
    while (k && (masks[k - 1].span != sp || masks[k - 1].word != i / 64))
      k--;
    if (!k) {
      if (n == sizeof(masks) / sizeof(*masks))
        return NULL;
      masks[n++] = (gc2_mask){sp, i / 64, bit};
    } else {
      if (masks[k - 1].bits & bit)
        continue;
      masks[k - 1].bits |= bit;
    }
    nodes++;
    pl_cell* p = pl_ptr(v);
    if (pl_hdr_kind(p[0]) == PL_K_NAT)
      continue;
    uint32_t cells = pl_hdr_cells(p[0]);
    if (pl_hdr_kind(p[0]) != PL_K_APP || !(pl_hdr_flags(p[0]) & PL_F_NORMAL) ||
        cells < 3 || cells > sp->stride / sizeof(pl_cell) || cells > budget)
      return NULL;
    budget -= cells;
    for (uint32_t j = 1; j < cells; j++) {
      if (pl_is_nat63(p[j]))
        continue;
      if (top == sizeof(stack) / sizeof(*stack))
        return NULL;
      stack[top++] = p[j];
    }
  }
  /* Sparse masks cost more than walking a small closure. */
  if (nodes < 16 || nodes < 2 * n)
    return NULL;
  gc2_summary* out = malloc(sizeof(*out) + n * sizeof(*masks));
  if (out) {
    out->count = n;
    memcpy(out->masks, masks, n * sizeof(*masks));
  }
  return out;
}

static bool mark_summary(gc2_trace* tr, pl_val root, gc2_span* owner,
                         uint32_t index) {
  gc2_summary* summary = owner->summaries ? owner->summaries[index] : NULL;
  if (!summary) {
    summary = summarize(tr->store, root);
    if (!summary)
      return false;
    if (!owner->summaries) {
      owner->summaries = calloc(owner->count, sizeof(*owner->summaries));
      if (!owner->summaries) {
        free(summary);
        return false;
      }
    }
    owner->summaries[index] = summary;
  }
  for (size_t i = 0; i < summary->count; i++) {
    gc2_mask m = summary->masks[i];
    uint64_t* word = &m.span->marks[m.word];
    unsigned added = (unsigned)__builtin_popcountll(m.bits & ~*word);
    *word |= m.bits;
    m.span->marked += added;
    tr->live += added * m.span->stride;
  }
  return true;
}

static void trace_drain(gc2_trace* tr) {
  while (ax_arrlen(tr->todo)) {
    pl_val v = ax_arrpop(tr->todo);
    pl_cell* p = pl_ptr(v);
    bool shared = pl_store_owns(tr->store, v);
    uint32_t cells = pl_hdr_cells(p[0]);
    size_t available_bytes;
    gc2_slot* slot = NULL;
    gc2_span* sp = NULL;
    if (shared) {
      slot = find_slot(tr->store, v, &sp);
      ax_assume(slot != NULL, "lost gc2 object");
      available_bytes = sp->stride;
    } else {
      available_bytes = heap_end(tr, pl_addr(v)) - pl_addr(v);
    }
    ax_assume(cells && cells <= available_bytes / sizeof(pl_cell),
              "invalid object size during gc2");
    uint32_t first = 0, count = 0;
    switch (pl_hdr_kind(p[0])) {
    case PL_K_NAT:
    case PL_K_HANDLE: /* host type and payload bytes are opaque */
      break;
    case PL_K_APP:
      if (shared && tr->epoch && !tr->probe && !tr->store->gc2->young &&
          cells >= PL_APP_CELLS(8) &&
          mark_summary(tr, v, sp, (uint32_t)(slot - sp->slots)))
        continue;
      /* fall through */
    case PL_K_ENV:
      first = 1;
      count = cells - 1;
      break;
    case PL_K_LAW:
      first = 2;
      count = 2;
      break;
    case PL_K_THUNK:
      first = 1;
      count = 2;
      break;
    case PL_K_THKE:
      first = 2;
      count = cells - 2;
      break;
    case PL_K_IND:
    case PL_K_BH:
      first = 1;
      count = 1;
      break;
    case PL_K_PIN:
      if (tr->epoch && !tr->store->gc2->young &&
          (!tr->color || slot->paths == tr->color))
        ax_arrpush(tr->store->gc2->old_pins, v);
      if (pl_pin_is_proxy(p)) {
        pl_val target = pl_pin_proxy_target(p);
        trace_edge(tr, target ? target : (pl_val)p[5], shared);
      } else {
        ax_assume(shared, "canonical PIN in actor heap");
        trace_edge(tr, (pl_val)p[5], true);
        first = 7;
        count = pl_hdr_meta(p[0]);
        trace_code(tr, pl_pin_code(p));
      }
      break;
    default:
      ax_abort("invalid kind during gc2");
    }
    ax_assume(first <= cells && count <= cells - first, "invalid gc2 fields");
    for (uint32_t i = 0; i < count; i++)
      trace_edge(tr, (pl_val)p[first + i], shared);
  }
}

/* All weak reads serialize with final weak-table cleanup. A weak hit can
 * become a new strong root even though the graph was dead at the cut. */
void pl_gc2_promote(pl_store* s, pl_val v) {
  struct pl_gc2* g = s->gc2;
  if (g->trace && !pl_is_nat63(v)) {
    gc2_slot* slot = find_slot(s, v, NULL);
    if (slot && slot->serial <= g->cut)
      ax_arrpush(g->escaped, v);
  }
}

/* Called under save_mu. Keep the disappearing edge of a shared proxy
 * even if the marker first sees it after target publication. Never read
 * p[5] again once the target exists: its old body may have been swept. */
void pl_gc2_resolve(pl_store* s, pl_cell* p, pl_val target) {
  if (pl_store_owns(s, pl_make(PL_TAG_PIN, p))) {
    pl_store_lock(s);
    pl_gc2_promote(s, p[5]);
    pl_gc2_promote(s, target);
    pl_store_unlock(s);
  }
  pl_pin_set_target(p, target);
}

static void trace_heap(gc2_trace* tr, pl_heap* h) {
  for (size_t i = 0; i < h->nroots; i++)
    h->roots[i].fn(trace_visit, tr, h->roots[i].ctx);
  for (pl_thread* t = h->threads; t; t = t->gc2_next) {
    /* Only pointer keys are weak. Most threads have only immediate names. */
    if (t->op_memo_refs) {
      memset(t->op_memo, 0, sizeof(t->op_memo));
      t->op_memo_refs = false;
    }
    for (size_t i = 0; i < t->fsp; i++)
      if (t->fstack[i].kind == PL_F_EXEC || t->fstack[i].kind == PL_F_EXECV)
        trace_code(tr, t->fstack[i].code);
  }
  if (tr->capture)
    trace_drain(tr);
}

/* Each private traversal has its own bitmap. A large heap with a single
 * store-resident root needs no bitmap at all. */
static void remember(pl_heap* h) {
  uint64_t bits[128];
  size_t cells = (size_t)(h->free - h->from);
  if (h->gc2_roots)
    ax_dshead(h->gc2_roots)->length = 0;
  gc2_trace tr = {.store = h->store,
                  .local = {(uintptr_t)h->from, (uintptr_t)h->free},
                  .shared = h->gc2_roots,
                  .capture = true,
                  .borrowed = true};
  if (cells <= 8 * sizeof(bits))
    tr.bits = memset(bits, 0, ((cells + 63) / 64) * sizeof(uint64_t));
  trace_heap(&tr, h);
  if (tr.bits != bits)
    free(tr.bits);
  h->gc2_roots = tr.shared;
  h->gc2_valid = true;
  ax_arrfree(tr.todo);
  ax_hmfree(tr.codes);
}

void pl_gc_remember_yield(pl_heap* h) {
  struct pl_gc2* g = h->store->gc2;
  if (h->nroots != 2 || h->gc2_owned_roots != 2 || g->classic ||
      (!__atomic_load_n(&g->sweeping, __ATOMIC_RELAXED) &&
       !__atomic_load_n(&g->requested, __ATOMIC_RELAXED)) ||
      (size_t)(h->free - h->from) > 8192)
    return;
  pl_gc_publish(h);
}

void pl_gc_publish(pl_heap* h) {
  pl_gc_thaw(h);
  if (h->store && !h->store->gc2->classic)
    remember(h);
  pl_gc_freeze(h);
}

#ifndef ENKI_WASM
static void finish_job(struct pl_gc2* g, gc2_job* job) {
  GC2_LOCK(&g->mu);
  pl_heap* h = job->heap;
  if (!h) {
    job->waiting = true;
    while (!job->done)
      GC2_WAIT(&g->cv, &g->mu);
    GC2_UNLOCK(&g->mu);
    return;
  }
  job->heap = NULL;
  GC2_UNLOCK(&g->mu);

  if (!h->gc2_valid)
    remember(h);
  ptrdiff_t n = ax_arrlen(h->gc2_roots);
  if (n)
    memcpy(ax_arraddn(job->edges, n), h->gc2_roots, (size_t)n * sizeof(pl_val));

  GC2_LOCK(&g->mu);
  job->done = true;
  __atomic_store_n(&h->gc2_job, NULL, __ATOMIC_RELEASE);
  if (job->waiting)
    GC2_BROADCAST(&g->cv);
  GC2_UNLOCK(&g->mu);
}
#endif

void pl_gc_freeze(pl_heap* h) {
  h->gc2_frozen = true;
}

void pl_gc_thaw(pl_heap* h) {
  if (!h->gc2_frozen)
    return;
#ifndef ENKI_WASM
  /* A mutator scope excludes the next cut and hence job array reuse. */
  gc2_job* job = __atomic_load_n(&h->gc2_job, __ATOMIC_ACQUIRE);
  if (job)
    finish_job(h->store->gc2, job);
#endif
  h->gc2_frozen = h->gc2_valid = false;
}

static void roots(pl_store* s, gc2_trace* result, bool capture,
                  gc2_probe* probe) {
  struct pl_gc2* g = s->gc2;
  gc2_trace tr = {.store = s, .capture = capture, .probe = probe};
  size_t n = (size_t)ax_arrlen(s->heaps);
  if (capture) {
    if (g->capacity < n) {
      g->capacity = n + n / 2;
      g->jobs = realloc(g->jobs, g->capacity * sizeof(*g->jobs));
      ax_assume(g->jobs, "oom");
    }
    g->njobs = 0;
  } else {
    for (size_t i = 0; i < n; i++) {
      pl_heap* h = s->heaps[i];
      ax_arrpush(tr.heaps,
                 ((gc2_range){(uintptr_t)h->from, (uintptr_t)h->free}));
    }
    tr.nheaps = (size_t)ax_arrlen(tr.heaps);
    if (tr.nheaps)
      qsort(tr.heaps, tr.nheaps, sizeof(*tr.heaps), range_cmp);
  }
  for (size_t i = n; i > 0; i--) {
    pl_heap* h = s->heaps[i - 1];
    if (i > 16)
      __builtin_prefetch(&s->heaps[i - 17]->gc2_job, 1);
#ifndef NDEBUG
    ax_assume(h->forbid_depth == 0, "gc2 inside a no-collect window");
#endif
    unsigned source = 0;
    if (probe && h->threads && !h->threads->gc2_next)
      source = probe_source(probe, h->threads->host);
    if (probe && !source && h->gc2_owned_roots)
      source = OTHER_ACTORS;
    if (capture && h->gc2_frozen) {
      tr.hits += h->gc2_valid;
      if (h->gc2_valid && !h->gc2_roots)
        continue;
      gc2_job* job = &g->jobs[g->njobs++];
      *job = (gc2_job){
          .heap = h, .host = !h->gc2_owned_roots, .source = (uint8_t)source};
      __atomic_store_n(&h->gc2_job, job, __ATOMIC_RELEASE);
      continue;
    }
    if (capture) {
      tr.bits = NULL;
      tr.local = (gc2_range){(uintptr_t)h->from, (uintptr_t)h->free};
    }
    if (source)
      ax_hmfree(tr.codes);
    tr.source = source;
    trace_heap(&tr, h);
    if (source)
      ax_hmfree(tr.codes);
  }
  tr.source = 0;
  tr.local = (gc2_range){0};
  tr.bits = NULL;
  for (ptrdiff_t i = 0; i < ax_arrlen(g->roots); i++)
    g->roots[i].fn(trace_visit, &tr, g->roots[i].ctx);
  if (!capture)
    pl_store_gc_roots(s, trace_visit, trace_code_root, &tr);
  else {
    tr.source = probe ? PROGRAMS : 0;
    trace_visit(&s->ix0_expr, &tr);
    trace_visit(&s->ix1_expr, &tr);
    tr.source = 0;
    /* The dense native side table only changes real pointers through
     * pl_pin_set_code. Warmup counters and pending sentinels cannot hold
     * references. Reuse the handles until an attachment changes. */
    uint64_t revision =
        __atomic_load_n(&pl_native_code_revision, __ATOMIC_ACQUIRE);
    if (s->native_code_count &&
        (g->code_revision != revision ||
         (size_t)ax_arrlen(g->native_codes) != s->native_code_count)) {
      g->code_revision = revision;
      ax_arrsetlen(g->native_codes, s->native_code_count);
      memcpy(g->native_codes, pl_native_code_slots,
             s->native_code_count * sizeof(pl_cell));
    }
  }
  trace_drain(&tr);
  ax_arrfree(tr.heaps);
  tr.nheaps = 0;
  ax_hmfree(tr.seen);
  ax_hmfree(tr.codes);
  ax_arrfree(tr.todo);
  tr.capture = false;
  *result = tr;
}

/* Reference implementation: traverse the complete live graph while all
 * mutators are stopped. Verify mode records its verdict per old slot. */
static void mark_world(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  gc2_trace tr;
  roots(s, &tr, false, NULL);
  if (g->verify) {
    for (gc2_span* sp = g->spans; sp; sp = sp->next) {
      for (uint32_t i = 0; i < sp->count; i++)
        sp->slots[i].oracle = marked(sp, i);
      clear_marks(sp);
    }
  } else {
    GC2_LOCK(&g->mu);
    g->stats.live_bytes = tr.live;
    GC2_UNLOCK(&g->mu);
    pl_store_gc_weak(s);
  }
}

#ifndef ENKI_WASM
/* An opted-in host may resume independently of the actor queue. Finish
 * those loans first so a frame need not wait behind a large actor pool.
 * Each loan ends before its owner can mutate or destroy the heap. */
static void trace_epoch(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  gc2_trace* tr = g->trace;
  uint64_t start = gc2_now();
  tr->epoch = true;
  tr->color = tr->probe ? 1u << (HOST_ROOTS - 1) : 0;
  if (g->young)
    tr->live = g->old_bytes;
  for (size_t i = 0; i < g->njobs; i++)
    if (g->jobs[i].host)
      finish_job(g, &g->jobs[i]);
  for (size_t i = 0; i < g->njobs; i++) {
    gc2_job* job = &g->jobs[i];
    if (!job->host)
      finish_job(g, job);
    for (ptrdiff_t k = 0; k < ax_arrlen(job->edges); k++) {
      if (job->source)
        ax_arrpush(tr->probe->edges[job->source - 1], job->edges[k]);
      else
        trace_visit(&job->edges[k], tr);
    }
    ax_arrfree(job->edges);
  }
  if (tr->probe) {
    trace_drain(tr);
    ax_hmfree(tr->codes);
    tr->color = 1u << (PROGRAMS - 1);
  }
  for (ptrdiff_t i = 0; i < ax_arrlen(g->native_codes); i++)
    if (g->native_codes[i] > (uintptr_t)PL_CODE_WARM_MAX)
      trace_code(tr, (const pl_code*)g->native_codes[i]);
  if (g->young) {
    for (ptrdiff_t i = 0; i < ax_arrlen(g->old_pins); i++) {
      pl_cell* p = pl_ptr(g->old_pins[i]);
      if (pl_pin_is_proxy(p))
        trace_edge(tr, pl_pin_proxy_target(p), true);
      else
        trace_code(tr, pl_pin_code(p));
    }
  } else {
    ax_arrfree(g->old_pins);
  }
  /* Store-owned code and retired tables live until store teardown.
   * Copy only their pointers under mu, then decode outside the lock. */
  pl_store_trace_programs(s, trace_visit, trace_code_root, tr);
  if (tr->probe) {
    /* Drain a color completely before switching. Code constants may be
     * reachable through several owners, just like ordinary store edges. */
    trace_drain(tr);
    for (unsigned i = 0; i < QUEUED; i++) {
      ax_hmfree(tr->codes);
      tr->color = 1u << i;
      pl_val* edges = tr->probe->edges[i];
      for (ptrdiff_t j = 0; j < ax_arrlen(edges); j++)
        trace_visit(&edges[j], tr);
      ax_arrfree(edges);
      trace_drain(tr);
    }
    ax_hmfree(tr->codes);
    tr->color = 1u << (HOST_ROOTS - 1);
  }
  for (;;) {
    for (ptrdiff_t i = 0; i < ax_arrlen(tr->shared); i++)
      trace_visit(&tr->shared[i], tr);
    ax_arrfree(tr->shared);
    trace_drain(tr);
    pl_store_lock(s);
    if (!g->escaped)
      break;
    if (tr->probe)
      tr->color = 1u << (LATE - 1);
    tr->shared = g->escaped;
    g->escaped = NULL;
    pl_store_unlock(s);
    if (tr->probe)
      ax_hmfree(tr->codes);
  }
  /* Never free a weak object between lookup and promotion. */
  pl_store_gc_weak(s);
  GC2_LOCK(&g->mu);
  g->trace = NULL;
  g->stats.trace_ns = gc2_now() - start;
  g->stats.live_bytes = tr->live;
  if (!g->young) {
    g->old_cut = g->cut;
    g->old_bytes = tr->live;
    g->age = 0;
  } else {
    g->age++;
    g->stats.young_collections++;
  }
  g->budget = tr->live > g->threshold ? tr->live : g->threshold;
  GC2_UNLOCK(&g->mu);
  pl_store_unlock(s);
  ax_arrfree(tr->todo);
  ax_hmfree(tr->codes);
  free(tr);
}
#endif

void pl_store_gc_request(pl_store* s) {
  __atomic_store_n(&s->gc2->requested, true, __ATOMIC_RELEASE);
}

static bool collect(pl_store* s, bool force, gc2_probe* probe) {
  struct pl_gc2* g = s->gc2;
  gc2_scope* scope = scope_for(s);
  ax_assume(!scope || (probe && scope->parked),
            "gc2 collection inside an active mutator scope");
  GC2_LOCK(&g->world_mu);
#ifndef ENKI_WASM
retry:
  while (g->stopped)
    pthread_cond_wait(&g->world_cv, &g->world_mu);
#endif
  if (!force && !__atomic_load_n(&g->requested, __ATOMIC_ACQUIRE)) {
    GC2_UNLOCK(&g->world_mu);
    return false;
  }
  if (g->blocking) {
#ifndef ENKI_WASM
    if (force) {
      pthread_cond_wait(&g->world_cv, &g->world_mu);
      goto retry;
    }
#endif
    GC2_UNLOCK(&g->world_mu);
    return false;
  }
#ifndef ENKI_WASM
  /* Prefer a natural gap between turns. A continuously occupied pool
   * still gets a handshake after one short grace period. */
  if (g->active && !g->classic) {
    uint64_t now = gc2_now();
    if (!g->pending_since)
      g->pending_since = now;
    if (now - g->pending_since < 20000000) {
      if (!force) {
        GC2_UNLOCK(&g->world_mu);
        return false;
      }
      pthread_cond_wait(&g->world_cv, &g->world_mu);
      goto retry;
    }
  }
  /* Never wait for an older epoch with the mutator gate closed. */
  if (__atomic_load_n(&g->sweeping, __ATOMIC_ACQUIRE)) {
    GC2_UNLOCK(&g->world_mu);
    if (!force)
      return false;
    pl_store_gc_wait(s);
    GC2_LOCK(&g->world_mu);
    goto retry;
  }
#endif
  uint64_t start = gc2_now();
  g->pending_since = 0;
  g->stopped = true;
#ifndef ENKI_WASM
  if (g->active) {
    /* Do not turn one long snapshot into a global stop. A saturated
     * worker pool gets a short window to drain, then new arrivals may
     * enter again. The request remains pending. This timeout only
     * applies before capture, never partway through a root snapshot. */
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 20000;
    if (deadline.tv_nsec >= 1000000000) {
      deadline.tv_sec++;
      deadline.tv_nsec -= 1000000000;
    }
    while (g->active && !g->blocking) {
      int rc = g->classic ? pthread_cond_wait(&g->world_cv, &g->world_mu)
                          : pthread_cond_timedwait(&g->world_cv, &g->world_mu,
                                                   &deadline);
      if (rc == ETIMEDOUT)
        break;
      ax_assume(!rc, "gc2 handshake wait");
    }
  }
  if (g->blocking || g->active) {
    uint64_t ns = gc2_now() - start;
    g->deferred++;
    if (ns > g->max_deferred_ns)
      g->max_deferred_ns = ns;
    g->stopped = false;
    pthread_cond_broadcast(&g->world_cv);
    if (force)
      goto retry;
    pthread_mutex_unlock(&g->world_mu);
    return false;
  }
#endif
  GC2_UNLOCK(&g->world_mu);
  /* No active scopes, no previous sweep, gate closed. Invoke host
   * callbacks without holding allocator or store locks: the scheduler
   * itself allocates while holding its mailbox mutex. */
  g->cut = g->serial;
  /* Explicit collection always requests an exact new baseline. Bound
   * stale retention even for actors that never run a local GC. */
  g->young =
      !force && !g->classic && g->old_bytes >= ((size_t)16 << 20) && g->age < 3;
  g->started = start;
  if (g->classic || g->verify)
    mark_world(s);
  if (!g->classic) {
    g->trace = calloc(1, sizeof(*g->trace));
    ax_assume(g->trace != NULL, "oom");
    roots(s, g->trace, true, probe);
  }
  GC2_LOCK(&g->mu);
  if (g->trace)
    g->stats.remembered_hits += g->trace->hits;
  /* Detach all old spans in constant time. The list grows at the front
   * and rollback can only unlink fresh, unpublished allocations. */
  memset(g->available, 0, sizeof(g->available));
  g->work = g->spans;
  g->work_n = g->span_count;
  g->stats.collections++;
  g->allocated_since = 0;
  g->budget =
      g->stats.live_bytes > g->threshold ? g->stats.live_bytes : g->threshold;
  __atomic_store_n(&g->requested, false, __ATOMIC_RELEASE);
#ifdef ENKI_WASM
  while (g->work) {
    gc2_span* sp = g->work;
    g->work = sp->next;
    g->work_n--;
    sweep_span(s, sp);
  }
  g->sweeping = false;
#else
  __atomic_store_n(&g->sweeping, true, __ATOMIC_RELEASE);
  GC2_LOCK(&g->world_mu);
  g->stats.pause_start_ns = start;
  g->stats.pause_ns = gc2_now() - start;
  if (g->stats.pause_ns > g->stats.max_pause_ns)
    g->stats.max_pause_ns = g->stats.pause_ns;
  pthread_cond_signal(&g->cv);
#endif
  g->stopped = false;
  GC2_BROADCAST(&g->world_cv);
  GC2_UNLOCK(&g->world_mu);
  GC2_UNLOCK(&g->mu);
  return true;
}

bool pl_store_retention(pl_store* s, const void* a, const void* b,
                        pl_retention* out) {
  *out = (pl_retention){0};
  if (!a || s->gc2->classic)
    return false;
  gc2_probe probe = {.a = a, .b = b, .out = out};
  if (!collect(s, true, &probe))
    return false;
  pl_store_gc_wait(s);
  return true;
}

void pl_store_gc_collect(pl_store* s) {
  (void)collect(s, true, NULL);
}

bool pl_store_gc_poll(pl_store* s) {
  pl_store_gc_run_finalizers(s);
  if (!__atomic_load_n(&s->gc2->requested, __ATOMIC_ACQUIRE))
    return false;
  return collect(s, false, NULL);
}

void pl_store_gc_set_threshold(pl_store* s, size_t bytes) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  g->threshold = bytes;
  g->budget = bytes > g->stats.live_bytes ? bytes : g->stats.live_bytes;
  if (bytes && g->allocated_since >= g->budget)
    pl_store_gc_request(s);
  GC2_UNLOCK(&g->mu);
}

pl_gc2_stats pl_store_gc_stats(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  pl_gc2_stats stats = g->stats;
  stats.pending_spans = g->work_n;
  stats.sweeping = g->sweeping;
  GC2_UNLOCK(&g->mu);
  GC2_LOCK(&g->world_mu);
  stats.deferred = g->deferred;
  stats.max_deferred_ns = g->max_deferred_ns;
  GC2_UNLOCK(&g->world_mu);
  return stats;
}
