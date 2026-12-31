#include "gc2_internal.h"
#include "axsys/assume.h"
#include "axsys/buddy.h"
#include "axsys/diag.h"
#include "axsys/ds.h"
#include "batch.h"
#include "old_heap.h"
#include "store_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef ENKI_WASM
#include <sys/mman.h>
#include <time.h>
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
typedef struct gc2_class_meta {
  size_t stride;
  uint8_t shift;
  bool div3;
} gc2_class_meta;
static const gc2_class_meta class_meta[] = {
    {16, 4, false},  {32, 5, false},    {48, 4, true},     {64, 6, false},
    {96, 5, true},   {128, 7, false},   {192, 6, true},    {256, 8, false},
    {384, 7, true},  {512, 9, false},   {768, 8, true},    {1024, 10, false},
    {1536, 9, true}, {2048, 11, false}, {4096, 12, false},
};
#define GC2_CLASSES (sizeof(class_meta) / sizeof(class_meta[0]))

typedef struct gc2_finalizer {
  struct gc2_finalizer* next;
  void (*drop)(void*);
  void* context;
  size_t bytes;
} gc2_finalizer;

typedef struct gc2_seen {
  uintptr_t key;
  bool value;
} gc2_seen;

typedef struct gc2_slot {
  size_t serial; /* atomic release/acquire on alloc/free vs concurrent mark */
  gc2_finalizer* finalizer;
  uint32_t next;
} gc2_slot;

typedef struct gc2_span {
  struct gc2_span *next, *prev, *avail_next, *avail_prev;
  size_t offset, bytes, stride, klass;
  uint32_t count, used, free_head, mark_words;
  uint8_t shift;
  bool div3;
  bool available;
  bool immortal;
  uint64_t* mark_bits; /* 1-bit/slot atomic bitmap trailing slots[count] */
  gc2_slot slots[];
} gc2_span;

static inline bool span_mark_bit_test(const gc2_span* sp, uint32_t i) {
  return (__atomic_load_n(&sp->mark_bits[i >> 6], __ATOMIC_RELAXED) &
          (1ULL << (i & 63))) != 0;
}

static inline bool span_mark_bit_set(gc2_span* sp, uint32_t i) {
  uint64_t bit = 1ULL << (i & 63);
  return (__atomic_fetch_or(&sp->mark_bits[i >> 6], bit, __ATOMIC_RELAXED) &
          bit) == 0;
}

static inline void span_mark_bit_clear(gc2_span* sp, uint32_t i) {
  uint64_t bit = 1ULL << (i & 63);
  __atomic_fetch_and(&sp->mark_bits[i >> 6], ~bit, __ATOMIC_RELAXED);
}

struct pl_gc2 {
#ifndef ENKI_WASM
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t sweeper;
#endif
  bool shutdown, sweeping, collecting;
  bool marking; /* atomic via __atomic builtins */
  ax_buddy buddy;
  gc2_span** pages;
  gc2_span* spans;
  gc2_span* immortal_spans;
  pl_val* immortal_proxies;
  gc2_span* available[GC2_CLASSES];
  gc2_span** work;
  size_t work_n;
  uint64_t* pause1_bits;
  size_t pause1_bits_cap;
  pl_val* pause1_todo;
  size_t serial, allocated_since, threshold, budget;
  pl_gc2_stats stats;
  gc2_finalizer* finalizers;
#ifndef ENKI_WASM
  pthread_mutex_t world_mu;
  pthread_cond_t world_cv;
#endif
  size_t active, blocking;
  bool stopped;
  bool requested; /* atomic via __atomic builtins */
  pl_root_entry* roots;
  /* Concurrent SATB marking state (mark_todo/mark_codes/mark_live owned by
   * the worker thread while marking == true; satb_vals/mark_alloc_live
   * protected by mu). */
  pl_val* mark_todo;
  gc2_seen* mark_codes;
  pl_val* satb_vals;
  size_t mark_live;
  size_t mark_alloc_live;
  ptrdiff_t codes_snap_n;
  ptrdiff_t lawblk_retired_snap_n;
  bool cycle_trace, cycle_force;
  uint64_t cycle_t0_ns, cycle_stop1_ns, cycle_p1_ns;
  size_t cycle_alloc_before, cycle_budget_before, cycle_ext_before;
};

typedef struct gc2_scope {
  pl_store* store;
  size_t depth;
  bool blocking;
  bool parked; /* inside a syscall that touches neither heap nor store */
  struct gc2_scope* next;
} gc2_scope;
#ifdef ENKI_WASM
static gc2_scope* scopes;
#else
static _Thread_local gc2_scope* scopes;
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
  sc = malloc(sizeof(*sc));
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
  bool blocking = sc->blocking;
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

static void span_free(pl_store* s, gc2_span* sp) {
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
    __atomic_store_n(&g->pages[p], (gc2_span*)NULL, __ATOMIC_RELEASE);
#ifndef ENKI_WASM
  /* Discard only whole, empty extents. Never discard live slab neighbours. */
  (void)madvise(s->lo + sp->offset, sp->bytes, MADV_DONTNEED);
#endif
  ax_buddy_free(&g->buddy, sp->offset, sp->bytes);
  g->stats.span_bytes -= sp->bytes;
  free(sp);
}

static void slot_free(struct pl_gc2* g, gc2_span* sp, uint32_t i) {
  gc2_finalizer* f = sp->slots[i].finalizer;
  if (f) {
    f->next = g->finalizers;
    g->finalizers = f;
    sp->slots[i].finalizer = NULL;
  }
  if (__atomic_load_n(&g->marking, __ATOMIC_RELAXED) &&
      span_mark_bit_test(sp, i)) {
    ax_assume(g->mark_alloc_live >= sp->stride,
              "gc2 mark_alloc_live underflow");
    g->mark_alloc_live -= sp->stride;
  }
  __atomic_store_n(&sp->slots[i].serial, (size_t)0, __ATOMIC_RELEASE);
  span_mark_bit_clear(sp, i);
  sp->slots[i].next = sp->free_head;
  sp->free_head = i;
  sp->used--;
  g->stats.allocated_bytes -= sp->stride;
}

