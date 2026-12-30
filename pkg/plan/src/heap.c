#include "plan/bytebuffer.h"
#include "plan/heap.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef ENKI_WASM
#include <sys/mman.h>
#include <time.h>
#endif

#include "axsys/assume.h"
#include "axsys/diag.h"
#include "plan/law_prof.h"
#include "axsys/ds.h"
#include "axsys/perf.h"
#include "internal.h"
#include "old_heap.h"
#include "plan/nogfx.h"
#include "plan/store.h"
#include "store_internal.h"

#ifdef PL_CACHE_STATS
static pthread_mutex_t pl_cache_stats_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t pl_cache_stats_once = PTHREAD_ONCE_INIT;
static pl_cache_stats pl_cache_stats_total;
static uint64_t pl_cache_stats_threads;

static const char* const pl_cache_kind_names[PL_CACHE_KIND_CAP] = {
    [PL_K_NAT] = "NAT",           [PL_K_APP] = "APP",
    [PL_K_LAW] = "LAW",           [PL_K_PIN] = "PIN",
    [PL_K_THUNK] = "THUNK",       [PL_K_ENV] = "ENV",
    [PL_K_IND] = "IND",           [PL_K_BH] = "BH",
    [PL_K_FWD] = "FWD",           [PL_K_THKE] = "THKE",
    [PL_K_WORMHOLE] = "WORMHOLE", [PL_K_PAD] = "PAD",
};

static const char* const pl_cache_frame_names[PL_CACHE_FRAME_CAP] = {
    [PL_F_UPDATE] = "UPDATE",
    [PL_F_APPLY] = "APPLY",
    [PL_F_SEQ] = "SEQ",
    [PL_F_KAL] = "KAL",
    [PL_F_KAPP] = "KAPP",
    [PL_F_OPENT] = "OPENT",
    [PL_F_OPARG] = "OPARG",
    [PL_F_OPDEEP] = "OPDEEP",
    [PL_F_NF] = "NF",
    [PL_F_NFOBJ] = "NFOBJ",
    [PL_F_EXEC] = "EXEC",
    [PL_F_EXECV] = "EXECV",
    [PL_F_HOST] = "HOST",
    [PL_F_STRICT] = "STRICT",
    [PL_F_OPHOST] = "OPHOST",
    [PL_F_CAPS] = "CAPS",
    [PL_F_CAPITEM] = "CAPITEM",
    [PL_F_UPD] = "UPD",
    [PL_F_TRY] = "TRY",
    [PL_F_JUDGE] = "JUDGE",
    [PL_F_TRY_TIMED] = "TRY_TIMED",
    [PL_F_NIL] = "NIL",
    [PL_F_PROF] = "PROF",
    [PL_F_APPLYN] = "APPLYN",
    [PL_F_MEMO] = "MEMO",
};

static const char* const pl_cache_move_names[PL_CACHE_MOVE_COUNT] = {
    [PL_CACHE_MOVE_TAIL_FAST] = "tail_fast",
    [PL_CACHE_MOVE_TAIL_KNOWN] = "tail_known",
    [PL_CACHE_MOVE_TAIL_SLOW] = "tail_slow",
    [PL_CACHE_MOVE_CALL_KNOWN] = "call_known",
    [PL_CACHE_MOVE_APPLY_SPLICE] = "apply_splice",
};

static void pl_cache_stats_print(void) {
  const pl_cache_stats* s = &pl_cache_stats_total;
  uint64_t alloc_objects = 0, alloc_cells = 0;
  for (unsigned i = 0; i < PL_CACHE_KIND_CAP; i++) {
    alloc_objects += s->alloc_objects[i];
    alloc_cells += s->alloc_cells[i];
  }
  fprintf(stderr,
          "PLAN_CACHE_STATS summary threads=%" PRIu64 " alloc_objects=%" PRIu64
          " alloc_cells=%" PRIu64 "\n",
          pl_cache_stats_threads, alloc_objects, alloc_cells);
  for (unsigned i = 0; i < PL_CACHE_KIND_CAP; i++) {
    if (s->alloc_objects[i] == 0)
      continue;
    fprintf(stderr,
            "PLAN_CACHE_STATS alloc kind=%s objects=%" PRIu64 " cells=%" PRIu64
            "\n",
            pl_cache_kind_names[i] == NULL ? "UNKNOWN" : pl_cache_kind_names[i],
            s->alloc_objects[i], s->alloc_cells[i]);
  }
  fprintf(stderr, "PLAN_CACHE_STATS reserves calls=%" PRIu64 "\n",
          s->reserve_calls);
  fprintf(stderr,
          "PLAN_CACHE_STATS gc collections=%" PRIu64 " copied_objects=%" PRIu64
          " copied_cells=%" PRIu64 " root_slots=%" PRIu64
          " pointer_slots=%" PRIu64 " store_terminals=%" PRIu64
          " indirections=%" PRIu64 "\n",
          s->gc_collections, s->gc_copied_objects, s->gc_copied_cells,
          s->gc_root_slots, s->gc_pointer_slots, s->gc_store_terminals,
          s->gc_indirections);
  fprintf(stderr,
          "PLAN_CACHE_STATS stacks vpushes=%" PRIu64 " max_vsp=%" PRIu64
          " frame_pushes=%" PRIu64 " max_fsp=%" PRIu64
          " max_stack_bytes=%" PRIu64 " move_calls=%" PRIu64
          " move_bytes=%" PRIu64 "\n",
          s->vpushes, s->max_vsp, s->frame_pushes, s->max_fsp,
          s->max_stack_bytes, s->vstack_move_calls, s->vstack_move_bytes);
  fprintf(stderr, "PLAN_CACHE_STATS frame_depth");
  for (unsigned i = 0; i < PL_CACHE_DEPTH_BUCKETS; i++)
    fprintf(stderr, " b%u=%" PRIu64, i, s->frame_depth[i]);
  fputc('\n', stderr);
  fprintf(stderr,
          "PLAN_CACHE_STATS upd_chain frames=%" PRIu64 " chains=%" PRIu64
          " max_run=%" PRIu64 " side_pushes=%" PRIu64 " max_usp=%" PRIu64 "\n",
          s->upd_frames, s->upd_chains, s->upd_max_run, s->upd_side_pushes,
          s->upd_max_usp);
  fprintf(stderr, "PLAN_CACHE_STATS upd_run_depth");
  for (unsigned i = 0; i < PL_CACHE_DEPTH_BUCKETS; i++)
    fprintf(stderr, " b%u=%" PRIu64, i, s->upd_run_depth[i]);
  fputc('\n', stderr);
  for (unsigned i = 0; i < PL_CACHE_FRAME_CAP; i++) {
    if (s->gc_frame_kinds[i] == 0)
      continue;
    fprintf(stderr, "PLAN_CACHE_STATS gc_frame kind=%s visits=%" PRIu64 "\n",
            pl_cache_frame_names[i] == NULL ? "UNKNOWN"
                                            : pl_cache_frame_names[i],
            s->gc_frame_kinds[i]);
  }
  for (unsigned i = 0; i < PL_CACHE_MOVE_COUNT; i++) {
    fprintf(stderr,
            "PLAN_CACHE_STATS move site=%s calls=%" PRIu64 " bytes=%" PRIu64
            " same_calls=%" PRIu64 " same_bytes=%" PRIu64 " one_calls=%" PRIu64
            " one_bytes=%" PRIu64 "\n",
            pl_cache_move_names[i], s->vstack_move_site_calls[i],
            s->vstack_move_site_bytes[i], s->vstack_move_same_calls[i],
            s->vstack_move_same_bytes[i], s->vstack_move_one_calls[i],
            s->vstack_move_one_bytes[i]);
  }
  fprintf(stderr,
          "PLAN_CACHE_STATS env lookups=%" PRIu64 " hits=%" PRIu64
          " probes=%" PRIu64 " max_probes=%" PRIu64 " cloned_entries=%" PRIu64
          " root_slots=%" PRIu64 "\n",
          s->env_lookups, s->env_hits, s->env_probes, s->env_max_probes,
          s->env_cloned_entries, s->env_root_slots);
}

