#include "gc2_internal.h"
#include "axsys/assume.h"
#include "axsys/buddy.h"
#include "axsys/ds.h"
#include "batch.h"
#include "store_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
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
static const size_t classes[] = {16,  32,  48,  64,   96,   128,  192, 256,
                                 384, 512, 768, 1024, 1536, 2048, 4096};
#define GC2_CLASSES (sizeof(classes) / sizeof(classes[0]))

typedef struct gc2_finalizer {
  struct gc2_finalizer* next;
  void (*drop)(void*);
  void* context;
  size_t bytes;
} gc2_finalizer;

/* A 64 KiB slab has at most 64 groups of 64 slots. Each nonfull bit
 * marks a group with free slots. Padding bits are never free. */
typedef struct gc2_group {
  uint64_t free, marked;
} gc2_group;

static uint64_t low_bits(uint32_t n) {
  return n >= 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1;
}

static uint64_t slot_bit(uint32_t i) {
  return UINT64_C(1) << (i % 64);
}

typedef struct gc2_span {
  struct gc2_span *next, *prev, *avail_next, *avail_prev;
  size_t offset, bytes, stride, klass;
  uint64_t nonfull;
  uint32_t count, used;
  uint32_t active; /* lowest set bit index of nonfull while available */
  bool available;
  /* Only slabs holding host resources need a finalizer table. */
  gc2_finalizer** finalizers;
  size_t* serial; /* valid only for allocated slots */
  gc2_group groups[];
} gc2_span;

struct pl_gc2 {
#ifndef ENKI_WASM
  pthread_cond_t cv;
  pthread_t sweeper;
  bool shutdown;
#endif
  ax_buddy buddy;
  gc2_span** pages;
  gc2_span* spans;
  gc2_span* available[GC2_CLASSES];
  gc2_span** work;
  size_t work_n;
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
  if (sp->klass == GC2_CLASSES || !sp->nonfull)
    return;
  sp->active = (uint32_t)__builtin_ctzll(sp->nonfull);
  if (sp->available)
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
    g->pages[p] = NULL;
#ifndef ENKI_WASM
  /* Discard only whole, empty extents. Never discard live slab neighbours. */
  (void)madvise(s->lo + sp->offset, sp->bytes, MADV_DONTNEED);
#endif
  ax_buddy_free(&g->buddy, sp->offset, sp->bytes);
  g->stats.span_bytes -= sp->bytes;
  free(sp->serial);
  free(sp->finalizers);
  free(sp);
}

static void queue_finalizer(struct pl_gc2* g, gc2_span* sp, uint32_t i) {
  gc2_finalizer* f = sp->finalizers[i];
  if (f) {
    f->next = g->finalizers;
    g->finalizers = f;
    sp->finalizers[i] = NULL;
  }
}

static void sweep_span(pl_store* s, gc2_span* sp) {
  struct pl_gc2* g = s->gc2;
  /* Weak indexes have already been pruned. Recover the free bits
   * directly from this epoch's marks, including previously free slots. */
  uint32_t live = 0;
  sp->nonfull = 0;
  for (uint32_t base = 0; base < sp->count; base += 64) {
    gc2_group* group = &sp->groups[base / 64];
    uint64_t free_bits = low_bits(sp->count - base) & ~group->marked;
    if (sp->finalizers) {
      uint64_t dead = free_bits & ~group->free;
      while (dead) {
        queue_finalizer(g, sp, base + (uint32_t)__builtin_ctzll(dead));
        dead &= dead - 1;
      }
    }
    live += (uint32_t)__builtin_popcountll(group->marked);
    group->marked = 0;
    group->free = free_bits;
    if (free_bits)
      sp->nonfull |= slot_bit(base / 64);
  }
  size_t reclaimed = (sp->used - live) * sp->stride;
  g->stats.allocated_bytes -= reclaimed;
  g->stats.reclaimed_bytes += reclaimed;
  sp->used = live;
  if (!live)
    span_free(s, sp);
  else
    available(g, sp);
}