static void sweep_span(pl_store* s, gc2_span* sp) {
  struct pl_gc2* g = s->gc2;
  for (uint32_t i = 0; i < sp->count; i++) {
    if (__atomic_load_n(&sp->slots[i].serial, __ATOMIC_RELAXED) &&
        !span_mark_bit_test(sp, i)) {
      slot_free(g, sp, i);
      g->stats.reclaimed_bytes += sp->stride;
    }
  }
  if (!sp->used)
    span_free(s, sp);
  else
    available(g, sp);
}

#ifndef ENKI_WASM
static void mark_concurrent_and_pause2(pl_store* s);

static void* sweep_main(void* arg) {
  pl_store* s = arg;
  struct pl_gc2* g = s->gc2;
  pthread_mutex_lock(&g->mu);
  for (;;) {
    while (!__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) && !g->sweeping &&
           !g->shutdown)
      pthread_cond_wait(&g->cv, &g->mu);
    if (g->shutdown && !__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) &&
        !g->sweeping)
      break;
    if (__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE)) {
      pthread_mutex_unlock(&g->mu);
      mark_concurrent_and_pause2(s);
      pthread_mutex_lock(&g->mu);
    }
    if (g->sweeping) {
      while (g->work_n) {
        gc2_span* sp = g->work[--g->work_n];
        sweep_span(s, sp);
        /* One slab/extent per lock hold; allocation can also assist below. */
        pthread_mutex_unlock(&g->mu);
        pthread_mutex_lock(&g->mu);
      }
      free(g->work);
      g->work = NULL;
      g->sweeping = false;
      pthread_cond_broadcast(&g->cv);
    }
  }
  pthread_mutex_unlock(&g->mu);
  return NULL;
}
#endif

void pl_gc2_init(pl_store* s, size_t capacity) {
  struct pl_gc2* g = calloc(1, sizeof(*g));
  ax_assume(g != NULL, "oom");
  s->gc2 = g;
#ifdef ENKI_WASM
  s->lo = calloc(1, capacity);
  ax_assume(s->lo != NULL, "gc2 wasm allocation of %zu bytes failed", capacity);
#else
  /* Reserve address space without charging the entire (normally 256 GiB)
   * window against Linux's commit limit, as the previous arena did.
   * On constrained-VA targets (such as physical iOS without extended VA),
   * step down by powers of two until a contiguous VA window fits. */
  for (;;) {
    s->lo = mmap(NULL, capacity, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (s->lo != MAP_FAILED)
      break;
    if (capacity <= ((size_t)256 << 20))
      break;
    capacity >>= 1;
  }
  ax_assume(s->lo != MAP_FAILED,
            "gc2 address reservation of %zu bytes failed: %s", capacity,
            strerror(errno));
#endif
  ax_assume(ax_buddy_init(&g->buddy, capacity, GC2_PAGE), "gc2 buddy init");
  s->hi = s->lo + capacity;
  g->pages = calloc(capacity / GC2_PAGE, sizeof(*g->pages));
  ax_assume(g->pages != NULL, "oom");
  g->stats.capacity_bytes = capacity;
#ifdef ENKI_WASM
  g->threshold = g->budget = (size_t)8 << 20;
#else
  g->threshold = g->budget = (size_t)64 << 20;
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
  ax_assume(scope_for(s) == NULL, "gc2 wait inside a mutator scope");
  pthread_mutex_lock(&g->mu);
  while (__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) || g->sweeping)
    pthread_cond_wait(&g->cv, &g->mu);
  pthread_mutex_unlock(&g->mu);
#endif
  pl_store_gc_run_finalizers(s);
}

void pl_gc2_destroy(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_gc_wait(s);
  ax_assume(!g->active && !g->stopped && !s->heaps && !ax_arrlen(g->roots),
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
      if (__atomic_load_n(&g->spans->slots[i].serial, __ATOMIC_RELAXED))
        slot_free(g, g->spans, i);
    free(g->spans);
    g->spans = next;
  }
  while (g->immortal_spans) {
    gc2_span* next = g->immortal_spans->next;
    for (uint32_t i = 0; i < g->immortal_spans->count; i++)
      if (__atomic_load_n(&g->immortal_spans->slots[i].serial,
                          __ATOMIC_RELAXED))
        slot_free(g, g->immortal_spans, i);
    free(g->immortal_spans);
    g->immortal_spans = next;
  }
  pl_store_gc_run_finalizers(s);
#ifdef ENKI_WASM
  free(s->lo);
#else
  (void)munmap(s->lo, g->buddy.capacity);
#endif
  ax_buddy_destroy(&g->buddy);
  free(g->pages);
  free(g->pause1_bits);
  ax_arrfree(g->pause1_todo);
  ax_arrfree(g->immortal_proxies);
  ax_arrfree(g->roots);
  ax_arrfree(g->satb_vals);
  ax_arrfree(g->mark_todo);
  ax_hmfree(g->mark_codes);
#ifndef ENKI_WASM
  pthread_cond_destroy(&g->cv);
  pthread_mutex_destroy(&g->mu);
  pthread_cond_destroy(&g->world_cv);
  pthread_mutex_destroy(&g->world_mu);
#endif
  free(g);
}