static void pl_cache_stats_register(void) {
  ax_assume(atexit(pl_cache_stats_print) == 0,
            "could not register cache-stat reporter");
}

static void pl_cache_stats_merge(const pl_cache_stats* s) {
  pthread_mutex_lock(&pl_cache_stats_mu);
  pl_cache_stats_threads++;
  for (unsigned i = 0; i < PL_CACHE_KIND_CAP; i++) {
    pl_cache_stats_total.alloc_objects[i] += s->alloc_objects[i];
    pl_cache_stats_total.alloc_cells[i] += s->alloc_cells[i];
  }
#define PL_CACHE_ADD(field) pl_cache_stats_total.field += s->field
  PL_CACHE_ADD(gc_collections);
  PL_CACHE_ADD(reserve_calls);
  PL_CACHE_ADD(gc_copied_objects);
  PL_CACHE_ADD(gc_copied_cells);
  PL_CACHE_ADD(gc_root_slots);
  PL_CACHE_ADD(gc_pointer_slots);
  PL_CACHE_ADD(gc_store_terminals);
  PL_CACHE_ADD(gc_indirections);
  PL_CACHE_ADD(vpushes);
  PL_CACHE_ADD(frame_pushes);
  PL_CACHE_ADD(upd_frames);
  PL_CACHE_ADD(upd_chains);
  PL_CACHE_ADD(upd_side_pushes);
  PL_CACHE_ADD(vstack_move_calls);
  PL_CACHE_ADD(vstack_move_bytes);
  PL_CACHE_ADD(env_lookups);
  PL_CACHE_ADD(env_hits);
  PL_CACHE_ADD(env_probes);
  PL_CACHE_ADD(env_cloned_entries);
  PL_CACHE_ADD(env_root_slots);
#undef PL_CACHE_ADD
  if (s->max_vsp > pl_cache_stats_total.max_vsp)
    pl_cache_stats_total.max_vsp = s->max_vsp;
  if (s->max_fsp > pl_cache_stats_total.max_fsp)
    pl_cache_stats_total.max_fsp = s->max_fsp;
  if (s->max_stack_bytes > pl_cache_stats_total.max_stack_bytes)
    pl_cache_stats_total.max_stack_bytes = s->max_stack_bytes;
  if (s->upd_max_run > pl_cache_stats_total.upd_max_run)
    pl_cache_stats_total.upd_max_run = s->upd_max_run;
  if (s->upd_max_usp > pl_cache_stats_total.upd_max_usp)
    pl_cache_stats_total.upd_max_usp = s->upd_max_usp;
  if (s->env_max_probes > pl_cache_stats_total.env_max_probes)
    pl_cache_stats_total.env_max_probes = s->env_max_probes;
  for (unsigned i = 0; i < PL_CACHE_DEPTH_BUCKETS; i++) {
    pl_cache_stats_total.frame_depth[i] += s->frame_depth[i];
    pl_cache_stats_total.upd_run_depth[i] += s->upd_run_depth[i];
  }
  for (unsigned i = 0; i < PL_CACHE_FRAME_CAP; i++)
    pl_cache_stats_total.gc_frame_kinds[i] += s->gc_frame_kinds[i];
  for (unsigned i = 0; i < PL_CACHE_MOVE_COUNT; i++) {
    pl_cache_stats_total.vstack_move_site_calls[i] +=
        s->vstack_move_site_calls[i];
    pl_cache_stats_total.vstack_move_site_bytes[i] +=
        s->vstack_move_site_bytes[i];
    pl_cache_stats_total.vstack_move_same_calls[i] +=
        s->vstack_move_same_calls[i];
    pl_cache_stats_total.vstack_move_same_bytes[i] +=
        s->vstack_move_same_bytes[i];
    pl_cache_stats_total.vstack_move_one_calls[i] +=
        s->vstack_move_one_calls[i];
    pl_cache_stats_total.vstack_move_one_bytes[i] +=
        s->vstack_move_one_bytes[i];
  }
  pthread_mutex_unlock(&pl_cache_stats_mu);
}
#endif

/* ── Heap lifecycle ────────────────────────────────────────────────────── */