/* The store mutex protects both the queue and the slab being swept. */
static void sweep_next(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  sweep_span(s, g->work[--g->work_n]);
  if (!g->work_n) {
    free(g->work);
    g->work = NULL;
  }
}

#ifndef ENKI_WASM
static void* sweep_main(void* arg) {
  pl_store* s = arg;
  struct pl_gc2* g = s->gc2;
  for (;;) {
    pl_store_lock(s);
    /* Only this thread waits on cv, always at recursion depth one. */
    while (!g->work_n && !g->shutdown)
      pthread_cond_wait(&g->cv, &s->mu);
    if (g->shutdown) {
      pl_store_unlock(s);
      return NULL;
    }
    sweep_next(s);
    pl_store_unlock(s);
  }
}
#endif

void pl_gc2_init(pl_store* s, size_t capacity) {
  struct pl_gc2* g = calloc(1, sizeof(*g));
  ax_assume(g != NULL, "oom");
  s->gc2 = g;
  ax_assume(ax_buddy_init(&g->buddy, capacity, GC2_PAGE), "gc2 buddy init");
#ifdef ENKI_WASM
  // Initialize spans on acquisition, keeping untouched capacity virtual.
  s->lo = malloc(capacity);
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
  g->threshold = g->budget = (size_t)8 << 20;
#else
  g->threshold = g->budget = (size_t)64 << 20;
  ax_assume(pthread_cond_init(&g->cv, NULL) == 0, "gc2 cond");
  ax_assume(pthread_mutex_init(&g->world_mu, NULL) == 0, "gc2 world mutex");
  ax_assume(pthread_cond_init(&g->world_cv, NULL) == 0, "gc2 world cond");
  ax_assume(pthread_create(&g->sweeper, NULL, sweep_main, s) == 0,
            "gc2 sweeper creation");
#endif
}

void pl_store_gc_run_finalizers(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_lock(s);
  gc2_finalizer* list = g->finalizers;
  g->finalizers = NULL;
  pl_store_unlock(s);
  while (list) {
    gc2_finalizer* f = list;
    list = f->next;
    f->drop(f->context);
    pl_store_lock(s);
    g->stats.external_bytes -= f->bytes;
    pl_store_unlock(s);
    free(f);
  }
}

void pl_store_gc_wait(pl_store* s) {
#ifndef ENKI_WASM
  /* Waiting on a recursively held mutex could strand the sweeper.
   * Help it finish, releasing our lock between spans for mutators. */
  pl_store_lock(s);
  while (s->gc2->work_n) {
    sweep_next(s);
    pl_store_unlock(s);
    pl_store_lock(s);
  }
  pl_store_unlock(s);
#endif
  pl_store_gc_run_finalizers(s);
}

void pl_gc2_destroy(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_gc_wait(s);
  ax_assume(!g->active && !g->stopped && !s->heaps && !ax_arrlen(g->roots),
            "gc2 teardown with live participants");
#ifndef ENKI_WASM
  pl_store_lock(s);
  g->shutdown = true;
  pthread_cond_signal(&g->cv);
  pl_store_unlock(s);
  ax_assume(pthread_join(g->sweeper, NULL) == 0, "gc2 sweeper join");
#endif
  while (g->spans) {
    gc2_span* next = g->spans->next;
    if (g->spans->finalizers)
      for (uint32_t i = 0; i < g->spans->count; i++)
        queue_finalizer(g, g->spans, i);
    g->stats.allocated_bytes -= g->spans->used * g->spans->stride;
    free(g->spans->serial);
    free(g->spans->finalizers);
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
  ax_arrfree(g->roots);
#ifndef ENKI_WASM
  pthread_cond_destroy(&g->cv);
  pthread_cond_destroy(&g->world_cv);
  pthread_mutex_destroy(&g->world_mu);
#endif
  free(g);
}

void pl_store_lock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  pl_check(pthread_mutex_lock(&s->mu) == 0, "pthread_mutex_lock");
#endif
}

void pl_store_unlock(pl_store* s) {
#ifdef ENKI_WASM
  AX_UNUSED(s);
#else
  pl_check(pthread_mutex_unlock(&s->mu) == 0, "pthread_mutex_unlock");
#endif
}