pl_cell* pl_gc2_alloc(pl_store* s, size_t cells) {
  struct pl_gc2* g = s->gc2;
  if (!cells || cells > SIZE_MAX / sizeof(pl_cell))
    return NULL;
  size_t bytes = cells * sizeof(pl_cell), klass = 0;
  while (klass < GC2_CLASSES && class_meta[klass].stride < bytes)
    klass++;
  GC2_LOCK(&g->mu);
  gc2_span* sp = klass < GC2_CLASSES ? g->available[klass] : NULL;
  /* Sweep before growing/reusing a span. No new allocation is ever placed
   * in a span still on this epoch's sweep queue. */
  while (!sp && g->work_n) {
    sweep_span(s, g->work[--g->work_n]);
    sp = klass < GC2_CLASSES ? g->available[klass] : NULL;
  }
  if (!sp) {
    size_t actual;
    size_t offset =
        ax_buddy_alloc(&g->buddy, bytes < GC2_PAGE ? GC2_PAGE : bytes, &actual);
    if (offset == SIZE_MAX) {
      GC2_UNLOCK(&g->mu);
      return NULL;
    }
    size_t stride = klass < GC2_CLASSES ? class_meta[klass].stride : actual;
    uint32_t count = (uint32_t)(actual / stride);
    size_t slots_bytes =
        (sizeof(*sp) + count * sizeof(gc2_slot) + 7) & ~(size_t)7;
    uint32_t mark_words = (count + 63) / 64;
    sp = calloc(1, slots_bytes + mark_words * sizeof(uint64_t));
    ax_assume(sp != NULL, "oom");
    sp->offset = offset;
    sp->bytes = actual;
    sp->stride = stride;
    sp->klass = klass;
    sp->count = count;
    sp->mark_words = mark_words;
    if (klass < GC2_CLASSES) {
      sp->shift = class_meta[klass].shift;
      sp->div3 = class_meta[klass].div3;
    }
    sp->mark_bits = (uint64_t*)((uint8_t*)sp + slots_bytes);
    sp->next = g->spans;
    if (sp->next)
      sp->next->prev = sp;
    g->spans = sp;
    for (uint32_t i = 0; i < count; i++)
      sp->slots[i].next = i + 1 < count ? i + 1 : GC2_NONE;
    for (size_t p = offset / GC2_PAGE; p < (offset + actual) / GC2_PAGE; p++)
      __atomic_store_n(&g->pages[p], sp, __ATOMIC_RELEASE);
    g->stats.span_bytes += actual;
    available(g, sp);
  }
  uint32_t i = sp->free_head;
  ax_assume(i != GC2_NONE, "gc2 full slab in allocation list");
  sp->free_head = sp->slots[i].next;
  ax_assume(g->serial < SIZE_MAX, "gc2 allocation serial overflow");
  if (__atomic_load_n(&g->marking, __ATOMIC_RELAXED)) {
    /* Allocate-black during concurrent SATB marking so newly allocated store
     * objects survive without mutator write barriers. */
    if (span_mark_bit_set(sp, i))
      g->mark_alloc_live += sp->stride;
  } else {
    span_mark_bit_clear(sp, i);
  }
  __atomic_store_n(&sp->slots[i].serial, ++g->serial, __ATOMIC_RELEASE);
  sp->used++;
  if (sp->free_head == GC2_NONE)
    unavailable(g, sp);
  g->stats.allocated_bytes += sp->stride;
  g->allocated_since = sp->stride > SIZE_MAX - g->allocated_since
                           ? SIZE_MAX
                           : g->allocated_since + sp->stride;
  if (g->threshold && g->allocated_since >= g->budget)
    __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
  pl_cell* out = (pl_cell*)(s->lo + sp->offset + i * sp->stride);
  GC2_UNLOCK(&g->mu);
  return out;
}

size_t pl_gc2_checkpoint(pl_store* s) {
  GC2_LOCK(&s->gc2->mu);
  size_t serial = s->gc2->serial;
  GC2_UNLOCK(&s->gc2->mu);
  return serial;
}

void pl_gc2_rollback(pl_store* s, size_t checkpoint) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  ax_assume(checkpoint <= g->serial, "invalid gc2 checkpoint");
  /* Load transactions retain store.mu throughout. Other allocations take
   * that same lock; post-checkpoint objects are unpublished and swept/fresh. */
  bool marking = __atomic_load_n(&g->marking, __ATOMIC_RELAXED);
  for (gc2_span* sp = g->spans; sp;) {
    gc2_span* next = sp->next;
    bool changed = false;
    for (uint32_t i = 0; i < sp->count; i++)
      if (__atomic_load_n(&sp->slots[i].serial, __ATOMIC_RELAXED) >
          checkpoint) {
        slot_free(g, sp, i);
        changed = true;
      }
    if (changed) {
      if (!sp->used && !marking)
        span_free(s, sp);
      else
        available(g, sp);
    }
    sp = next;
  }
  g->serial = checkpoint;
  GC2_UNLOCK(&g->mu);
}

static inline gc2_slot* find_slot(pl_store* s, pl_val v, gc2_span** span,
                                  uint32_t* idx_out) {
  uintptr_t addr = pl_addr(v);
  if (addr < (uintptr_t)s->lo || addr >= (uintptr_t)s->hi)
    return NULL;
  size_t offset = addr - (uintptr_t)s->lo;
  gc2_span* sp =
      __atomic_load_n(&s->gc2->pages[offset / GC2_PAGE], __ATOMIC_ACQUIRE);
  if (ax_unlikely(!sp))
    return NULL;
  size_t rel = offset - sp->offset;
  uint32_t idx;
  if (ax_likely(sp->klass < GC2_CLASSES)) {
    size_t mask = ((size_t)1 << sp->shift) - 1;
    if (ax_unlikely((rel & mask) != 0))
      return NULL;
    uint32_t u = (uint32_t)(rel >> sp->shift);
    if (sp->div3) {
      idx = (uint32_t)(((uint64_t)u * 0xAAAAAAABULL) >> 33);
      if (ax_unlikely(idx * 3u != u))
        return NULL;
    } else {
      idx = u;
    }
    if (ax_unlikely(idx >= sp->count))
      return NULL;
  } else {
    if (ax_unlikely(rel != 0))
      return NULL;
    idx = 0;
  }
  gc2_slot* slot = &sp->slots[idx];
  if (!__atomic_load_n(&slot->serial, __ATOMIC_ACQUIRE))
    return NULL;
  if (span)
    *span = sp;
  if (idx_out)
    *idx_out = idx;
  return slot;
}