static pl_cell* pl_space_alloc(size_t cells) {
#ifdef ENKI_WASM
  pl_cell* p = calloc(cells, sizeof(pl_cell));
  ax_assume(p != NULL, "heap semispace allocation failed (%zu cells)", cells);
  ax_assume(((uintptr_t)p & 7u) == 0, "semispace not 8-aligned");
  return p;
#else
  pl_cell* p = mmap(NULL, cells * sizeof(pl_cell), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
  ax_assume(p != MAP_FAILED, "heap semispace allocation failed (%zu cells)",
            cells);
  ax_assume(((uintptr_t)p & 7u) == 0, "semispace not 8-aligned");
  ax_assume(((uintptr_t)(p + cells) & ~PL_ADDR_MASK) == 0,
            "heap address exceeds 56 bits");
#if defined(__linux__) && defined(MADV_HUGEPAGE)
  /* A semispace is discarded after every collection (pl_space_discard), so
   * each cycle touches the whole of it again.  With 4 KiB pages that is one
   * fault for every 4 KiB allocated: a third of a build's time was spent in
   * the kernel's fault path.  Ask for huge pages where the space is large
   * enough to hold them; the kernel honours it where transparent huge pages
   * are set to madvise or always and ignores it otherwise.  PL_HEAP_HUGE=0
   * leaves the space on small pages. */
  static _Atomic int cached = -1;
  int huge = atomic_load_explicit(&cached, memory_order_relaxed);
  if (huge < 0) {
    const char* v = getenv("PL_HEAP_HUGE");
    huge = v == NULL || strcmp(v, "0") != 0;
    atomic_store_explicit(&cached, huge, memory_order_relaxed);
  }
  if (huge && cells * sizeof(pl_cell) >= ((size_t)4 << 20))
    (void)madvise(p, cells * sizeof(pl_cell), MADV_HUGEPAGE);
#endif
  return p;
#endif
}

static void pl_space_free(pl_cell* space, size_t cells) {
#ifdef ENKI_WASM
  (void)cells;
  free(space);
#else
  (void)munmap(space, cells * sizeof(pl_cell));
#endif
}
static void pl_space_discard(pl_cell* space, size_t cells) {
#ifdef ENKI_WASM
  (void)space;
  (void)cells;
#elif defined(__APPLE__)
  (void)madvise(space, cells * sizeof(pl_cell), MADV_FREE_REUSABLE);
#else
  (void)madvise(space, cells * sizeof(pl_cell), MADV_DONTNEED);
#endif
}
static void pl_space_reuse(pl_cell* space, size_t cells) {
#if !defined(ENKI_WASM) && defined(__APPLE__)
  (void)madvise(space, cells * sizeof(pl_cell), MADV_FREE_REUSE);
#else
  (void)space;
  (void)cells;
#endif
}

pl_heap* pl_heap_new(size_t cells, pl_store* store) {
  if (cells < 4096)
    cells = 4096;
  pl_heap* h = calloc(1, sizeof(*h));
  ax_assume(h != NULL, "oom");
  h->cells = cells;
  h->from = pl_space_alloc(cells);
  h->to = pl_space_alloc(cells);
  h->free = h->from;
  h->limit = h->from + cells;
  h->store = store;
  if (store != NULL) {
    pl_store_lock(store);
    h->gc2_next = store->heaps;
    store->heaps = h;
    pl_store_unlock(store);
  }
  return h;
}

void pl_heap_free(pl_heap* h) {
  if (h == NULL)
    return;
  ax_assume(h->threads == NULL, "free heap before its threads");
  if (h->store != NULL) {
    pl_store_lock(h->store);
    pl_heap** at = &h->store->heaps;
    while (*at != h) {
      ax_assume(*at != NULL, "unregistered heap");
      at = &(*at)->gc2_next;
    }
    *at = h->gc2_next;
    pl_store_unlock(h->store);
  }
  pl_old_free(h);
  free(h->remset);
  pl_space_free(h->from, h->cells);
  if (h->to != NULL)
    pl_space_free(h->to, h->cells);
  free(h->roots);
  free(h);
}

pl_store* pl_heap_store(pl_heap* h) {
  return h->store;
}

#ifndef NDEBUG
void pl_gc_forbid(pl_heap* h) {
  h->forbid_depth++;
}
void pl_gc_allow(pl_heap* h) {
  ax_assume(h->forbid_depth > 0, "GC_ALLOW without matching GC_FORBID");
  h->forbid_depth--;
}
#endif

/* ── Root sources ──────────────────────────────────────────────────────── */

void pl_gc_add_root_source(pl_heap* h, pl_root_source src, void* src_ctx) {
  if (h->nroots == h->rootcap) {
    h->rootcap = h->rootcap ? h->rootcap * 2 : 8;
    h->roots = realloc(h->roots, h->rootcap * sizeof(*h->roots));
    ax_assume(h->roots != NULL, "oom");
  }
  h->roots[h->nroots++] = (pl_root_entry){src, src_ctx};
}

void pl_gc_del_root_source(pl_heap* h, pl_root_source src, void* src_ctx) {
  for (size_t i = 0; i < h->nroots; i++) {
    if (h->roots[i].fn == src && h->roots[i].ctx == src_ctx) {
      h->roots[i] = h->roots[h->nroots - 1];
      h->nroots--;
      return;
    }
  }
  ax_abort("pl_gc_del_root_source: source not registered");
}

/* ── Cheney collection ─────────────────────────────────────────────────── */

typedef struct pl_gc_ctx {
  pl_heap* h;
  pl_cell* target;
  pl_cell* target_free;
#ifdef PL_CACHE_STATS
  pl_thread* thread;
#endif
} pl_gc_ctx;

#ifndef NDEBUG
/* Store values are collector terminals.  A store-resident proxy is therefore
 * valid only when its unresolved body (or its published target) is itself a
 * store value.  Checking the direct edge here catches the dangerous
 * store-to-moving-heap case at the first collection that observes it. */
static void pl_gc_check_store_pin(pl_gc_ctx* gc, pl_val v) {
  pl_cell* p = pl_ptr(v);
  if (pl_hdr_kind(p[0]) != PL_K_PIN || !pl_pin_is_proxy(p))
    return;
  ax_assume(pl_hdr_meta(p[0]) == 0 && pl_hdr_cells(p[0]) == PL_PIN_CELLS(0),
            "store PIN proxy has a non-proxy layout");
  pl_val target = pl_pin_proxy_target(p);
  pl_val edge = target != 0 ? target : (pl_val)p[5];
  ax_assume(pl_is_nat63(edge) || pl_store_owns(gc->h->store, edge),
            "store PIN proxy points into a moving heap");
  if (target != 0) {
    ax_assume(pl_tag(target) == PL_TAG_PIN,
              "store PIN proxy target is not a PIN");
    pl_cell* canonical = pl_ptr(target);
    ax_assume(pl_hdr_kind(canonical[0]) == PL_K_PIN &&
                  !pl_pin_is_proxy(canonical) &&
                  (pl_hdr_flags(canonical[0]) & PL_F_PIN_HASHED) != 0,
              "store PIN proxy target is not canonical");
  }
}

static void pl_gc_check_local_pointer(pl_gc_ctx* gc, pl_val v) {
  uintptr_t addr = pl_addr(v);
  uintptr_t lo = (uintptr_t)gc->h->from;
  uintptr_t hi = (uintptr_t)gc->h->free;
  ax_assume((addr & (sizeof(pl_cell) - 1u)) == 0 && addr >= lo && addr < hi,
            "collector observed a pointer owned by another heap");
}
#endif

static pl_val pl_forward(pl_gc_ctx* gc, pl_val v) {
#ifdef PL_CACHE_STATS
  gc->thread->cache_stats.gc_pointer_slots++;
#endif
  for (;;) {
    if (pl_is_nat63(v))
      return v;
    if (gc->h->store != NULL && pl_store_owns(gc->h->store, v)) {
#ifdef PL_CACHE_STATS
      gc->thread->cache_stats.gc_store_terminals++;
#endif
#ifndef NDEBUG
      pl_gc_check_store_pin(gc, v);
#endif
      return v; /* store region is non-moving and closed */
    }
    pl_cell* p = pl_ptr(v);
#ifndef NDEBUG
    pl_gc_check_local_pointer(gc, v);
#endif
    pl_cell hdr = p[0];
    pl_kind kind = pl_hdr_kind(hdr);
    assert(kind != PL_K_PAD); /* Padding is never a reachable value. */
    if (kind == PL_K_FWD)
      return (pl_val)p[1];
    if (kind == PL_K_IND) {
#ifdef PL_CACHE_STATS
      gc->thread->cache_stats.gc_indirections++;
#endif
      /* Short-circuit indirections during evacuation; the slot gets the
       * target's stable tag for free. */
      v = (pl_val)p[1];
      continue;
    }
    uint32_t cells = pl_hdr_cells(hdr);
#ifndef NDEBUG
    ax_assume(cells != 0 &&
                  (size_t)cells <=
                      ((uintptr_t)gc->h->free - pl_addr(v)) / sizeof(pl_cell),
              "collector observed an invalid heap object size");
#endif
    pl_cell* np = gc->target_free;
    gc->target_free += cells;
#ifdef PL_CACHE_STATS
    gc->thread->cache_stats.gc_copied_objects++;
    gc->thread->cache_stats.gc_copied_cells += cells;
#endif
    memcpy(np, p, cells * sizeof(pl_cell));
    pl_val nv = pl_make(pl_tag_for_kind(kind), np);
    p[0] = pl_hdr_make(PL_K_FWD, 0, 0, cells);
    p[1] = nv;
    return nv;
  }
}

static void pl_gc_visit(pl_val* slot, void* gc_ctx) {
  pl_gc_ctx* gc = gc_ctx;
#ifdef PL_CACHE_STATS
  gc->thread->cache_stats.gc_root_slots++;
#endif
  *slot = pl_forward(gc, *slot);
}

static void pl_cheney_scan(pl_gc_ctx* gc) {
  pl_cell* scan = gc->target;
  while (scan < gc->target_free) {
    pl_cell hdr = scan[0];
    pl_kind kind = pl_hdr_kind(hdr);
    uint32_t cells = pl_hdr_cells(hdr);
    uint32_t first = 0, count = 0;
    switch (kind) {
    case PL_K_PAD: /* Header-only padding has no edges, even at one cell. */
    case PL_K_NAT:
    case PL_K_WORMHOLE: /* host bytes are not PLAN edges */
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
      ax_assume(pl_pin_is_proxy(scan) && pl_hdr_meta(hdr) == 0 &&
                    cells == PL_PIN_CELLS(0),
                "canonical PIN appeared in a moving heap");
      pl_val target = pl_pin_proxy_target(scan);
      if (target == 0) {
        /* The body is the proxy's only live edge until Save publishes a
         * canonical target. */
        pl_val* body = (pl_val*)&scan[5];
        *body = pl_forward(gc, *body);
      } else {
        /* Resolved targets are canonical store PINs.  Check that forwarding
         * treats the target as terminal, then discard the obsolete heap-body
         * edge so it is not retained by this collection. */
        ax_assume(gc->h->store != NULL && pl_tag(target) == PL_TAG_PIN &&
                      pl_store_owns(gc->h->store, target),
                  "resolved PIN proxy target is not store-resident");
        pl_val stable = pl_forward(gc, target);
        ax_assume(stable == target,
                  "resolved PIN proxy target moved during collection");
        scan[5] = 0;
        pl_pin_set_target(scan, stable);
      }
      scan += cells;
      continue;
    }
    default:
      ax_abort("cheney_scan: bad kind %d", (int)kind);
    }
    for (uint32_t i = first; i < first + count; i++) {
      pl_val* f = (pl_val*)&scan[i];
      *f = pl_forward(gc, *f);
    }
    scan += cells;
  }
}

