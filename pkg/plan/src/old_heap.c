#include "old_heap.h"

#ifdef ENKI_WASM
#include "axsys/assume.h"

struct pl_old_heap* pl_old_new(pl_heap* h) {
  (void)h;
  return NULL;
}
void pl_old_free(pl_heap* h) {
  (void)h;
}
void pl_old_lock(struct pl_old_heap* old) {
  (void)old;
}
void pl_old_unlock(struct pl_old_heap* old) {
  (void)old;
}
pl_cell* pl_old_alloc_locked(struct pl_old_heap* old, size_t cells,
                             old_span** out_span) {
  (void)old;
  (void)cells;
  (void)out_span;
  ax_abort("pl_old_alloc_locked on WASM");
}
void pl_old_span_mark_store_ref(old_span* sp) {
  (void)sp;
}
void pl_old_clear_rem_bit(struct pl_old_heap* old, pl_cell* p) {
  (void)old;
  (void)p;
}
bool pl_old_is_marked(struct pl_old_heap* old, pl_val v) {
  (void)old;
  (void)v;
  return false;
}
bool pl_old_owns_addr(const struct pl_old_heap* old, uintptr_t addr) {
  (void)old;
  (void)addr;
  return false;
}
size_t pl_old_live_bytes(const struct pl_old_heap* old) {
  (void)old;
  return 0;
}
size_t pl_old_allocated_bytes(const struct pl_old_heap* old) {
  (void)old;
  return 0;
}
pl_old_promo_item** pl_old_promo_buf(struct pl_old_heap* old) {
  (void)old;
  ax_abort("pl_old_promo_buf on WASM");
}
void pl_old_maybe_step_major(pl_thread* t, pl_heap* h, bool force_sync) {
  (void)t;
  (void)h;
  (void)force_sync;
}
void pl_old_request_gc(struct pl_old_heap* old) {
  (void)old;
}
void pl_old_gc2_scan_store_refs(struct pl_old_heap* old, pl_store* s,
                                pl_root_visit visit, void* ctx) {
  (void)old;
  (void)s;
  (void)visit;
  (void)ctx;
}
void pl_old_gc2_exact_begin(struct pl_old_heap* old) {
  (void)old;
}
bool pl_old_gc2_exact_mark(struct pl_old_heap* old, uintptr_t addr) {
  (void)old;
  (void)addr;
  return false;
}
void pl_old_gc2_exact_end(struct pl_old_heap* old) {
  (void)old;
}
void pl_old_barrier_thunk_update(pl_heap* h, pl_cell* p, pl_kind old_kind,
                                 pl_val result) {
  (void)h;
  (void)p;
  (void)old_kind;
  (void)result;
}
void pl_old_barrier_thke_update(pl_heap* h, pl_cell* p, pl_val result) {
  (void)h;
  (void)p;
  (void)result;
}
void pl_old_barrier_edge(pl_heap* h, pl_cell* p, pl_val old_v, pl_val new_v) {
  (void)h;
  (void)p;
  (void)old_v;
  (void)new_v;
}
void pl_old_mark_store_ref(pl_heap* h, const pl_cell* p) {
  (void)h;
  (void)p;
}
#else

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "axsys/assume.h"
#include "axsys/buddy.h"
#include "axsys/ds.h"

#define OLD_PAGE ((size_t)65536)
#define OLD_NONE UINT32_MAX

#if defined(__APPLE__) && TARGET_OS_IPHONE
#define OLD_VA_CAP_DEFAULT ((size_t)256 << 20)
#define OLD_VA_CAP_MIN     ((size_t)64 << 20)
#else
#define OLD_VA_CAP_DEFAULT ((size_t)4 << 30)
#define OLD_VA_CAP_MIN     ((size_t)128 << 20)
#endif

#define OLD_MIN_BUDGET ((size_t)32 << 20)

typedef struct old_class_meta {
  size_t stride;
  uint8_t shift;
  bool div3;
} old_class_meta;

static const old_class_meta old_classes[] = {
    {16, 4, false},  {32, 5, false},    {48, 4, true},     {64, 6, false},
    {96, 5, true},   {128, 7, false},   {192, 6, true},    {256, 8, false},
    {384, 7, true},  {512, 9, false},   {768, 8, true},    {1024, 10, false},
    {1536, 9, true}, {2048, 11, false}, {4096, 12, false},
};
#define OLD_CLASSES    (sizeof(old_classes) / sizeof(old_classes[0]))

struct old_span {
  struct old_span *next, *prev, *avail_next, *avail_prev, *sweep_next;
  size_t offset, bytes, stride, klass;
  uint32_t count, used, bump, free_head, mark_words;
  uint8_t shift;
  bool div3;
  bool available;
  bool has_store_ref;
  uint64_t* alloc_bits; /* 1 bit/slot: live allocation */
  uint64_t* mark_bits;  /* 1 bit/slot: atomic concurrent mark bitmap */
  uint64_t* rem_bits;   /* 1 bit/slot: currently in h->remset */
  uint64_t* gc2_bits;   /* temporary bitmap allocated only during exact GC2 */
};