static gc2_span* acquire_span(pl_store* s, size_t klass, size_t bytes) {
  struct pl_gc2* g = s->gc2;
  gc2_span* sp = NULL;
  /* Sweep before growing/reusing a span. No new allocation is ever placed
   * in a span still on this epoch's sweep queue. */
  while (!sp && g->work_n) {
    sweep_next(s);
    sp = klass < GC2_CLASSES ? g->available[klass] : NULL;
  }
  if (!sp) {
    size_t actual;
    size_t offset =
        ax_buddy_alloc(&g->buddy, bytes < GC2_PAGE ? GC2_PAGE : bytes, &actual);
    if (offset == SIZE_MAX)
      return NULL;
#ifdef ENKI_WASM
    memset(s->lo + offset, 0, actual);
#endif
    size_t stride = klass < GC2_CLASSES ? classes[klass] : actual;
    uint32_t count = (uint32_t)(actual / stride);
    uint32_t groups = (count + 63) / 64;
    ax_assume(groups && groups <= 64, "invalid gc2 slab size");
    sp = calloc(1, sizeof(*sp) + groups * sizeof(gc2_group));
    ax_assume(sp != NULL, "oom");
    sp->offset = offset;
    sp->bytes = actual;
    sp->stride = stride;
    sp->klass = klass;
    sp->count = count;
    sp->next = g->spans;
    if (sp->next)
      sp->next->prev = sp;
    g->spans = sp;
    sp->serial = malloc(count * sizeof(*sp->serial));
    ax_assume(sp->serial != NULL, "oom");
    sp->nonfull = low_bits(groups);
    for (uint32_t k = 0; k < groups; k++)
      sp->groups[k].free = low_bits(count - k * 64);
    for (size_t p = offset / GC2_PAGE; p < (offset + actual) / GC2_PAGE; p++)
      g->pages[p] = sp;
    g->stats.span_bytes += actual;
    available(g, sp);
  }
  return sp;
}

static inline ax_always_inline pl_cell* alloc_cells(pl_store* s, size_t cells) {
  struct pl_gc2* g = s->gc2;
  if (!cells || cells > SIZE_MAX / sizeof(pl_cell))
    return NULL;
  size_t bytes = cells * sizeof(pl_cell), klass = 0;
  while (klass < GC2_CLASSES && classes[klass] < bytes)
    klass++;
  pl_store_lock(s);
  gc2_span* sp = klass < GC2_CLASSES ? g->available[klass] : NULL;
  if (ax_unlikely(!sp)) {
    sp = acquire_span(s, klass, bytes);
    if (!sp) {
      pl_store_unlock(s);
      return NULL;
    }
  }
  pl_check(sp->nonfull, "gc2 full slab in allocation list");
  uint32_t k = sp->active;
  gc2_group* group = &sp->groups[k];
  uint32_t i = k * 64 + (uint32_t)__builtin_ctzll(group->free);
  group->free &= group->free - 1;
  if (!group->free) {
    sp->nonfull &= sp->nonfull - 1;
    if (!sp->nonfull)
      unavailable(g, sp);
    else
      sp->active = (uint32_t)__builtin_ctzll(sp->nonfull);
  }
  pl_check(g->serial < SIZE_MAX, "gc2 allocation serial overflow");
  sp->serial[i] = ++g->serial;
  const size_t stride = sp->stride;
  sp->used++;
  g->stats.allocated_bytes += stride;
  g->allocated_since = stride > SIZE_MAX - g->allocated_since
                           ? SIZE_MAX
                           : g->allocated_since + stride;
  if (g->threshold && g->allocated_since >= g->budget)
    __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
  pl_cell* out = (pl_cell*)(s->lo + sp->offset + i * stride);
  pl_store_unlock(s);
  return out;
}

pl_cell* pl_gc2_alloc(pl_store* s, size_t cells) {
  return alloc_cells(s, cells);
}