static void pl_thread_roots(pl_root_visit visit, void* gc_ctx, void* src_ctx);

static pl_val pl_live_update_target(pl_gc_ctx* gc, pl_val value) {
  if (value == 0)
    return 0;
  if (gc->h->store != NULL && pl_store_owns(gc->h->store, value))
    return value;
  pl_cell* p = pl_ptr(value);
  return pl_hdr_kind(p[0]) == PL_K_FWD ? (pl_val)p[1] : 0;
}

static void pl_collect_update_targets(pl_gc_ctx* gc, pl_thread* t) {
  size_t out = 0;
  for (size_t i = 0; i < t->fsp; i++) {
    pl_frame* fr = &t->fstack[i];
    if (fr->kind != PL_F_UPD)
      continue;
    uint32_t previous_count = fr->argc;
    size_t previous_base = fr->argbase;
    pl_val first = pl_live_update_target(gc, fr->a);
    uint32_t count = first != 0;
    size_t start = out;
    for (uint32_t j = 1; j < previous_count; j++) {
      pl_val value =
          pl_live_update_target(gc, t->ustack[previous_base + j - 1]);
      if (value == 0)
        continue;
      if (count == 0)
        first = value;
      else
        t->ustack[out++] = value;
      count++;
    }
    fr->a = first;
    fr->argbase = (uint32_t)start;
    fr->argc = count;
  }
  t->usp = out;
}