struct pl_old_heap {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t worker;
  bool shutdown;
  bool marking;      /* atomic: concurrent SATB marking active */
  bool mark_ready;   /* atomic: worker finished mark_todo; ready for Pause 2 */
  bool sweeping;     /* concurrent bitmask sweep active */
  bool gc_requested; /* atomic: external nudge (e.g. from GC2) */

  uint8_t* lo;
  size_t cap;
  ax_buddy buddy;
  old_span** pages;
  old_span* spans;
  old_span* available[OLD_CLASSES];
  old_span* sweep_head[OLD_CLASSES + 1];
  size_t sweep_pending;

  /* Accounting (protected by mu; allocated_bytes & live_bytes are updated and
   * read atomically so actor threads can inspect them lock-free). */
  size_t allocated_bytes;
  size_t live_bytes;
  size_t span_bytes;
  size_t allocated_since;
  size_t budget;
  uint64_t collections;

  /* Concurrent mark state: mark_todo owned by worker while marking &&
   * !mark_ready; satb_buf owned EXCLUSIVELY by the actor thread (zero-lock
   * write barrier!). */
  pl_val* mark_todo;
  pl_val* satb_buf;
  size_t mark_live;
  size_t mark_alloc_live;

  /* Reusable minor-GC promotion worklist (actor thread only). */
  pl_old_promo_item* promo_buf;

  /* Trace timing */
  uint64_t cycle_p1_ns;
  uint64_t cycle_conc_ns;
};

static int old_trace_level(void) {
  static int level = -1;
  int v = __atomic_load_n(&level, __ATOMIC_RELAXED);
  if (v < 0) {
    const char* s = getenv("PL_GC_TRACE");
    v = (s && s[0] && s[0] != '0') ? atoi(s) : 0;
    __atomic_store_n(&level, v, __ATOMIC_RELAXED);
  }
  return v;
}

static uint64_t old_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline bool old_bit_test(const uint64_t* bits, uint32_t i) {
  return (__atomic_load_n(&bits[i >> 6], __ATOMIC_RELAXED) &
          (1ULL << (i & 63))) != 0;
}

static inline bool old_bit_set_atomic(uint64_t* bits, uint32_t i) {
  uint64_t bit = 1ULL << (i & 63);
  return (__atomic_fetch_or(&bits[i >> 6], bit, __ATOMIC_RELAXED) & bit) == 0;
}

static inline void old_bit_set_release(uint64_t* bits, uint32_t i) {
  uint64_t bit = 1ULL << (i & 63);
  (void)__atomic_fetch_or(&bits[i >> 6], bit, __ATOMIC_RELEASE);
}

static inline void old_bit_clear_relaxed(uint64_t* bits, uint32_t i) {
  uint64_t bit = 1ULL << (i & 63);
  (void)__atomic_fetch_and(&bits[i >> 6], ~bit, __ATOMIC_RELAXED);
}

static inline uint8_t* old_slot_ptr(const struct pl_old_heap* old,
                                    const old_span* sp, uint32_t i) {
  return old->lo + sp->offset + (size_t)i * sp->stride;
}

static inline bool old_find_slot(const struct pl_old_heap* old, uintptr_t addr,
                                 old_span** span_out, uint32_t* idx_out) {
  size_t offset = (addr & PL_ADDR_MASK) - (uintptr_t)old->lo;
  if (ax_unlikely(offset >= old->cap))
    return false;
  old_span* sp =
      __atomic_load_n(&old->pages[offset / OLD_PAGE], __ATOMIC_ACQUIRE);
  if (ax_unlikely(!sp))
    return false;
  size_t rel = offset - sp->offset;
  uint32_t idx;
  if (ax_likely(sp->klass < OLD_CLASSES)) {
    size_t mask = ((size_t)1 << sp->shift) - 1;
    if (ax_unlikely((rel & mask) != 0))
      return false;
    uint32_t u = (uint32_t)(rel >> sp->shift);
    if (sp->div3) {
      idx = (uint32_t)(((uint64_t)u * 0xAAAAAAABULL) >> 33);
      if (ax_unlikely(idx * 3u != u))
        return false;
    } else {
      idx = u;
    }
    if (ax_unlikely(idx >= sp->count))
      return false;
  } else {
    if (ax_unlikely(rel != 0))
      return false;
    idx = 0;
  }
  if (!(__atomic_load_n(&sp->alloc_bits[idx >> 6], __ATOMIC_ACQUIRE) &
        (1ULL << (idx & 63))))
    return false;
  if (span_out)
    *span_out = sp;
  if (idx_out)
    *idx_out = idx;
  return true;
}