bool pl_gc2_live(pl_store* s, pl_val v) {
  if (pl_is_nat63(v))
    return true;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return true;
  gc2_span* sp = NULL;
  uint32_t idx = 0;
  gc2_slot* slot = find_slot(s, v, &sp, &idx);
  return slot && (sp->immortal || span_mark_bit_test(sp, idx));
}

void pl_gc2_satb_keep(pl_store* s, pl_val v) {
  if (!v || pl_is_nat63(v))
    return;
  struct pl_gc2* g = s->gc2;
  if (ax_likely(!__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE)))
    return;
  uintptr_t addr = pl_addr(v);
  if (addr < (uintptr_t)s->lo || addr >= (uintptr_t)s->hi)
    return;
  GC2_LOCK(&g->mu);
  if (__atomic_load_n(&g->marking, __ATOMIC_RELAXED))
    ax_arrpush(g->satb_vals, v);
  GC2_UNLOCK(&g->mu);
}

typedef struct gc2_range {
  uintptr_t lo, hi;
  uint64_t* seen_bits;     /* 1 bit per cell (8 bytes) in nursery [lo, hi) */
  struct pl_old_heap* old; /* non-NULL for generational non-moving old_heap */
} gc2_range;
typedef struct gc2_trace {
  pl_store* store;
  pl_val* todo;
  pl_val* shared_todo;
  gc2_seen* codes;
  gc2_range* heaps;
  gc2_range* last_heap;
  size_t nheaps;
  size_t live_bytes;
  bool defer_shared;
  bool exact_old;
} gc2_trace;

static int range_cmp(const void* a, const void* b) {
  uintptr_t x = ((const gc2_range*)a)->lo, y = ((const gc2_range*)b)->lo;
  return x < y ? -1 : x > y;
}

static inline gc2_range* find_heap(gc2_trace* tr, uintptr_t addr) {
  size_t lo = 0, hi = tr->nheaps;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    gc2_range* r = &tr->heaps[mid];
    if (addr < r->lo)
      hi = mid;
    else if (addr >= r->hi)
      lo = mid + 1;
    else
      return r;
  }
  return NULL;
}

static uintptr_t heap_end(gc2_trace* tr, uintptr_t addr) {
  gc2_range* r = find_heap(tr, addr);
  return r ? r->hi : 0;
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
    gc2_span* sp = NULL;
    uint32_t idx = 0;
    gc2_slot* mark = find_slot(s, v, &sp, &idx);
    ax_assume(mark != NULL, "gc2 root points at a freed/non-object address");
    if (sp->immortal || !span_mark_bit_set(sp, idx))
      return;
    tr->live_bytes += sp->stride;
    if (tr->defer_shared)
      ax_arrpush(tr->shared_todo, v);
    else
      ax_arrpush(tr->todo, v);
    return;
  }
  ax_assume(!(addr & 7), "gc2 unaligned heap root");
  gc2_range* r = tr->last_heap;
  if (ax_unlikely(!r || addr < r->lo || addr >= r->hi)) {
    r = find_heap(tr, addr);
    ax_assume(r != NULL, "gc2 unregistered heap root");
    tr->last_heap = r;
  }
  if (r->old != NULL) {
    if (!tr->exact_old)
      return; /* non-forced GC2 scans old->has_store_ref spans directly */
    if (!pl_old_gc2_exact_mark(r->old, addr))
      return;
    ax_arrpush(tr->todo, v);
    return;
  }
  size_t cell = (addr - r->lo) >> 3;
  uint64_t bit = 1ULL << (cell & 63);
  uint64_t* word = &r->seen_bits[cell >> 6];
  if (*word & bit)
    return;
  *word |= bit;
  ax_arrpush(tr->todo, v);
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
  gc2_slot* slot = find_slot(s, v, NULL, NULL);
  ax_assume(slot && __atomic_load_n(&slot->serial, __ATOMIC_RELAXED) &&
                !slot->finalizer,
            "invalid resource allocation");
  slot->finalizer = f;
  GC2_UNLOCK(&g->mu);
}

void pl_store_gc_charge(pl_store* s, pl_val v, size_t bytes) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  gc2_slot* slot = find_slot(s, v, NULL, NULL);
  ax_assume(slot && __atomic_load_n(&slot->serial, __ATOMIC_RELAXED) &&
                slot->finalizer,
            "charge without resource");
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

