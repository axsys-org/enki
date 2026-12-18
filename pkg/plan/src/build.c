#include "plan/build.h"

#include <string.h>

#include "axsys/assume.h"
#include "plan/nat.h"
#include "store_internal.h"
#include "gc2_internal.h"

/* gcc -O3's inliner chains the pl_as-returned-NULL fact into
 * pl_arity's APP case and reports an impossible null dereference
 * (APP-tagged vals always carry an address); clang and lower -O
 * levels are clean. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wnull-dereference"
#endif

/* ── Nats ──────────────────────────────────────────────────────────────── */

pl_val pl_mk_nat_u64(pl_thread* t, uint64_t n) {
  if (n <= PL_NAT63_MAX)
    return n;
  pl_cell* p = pl_bump(t, PL_NAT_CELLS(1));
  pl_cache_stat_alloc(t, PL_K_NAT, PL_NAT_CELLS(1));
  p[0] = pl_hdr_make(PL_K_NAT, PL_F_NORMAL, 1, PL_NAT_CELLS(1));
  p[1] = n;
  return pl_make(PL_TAG_NAT, p);
}

pl_val pl_mk_nat_limbs(pl_thread* t, size_t limbs, uint64_t** out) {
  ax_assume(limbs >= 1 && limbs < (1u << 20), "nat limb count out of range");
  pl_cell* p = pl_bump(t, PL_NAT_CELLS(limbs));
  pl_cache_stat_alloc(t, PL_K_NAT, PL_NAT_CELLS(limbs));
  p[0] =
      pl_hdr_make(PL_K_NAT, PL_F_NORMAL, (uint32_t)limbs, PL_NAT_CELLS(limbs));
  *out = (uint64_t*)(p + 1);
  return pl_make(PL_TAG_NAT, p);
}

pl_val pl_nat_trim(pl_thread* t, pl_val v) {
  if (pl_is_nat63(v))
    return v;
  /* Use the canonical address for comparison with the untagged frontier
   * (pl_ptr preserves the top-byte tag on TBI hosts). */
  pl_cell* p = (pl_cell*)pl_addr(v);
  ax_assume(pl_hdr_kind(p[0]) == PL_K_NAT, "trim of non-nat");
  uint32_t allocated = pl_hdr_cells(p[0]);
  uint32_t used = pl_nat_limbs(p);
  uint64_t* limb = pl_nat_limb_ptr(p);
  while (used > 0 && limb[used - 1] == 0)
    used--;
  if (used == 0)
    v = 0;
  else if (used == 1 && limb[0] <= PL_NAT63_MAX)
    v = limb[0];
  uint32_t cells = pl_is_nat63(v) ? 0 : PL_NAT_CELLS(used);
  if (cells != 0)
    p[0] = pl_hdr_make(PL_K_NAT, PL_F_NORMAL, used, cells);
  if (cells < allocated) {
    if (p + allocated == t->heap->free)
      t->heap->free = p + cells;
    else
      p[cells] = pl_hdr_make(PL_K_PAD, 0, 0, allocated - cells);
  }
  return v;
}

/* ── APPs ──────────────────────────────────────────────────────────────── */

pl_val pl_mk_app_cat(pl_thread* t, pl_val f, uint32_t m, const pl_val* args) {
  ax_assume(m >= 1, "empty cat");
  pl_cell* fp = pl_as(PL_TAG_APP, f);
  if (fp == NULL)
    return pl_mk_app_from(t, f, m, args);
  uint32_t n = pl_app_n(fp);
  pl_cell* p = pl_bump(t, PL_APP_CELLS(n + m));
  pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(n + m));
  p[0] = pl_hdr_make(PL_K_APP, 0, pl_need_after(pl_app_head(fp), n + m),
                     PL_APP_CELLS(n + m));
  p[1] = fp[1];
  memcpy(p + 2, fp + 2, n * sizeof(pl_val));
  memcpy(p + 2 + n, args, m * sizeof(pl_val));
  return pl_make(PL_TAG_APP, p);
}

pl_val pl_mk_app_take(pl_thread* t, pl_val app, uint32_t n) {
  pl_cell* ap = pl_as(PL_TAG_APP, app);
  ax_assume(ap != NULL && n >= 1 && n < pl_app_n(ap), "bad app take");
  pl_cell* p = pl_bump(t, PL_APP_CELLS(n));
  pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(n));
  p[0] = pl_hdr_make(PL_K_APP, 0, pl_need_after(pl_app_head(ap), n),
                     PL_APP_CELLS(n));
  p[1] = ap[1];
  memcpy(p + 2, ap + 2, n * sizeof(pl_val));
  return pl_make(PL_TAG_APP, p);
}

/* ── Laws / envs / thunks ──────────────────────────────────────────────── */