static void pl_collect_into(pl_thread* t, pl_heap* h, pl_cell* target) {
#ifndef PL_CACHE_STATS
  (void)t;
#endif
#ifndef NDEBUG
  ax_assume(h->forbid_depth == 0, "collection inside a no-collect window (I1)");
#endif
  pl_gc_ctx gc = {.h = h,
                  .target = target,
                  .target_free = target
#ifdef PL_CACHE_STATS
                  ,
                  .thread = t
#endif
  };
#ifdef PL_CACHE_STATS
  t->cache_stats.gc_collections++;
#endif
  for (size_t i = 0; i < h->nroots; i++)
    h->roots[i].fn(pl_gc_visit, &gc, h->roots[i].ctx);
  for (pl_thread* th = h->threads; th; th = th->gc2_next) {
    /* Identity cache entries are weak; semispace reuse must not hit them. */
    memset(th->op_memo, 0, sizeof(th->op_memo));
  }
  pl_cheney_scan(&gc);
  for (size_t i = 0; i < h->nroots; i++)
    if (h->roots[i].fn == pl_thread_roots)
      pl_collect_update_targets(&gc, h->roots[i].ctx);
  size_t before_used = (size_t)(h->free - h->from);
  h->live_cells = (size_t)(gc.target_free - target);
  if (before_used > h->live_cells)
    h->diag_nursery_cum_bytes +=
        (uint64_t)((before_used - h->live_cells) * sizeof(pl_cell));
  h->free = gc.target_free;
}

static void pl_gc_scavenge(pl_thread* t, pl_heap* h) {
  pl_space_reuse(h->to, h->cells);
  pl_collect_into(t, h, h->to);
  pl_cell* old_from = h->from;
  h->from = h->to;
  h->to = old_from;
  h->limit = h->from + h->cells;

  pl_space_discard(h->to, h->cells);
}

/* Keep <= 50% post-grow occupancy (at least live + need of headroom after
 * growth/trim). Checked arithmetic also bounds the byte size passed to mmap. */
static size_t pl_gc_target_cells(size_t live, size_t need, size_t minimum) {
  const size_t max_cells = SIZE_MAX / sizeof(pl_cell);
  ax_assume(need <= max_cells - 4096 && live <= (max_cells - 4096) / 2 - need,
            "heap target size overflow");
  size_t min_cells = live + need;
  size_t target = min_cells + min_cells + 4096;
  size_t want = minimum;
  while (want < target) {
    ax_assume(want <= max_cells / 2, "heap capacity overflow");
    want *= 2;
  }
  return want;
}

static int pl_gc_trace_level(void) {
  static int level = -1;
  int v = __atomic_load_n(&level, __ATOMIC_RELAXED);
  if (v < 0) {
    const char* s = getenv("PL_GC_TRACE");
    v = (s && s[0] && s[0] != '0') ? atoi(s) : 0;
    __atomic_store_n(&level, v, __ATOMIC_RELAXED);
  }
  return v;
}

static uint64_t pl_gc_mono_ns(void) {
#ifdef ENKI_WASM
  return 0;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static void pl_gc_resize(pl_thread* t, pl_heap* h, size_t want) {
  size_t old_cells = h->cells;
  pl_cell* nfrom = pl_space_alloc(want);
  pl_cell* nto = pl_space_alloc(want);
  pl_cell* old_from = h->from;
  pl_cell* old_to = h->to;
  pl_collect_into(t, h, nfrom);
  h->from = nfrom;
  h->to = nto;
  h->cells = want;
  h->limit = h->from + want;
  pl_space_free(old_from, old_cells);
  pl_space_free(old_to, old_cells);
}

static void pl_gc_grow(pl_thread* t, pl_heap* h, size_t need_cells) {
  size_t want = pl_gc_target_cells(h->live_cells, need_cells, h->cells);
  pl_gc_resize(t, h, want);
}

/* ── Generational minor collection (nursery -> non-moving old_heap) ────── */

typedef struct pl_minor_ctx {
  pl_heap* h;
  struct pl_old_heap* old;
  uintptr_t nursery_lo;
  uintptr_t nursery_hi;
  pl_old_promo_item** promo;
  size_t promoted_cells;
#ifdef PL_CACHE_STATS
  pl_thread* thread;
#endif
} pl_minor_ctx;

static pl_val pl_minor_forward(pl_minor_ctx* mc, pl_val v) {
#ifdef PL_CACHE_STATS
  mc->thread->cache_stats.gc_pointer_slots++;
#endif
  for (;;) {
    if (pl_is_nat63(v))
      return v;
    uintptr_t addr = pl_addr(v);
    if (addr < mc->nursery_lo || addr >= mc->nursery_hi) {
      /* Store values and non-moving old-gen values are O(1) terminals. */
#ifdef PL_CACHE_STATS
      mc->thread->cache_stats.gc_store_terminals++;
#endif
      return v;
    }
    pl_cell* p = pl_ptr(v);
    pl_cell hdr = p[0];
    pl_kind kind = pl_hdr_kind(hdr);
    assert(kind != PL_K_PAD);
    if (kind == PL_K_FWD)
      return (pl_val)p[1];
    if (kind == PL_K_IND) {
#ifdef PL_CACHE_STATS
      mc->thread->cache_stats.gc_indirections++;
#endif
      v = (pl_val)p[1];
      continue;
    }
    uint32_t cells = pl_hdr_cells(hdr);
#ifndef NDEBUG
    ax_assume(cells != 0 &&
                  (size_t)cells <= (mc->nursery_hi - addr) / sizeof(pl_cell),
              "minor collector observed invalid nursery object size");
#endif
    old_span* sp = NULL;
    pl_cell* np = pl_old_alloc_locked(mc->old, cells, &sp);
    mc->promoted_cells += cells;
#ifdef PL_CACHE_STATS
    mc->thread->cache_stats.gc_copied_objects++;
    mc->thread->cache_stats.gc_copied_cells += cells;
#endif
    memcpy(np, p, cells * sizeof(pl_cell));
    pl_val nv = pl_make(pl_tag_for_kind(kind), np);
    p[0] = pl_hdr_make(PL_K_FWD, 0, 0, cells);
    p[1] = nv;
    ax_arrpush(*mc->promo, ((pl_old_promo_item){np, sp}));
    return nv;
  }
}

static void pl_minor_visit(pl_val* slot, void* gc_ctx) {
  pl_minor_ctx* mc = gc_ctx;
#ifdef PL_CACHE_STATS
  mc->thread->cache_stats.gc_root_slots++;
#endif
  *slot = pl_minor_forward(mc, *slot);
}

static void pl_minor_scan_obj(pl_minor_ctx* mc, pl_cell* scan, old_span* sp,
                              bool is_remset) {
  pl_cell hdr = scan[0];
  pl_kind kind = pl_hdr_kind(hdr);
  uint32_t cells = pl_hdr_cells(hdr);
  uint32_t first = 0, count = 0;
  pl_store* store = mc->h->store;
  switch (kind) {
  case PL_K_PAD:
  case PL_K_NAT:
  case PL_K_WORMHOLE:
    return;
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
    ax_assume(pl_pin_is_proxy(scan) && pl_hdr_meta(hdr) == 0 &&
                  cells == PL_PIN_CELLS(0),
              "canonical PIN appeared in a moving heap");
    /* Mark span so GC2 Pause 1 always sees this proxy even if resolved later.
     */
    if (sp)
      pl_old_span_mark_store_ref(sp);
    else
      pl_old_mark_store_ref(mc->h, scan);
    pl_val target = pl_pin_proxy_target(scan);
    if (target == 0) {
      pl_val nv = pl_minor_forward(mc, (pl_val)scan[5]);
      if (is_remset)
        __atomic_store_n(&scan[5], nv, __ATOMIC_RELEASE);
      else
        scan[5] = nv;
    } else {
      if (is_remset) {
        pl_val old_body = (pl_val)scan[5];
        if (old_body != 0)
          pl_old_barrier_edge(mc->h, scan, old_body, 0);
        __atomic_store_n(&scan[5], (pl_cell)0, __ATOMIC_RELEASE);
      } else {
        scan[5] = 0;
      }
    }
    return;
  }
  default:
    ax_abort("minor_scan: bad kind %d", (int)kind);
  }
  for (uint32_t i = first; i < first + count; i++) {
    pl_val nv = pl_minor_forward(mc, (pl_val)scan[i]);
    if (is_remset)
      __atomic_store_n(&scan[i], nv, __ATOMIC_RELEASE);
    else
      scan[i] = nv;
    if (store != NULL && !pl_is_nat63(nv) && pl_store_owns(store, nv)) {
      if (sp)
        pl_old_span_mark_store_ref(sp);
      else
        pl_old_mark_store_ref(mc->h, scan);
    }
  }
}