static void trace_obj_fields(gc2_trace* tr, pl_cell* p, bool shared) {
  uint32_t cells = pl_hdr_cells(p[0]);
  uint32_t first = 0, count = 0;
  switch (pl_hdr_kind(p[0])) {
  case PL_K_NAT:
  case PL_K_HANDLE: /* host type and payload bytes are opaque */
  case PL_K_PAD:
    break;
  case PL_K_APP:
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

static void trace_drain(gc2_trace* tr) {
  while (ax_arrlen(tr->todo)) {
    pl_val v = ax_arrpop(tr->todo);
    pl_cell* p = pl_ptr(v);
    bool shared = pl_store_owns(tr->store, v);
#ifndef NDEBUG
    uint32_t cells = pl_hdr_cells(p[0]);
    size_t available_bytes;
    if (shared) {
      gc2_span* sp = NULL;
      ax_assume(find_slot(tr->store, v, &sp, NULL) != NULL, "lost gc2 object");
      available_bytes = sp->stride;
    } else {
      available_bytes = heap_end(tr, pl_addr(v)) - pl_addr(v);
    }
    ax_assume(cells && cells <= available_bytes / sizeof(pl_cell),
              "invalid object size during gc2");
#endif
    trace_obj_fields(tr, p, shared);
  }
}

/* Shared-only visitor used during Concurrent Mark and Pause 2 remark.
 * Only store objects (s->lo..s->hi) are ever queued or traced here. */
static void trace_visit_shared(pl_val* slot, void* ctx) {
  gc2_trace* tr = ctx;
  pl_val v = *slot;
  if (pl_is_nat63(v))
    return;
  pl_store* s = tr->store;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return;
  ax_assume(addr >= (uintptr_t)s->lo && addr < (uintptr_t)s->hi,
            "gc2 shared trace saw non-store pointer");
  gc2_span* sp = NULL;
  uint32_t idx = 0;
  gc2_slot* mark = find_slot(s, v, &sp, &idx);
  ax_assume(mark != NULL, "gc2 shared edge points at freed/non-object address");
  if (sp->immortal || !span_mark_bit_set(sp, idx))
    return;
  tr->live_bytes += sp->stride;
  ax_arrpush(tr->todo, v);
}

static void trace_code_shared(gc2_trace* tr, const pl_code* code) {
  if (!code || ax_hmgeti(tr->codes, (uintptr_t)code) >= 0)
    return;
  ax_hmput(tr->codes, (uintptr_t)code, true);
  pl_gc2_visit_code(code, trace_visit_shared, tr);
}

#ifndef ENKI_WASM
static void trace_code_shared_root(const pl_code* code, void* ctx) {
  trace_code_shared(ctx, code);
}
#endif

static void trace_drain_shared(gc2_trace* tr) {
  while (ax_arrlen(tr->todo)) {
    pl_val v = ax_arrpop(tr->todo);
    pl_cell* p = pl_ptr(v);
    uint32_t cells = pl_hdr_cells(p[0]);
#ifndef NDEBUG
    gc2_span* sp = NULL;
    ax_assume(find_slot(tr->store, v, &sp, NULL) != NULL, "lost gc2 object");
    ax_assume(cells && cells <= sp->stride / sizeof(pl_cell),
              "invalid object size during gc2");
#endif
    uint32_t first = 0, count = 0;
    switch (pl_hdr_kind(p[0])) {
    case PL_K_NAT:
    case PL_K_HANDLE: /* host type and payload bytes are opaque */
      break;
    case PL_K_APP:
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
      if (pl_pin_is_proxy(p)) {
        pl_val target = pl_pin_proxy_target(p);
        pl_val edge = target ? target : (pl_val)p[5];
        trace_visit_shared(&edge, tr);
      } else {
        pl_val body = (pl_val)p[5];
        trace_visit_shared(&body, tr);
        first = 7;
        count = pl_hdr_meta(p[0]);
        trace_code_shared(tr, pl_pin_code(p));
      }
      break;
    default:
      ax_abort("invalid kind during gc2");
    }
    ax_assume(first <= cells && count <= cells - first, "invalid gc2 fields");
    for (uint32_t i = 0; i < count; i++) {
      pl_val edge = (pl_val)p[first + i];
      trace_visit_shared(&edge, tr);
    }
  }
}

#ifndef ENKI_WASM
static bool gc2_trace_enabled(void) {
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v < 0) {
    const char* e = getenv("PL_GC_TRACE");
    v = (e != NULL && e[0] != '\0' && strcmp(e, "0") != 0) ? 1 : 0;
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
  }
  return v != 0;
}

static uint64_t gc2_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#endif

/* Pause 1 (STW, holding save_mu -> mu -> g->mu): clear dense 1-bit mark
 * bitmaps, trace actor-local heaps completely, and capture the store boundary
 * into g->mark_todo for lock-free concurrent marking. */
static void mark_pause1(pl_store* s, bool exact_old) {
  struct pl_gc2* g = s->gc2;
  ax_arrclear(g->pause1_todo);
  gc2_trace tr = {
      .store = s,
      .todo = g->pause1_todo,
      .defer_shared = true,
      .exact_old = exact_old,
  };
  for (gc2_span* sp = g->spans; sp; sp = sp->next)
    memset(sp->mark_bits, 0, sp->mark_words * sizeof(uint64_t));
  g->mark_live = 0;
  g->mark_alloc_live = 0;
  ax_arrfree(g->satb_vals);
  g->satb_vals = NULL;
  size_t total_words = 0;
  for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
    if (h->old != NULL) {
      pl_old_lock(h->old);
      if (exact_old)
        pl_old_gc2_exact_begin(h->old);
    }
    uintptr_t lo = (uintptr_t)h->from;
    uintptr_t hi = (uintptr_t)h->free;
    size_t ncells = (hi - lo) >> 3;
    total_words += (ncells + 63) >> 6;
  }
  if (total_words > g->pause1_bits_cap) {
    size_t ncap = g->pause1_bits_cap ? g->pause1_bits_cap : 4096;
    while (ncap < total_words)
      ncap *= 2;
    uint64_t* nb = realloc(g->pause1_bits, ncap * sizeof(uint64_t));
    ax_assume(nb != NULL, "oom");
    g->pause1_bits = nb;
    g->pause1_bits_cap = ncap;
  }
  if (total_words)
    memset(g->pause1_bits, 0, total_words * sizeof(uint64_t));
  size_t word_off = 0;
  for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
    uintptr_t lo = (uintptr_t)h->from;
    uintptr_t hi = (uintptr_t)h->free;
    size_t nwords = (((hi - lo) >> 3) + 63) >> 6;
    ax_arrpush(tr.heaps,
               ((gc2_range){lo, hi, g->pause1_bits + word_off, NULL}));
    word_off += nwords;
    if (h->old != NULL)
      ax_arrpush(tr.heaps, ((gc2_range){h->old_lo, h->old_lo + h->old_cap, NULL,
                                        h->old}));
  }
  tr.nheaps = (size_t)ax_arrlen(tr.heaps);
  if (tr.nheaps > 1)
    qsort(tr.heaps, tr.nheaps, sizeof(*tr.heaps), range_cmp);
  if (tr.nheaps)
    tr.last_heap = &tr.heaps[0];
  for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
