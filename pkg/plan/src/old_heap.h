#ifndef PL_OLD_HEAP_H
#define PL_OLD_HEAP_H

#include "plan/heap.h"
#include "plan/store.h"

/* Non-moving buddy+slab Old Generation attached lazily to a pl_heap when live
 * data grows past PL_OLD_ACTIVATE_LIVE_CELLS.
 *
 * Nursery (h->from..h->free) remains a fast bump-allocated young semispace
 * (unchanged SLJIT/AOT/pl_bump fast paths). Minor GC promotes live young
 * objects directly into pl_old_heap; Major GC runs concurrent SATB marking and
 * concurrent bitmask sweeping on a dedicated leaf-lock worker thread. */

#define PL_NURSERY_TARGET_CELLS    ((size_t)1 << 20) /* 8 MiB */
#define PL_OLD_ACTIVATE_LIVE_CELLS ((size_t)1 << 18) /* 2 MiB */

typedef struct old_span old_span;

typedef struct pl_old_promo_item {
  pl_cell* ptr;
  old_span* span;
} pl_old_promo_item;

/* Lifecycle (lazy creation on first promotion, teardown on pl_heap_free). */
struct pl_old_heap* pl_old_new(pl_heap* h);
void pl_old_free(pl_heap* h);

/* Lock around minor GC promotion batches or GC2 Pause 1 access. Pure leaf lock:
 * the old-gen worker thread never acquires store/gc2 locks. */
void pl_old_lock(struct pl_old_heap* old);
void pl_old_unlock(struct pl_old_heap* old);

/* Allocate `cells` in the non-moving buddy+slab old generation (caller holds
 * pl_old_lock). Sets `*out_span` to the owning span. Allocates black while
 * concurrent marking is active. */
pl_cell* pl_old_alloc_locked(struct pl_old_heap* old, size_t cells,
                             old_span** out_span);
void pl_old_span_mark_store_ref(old_span* sp);
void pl_old_clear_rem_bit(struct pl_old_heap* old, pl_cell* p);
bool pl_old_is_marked(struct pl_old_heap* old, pl_val v);
bool pl_old_owns_addr(const struct pl_old_heap* old, uintptr_t addr);
size_t pl_old_live_bytes(const struct pl_old_heap* old);
size_t pl_old_allocated_bytes(const struct pl_old_heap* old);

/* Reusable promotion worklist owned by pl_old_heap (avoids per-minor-GC
 * malloc/free). */
pl_old_promo_item** pl_old_promo_buf(struct pl_old_heap* old);

/* Major GC state machine driven at Minor GC safepoints (nursery MUST be empty
 * and remset empty when called). */
void pl_old_maybe_step_major(pl_thread* t, pl_heap* h, bool force_sync);
void pl_old_request_gc(struct pl_old_heap* old);

/* GC2 integration (called during GC2 Pause 1 with world stopped):
 * - Non-forced GC2: scans allocated slots in spans with has_store_ref == true.
 * - Forced/exact GC2: allocates/clears temporary per-span gc2_seen bitmaps so
 *   gc2.c can trace old-gen precisely from roots. */
void pl_old_gc2_scan_store_refs(struct pl_old_heap* old, pl_store* s,
                                pl_root_visit visit, void* ctx);
void pl_old_gc2_exact_begin(struct pl_old_heap* old);
bool pl_old_gc2_exact_mark(struct pl_old_heap* old, uintptr_t addr);
void pl_old_gc2_exact_end(struct pl_old_heap* old);

#endif