static void old_unavailable(struct pl_old_heap* old, old_span* sp) {
  if (!sp->available)
    return;
  if (sp->avail_prev)
    sp->avail_prev->avail_next = sp->avail_next;
  else
    old->available[sp->klass] = sp->avail_next;
  if (sp->avail_next)
    sp->avail_next->avail_prev = sp->avail_prev;
  sp->avail_next = sp->avail_prev = NULL;
  sp->available = false;
}

static void old_available(struct pl_old_heap* old, old_span* sp) {
  if (sp->klass == OLD_CLASSES || sp->available ||
      (sp->free_head == OLD_NONE && sp->bump >= sp->count))
    return;
  sp->avail_prev = NULL;
  sp->avail_next = old->available[sp->klass];
  if (sp->avail_next)
    sp->avail_next->avail_prev = sp;
  old->available[sp->klass] = sp;
  sp->available = true;
}

static void old_span_free(struct pl_old_heap* old, old_span* sp) {
  old_unavailable(old, sp);
  if (sp->prev)
    sp->prev->next = sp->next;
  else
    old->spans = sp->next;
  if (sp->next)
    sp->next->prev = sp->prev;
  for (size_t p = sp->offset / OLD_PAGE;
       p < (sp->offset + sp->bytes) / OLD_PAGE; p++)
    __atomic_store_n(&old->pages[p], (old_span*)NULL, __ATOMIC_RELEASE);
  (void)madvise(old->lo + sp->offset, sp->bytes, MADV_DONTNEED);
  ax_buddy_free(&old->buddy, sp->offset, sp->bytes);
  old->span_bytes -= sp->bytes;
  free(sp->gc2_bits);
  free(sp);
}

static void old_sweep_span(struct pl_old_heap* old, old_span* sp) {
  uint32_t max_words = (sp->bump + 63u) >> 6;
  for (uint32_t w = 0; w < max_words; w++) {
    uint64_t alloc = __atomic_load_n(&sp->alloc_bits[w], __ATOMIC_RELAXED);
    uint64_t mark = __atomic_load_n(&sp->mark_bits[w], __ATOMIC_RELAXED);
    uint64_t dead = alloc & ~mark;
    if (!dead)
      continue;
    __atomic_store_n(&sp->alloc_bits[w], alloc & ~dead, __ATOMIC_RELEASE);
    __atomic_fetch_and(&sp->rem_bits[w], ~dead, __ATOMIC_RELAXED);
    uint32_t freed = 0;
    uint64_t tmp = dead;
    while (tmp) {
      unsigned bit = (unsigned)__builtin_ctzll(tmp);
      tmp &= tmp - 1;
      uint32_t idx = (w << 6) + bit;
      uint32_t* link = (uint32_t*)old_slot_ptr(old, sp, idx);
      *link = sp->free_head;
      sp->free_head = idx;
      freed++;
    }
    sp->used -= freed;
    __atomic_fetch_sub(&old->allocated_bytes, (size_t)freed * sp->stride,
                       __ATOMIC_RELAXED);
  }
  if (!sp->used)
    old_span_free(old, sp);
  else
    old_available(old, sp);
}

static inline void old_trace_val(struct pl_old_heap* old, pl_val v) {
  if (pl_is_nat63(v))
    return;
  uintptr_t addr = pl_addr(v);
  if (addr - (uintptr_t)old->lo >= old->cap)
    return;
  old_span* sp = NULL;
  uint32_t idx = 0;
  if (!old_find_slot(old, addr, &sp, &idx))
    return;
  if (!old_bit_set_atomic(sp->mark_bits, idx))
    return;
  old->mark_live += sp->stride;
  ax_arrpush(old->mark_todo, v);
}

static void old_trace_drain(struct pl_old_heap* old) {
  while (ax_arrlen(old->mark_todo)) {
    pl_val v = ax_arrpop(old->mark_todo);
    pl_cell* p = pl_ptr(v);
    pl_cell hdr = __atomic_load_n(&p[0], __ATOMIC_ACQUIRE);
    uint32_t cells = pl_hdr_cells(hdr);
    uint32_t first = 0, count = 0;
    switch (pl_hdr_kind(hdr)) {
    case PL_K_NAT:
    case PL_K_WORMHOLE:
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
    case PL_K_PIN: {
      /* Always trace p[5] if non-zero (even if concurrently resolved by
       * pl_pin_set_target, which does not have pl_heap* for an SATB barrier).
       * Use the already-loaded atomic hdr instead of non-atomic
       * pl_pin_is_proxy.
       */
      if (pl_hdr_flags(hdr) & PL_F_PIN_PROXY) {
        pl_val body = (pl_val)__atomic_load_n(&p[5], __ATOMIC_RELAXED);
        if (body != 0)
          old_trace_val(old, body);
      }
      break;
    }
    default:
      ax_abort("old_trace_drain: bad kind %d", (int)pl_hdr_kind(hdr));
    }
    for (uint32_t i = 0; i < count; i++) {
      pl_val edge = (pl_val)__atomic_load_n(&p[first + i], __ATOMIC_RELAXED);
      old_trace_val(old, edge);
    }
  }
}