static pl_val pl_minor_live_update_target(pl_minor_ctx* mc, pl_val value) {
  if (value == 0)
    return 0;
  uintptr_t addr = pl_addr(value);
  if (addr < mc->nursery_lo || addr >= mc->nursery_hi)
    return value; /* store or old-gen */
  pl_cell* p = pl_ptr(value);
  return pl_hdr_kind(p[0]) == PL_K_FWD ? (pl_val)p[1] : 0;
}

static void pl_minor_collect_update_targets(pl_minor_ctx* mc, pl_thread* th) {
  size_t out = 0;
  for (size_t i = 0; i < th->fsp; i++) {
    pl_frame* fr = &th->fstack[i];
    if (fr->kind != PL_F_UPD)
      continue;
    uint32_t previous_count = fr->argc;
    size_t previous_base = fr->argbase;
    pl_val first = pl_minor_live_update_target(mc, fr->a);
    uint32_t count = first != 0;
    size_t start = out;
    for (uint32_t j = 1; j < previous_count; j++) {
      pl_val value =
          pl_minor_live_update_target(mc, th->ustack[previous_base + j - 1]);
      if (value == 0)
        continue;
      if (count == 0)
        first = value;
      else
        th->ustack[out++] = value;
      count++;
    }
    fr->a = first;
    fr->argbase = (uint32_t)start;
    fr->argc = count;
  }
  th->usp = out;
}

static void pl_minor_collect(pl_thread* t, pl_heap* h, size_t need_cells,
                             bool force_major) {
#ifndef PL_CACHE_STATS
  (void)t;
#endif
#ifndef NDEBUG
  ax_assume(h->forbid_depth == 0, "collection inside a no-collect window (I1)");
#endif
  int trace = pl_gc_trace_level();
  bool diag = ax_diag_enabled();
  uint64_t t0 = (trace || diag) ? pl_gc_mono_ns() : 0;
  size_t before_used = (size_t)(h->free - h->from);

  struct pl_old_heap* old = h->old;
  pl_old_lock(old);
  pl_old_promo_item** promo = pl_old_promo_buf(old);
  if (*promo)
    ax_arrclear(*promo);

  pl_minor_ctx mc = {
      .h = h,
      .old = old,
      .nursery_lo = (uintptr_t)h->from,
      .nursery_hi = (uintptr_t)h->free,
      .promo = promo,
#ifdef PL_CACHE_STATS
      .thread = t,
#endif
  };
#ifdef PL_CACHE_STATS
  t->cache_stats.gc_collections++;
#endif

  for (size_t i = 0; i < h->nroots; i++)
    h->roots[i].fn(pl_minor_visit, &mc, h->roots[i].ctx);
  for (pl_thread* th = h->threads; th; th = th->gc2_next)
    memset(th->op_memo, 0, sizeof(th->op_memo));

  for (size_t r = 0; r < h->remset_n; r++) {
    pl_cell* rp = h->remset[r];
    pl_old_clear_rem_bit(old, rp);
    pl_minor_scan_obj(&mc, rp, NULL, true);
  }
  h->remset_n = 0;

  for (ptrdiff_t idx = 0; idx < ax_arrlen(*promo); idx++) {
    pl_old_promo_item it = (*promo)[idx];
    pl_minor_scan_obj(&mc, it.ptr, it.span, false);
  }

  for (size_t i = 0; i < h->nroots; i++)
    if (h->roots[i].fn == pl_thread_roots)
      pl_minor_collect_update_targets(&mc, h->roots[i].ctx);

  pl_old_unlock(old);

  /* Nursery is now 100% empty. Reuse the hot nursery buffer without madvise
   * unless resizing to/from PL_NURSERY_TARGET_CELLS. */
  if (h->to != NULL) {
    pl_space_free(h->to, h->cells);
    h->to = NULL;
  }
  size_t want = pl_gc_target_cells(0, need_cells, PL_NURSERY_TARGET_CELLS);
  if (h->cells != want) {
    pl_space_free(h->from, h->cells);
    h->from = pl_space_alloc(want);
    h->cells = want;
  }
  h->free = h->from;
  h->limit = h->from + h->cells;
  h->live_cells = 0;
  h->diag_nursery_cum_bytes += (uint64_t)(before_used * sizeof(pl_cell));
  h->diag_promo_cum_bytes += (uint64_t)(mc.promoted_cells * sizeof(pl_cell));
  if (ax_unlikely(pl_law_prof_enabled)) {
    pl_law_prof_on_minor_gc(t, (uint64_t)(before_used * sizeof(pl_cell)),
                            (uint64_t)(mc.promoted_cells * sizeof(pl_cell)));
  }

  /* Drive Old-Gen concurrent SATB mark / remark / sweep state machine now that
   * the nursery and remset are completely empty. */
  pl_old_maybe_step_major(t, h, force_major);

  if (trace || diag) {
    uint64_t t1 = pl_gc_mono_ns();
    if (diag) {
      ax_diag_emit_at(t1, AX_DCAT_GC, AX_DK_GC1_MINOR, AX_DPH_COMPLETE,
                      t1 - t0, (uint64_t)(before_used * sizeof(pl_cell)),
                      (uint64_t)(mc.promoted_cells * sizeof(pl_cell)),
                      (uint64_t)pl_old_allocated_bytes(old));
    }
    if (trace) {
      double ms = (double)(t1 - t0) / 1e6;
      if (ms >= 0.5 || trace >= 2) {
        fprintf(stderr,
                "[GC-minor] dt=%.2fms promo=%.2fMB used=%.2fMB old_alloc=%.2fMB "
                "old_live=%.2fMB\n",
                ms,
                (double)(mc.promoted_cells * sizeof(pl_cell)) / (1024.0 * 1024.0),
                (double)(before_used * sizeof(pl_cell)) / (1024.0 * 1024.0),
                (double)pl_old_allocated_bytes(old) / (1024.0 * 1024.0),
                (double)pl_old_live_bytes(old) / (1024.0 * 1024.0));
      }
    }
  }
}