#ifndef NDEBUG
    ax_assume(h->forbid_depth == 0, "gc2 inside a no-collect window");
#endif
    for (size_t i = 0; i < h->nroots; i++)
      h->roots[i].fn(trace_visit, &tr, h->roots[i].ctx);
    for (pl_thread* t = h->threads; t; t = t->gc2_next) {
      /* Clear weak identity cache at Pause 1 so no pre-snapshot store pointer
       * can be resurrected out of op_memo during concurrent marking. */
      memset(t->op_memo, 0, sizeof(t->op_memo));
      for (size_t i = 0; i < t->fsp; i++)
        if (t->fstack[i].kind == PL_F_EXEC || t->fstack[i].kind == PL_F_EXECV)
          trace_code(&tr, t->fstack[i].code);
    }
  }
  for (ptrdiff_t i = 0; i < ax_arrlen(g->roots); i++)
    g->roots[i].fn(trace_visit, &tr, g->roots[i].ctx);
  for (ptrdiff_t i = 0; i < ax_arrlen(g->immortal_proxies); i++) {
    pl_val target = pl_pin_proxy_target(pl_ptr(g->immortal_proxies[i]));
    if (target != 0)
      trace_visit(&target, &tr);
  }
  pl_store_gc_roots(s, trace_visit, trace_code_root, &tr);
  /* When !exact_old, old-gen objects are skipped during root traversal, so an
   * old->nursery->store path would be missed unless we seed nursery objects
   * from each heap's remembered set before draining tr.todo. */
  if (!exact_old) {
    for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
      if (h->old != NULL) {
        for (size_t i = 0; i < h->remset_n; i++)
          trace_obj_fields(&tr, h->remset[i], false);
      }
    }
  }
  /* Drains ONLY actor-heap objects; store objects go into tr.shared_todo. */
  trace_drain(&tr);
  for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
    if (h->old != NULL) {
      if (!exact_old) {
        pl_old_gc2_scan_store_refs(h->old, s, trace_visit, &tr);
        if (g->stats.external_bytes > ((size_t)16 << 20) ||
            g->stats.live_bytes >
                (g->threshold ? g->threshold : ((size_t)64 << 20)))
          pl_old_request_gc(h->old);
      } else {
        pl_old_gc2_exact_end(h->old);
      }
      pl_old_unlock(h->old);
    }
  }
  g->pause1_todo = tr.todo;
  g->mark_todo = tr.shared_todo;
  g->mark_codes = tr.codes;
  g->mark_live = tr.live_bytes;
  g->codes_snap_n = ax_arrlen(s->codes);
  g->lawblk_retired_snap_n = ax_arrlen(s->lawblk_retired);
  ax_arrfree(tr.heaps);
}

#ifndef ENKI_WASM
/* Worker thread: drain store mark graph concurrently while mutators run, then
 * run brief STW Pause 2 to remark the SATB delta, prune weak tables, and hand
 * spans to concurrent sweep. */