static void* old_worker_main(void* arg) {
  struct pl_old_heap* old = arg;
  pthread_mutex_lock(&old->mu);
  for (;;) {
    while (!old->shutdown &&
           !(__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE)) &&
           !old->sweeping)
      pthread_cond_wait(&old->cv, &old->mu);
    if (old->shutdown)
      break;
    if (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE)) {
      pthread_mutex_unlock(&old->mu);
      uint64_t t0 = old_trace_level() ? old_mono_ns() : 0;
      old_trace_drain(old);
      uint64_t t1 = old_trace_level() ? old_mono_ns() : 0;
      pthread_mutex_lock(&old->mu);
      old->cycle_conc_ns = t1 - t0;
      __atomic_store_n(&old->mark_ready, true, __ATOMIC_RELEASE);
      pthread_cond_broadcast(&old->cv);
    }
    if (old->sweeping) {
      while (old->sweep_pending && !old->shutdown) {
        old_span* sp = NULL;
        for (size_t k = 0; k <= OLD_CLASSES; k++) {
          if (old->sweep_head[k]) {
            sp = old->sweep_head[k];
            old->sweep_head[k] = sp->sweep_next;
            sp->sweep_next = NULL;
            old->sweep_pending--;
            break;
          }
        }
        if (!sp)
          break;
        old_sweep_span(old, sp);
        /* Release between 64 KiB spans so minor GC promotion / GC2 Pause 1
         * acquires old->mu in microseconds. */
        pthread_mutex_unlock(&old->mu);
        pthread_mutex_lock(&old->mu);
      }
      if (old->sweep_pending == 0) {
        old->sweeping = false;
        pthread_cond_broadcast(&old->cv);
      }
    }
  }
  pthread_mutex_unlock(&old->mu);
  return NULL;
}