static void pl_gc_collect(pl_thread* t, pl_heap* h, size_t need_cells) {
  if (h->old != NULL) {
    pl_minor_collect(t, h, need_cells, false);
    return;
  }
  int trace = pl_gc_trace_level();
  bool diag = ax_diag_enabled();
  uint64_t t0 = (trace || diag) ? pl_gc_mono_ns() : 0;
  size_t before_used = (size_t)(h->free - h->from);
  size_t before_cells = h->cells;
  pl_gc_scavenge(t, h);
  /* Upgrade to generational nursery + non-moving buddy/slab old generation once
   * live data crosses PL_OLD_ACTIVATE_LIVE_CELLS (2 MiB). Tiny short-lived
   * actor heaps stay in classic semispace with zero mmap/thread overhead. */
#ifndef ENKI_WASM
  if (h->live_cells >= PL_OLD_ACTIVATE_LIVE_CELLS) {
    if (pl_old_new(h) != NULL) {
      pl_minor_collect(t, h, need_cells, false);
      return;
    }
  }
#endif
  int resized = 0;
  /* Copying a large live set for less than one live-set of new allocation
   * causes long, frequent pauses. Grow at ceil(cells/2), with slack so the
   * next collection cannot immediately grow again for the same survivors. */
  if (h->live_cells + need_cells > h->cells / 2 ||
      need_cells > (size_t)(h->limit - h->free)) {
    pl_gc_grow(t, h, need_cells);
    resized = 1;
  } else if (h->cells * sizeof(pl_cell) > ((size_t)64 << 20) &&
             h->live_cells <= h->cells / 8) {
    size_t want = pl_gc_target_cells(h->live_cells, need_cells,
                                     ((size_t)64 << 20) / sizeof(pl_cell));
    if (want < h->cells) {
      pl_gc_resize(t, h, want);
      resized = -1;
    }
  }
  if (trace) {
    uint64_t t1 = pl_gc_mono_ns();
    double ms = (double)(t1 - t0) / 1e6;
    if (ms >= 0.5 || trace >= 2) {
      fprintf(stderr,
              "[GC-local] dt=%.2fms live=%.2fMB used=%.2fMB cap=%.2fMB->%.2fMB "
              "resized=%d\n",
              ms, (double)(h->live_cells * sizeof(pl_cell)) / (1024.0 * 1024.0),
              (double)(before_used * sizeof(pl_cell)) / (1024.0 * 1024.0),
              (double)(before_cells * sizeof(pl_cell)) / (1024.0 * 1024.0),
              (double)(h->cells * sizeof(pl_cell)) / (1024.0 * 1024.0),
              resized);
    }
  }
}

void pl_invariant_failed(const char* file, int line, const char* func,
                         const char* what) {
  fprintf(stderr, "%s:%d: %s: Assertion failed: %s\n", file, line, func, what);
  fflush(stderr);
  abort();
}

void pl_gc_reserve_slow(pl_thread* t, size_t cells) {
  pl_heap* h = t->heap;
#ifndef PL_GC_STRESS
  if (ax_likely(h->free + cells <= h->limit))
    return;
#endif
  pl_gc_collect(t, h, cells);
  ax_assume(h->free + cells <= h->limit, "heap exhausted after grow");
}

size_t pl_gc_headroom(pl_thread* t) {
  return (size_t)(t->heap->limit - t->heap->free);
}

size_t pl_gc_live_cells(pl_heap* h) {
  if (h->old != NULL) {
    size_t old_b = pl_old_live_bytes(h->old);
    if (old_b == 0)
      old_b = pl_old_allocated_bytes(h->old);
    return h->live_cells + old_b / sizeof(pl_cell);
  }
  return h->live_cells;
}

bool pl_gc_collect_if_pressure(pl_thread* t, size_t allocation_floor_cells) {
  pl_heap* h = t->heap;
  size_t used_cells = (size_t)(h->free - h->from);
  if (h->old != NULL) {
    if (used_cells == 0 || used_cells < allocation_floor_cells)
      return false;
    pl_minor_collect(t, h, 0, false);
    return true;
  }
  ax_assume(used_cells >= h->live_cells,
            "heap frontier precedes last live-set size");
  size_t allocated_cells = used_cells - h->live_cells;
  size_t threshold = h->live_cells > allocation_floor_cells
                         ? h->live_cells
                         : allocation_floor_cells;
  if (allocated_cells == 0 || allocated_cells < threshold)
    return false;
  pl_gc_collect(t, h, 0);
  return true;
}