pl_val pl_mk_law(pl_thread* t, uint64_t arity, pl_val name, pl_val body) {
  pl_cell* p = pl_bump(t, PL_LAW_CELLS);
  pl_cache_stat_alloc(t, PL_K_LAW, PL_LAW_CELLS);
  p[0] = pl_hdr_make(PL_K_LAW, 0, 0, PL_LAW_CELLS);
  p[1] = arity;
  p[2] = name;
  p[3] = body;
  return pl_make(PL_TAG_LAW, p);
}

pl_val pl_mk_env_uninit(pl_thread* t, uint32_t nslots) {
  pl_cell* p = pl_bump(t, PL_ENV_CELLS(nslots));
  pl_cache_stat_alloc(t, PL_K_ENV, PL_ENV_CELLS(nslots));
  p[0] = pl_hdr_make(PL_K_ENV, 0, 0, PL_ENV_CELLS(nslots));
  return pl_make(PL_TAG_ENV, p);
}

pl_val pl_mk_env(pl_thread* t, uint32_t nslots) {
  pl_val env = pl_mk_env_uninit(t, nslots);
  memset(pl_env_slots(pl_ptr(env)), 0, nslots * sizeof(pl_cell));
  return env;
}

/* ── Mutation sites ───────────────────────────────────────────────── */

void pl_nf_writeback(pl_thread* t, pl_val parent, uint32_t field,
                     pl_val child) {
  pl_cell* p = pl_ptr(parent);
  uint32_t idx;
  switch (pl_hdr_kind(p[0])) {
  case PL_K_APP:
    idx = 1 + field;
    break;
  case PL_K_LAW:
    idx = 2 + field;
    break;
  case PL_K_PIN:
    ax_assume(pl_pin_is_proxy(p) && pl_pin_proxy_target(p) == 0 && field == 0,
              "nf_writeback on a resolved or canonical PIN");
    idx = 5;
    break;
  default:
    ax_abort("nf_writeback on kind %d", (int)pl_hdr_kind(p[0]));
  }
  if (ax_unlikely(pl_heap_is_old(t->heap, p))) {
    pl_old_barrier_edge(t->heap, p, (pl_val)p[idx], child);
    __atomic_store_n(&p[idx], child, __ATOMIC_RELEASE);
    return;
  }
  p[idx] = child;
}

uint32_t pl_nf_nfields(pl_val v) {
  if (pl_is_nat63(v))
    return 0;
  switch (pl_tag(v)) {
  case PL_TAG_APP:
    return pl_app_n(pl_ptr(v)) + 1;
  case PL_TAG_LAW:
    return 2;
  case PL_TAG_PIN:
    return 1;
  default:
    return 0;
  }
}

pl_val pl_nf_field(pl_val v, uint32_t i) {
  pl_cell* p = pl_ptr(v);
  switch (pl_tag(v)) {
  case PL_TAG_APP:
    return (pl_val)p[1 + i];
  case PL_TAG_LAW:
    return (pl_val)p[2 + i];
  case PL_TAG_PIN:
    ax_assume(pl_pin_is_proxy(p) && pl_pin_proxy_target(p) == 0 && i == 0,
              "pl_nf_field on a resolved or canonical PIN");
    return (pl_val)p[5];
  default:
    ax_abort("pl_nf_field on tag 0x%llx", (unsigned long long)pl_tag(v));
  }
}

size_t pl_wormhole_cells(size_t n) {
  size_t max_cells = SIZE_MAX / sizeof(pl_cell);
  if ((uint64_t)max_cells > UINT32_MAX)
    max_cells = UINT32_MAX;
  if (n > (max_cells - 3) * sizeof(pl_cell))
    return 0;
  return 3 + n / sizeof(pl_cell) + (n % sizeof(pl_cell) != 0);
}

pl_val pl_mk_wormhole(pl_thread* t, const void* type, const void* bytes,
                      size_t n) {
  size_t cells = pl_wormhole_cells(n);
  pl_check(cells != 0 && (n == 0 || bytes != NULL), "invalid wormhole buffer");
  pl_store* store = pl_heap_store(t->heap);
  pl_check(store != NULL, "wormholes require a gc2 store");
  pl_cell* p = pl_store_alloc(store, cells);
  pl_cache_stat_alloc(t, PL_K_WORMHOLE, cells);
  p[0] = pl_hdr_make(PL_K_WORMHOLE, 0, 0, (uint32_t)cells);
  p[1] = n;
  p[2] = (pl_cell)(uintptr_t)type;
  if (n != 0) {
    p[cells - 1] = 0;
    memcpy(p + 3, bytes, n);
  }
  return pl_make(PL_TAG_DEFER, p);
}

pl_val pl_mk_resource(pl_thread* t, const void* type, const void* bytes,
                      size_t n, void (*drop)(void*), void* context) {
  pl_val v = pl_mk_wormhole(t, type, bytes, n);
  pl_gc2_set_finalizer(pl_heap_store(t->heap), v, drop, context);
  return v;
}