struct pl_old_heap* pl_old_new(pl_heap* h) {
  struct pl_old_heap* old = calloc(1, sizeof(*old));
  ax_assume(old != NULL, "oom");
  size_t cap = OLD_VA_CAP_DEFAULT;
  for (;;) {
    old->lo = mmap(NULL, cap, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (old->lo != MAP_FAILED)
      break;
    if (cap <= OLD_VA_CAP_MIN)
      break;
    cap >>= 1;
  }
  ax_assume(old->lo != MAP_FAILED,
            "old_heap address reservation of %zu bytes failed: %s", cap,
            strerror(errno));
  ax_assume(((uintptr_t)old->lo & 7u) == 0, "old_heap not 8-aligned");
  ax_assume((((uintptr_t)old->lo + cap) & ~PL_ADDR_MASK) == 0,
            "old_heap address exceeds 56 bits");
  old->cap = cap;
  ax_assume(ax_buddy_init(&old->buddy, cap, OLD_PAGE), "old_heap buddy init");
  old->pages = calloc(cap / OLD_PAGE, sizeof(*old->pages));
  ax_assume(old->pages != NULL, "oom");
  old->budget = OLD_MIN_BUDGET;
  ax_assume(pthread_mutex_init(&old->mu, NULL) == 0, "old_heap mutex");
  ax_assume(pthread_cond_init(&old->cv, NULL) == 0, "old_heap cond");
  ax_assume(pthread_create(&old->worker, NULL, old_worker_main, old) == 0,
            "old_heap worker creation");
  h->old = old;
  h->old_lo = (uintptr_t)old->lo;
  h->old_cap = cap;
  return old;
}

void pl_old_free(pl_heap* h) {
  struct pl_old_heap* old = h->old;
  if (!old)
    return;
  pthread_mutex_lock(&old->mu);
  old->shutdown = true;
  pthread_cond_broadcast(&old->cv);
  pthread_mutex_unlock(&old->mu);
  ax_assume(pthread_join(old->worker, NULL) == 0, "old_heap worker join");
  while (old->spans) {
    old_span* next = old->spans->next;
    free(old->spans->gc2_bits);
    free(old->spans);
    old->spans = next;
  }
  (void)munmap(old->lo, old->cap);
  ax_buddy_destroy(&old->buddy);
  free(old->pages);
  ax_arrfree(old->mark_todo);
  ax_arrfree(old->satb_buf);
  ax_arrfree(old->promo_buf);
  pthread_cond_destroy(&old->cv);
  pthread_mutex_destroy(&old->mu);
  free(old);
  h->old = NULL;
  h->old_lo = 0;
  h->old_cap = 0;
}

void pl_old_lock(struct pl_old_heap* old) {
  pthread_mutex_lock(&old->mu);
}

void pl_old_unlock(struct pl_old_heap* old) {
  pthread_mutex_unlock(&old->mu);
}

pl_cell* pl_old_alloc_locked(struct pl_old_heap* old, size_t cells,
                             old_span** out_span) {
  ax_assume(cells > 0 && cells <= SIZE_MAX / sizeof(pl_cell),
            "invalid old_heap allocation size");
  size_t bytes = cells * sizeof(pl_cell);
  size_t klass = 0;
  while (klass < OLD_CLASSES && old_classes[klass].stride < bytes)
    klass++;
  old_span* sp = klass < OLD_CLASSES ? old->available[klass] : NULL;
  /* Bounded same-class sweep assist so allocation reuses freed slots quickly
   * without ever stalling on unrelated size classes. */
  unsigned assisted = 0;
  while (!sp && klass < OLD_CLASSES && old->sweep_head[klass] && assisted < 4) {
    old_span* cand = old->sweep_head[klass];
    old->sweep_head[klass] = cand->sweep_next;
    cand->sweep_next = NULL;
    old->sweep_pending--;
    old_sweep_span(old, cand);
    sp = old->available[klass];
    assisted++;
  }
  if (!sp) {
    size_t req = bytes < OLD_PAGE ? OLD_PAGE : bytes;
    size_t actual = 0;
    size_t offset = ax_buddy_alloc(&old->buddy, req, &actual);
    if (offset == SIZE_MAX && old->sweep_pending > 0) {
      /* Drain all remaining lazy sweep queues across every size class to
       * reclaim dead spans back into the buddy before giving up. */
      for (size_t k = 0; k <= OLD_CLASSES; k++) {
        while (old->sweep_head[k]) {
          old_span* cand = old->sweep_head[k];
          old->sweep_head[k] = cand->sweep_next;
          cand->sweep_next = NULL;
          old->sweep_pending--;
          old_sweep_span(old, cand);
        }
      }
      sp = klass < OLD_CLASSES ? old->available[klass] : NULL;
      if (!sp)
        offset = ax_buddy_alloc(&old->buddy, req, &actual);
    }
    if (!sp) {
      ax_assume(offset != SIZE_MAX,
                "old_heap buddy out of address space (%zu B)", bytes);
      size_t stride = klass < OLD_CLASSES ? old_classes[klass].stride : actual;
      uint32_t count = (uint32_t)(actual / stride);
      uint32_t mark_words = (count + 63u) >> 6;
      size_t hdr_bytes = (sizeof(*sp) + 7u) & ~(size_t)7u;
      size_t bmp_bytes = (size_t)mark_words * sizeof(uint64_t);
      sp = calloc(1, hdr_bytes + 3u * bmp_bytes);
      ax_assume(sp != NULL, "oom");
      sp->offset = offset;
      sp->bytes = actual;
      sp->stride = stride;
      sp->klass = klass;
      sp->count = count;
      sp->free_head = OLD_NONE;
      sp->mark_words = mark_words;
      if (klass < OLD_CLASSES) {
        sp->shift = old_classes[klass].shift;
        sp->div3 = old_classes[klass].div3;
      }
      uint8_t* base_bmp = (uint8_t*)sp + hdr_bytes;
      sp->alloc_bits = (uint64_t*)base_bmp;
      sp->mark_bits = (uint64_t*)(base_bmp + bmp_bytes);
      sp->rem_bits = (uint64_t*)(base_bmp + 2u * bmp_bytes);
      sp->next = old->spans;
      if (sp->next)
        sp->next->prev = sp;
      old->spans = sp;
      for (size_t p = offset / OLD_PAGE; p < (offset + actual) / OLD_PAGE; p++)
        __atomic_store_n(&old->pages[p], sp, __ATOMIC_RELEASE);
      old->span_bytes += actual;
      old_available(old, sp);
    }
  }
  uint32_t idx;
  if (sp->free_head != OLD_NONE) {
    idx = sp->free_head;
    sp->free_head = *(uint32_t*)old_slot_ptr(old, sp, idx);
  } else {
    ax_assume(sp->bump < sp->count, "old_heap full slab in available list");
    idx = sp->bump++;
  }
  if (__atomic_load_n(&old->marking, __ATOMIC_RELAXED)) {
    if (old_bit_set_atomic(sp->mark_bits, idx))
      old->mark_alloc_live += sp->stride;
  } else {
    old_bit_clear_relaxed(sp->mark_bits, idx);
  }
  old_bit_set_release(sp->alloc_bits, idx);
  sp->used++;
  if (sp->free_head == OLD_NONE && sp->bump >= sp->count)
    old_unavailable(old, sp);
  __atomic_fetch_add(&old->allocated_bytes, sp->stride, __ATOMIC_RELAXED);
  old->allocated_since += sp->stride;
  if (out_span)
    *out_span = sp;
  return (pl_cell*)old_slot_ptr(old, sp, idx);
}

void pl_old_span_mark_store_ref(old_span* sp) {
  if (sp && !sp->has_store_ref)
    sp->has_store_ref = true;
}

void pl_old_clear_rem_bit(struct pl_old_heap* old, pl_cell* p) {
  old_span* sp = NULL;
  uint32_t idx = 0;
  if (old_find_slot(old, (uintptr_t)p, &sp, &idx))
    old_bit_clear_relaxed(sp->rem_bits, idx);
}

bool pl_old_is_marked(struct pl_old_heap* old, pl_val v) {
  if (pl_is_nat63(v))
    return true;
  old_span* sp = NULL;
  uint32_t idx = 0;
  if (!old_find_slot(old, pl_addr(v), &sp, &idx))
    return false;
  return old_bit_test(sp->mark_bits, idx);
}

bool pl_old_owns_addr(const struct pl_old_heap* old, uintptr_t addr) {
  return old && (((addr & PL_ADDR_MASK) - (uintptr_t)old->lo) < old->cap);
}

size_t pl_old_live_bytes(const struct pl_old_heap* old) {
  return old ? __atomic_load_n(&old->live_bytes, __ATOMIC_RELAXED) : 0;
}

size_t pl_old_allocated_bytes(const struct pl_old_heap* old) {
  return old ? __atomic_load_n(&old->allocated_bytes, __ATOMIC_RELAXED) : 0;
}

pl_old_promo_item** pl_old_promo_buf(struct pl_old_heap* old) {
  return &old->promo_buf;
}

void pl_old_request_gc(struct pl_old_heap* old) {
  if (old)
    __atomic_store_n(&old->gc_requested, true, __ATOMIC_RELEASE);
}

/* ── Write barriers (called on actor thread only when p is in old-gen) ─── */

static inline bool in_nursery(const pl_heap* h, pl_val v) {
  if (pl_is_nat63(v))
    return false;
  uintptr_t a = pl_addr(v);
  return a >= (uintptr_t)h->from && a < (uintptr_t)h->free;
}

static inline void old_satb_push(struct pl_old_heap* old, pl_val v) {
  if (pl_is_nat63(v))
    return;
  if (pl_addr(v) - (uintptr_t)old->lo < old->cap)
    ax_arrpush(old->satb_buf, v);
}

static void old_remember(pl_heap* h, pl_cell* p) {
  struct pl_old_heap* old = h->old;
  uintptr_t addr = (uintptr_t)p & PL_ADDR_MASK;
  old_span* sp = NULL;
  uint32_t idx = 0;
  bool found = old_find_slot(old, addr, &sp, &idx);
  ax_assume(found, "old_remember: slot not found for old-gen pointer");
  if (!old_bit_set_atomic(sp->rem_bits, idx))
    return;
  if (h->remset_n == h->remset_cap) {
    size_t ncap = h->remset_cap ? h->remset_cap * 2 : 256;
    pl_cell** nr = realloc(h->remset, ncap * sizeof(*nr));
    ax_assume(nr != NULL, "oom");
    h->remset = nr;
    h->remset_cap = ncap;
  }
  h->remset[h->remset_n++] = (pl_cell*)addr;
}

void pl_old_mark_store_ref(pl_heap* h, const pl_cell* p) {
  if (!h->old)
    return;
  old_span* sp = NULL;
  if (old_find_slot(h->old, (uintptr_t)p, &sp, NULL))
    sp->has_store_ref = true;
}

void pl_old_barrier_edge(pl_heap* h, pl_cell* p, pl_val old_v, pl_val new_v) {
  struct pl_old_heap* old = h->old;
  if (!old)
    return;
  if (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE))
    old_satb_push(old, old_v);
  if (in_nursery(h, new_v))
    old_remember(h, p);
  else if (h->store && !pl_is_nat63(new_v) && pl_store_owns(h->store, new_v))
    pl_old_mark_store_ref(h, p);
}