void pl_gc_collect_now(pl_thread* t) {
  pl_gc_collect(t, t->heap, 0);
}

void pl_gc_trim(pl_thread* t) {
  pl_heap* h = t->heap;
  if (h->old != NULL) {
    pl_minor_collect(t, h, 0, true);
    if (h->cells > 4096) {
      pl_space_free(h->from, h->cells);
      h->from = pl_space_alloc(4096);
      h->cells = 4096;
      h->free = h->from;
      h->limit = h->from + 4096;
    }
    return;
  }
  pl_gc_collect(t, h, 0);
  if (h->old != NULL) {
    pl_minor_collect(t, h, 0, true);
    if (h->cells > 4096) {
      pl_space_free(h->from, h->cells);
      h->from = pl_space_alloc(4096);
      h->cells = 4096;
      h->free = h->from;
      h->limit = h->from + 4096;
    }
    return;
  }
  size_t want = pl_gc_target_cells(h->live_cells, 0, 4096);
  if (want >= h->cells)
    return;
  size_t old_cells = h->cells;
  pl_cell* old_from = h->from;
  pl_cell* old_to = h->to;
  pl_cell* next = pl_space_alloc(want);
  pl_collect_into(t, h, next);
  h->from = next;
  h->to = pl_space_alloc(want);
  h->cells = want;
  h->limit = next + want;
  pl_space_free(old_from, old_cells);
  pl_space_free(old_to, old_cells);
}

/* ── Thread ────────────────────────────────────────────────────────────── */

static _Atomic uint64_t pl_next_profile_lane = 1;

static void pl_thread_roots(pl_root_visit visit, void* gc_ctx, void* src_ctx) {
  pl_thread* t = src_ctx;
  /* pl_forward is the identity on direct nats, and stack slots and frame
   * roots are mostly nats (pl_fpush zeroes a/b): test the tag inline
   * rather than paying an indirect call per slot to learn that. */
  for (size_t i = 0; i < t->vsp; i++)
    if (!pl_is_nat63(t->vstack[i]))
      visit(&t->vstack[i], gc_ctx);
  for (size_t i = 0; i < t->fsp; i++) {
#ifdef PL_CACHE_STATS
    if ((unsigned)t->fstack[i].kind < PL_CACHE_FRAME_CAP)
      t->cache_stats.gc_frame_kinds[t->fstack[i].kind]++;
#endif
    if (t->fstack[i].kind != PL_F_UPD && !pl_is_nat63(t->fstack[i].a))
      visit(&t->fstack[i].a, gc_ctx);
    if (!pl_is_nat63(t->fstack[i].b))
      visit(&t->fstack[i].b, gc_ctx);
  }
  visit(&t->exn, gc_ctx);
  visit(&t->resume_val, gc_ctx);
  visit(&t->blocked_on, gc_ctx);
  visit(&t->result, gc_ctx);
  for (size_t i = 0; i < t->profile_zone_n; i++)
    visit(&t->profile_zones[i].handle, gc_ctx);
}

pl_thread* pl_thread_new(pl_heap* h) {
  pl_thread* t = calloc(1, sizeof(*t));
  ax_assume(t != NULL, "oom");
  t->heap = h;
  t->vcap = 4096;
  t->vstack = malloc(t->vcap * sizeof(pl_val));
  t->fcap = 4096;
  t->fstack = malloc(t->fcap * sizeof(pl_frame));
  ax_assume(t->vstack != NULL && t->fstack != NULL, "oom");
#ifdef PL_CACHE_STATS
  ax_assume(pthread_once(&pl_cache_stats_once, pl_cache_stats_register) == 0,
            "pthread_once");
#endif
  t->fuel = UINT64_MAX; /* fuel is inert outside pl_thread_run */
  t->profile_next_generation = 1;
  t->profile_lane =
      atomic_fetch_add_explicit(&pl_next_profile_lane, 1, memory_order_relaxed);
  ax_assume(t->profile_lane != 0, "profile lane id exhausted");
  if (h->store != NULL)
    pl_store_lock(h->store);
  pl_gc_add_root_source(h, pl_thread_roots, t);
  t->gc2_next = h->threads;
  h->threads = t;
  if (h->store != NULL)
    pl_store_unlock(h->store);
  return t;
}

void pl_thread_free(pl_thread* t) {
  if (t == NULL)
    return;
  pl_nogfx_shutdown(t);
  pl_buffer_shutdown(t);
  pl_profile_thread_free(t);
#ifdef PL_CACHE_STATS
  pl_cache_stats_merge(&t->cache_stats);
#endif
  pl_store* store = t->heap->store;
  if (store != NULL)
    pl_store_lock(store);
  pl_gc_del_root_source(t->heap, pl_thread_roots, t);
  pl_thread** at = &t->heap->threads;
  while (*at != t) {
    ax_assume(*at != NULL, "unregistered thread");
    at = &(*at)->gc2_next;
  }
  *at = t->gc2_next;
  if (store != NULL)
    pl_store_unlock(store);
  free(t->vstack);
  free(t->fstack);
  free(t->ustack);
  free(t);
}

void pl_vstack_grow(pl_thread* t) {
  t->vcap *= 2;
  /* frames hold vstack offsets as u32 */
  ax_assume(t->vcap <= UINT32_MAX, "vstack exceeds u32 frame offsets");
  t->vstack = realloc(t->vstack, t->vcap * sizeof(pl_val));
  ax_assume(t->vstack != NULL, "oom");
}

void pl_fstack_grow(pl_thread* t) {
  t->fcap *= 2;
  t->fstack = realloc(t->fstack, t->fcap * sizeof(pl_frame));
  ax_assume(t->fstack != NULL, "oom");
}

void pl_ustack_grow(pl_thread* t) {
  size_t next = t->ucap == 0 ? 64 : t->ucap * 2;
  ax_assume(next > t->ucap && next <= UINT32_MAX &&
                next <= SIZE_MAX / sizeof(pl_val),
            "update stack exceeds u32 frame offsets");
  t->ustack = realloc(t->ustack, next * sizeof(pl_val));
  ax_assume(t->ustack != NULL, "oom");
  t->ucap = next;
}