static void mark_concurrent_and_pause2(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  bool trace = g->cycle_trace;
  uint64_t t_conc0 = trace ? gc2_mono_ns() : 0;

  gc2_trace tr = {
      .store = s,
      .todo = g->mark_todo,
      .codes = g->mark_codes,
      .live_bytes = g->mark_live,
  };
  g->mark_todo = NULL;
  g->mark_codes = NULL;

  trace_drain_shared(&tr);

  /* Non-STW SATB pre-clean: drain any weak-table resurrections that arrived
   * while concurrent marking ran, keeping STW Pause 2 minimal. */
  pthread_mutex_lock(&g->mu);
  pl_val* satb = g->satb_vals;
  g->satb_vals = NULL;
  pthread_mutex_unlock(&g->mu);
  if (satb) {
    for (ptrdiff_t i = 0; i < ax_arrlen(satb); i++)
      trace_visit_shared(&satb[i], &tr);
    ax_arrfree(satb);
    trace_drain_shared(&tr);
  }
  uint64_t t_conc1 = trace ? gc2_mono_ns() : 0;

  /* Pause 2: stop the world cleanly (never hold stopped while blocking > 0). */
  pthread_mutex_lock(&g->world_mu);
  for (;;) {
    while (g->stopped)
      pthread_cond_wait(&g->world_cv, &g->world_mu);
    if (g->blocking) {
      pthread_cond_wait(&g->world_cv, &g->world_mu);
      continue;
    }
    g->stopped = true;
    while (g->active && !g->blocking)
      pthread_cond_wait(&g->world_cv, &g->world_mu);
    if (g->blocking) {
      g->stopped = false;
      pthread_cond_broadcast(&g->world_cv);
      continue;
    }
    break;
  }
  pthread_mutex_unlock(&g->world_mu);
  uint64_t t_p2_0 = trace ? gc2_mono_ns() : 0;

  pthread_mutex_lock(&s->save_mu);
  pthread_mutex_lock(&s->mu);
  pthread_mutex_lock(&g->mu);

  for (pl_heap* h = s->heaps; h; h = h->gc2_next)
    for (pl_thread* t = h->threads; t; t = t->gc2_next)
      memset(t->op_memo, 0, sizeof(t->op_memo));

  if (g->satb_vals) {
    for (ptrdiff_t i = 0; i < ax_arrlen(g->satb_vals); i++)
      trace_visit_shared(&g->satb_vals[i], &tr);
    ax_arrfree(g->satb_vals);
    g->satb_vals = NULL;
  }
  for (ptrdiff_t i = 0; i < ax_arrlen(g->immortal_proxies); i++) {
    pl_val target = pl_pin_proxy_target(pl_ptr(g->immortal_proxies[i]));
    if (target != 0)
      trace_visit_shared(&target, &tr);
  }
  pl_store_gc_roots_delta(s, g->codes_snap_n, g->lawblk_retired_snap_n,
                          trace_visit_shared, trace_code_shared_root, &tr);
  trace_drain_shared(&tr);
  ax_arrfree(tr.todo);
  ax_hmfree(tr.codes);

  pl_store_gc_weak(s);

  size_t n = 0;
  for (gc2_span* sp = g->spans; sp; sp = sp->next)
    n++;
  g->work = n ? malloc(n * sizeof(*g->work)) : NULL;
  ax_assume(!n || g->work != NULL, "oom");
  for (gc2_span* sp = g->spans; sp; sp = sp->next) {
    unavailable(g, sp);
    g->work[g->work_n++] = sp;
  }

  g->stats.collections++;
  g->stats.live_bytes = tr.live_bytes + g->mark_alloc_live;
  g->budget =
      g->stats.live_bytes > g->threshold ? g->stats.live_bytes : g->threshold;
  if (g->threshold && g->allocated_since >= g->budget)
    __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
  size_t live_after = g->stats.live_bytes;
  __atomic_store_n(&g->marking, false, __ATOMIC_RELEASE);
  g->sweeping = true;
  pthread_cond_broadcast(&g->cv);

  pthread_mutex_unlock(&g->mu);
  pthread_mutex_unlock(&s->mu);
  pthread_mutex_unlock(&s->save_mu);

  pthread_mutex_lock(&g->world_mu);
  g->stopped = false;
  pthread_cond_broadcast(&g->world_cv);
  pthread_mutex_unlock(&g->world_mu);

  if (trace || ax_diag_enabled()) {
    uint64_t t_p2_1 = gc2_mono_ns();
    if (ax_diag_enabled()) {
      uint64_t stop2_ns = t_p2_0 >= t_conc1 ? (t_p2_0 - t_conc1) : 0;
      uint64_t p2_ns = t_p2_1 >= t_p2_0 ? (t_p2_1 - t_p2_0) : 0;
      uint64_t conc_ns = t_conc1 >= t_conc0 ? (t_conc1 - t_conc0) : 0;
      ax_diag_emit_at(t_p2_1, AX_DCAT_GC, AX_DK_GC2_P2, AX_DPH_COMPLETE, p2_ns,
                      stop2_ns, (uint64_t)live_after, conc_ns);
    }
    if (trace) {
      double p1_ms = (double)g->cycle_p1_ns / 1e6;
      double stop1_ms = (double)g->cycle_stop1_ns / 1e6;
      double conc_ms = (double)(t_conc1 - t_conc0) / 1e6;
      double stop2_ms = (double)(t_p2_0 - t_conc1) / 1e6;
      double p2_ms = (double)(t_p2_1 - t_p2_0) / 1e6;
      fprintf(
          stderr,
          "[GC2] stw=%.2fms (p1=%.2fms stop1=%.2fms p2=%.2fms stop2=%.2fms) "
          "conc_mark=%.2fms live=%.2fMB alloc_since=%.2fMB budget=%.2fMB "
          "ext=%.2fMB spans=%zu force=%d\n",
          p1_ms + p2_ms, p1_ms, stop1_ms, p2_ms, stop2_ms, conc_ms,
          (double)live_after / (1024.0 * 1024.0),
          (double)g->cycle_alloc_before / (1024.0 * 1024.0),
          (double)g->cycle_budget_before / (1024.0 * 1024.0),
          (double)g->cycle_ext_before / (1024.0 * 1024.0), n,
          g->cycle_force ? 1 : 0);
      fflush(stderr);
    }
  }
}
#endif

void pl_store_gc_request(pl_store* s) {
  __atomic_store_n(&s->gc2->requested, true, __ATOMIC_RELEASE);
}

static bool collect(pl_store* s, bool force) {
  struct pl_gc2* g = s->gc2;
  ax_assume(scope_for(s) == NULL, "gc2 collection inside a mutator scope");
#ifdef ENKI_WASM
  if (!force && !__atomic_load_n(&g->requested, __ATOMIC_ACQUIRE))
    return false;
  if (g->blocking)
    return false;
  g->stopped = true;
  bool exact_old =
      force || g->stats.allocated_bytes >= (g->stats.capacity_bytes >> 2);
  mark_pause1(s, exact_old);
  gc2_trace tr = {
      .store = s,
      .todo = g->mark_todo,
      .codes = g->mark_codes,
      .live_bytes = g->mark_live,
  };
  g->mark_todo = NULL;
  g->mark_codes = NULL;
  trace_drain_shared(&tr);
  ax_arrfree(tr.todo);
  ax_hmfree(tr.codes);
  pl_store_gc_weak(s);
  size_t n = 0;
  for (gc2_span* sp = g->spans; sp; sp = sp->next)
    n++;
  g->work = n ? malloc(n * sizeof(*g->work)) : NULL;
  ax_assume(!n || g->work != NULL, "oom");
  for (gc2_span* sp = g->spans; sp; sp = sp->next) {
    unavailable(g, sp);
    g->work[g->work_n++] = sp;
  }
  g->stats.collections++;
  g->stats.live_bytes = tr.live_bytes;
  g->budget =
      g->stats.live_bytes > g->threshold ? g->stats.live_bytes : g->threshold;
  g->allocated_since = 0;
  __atomic_store_n(&g->requested, false, __ATOMIC_RELEASE);
  while (g->work_n)
    sweep_span(s, g->work[--g->work_n]);
  free(g->work);
  g->work = NULL;
  g->sweeping = false;
  g->stopped = false;
  return true;
#else
  bool trace = gc2_trace_enabled();
  bool diag = ax_diag_enabled();
  uint64_t t0 = (trace || diag) ? gc2_mono_ns() : 0;

  /* Claim the right to initiate a collection cycle before stopping the world.
   * Non-forced polls never stall behind an active concurrent mark/sweep. */
  for (;;) {
    if (force)
      pl_store_gc_wait(s);
    pthread_mutex_lock(&g->mu);
    if (!g->collecting && !__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) &&
        !g->sweeping) {
      g->collecting = true;
      pthread_mutex_unlock(&g->mu);
      break;
    }
    if (!force) {
      pthread_mutex_unlock(&g->mu);
      return false;
    }
    while (g->collecting || __atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) ||
           g->sweeping)
      pthread_cond_wait(&g->cv, &g->mu);
    pthread_mutex_unlock(&g->mu);
  }

  pthread_mutex_lock(&g->world_mu);