void pl_old_barrier_thunk_update(pl_heap* h, pl_cell* p, pl_kind old_kind,
                                 pl_val result) {
  struct pl_old_heap* old = h->old;
  if (!old)
    return;
  if (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE)) {
    old_satb_push(old, (pl_val)p[1]);
    if (old_kind == PL_K_THUNK)
      old_satb_push(old, (pl_val)p[2]);
  }
  if (in_nursery(h, result))
    old_remember(h, p);
  else if (h->store && !pl_is_nat63(result) && pl_store_owns(h->store, result))
    pl_old_mark_store_ref(h, p);
}

void pl_old_barrier_thke_update(pl_heap* h, pl_cell* p, pl_val result) {
  struct pl_old_heap* old = h->old;
  if (!old)
    return;
  if (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE)) {
    uint32_t cells = pl_hdr_cells(p[0]);
    for (uint32_t i = 2; i < cells; i++)
      old_satb_push(old, (pl_val)p[i]);
  }
  if (in_nursery(h, result))
    old_remember(h, p);
  else if (h->store && !pl_is_nat63(result) && pl_store_owns(h->store, result))
    pl_old_mark_store_ref(h, p);
}

/* ── Major GC state machine (actor thread at empty-nursery safepoint) ──── */

static void old_root_visit(pl_val* slot, void* ctx) {
  old_trace_val(ctx, *slot);
}