pl_cell* pl_store_alloc(pl_store* s, size_t cells) {
  pl_cell* p = alloc_cells(s, cells);
  pl_check(p != NULL, "gc2 exhausted (request collection at a safe boundary)");
  return p;
}

size_t pl_gc2_checkpoint(pl_store* s) {
  pl_store_lock(s);
  size_t serial = s->gc2->serial;
  pl_store_unlock(s);
  return serial;
}

void pl_gc2_rollback(pl_store* s, size_t checkpoint) {
  struct pl_gc2* g = s->gc2;
  pl_store_lock(s);
  ax_assume(checkpoint <= g->serial, "invalid gc2 checkpoint");
  /* Load transactions retain store.mu throughout. Other allocations take
   * that same lock; post-checkpoint objects are unpublished and swept/fresh. */
  for (gc2_span* sp = g->spans; sp;) {
    gc2_span* next = sp->next;
    bool changed = false;
    for (uint32_t i = 0; i < sp->count; i++) {
      gc2_group* group = &sp->groups[i / 64];
      uint64_t bit = slot_bit(i);
      if (!(group->free & bit) && sp->serial[i] > checkpoint) {
        if (sp->finalizers)
          queue_finalizer(g, sp, i);
        group->free |= bit;
        group->marked &= ~bit;
        sp->nonfull |= slot_bit(i / 64);
        sp->used--;
        g->stats.allocated_bytes -= sp->stride;
        changed = true;
      }
    }
    if (changed) {
      if (!sp->used)
        span_free(s, sp);
      else
        available(g, sp);
    }
    sp = next;
  }
  g->serial = checkpoint;
  pl_store_unlock(s);
}

static inline ax_always_inline gc2_span* find_slot(pl_store* s, pl_val v,
                                                   uint32_t* index) {
  uintptr_t addr = pl_addr(v);
  if (addr < (uintptr_t)s->lo || addr >= (uintptr_t)s->hi)
    return NULL;
  size_t offset = addr - (uintptr_t)s->lo;
  gc2_span* sp = s->gc2->pages[offset / GC2_PAGE];
  if (!sp)
    return NULL;
  size_t delta = offset - sp->offset;
  if (delta % sp->stride || delta / sp->stride >= sp->count)
    return NULL;
  uint32_t i = (uint32_t)(delta / sp->stride);
  if (sp->groups[i / 64].free & slot_bit(i))
    return NULL;
  *index = i;
  return sp;
}

bool pl_gc2_live(pl_store* s, pl_val v) {
  if (pl_is_nat63(v))
    return true;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return true;
  uint32_t i;
  gc2_span* sp = find_slot(s, v, &i);
  return sp && (sp->groups[i / 64].marked & slot_bit(i));
}

typedef struct gc2_seen {
  uintptr_t key;
  bool value;
} gc2_seen;
typedef struct gc2_range {
  uintptr_t lo, hi;
} gc2_range;
typedef struct gc2_trace {
  pl_store* store;
  pl_val* todo;
  gc2_seen* seen;
  gc2_seen* codes;
  gc2_range* heaps;
  size_t nheaps;
} gc2_trace;

static int range_cmp(const void* a, const void* b) {
  uintptr_t x = ((const gc2_range*)a)->lo, y = ((const gc2_range*)b)->lo;
  return x < y ? -1 : x > y;
}