retry:
  while (g->stopped)
    pthread_cond_wait(&g->world_cv, &g->world_mu);
  if (!force && !__atomic_load_n(&g->requested, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&g->world_mu);
    pthread_mutex_lock(&g->mu);
    g->collecting = false;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->mu);
    return false;
  }
  if (g->blocking) {
    if (force) {
      pthread_cond_wait(&g->world_cv, &g->world_mu);
      goto retry;
    }
    pthread_mutex_unlock(&g->world_mu);
    pthread_mutex_lock(&g->mu);
    g->collecting = false;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->mu);
    return false;
  }
  g->stopped = true;
  while (g->active && !g->blocking)
    pthread_cond_wait(&g->world_cv, &g->world_mu);
  if (g->blocking) {
    g->stopped = false;
    pthread_cond_broadcast(&g->world_cv);
    if (force)
      goto retry;
    pthread_mutex_unlock(&g->world_mu);
    pthread_mutex_lock(&g->mu);
    g->collecting = false;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->mu);
    return false;
  }
  pthread_mutex_unlock(&g->world_mu);
  uint64_t t_p1_0 = (trace || diag) ? gc2_mono_ns() : 0;

  /* No mutator can own save_mu/mu now. Follow the store's lock order. */
  pl_store_save_lock(s);
  pl_store_lock(s);
  pthread_mutex_lock(&g->mu);
  g->cycle_trace = trace || diag;
  g->cycle_force = force;
  g->cycle_t0_ns = t0;
  g->cycle_stop1_ns = (trace || diag) ? (t_p1_0 - t0) : 0;
  g->cycle_alloc_before = g->allocated_since;
  g->cycle_budget_before = g->budget;
  g->cycle_ext_before = g->stats.external_bytes;

  bool exact_old =
      force || g->stats.allocated_bytes >= (g->stats.capacity_bytes >> 2);
  mark_pause1(s, exact_old);

  g->allocated_since = 0;
  __atomic_store_n(&g->requested, false, __ATOMIC_RELEASE);
  __atomic_store_n(&g->marking, true, __ATOMIC_RELEASE);
  g->collecting = false;
  uint64_t t_p1_1 = (trace || diag) ? gc2_mono_ns() : 0;
  g->cycle_p1_ns = (trace || diag) ? (t_p1_1 - t_p1_0) : 0;
  if (diag) {
    ax_diag_emit_at(t_p1_1, AX_DCAT_GC, AX_DK_GC2_P1, AX_DPH_COMPLETE,
                    g->cycle_p1_ns, g->cycle_stop1_ns,
                    (uint64_t)g->stats.live_bytes, force ? 1u : 0u);
  }
  pthread_cond_broadcast(&g->cv);
  pthread_mutex_unlock(&g->mu);
  pl_store_unlock(s);
  pl_store_save_unlock(s);

  pthread_mutex_lock(&g->world_mu);
  g->stopped = false;
  pthread_cond_broadcast(&g->world_cv);
  pthread_mutex_unlock(&g->world_mu);

  if (force) {
    /* Preserve pl_store_gc_collect's postcondition: mark (including Pause 2)
     * is complete and sweep is queued before returning. */
    pthread_mutex_lock(&g->mu);
    while (__atomic_load_n(&g->marking, __ATOMIC_ACQUIRE))
      pthread_cond_wait(&g->cv, &g->mu);
    pthread_mutex_unlock(&g->mu);
  }
  return true;
#endif
}

void pl_store_gc_collect(pl_store* s) {
  (void)collect(s, true);
}

bool pl_store_gc_poll(pl_store* s) {
  pl_store_gc_run_finalizers(s);
  if (!__atomic_load_n(&s->gc2->requested, __ATOMIC_ACQUIRE))
    return false;
  return collect(s, false);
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

void pl_store_gc_freeze_loaded(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_gc_wait(s);
  GC2_LOCK(&g->mu);
  while (g->collecting || __atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) ||
         g->sweeping)
    GC2_WAIT(&g->cv, &g->mu);
  while (g->spans) {
    gc2_span* sp = g->spans;
    g->spans = sp->next;
    if (g->spans)
      g->spans->prev = NULL;
    unavailable(g, sp);
    /* Any unresolved proxy in a frozen span could later be resolved to a
     * non-immortal canonical PIN; retain it as an immortal root source. */
    for (uint32_t i = 0; i < sp->count; i++) {
      if (!__atomic_load_n(&sp->slots[i].serial, __ATOMIC_RELAXED))
        continue;
      pl_cell* p = (pl_cell*)(s->lo + sp->offset + (size_t)i * sp->stride);
      if (pl_hdr_kind(p[0]) == PL_K_PIN && pl_pin_is_proxy(p) &&
          pl_pin_proxy_target(p) == 0)
        ax_arrpush(g->immortal_proxies, pl_make(PL_TAG_PIN, p));
    }
    sp->immortal = true;
    sp->prev = NULL;
    sp->next = g->immortal_spans;
    if (g->immortal_spans)
      g->immortal_spans->prev = sp;
    g->immortal_spans = sp;
  }
  g->allocated_since = 0;
  __atomic_store_n(&g->requested, false, __ATOMIC_RELEASE);
  g->budget = g->threshold;
  GC2_UNLOCK(&g->mu);
}

pl_gc2_stats pl_store_gc_stats(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  GC2_LOCK(&g->mu);
  pl_gc2_stats stats = g->stats;
  stats.sweeping =
      __atomic_load_n(&g->marking, __ATOMIC_ACQUIRE) || g->sweeping;
  GC2_UNLOCK(&g->mu);
  return stats;
}