static void old_prune_update_targets(struct pl_old_heap* old, pl_heap* h) {
  for (pl_thread* th = h->threads; th; th = th->gc2_next) {
    size_t out = 0;
    for (size_t i = 0; i < th->fsp; i++) {
      pl_frame* fr = &th->fstack[i];
      if (fr->kind != PL_F_UPD)
        continue;
      uint32_t prev_count = fr->argc;
      size_t prev_base = fr->argbase;
      pl_val first = fr->a;
      if (first && pl_old_owns_addr(old, pl_addr(first)) &&
          !pl_old_is_marked(old, first))
        first = 0;
      uint32_t count = first != 0;
      size_t start = out;
      for (uint32_t j = 1; j < prev_count; j++) {
        pl_val val = th->ustack[prev_base + j - 1];
        if (val && pl_old_owns_addr(old, pl_addr(val)) &&
            !pl_old_is_marked(old, val))
          continue;
        if (val == 0)
          continue;
        if (count == 0)
          first = val;
        else
          th->ustack[out++] = val;
        count++;
      }
      fr->a = first;
      fr->argbase = (uint32_t)start;
      fr->argc = count;
    }
    th->usp = out;
  }
}

static void old_start_pause1(pl_heap* h) {
  struct pl_old_heap* old = h->old;
  int trace = old_trace_level();
  uint64_t t0 = trace ? old_mono_ns() : 0;

  pthread_mutex_lock(&old->mu);
  for (old_span* sp = old->spans; sp; sp = sp->next)
    memset(sp->mark_bits, 0, sp->mark_words * sizeof(uint64_t));
  old->mark_live = 0;
  old->mark_alloc_live = 0;
  ax_arrclear(old->mark_todo);
  ax_arrclear(old->satb_buf);
  __atomic_store_n(&old->gc_requested, false, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&old->mu);

  for (size_t i = 0; i < h->nroots; i++)
    h->roots[i].fn(old_root_visit, old, h->roots[i].ctx);

  pthread_mutex_lock(&old->mu);
  old->cycle_p1_ns = trace ? (old_mono_ns() - t0) : 0;
  __atomic_store_n(&old->mark_ready, false, __ATOMIC_RELEASE);
  __atomic_store_n(&old->marking, true, __ATOMIC_RELEASE);
  pthread_cond_signal(&old->cv);
  pthread_mutex_unlock(&old->mu);
}

static void old_finish_pause2(pl_heap* h) {
  struct pl_old_heap* old = h->old;
  int trace = old_trace_level();
  uint64_t t0 = trace ? old_mono_ns() : 0;

  /* Worker is parked (mark_ready == true); actor drains satb_buf exclusively.
   */
  ptrdiff_t satb_n = ax_arrlen(old->satb_buf);
  for (ptrdiff_t i = 0; i < satb_n; i++)
    old_trace_val(old, old->satb_buf[i]);
  ax_arrclear(old->satb_buf);
  old_trace_drain(old);

  old_prune_update_targets(old, h);

  pthread_mutex_lock(&old->mu);
  size_t n = 0;
  for (size_t k = 0; k <= OLD_CLASSES; k++)
    old->sweep_head[k] = NULL;
  old->sweep_pending = 0;
  for (old_span* sp = old->spans; sp; sp = sp->next) {
    old_unavailable(old, sp);
    sp->sweep_next = old->sweep_head[sp->klass];
    old->sweep_head[sp->klass] = sp;
    old->sweep_pending++;
    n++;
  }
  old->collections++;
  size_t live = old->mark_live + old->mark_alloc_live;
  __atomic_store_n(&old->live_bytes, live, __ATOMIC_RELEASE);
  size_t alloc_before = old->allocated_bytes;
  old->allocated_since = 0;
  size_t half_live = live / 2;
  old->budget = half_live > OLD_MIN_BUDGET ? half_live : OLD_MIN_BUDGET;
  __atomic_store_n(&old->marking, false, __ATOMIC_RELEASE);
  __atomic_store_n(&old->mark_ready, false, __ATOMIC_RELEASE);
  old->sweeping = true;
  pthread_cond_signal(&old->cv);
  pthread_mutex_unlock(&old->mu);

  if (trace) {
    uint64_t p2_ns = old_mono_ns() - t0;
    fprintf(stderr,
            "[GC-old] stw=%.2fms (p1=%.2fms p2=%.2fms) conc_mark=%.2fms "
            "live=%.2fMB alloc=%.2fMB budget=%.2fMB spans=%zu satb=%td\n",
            (double)(old->cycle_p1_ns + p2_ns) / 1e6,
            (double)old->cycle_p1_ns / 1e6, (double)p2_ns / 1e6,
            (double)old->cycle_conc_ns / 1e6, (double)live / (1024.0 * 1024.0),
            (double)alloc_before / (1024.0 * 1024.0),
            (double)old->budget / (1024.0 * 1024.0), n, satb_n);
    fflush(stderr);
  }
}