static uintptr_t heap_end(gc2_trace* tr, uintptr_t addr) {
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

static size_t mark_actor(gc2_trace* tr, uintptr_t addr) {
  uintptr_t end = heap_end(tr, addr);
  pl_check(!(addr & 7) && end, "gc2 unregistered heap root");
  if (ax_hmgeti(tr->seen, addr) >= 0)
    return 0;
  ax_hmput(tr->seen, addr, true);
  return end - addr;
}

/* Return true only if this visit discovers an object to scan. */
static inline ax_always_inline bool trace_mark(gc2_trace* tr, pl_val v,
                                               bool shared) {
  if (pl_is_nat63(v))
    return false;
  pl_store* s = tr->store;
  uintptr_t addr = pl_addr(v);
  if (addr >= s->native_lo && addr < s->native_hi)
    return false;
  size_t available_bytes;
  if (addr >= (uintptr_t)s->lo && addr < (uintptr_t)s->hi) {
    uint32_t i;
    gc2_span* sp = find_slot(s, v, &i);
    pl_check(sp != NULL, "gc2 root points at a freed/non-object address");
    uint64_t bit = slot_bit(i);
    gc2_group* group = &sp->groups[i / 64];
    if (group->marked & bit)
      return false;
    group->marked |= bit;
    s->gc2->stats.live_bytes += sp->stride;
    available_bytes = sp->stride;
  } else {
    pl_check(!shared, "gc2 object references an actor heap");
    available_bytes = mark_actor(tr, addr);
    if (!available_bytes)
      return false;
  }
  /* The world stays stopped from validation through queue drain. */
  uint32_t cells = pl_hdr_cells(pl_ptr(v)[0]);
  pl_check(cells && cells <= available_bytes / sizeof(pl_cell),
           "invalid object size during gc2");
  return true;
}

static void trace_edge(gc2_trace* tr, pl_val v, bool shared) {
  if (trace_mark(tr, v, shared))
    ax_arrpush(tr->todo, v);
}

static void trace_visit(pl_val* slot, void* ctx) {
  trace_edge(ctx, *slot, false);
}

void pl_gc2_set_finalizer(pl_store* s, pl_val v, void (*drop)(void*),
                          void* context) {
  gc2_finalizer* f = calloc(1, sizeof(*f));
  ax_assume(f && drop, "invalid finalizer");
  f->drop = drop;
  f->context = context;
  pl_store_lock(s);
  uint32_t i;
  gc2_span* sp = find_slot(s, v, &i);
  ax_assume(sp, "invalid resource allocation");
  if (!sp->finalizers) {
    sp->finalizers = calloc(sp->count, sizeof(*sp->finalizers));
    ax_assume(sp->finalizers, "oom");
  }
  ax_assume(!sp->finalizers[i], "duplicate resource allocation");
  sp->finalizers[i] = f;
  pl_store_unlock(s);
}

void pl_store_gc_charge(pl_store* s, pl_val v, size_t bytes) {
  struct pl_gc2* g = s->gc2;
  pl_store_lock(s);
  uint32_t i;
  gc2_span* sp = find_slot(s, v, &i);
  ax_assume(sp && sp->finalizers, "charge without resource");
  gc2_finalizer* f = sp->finalizers[i];
  ax_assume(f, "charge without resource");
  size_t old = f->bytes;
  ax_assume(bytes <= SIZE_MAX - (g->stats.external_bytes - old),
            "foreign memory overflow");
  g->stats.external_bytes = g->stats.external_bytes - old + bytes;
  f->bytes = bytes;
  if (bytes > old) {
    size_t delta = bytes - old;
    g->allocated_since = delta > SIZE_MAX - g->allocated_since
                             ? SIZE_MAX
                             : g->allocated_since + delta;
    if (g->threshold && g->allocated_since >= g->budget)
      __atomic_store_n(&g->requested, true, __ATOMIC_RELEASE);
  }
  pl_store_unlock(s);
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

static void trace_drain(gc2_trace* tr) {
  while (ax_arrlen(tr->todo)) {
    pl_val v = ax_arrpop(tr->todo);
  descend:
    pl_cell* p = pl_ptr(v);
    bool shared = pl_store_owns(tr->store, v);
    uint32_t cells = pl_hdr_cells(p[0]);
    uint32_t first = 0, count = 0;
    switch (pl_hdr_kind(p[0])) {
    case PL_K_NAT:
    case PL_K_WORMHOLE: /* host type and payload bytes are opaque */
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
    /* Following the last child directly preserves LIFO order. */
    if (count) {
      for (uint32_t i = 0; i + 1 < count; i++)
        trace_edge(tr, (pl_val)p[first + i], shared);
      v = (pl_val)p[first + count - 1];
      if (trace_mark(tr, v, shared))
        goto descend;
    }
  }
}

static void mark_world(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  gc2_trace tr = {.store = s};
  g->stats.live_bytes = 0;
  for (pl_heap* h = s->heaps; h; h = h->gc2_next)
    ax_arrpush(tr.heaps, ((gc2_range){(uintptr_t)h->from, (uintptr_t)h->free}));
  tr.nheaps = (size_t)ax_arrlen(tr.heaps);
  if (tr.nheaps)
    qsort(tr.heaps, tr.nheaps, sizeof(*tr.heaps), range_cmp);
  for (pl_heap* h = s->heaps; h; h = h->gc2_next) {
#ifndef NDEBUG
    ax_assume(h->forbid_depth == 0, "gc2 inside a no-collect window");
#endif
    for (size_t i = 0; i < h->nroots; i++)
      h->roots[i].fn(trace_visit, &tr, h->roots[i].ctx);
    for (pl_thread* t = h->threads; t; t = t->gc2_next) {
      /* Identity cache entries are weak; address reuse must not hit them. */
      memset(t->op_memo, 0, sizeof(t->op_memo));
      for (size_t i = 0; i < t->fsp; i++)
        if (t->fstack[i].kind == PL_F_EXEC || t->fstack[i].kind == PL_F_EXECV)
          trace_code(&tr, t->fstack[i].code);
    }
  }
  for (ptrdiff_t i = 0; i < ax_arrlen(g->roots); i++)
    g->roots[i].fn(trace_visit, &tr, g->roots[i].ctx);
  pl_store_gc_roots(s, trace_visit, trace_code_root, &tr);
  trace_drain(&tr);
  pl_store_gc_weak(s);
  ax_arrfree(tr.heaps);
  ax_arrfree(tr.todo);
  ax_hmfree(tr.seen);
  ax_hmfree(tr.codes);
}

void pl_store_gc_request(pl_store* s) {
  __atomic_store_n(&s->gc2->requested, true, __ATOMIC_RELEASE);
}

static bool collect(pl_store* s, bool force) {
  struct pl_gc2* g = s->gc2;
  ax_assume(scope_for(s) == NULL, "gc2 collection inside a mutator scope");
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
  g->stopped = true;
#ifndef ENKI_WASM
  while (g->active && !g->blocking)
    pthread_cond_wait(&g->world_cv, &g->world_mu);
  if (g->blocking) {
    g->stopped = false;
    pthread_cond_broadcast(&g->world_cv);
    if (force)
      goto retry;
    pthread_mutex_unlock(&g->world_mu);
    return false;
  }
#endif
  GC2_UNLOCK(&g->world_mu);
  pl_store_gc_wait(s);
  /* No mutator can own save_mu/mu now. Follow the store's lock order. */
  pl_store_save_lock(s);
  pl_store_lock(s);
  mark_world(s);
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
  g->allocated_since = 0;
  g->budget =
      g->stats.live_bytes > g->threshold ? g->stats.live_bytes : g->threshold;
  __atomic_store_n(&g->requested, false, __ATOMIC_RELEASE);
#ifdef ENKI_WASM
  while (g->work_n)
    sweep_next(s);
#else
  if (g->work_n)
    pthread_cond_signal(&g->cv);
#endif
  pl_store_unlock(s);
  pl_store_save_unlock(s);
  GC2_LOCK(&g->world_mu);
  g->stopped = false;
  GC2_BROADCAST(&g->world_cv);
  GC2_UNLOCK(&g->world_mu);
  return true;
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
  pl_store_lock(s);
  g->threshold = bytes;
  g->budget = bytes > g->stats.live_bytes ? bytes : g->stats.live_bytes;
  if (bytes && g->allocated_since >= g->budget)
    pl_store_gc_request(s);
  pl_store_unlock(s);
}

pl_gc2_stats pl_store_gc_stats(pl_store* s) {
  struct pl_gc2* g = s->gc2;
  pl_store_lock(s);
  pl_gc2_stats stats = g->stats;
  stats.sweeping = g->work_n != 0;
  pl_store_unlock(s);
  return stats;
}