void pl_old_maybe_step_major(pl_thread* t, pl_heap* h, bool force_sync) {
  (void)t;
  struct pl_old_heap* old = h->old;
  if (!old)
    return;

  if (force_sync) {
    /* Finish any in-progress mark or sweep, then run one complete sync cycle.
     */
    pthread_mutex_lock(&old->mu);
    while (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE))
      pthread_cond_wait(&old->cv, &old->mu);
    pthread_mutex_unlock(&old->mu);
    if (__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE))
      old_finish_pause2(h);
    pthread_mutex_lock(&old->mu);
    while (old->sweeping)
      pthread_cond_wait(&old->cv, &old->mu);
    pthread_mutex_unlock(&old->mu);

    old_start_pause1(h);
    pthread_mutex_lock(&old->mu);
    while (!__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE))
      pthread_cond_wait(&old->cv, &old->mu);
    pthread_mutex_unlock(&old->mu);
    old_finish_pause2(h);
    pthread_mutex_lock(&old->mu);
    while (old->sweeping)
      pthread_cond_wait(&old->cv, &old->mu);
    pthread_mutex_unlock(&old->mu);
    return;
  }

  if (__atomic_load_n(&old->mark_ready, __ATOMIC_ACQUIRE)) {
    old_finish_pause2(h);
    return;
  }
  if (__atomic_load_n(&old->marking, __ATOMIC_ACQUIRE))
    return;

  pthread_mutex_lock(&old->mu);
  bool should_start =
      !old->sweeping && (old->allocated_since >= old->budget ||
                         __atomic_load_n(&old->gc_requested, __ATOMIC_ACQUIRE));
  pthread_mutex_unlock(&old->mu);

  if (should_start)
    old_start_pause1(h);
}

/* ── GC2 Pause 1 integration (called with world stopped & old->mu held) ── */

void pl_old_gc2_scan_store_refs(struct pl_old_heap* old, pl_store* s,
                                pl_root_visit visit, void* ctx) {
  uintptr_t slo = (uintptr_t)s->lo;
  uintptr_t shi = (uintptr_t)s->hi;
  for (old_span* sp = old->spans; sp; sp = sp->next) {
    if (!sp->has_store_ref)
      continue;
    uint32_t max_words = (sp->bump + 63u) >> 6;
    for (uint32_t w = 0; w < max_words; w++) {
      uint64_t bits = __atomic_load_n(&sp->alloc_bits[w], __ATOMIC_RELAXED);
      while (bits) {
        unsigned bit = (unsigned)__builtin_ctzll(bits);
        bits &= bits - 1;
        uint32_t idx = (w << 6) + bit;
        pl_cell* p = (pl_cell*)old_slot_ptr(old, sp, idx);
        pl_cell hdr = p[0];
        uint32_t cells = pl_hdr_cells(hdr);
        uint32_t first = 0, count = 0;
        switch (pl_hdr_kind(hdr)) {
        case PL_K_NAT:
        case PL_K_WORMHOLE:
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
        case PL_K_PIN: {
          pl_val target = pl_pin_proxy_target(p);
          pl_val edge = target ? target : (pl_val)p[5];
          if (!pl_is_nat63(edge)) {
            uintptr_t a = pl_addr(edge);
            if (a >= slo && a < shi)
              visit(&edge, ctx);
          }
          break;
        }
        default:
          ax_abort("pl_old_gc2_scan_store_refs: bad kind %d",
                   (int)pl_hdr_kind(hdr));
        }
        for (uint32_t i = 0; i < count; i++) {
          pl_val edge = (pl_val)p[first + i];
          if (!pl_is_nat63(edge)) {
            uintptr_t a = pl_addr(edge);
            if (a >= slo && a < shi)
              visit(&edge, ctx);
          }
        }
      }
    }
  }
}

void pl_old_gc2_exact_begin(struct pl_old_heap* old) {
  for (old_span* sp = old->spans; sp; sp = sp->next) {
    if (!sp->gc2_bits) {
      sp->gc2_bits = calloc(sp->mark_words, sizeof(uint64_t));
      ax_assume(sp->gc2_bits != NULL, "oom");
    } else {
      memset(sp->gc2_bits, 0, sp->mark_words * sizeof(uint64_t));
    }
  }
}

bool pl_old_gc2_exact_mark(struct pl_old_heap* old, uintptr_t addr) {
  old_span* sp = NULL;
  uint32_t idx = 0;
  if (!old_find_slot(old, addr, &sp, &idx))
    return false;
  uint64_t bit = 1ULL << (idx & 63);
  uint64_t* w = &sp->gc2_bits[idx >> 6];
  if (*w & bit)
    return false;
  *w |= bit;
  return true;
}

void pl_old_gc2_exact_end(struct pl_old_heap* old) {
  for (old_span* sp = old->spans; sp; sp = sp->next) {
    free(sp->gc2_bits);
    sp->gc2_bits = NULL;
  }
}
#endif
