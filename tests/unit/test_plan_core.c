#include "test.h"
#include <string.h>

#include "axsys/ds.h"
#include "../../pkg/plan/src/store_internal.h"
#include "test_plan.h"

/* ── Value representation ──────────────────────────────────────────────── */

TEST(value, tagged_pointer_address_views) {
  pl_cell cells[2] = {UINT64_C(0x123456789abcdef0), 0};
  pl_val v = pl_make(PL_TAG_APP, cells);

  ASSERT_EQ(pl_addr(v), (uintptr_t)cells);
  ASSERT_EQ(pl_ptr(v)[0], cells[0]);
#if AX_USE_TBI
  ASSERT_EQ((uintptr_t)pl_ptr(v), (uintptr_t)v);
#else
  ASSERT_EQ((uintptr_t)pl_ptr(v), (uintptr_t)cells);
#endif
}

TEST(value, direct_nat_boundary) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  pl_gc_reserve(t, PL_NAT_CELLS(1));
  pl_val small = pl_mk_nat_u64(t, PL_NAT63_MAX);
  ASSERT(pl_is_nat63(small));

  pl_gc_reserve(t, PL_NAT_CELLS(1));
  pl_val big = pl_mk_nat_u64(t, PL_NAT63_MAX + 1);
  ASSERT(!pl_is_nat63(big));
  ASSERT_EQ(pl_tag(big), PL_TAG_NAT);
  ASSERT(pl_is_whnf(big));
  ASSERT_EQ(pl_nat_u64_clamp(big), PL_NAT63_MAX + 1);

  test_rt_free(&rt);
}

TEST(value, nat_trim_canonicalizes) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  pl_gc_reserve(t, PL_NAT_CELLS(3));
  pl_cell* start = t->heap->free;
  uint64_t* limbs;
  pl_val v = pl_mk_nat_limbs(t, 3, &limbs);
  limbs[0] = 42;
  limbs[1] = 0;
  limbs[2] = 0;
  v = pl_nat_trim(t, v);
  ASSERT_EQ(v, 42); /* trims to a direct nat */
  ASSERT(t->heap->free == start);

  test_rt_free(&rt);
}

TEST(value, nat_trim_rewinds_boxed_tail) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_gc_reserve(t, PL_NAT_CELLS(3) + PL_NAT_CELLS(1));
  pl_cell* start = t->heap->free;
  uint64_t* limbs;
  pl_val v = pl_mk_nat_limbs(t, 3, &limbs);
  limbs[0] = 17;
  limbs[1] = 1;
  limbs[2] = 0;
  ASSERT_EQ(pl_nat_trim(t, v), v);
  ASSERT_EQ(pl_hdr_cells(start[0]), PL_NAT_CELLS(2));
  ASSERT_EQ(pl_nat_limbs(start), 2);
  ASSERT(t->heap->free == start + PL_NAT_CELLS(2));

  /* Repeated trimming is a no-op, and the next allocation uses the tail. */
  ASSERT_EQ(pl_nat_trim(t, v), v);
  pl_cell* tail = t->heap->free;
  pl_vpush(t, v);
  pl_val next = pl_mk_nat_u64(t, UINT64_MAX);
  ASSERT_EQ(pl_addr(next), (uintptr_t)tail);
  ASSERT_EQ(pl_nat_limb_at(t->vstack[0], 0), 17);
  ASSERT_EQ(pl_nat_limb_at(t->vstack[0], 1), 1);
  test_rt_free(&rt);
}

TEST(value, nat_trim_zero_reclaims_whole_allocation) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_gc_reserve(t, PL_NAT_CELLS(3));
  pl_cell* start = t->heap->free;
  uint64_t* limbs;
  pl_val v = pl_mk_nat_limbs(t, 3, &limbs);
  memset(limbs, 0, 3 * sizeof(*limbs));
  ASSERT_EQ(pl_nat_trim(t, v), 0);
  ASSERT(t->heap->free == start);
  test_rt_free(&rt);
}

TEST(value, nat_trim_padding_preserves_next_object_and_collects) {
  /* Include the header-only case as well as a multi-cell padding object. */
  for (uint32_t spare = 1; spare <= 3; spare += 2) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    pl_gc_reserve(t, PL_NAT_CELLS(1 + spare) + PL_NAT_CELLS(1));
    pl_cell* start = t->heap->free;
    uint64_t* limbs;
    pl_val v = pl_mk_nat_limbs(t, 1 + spare, &limbs);
    limbs[0] = UINT64_C(1) << 63;
    memset(limbs + 1, 0, spare * sizeof(*limbs));
    pl_val next = pl_mk_nat_u64(t, UINT64_MAX);
    pl_cell* end = t->heap->free;
    ASSERT_EQ(pl_nat_trim(t, v), v);
    ASSERT(t->heap->free == end);
    ASSERT_EQ(pl_hdr_cells(start[0]), PL_NAT_CELLS(1));
    ASSERT_EQ(pl_nat_limbs(start), 1);
    pl_cell* pad = start + pl_hdr_cells(start[0]);
    ASSERT_EQ(pl_hdr_kind(pad[0]), PL_K_PAD);
    ASSERT_EQ(pl_hdr_cells(pad[0]), spare);
    ASSERT_EQ((uintptr_t)(pad + pl_hdr_cells(pad[0])), pl_addr(next));
    ASSERT_EQ(pl_nat_u64_clamp(next), UINT64_MAX);

    pl_vpush(t, v);
    pl_vpush(t, next);
    pl_vpush(t, v); /* aliases must still forward correctly */
    pl_gc_collect_now(t);
    ASSERT_EQ(pl_gc_live_cells(rt.heap), 2 * PL_NAT_CELLS(1));
    ASSERT_EQ(pl_nat_u64_clamp(t->vstack[0]), UINT64_C(1) << 63);
    ASSERT_EQ(pl_nat_u64_clamp(t->vstack[1]), UINT64_MAX);
    ASSERT_EQ(t->vstack[0], t->vstack[2]);
    test_rt_free(&rt);
  }
}

TEST(value, nat_trim_direct_pads_whole_older_allocation) {
  const uint64_t values[] = {0, 42};
  for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    pl_gc_reserve(t, PL_NAT_CELLS(3) + PL_NAT_CELLS(1));
    pl_cell* start = t->heap->free;
    uint64_t* limbs;
    pl_val v = pl_mk_nat_limbs(t, 3, &limbs);
    limbs[0] = values[i];
    limbs[1] = limbs[2] = 0;
    pl_val next = pl_mk_nat_u64(t, UINT64_MAX);
    pl_cell* end = t->heap->free;
    ASSERT_EQ(pl_nat_trim(t, v), values[i]);
    ASSERT(t->heap->free == end);
    ASSERT_EQ(pl_hdr_kind(start[0]), PL_K_PAD);
    ASSERT_EQ(pl_hdr_cells(start[0]), PL_NAT_CELLS(3));
    ASSERT_EQ((uintptr_t)(start + pl_hdr_cells(start[0])), pl_addr(next));
    pl_vpush(t, next);
    pl_gc_collect_now(t);
    ASSERT_EQ(pl_gc_live_cells(rt.heap), PL_NAT_CELLS(1));
    ASSERT_EQ(pl_nat_u64_clamp(t->vstack[0]), UINT64_MAX);
    test_rt_free(&rt);
  }
}

TEST(value, app_need_cache) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  pl_val law = test_law(t, 3, 0, 1);
  ASSERT_EQ(pl_arity(law), 3);
  pl_val a1 = test_app1(t, law, 7);
  ASSERT_EQ(pl_arity(a1), 2);

  pl_vpush(t, a1);
  pl_gc_reserve(t, PL_APP_CELLS(2));
  pl_val a2 = pl_mk_app_snoc(t, pl_vpop(t), 8);
  ASSERT_EQ(pl_arity(a2), 1);

  /* inert app: nat head has arity 0 */
  pl_val row = test_app2(t, 0, 1, 2);
  ASSERT_EQ(pl_arity(row), 0);

  test_rt_free(&rt);
}

TEST(value, env_constructor_zeroes_slots) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  pl_gc_reserve(t, PL_ENV_CELLS(4));
  pl_val env = pl_mk_env(t, 4);
  pl_cell* p = pl_as(PL_TAG_ENV, env);
  ASSERT_NOT_NULL(p);
  for (uint32_t i = 0; i < 4; i++)
    ASSERT_EQ(pl_env_slots(p)[i], 0);

  test_rt_free(&rt);
}

/* ── Nat arithmetic ────────────────────────────────────────────────────── */

TEST(nat, add_carries_across_boundary) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  size_t a = t->vsp;
  pl_vpush(t, PL_NAT63_MAX);
  pl_vpush(t, 1);
  pl_val sum = pl_nat_add(t, &t->vstack[a], &t->vstack[a + 1]);
  ASSERT(!pl_is_nat63(sum));
  ASSERT_EQ(pl_nat_u64_clamp(sum), UINT64_C(1) << 63);

  /* and back below the boundary via sub */
  t->vsp = a;
  pl_vpush(t, sum);
  pl_vpush(t, 1);
  pl_val back = pl_nat_sub(t, &t->vstack[a], &t->vstack[a + 1]);
  ASSERT(pl_is_nat63(back));
  ASSERT_EQ(back, PL_NAT63_MAX);

  test_rt_free(&rt);
}

TEST(nat, sub_floors_at_zero) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t a = t->vsp;
  pl_vpush(t, 3);
  pl_vpush(t, 5);
  ASSERT_EQ(pl_nat_sub(t, &t->vstack[a], &t->vstack[a + 1]), 0);
  test_rt_free(&rt);
}

TEST(nat, mul_two_limbs) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t a = t->vsp;
  pl_vpush(t, UINT64_C(0xffffffffffffffff) >> 1);
  pl_vpush(t, 16);
  pl_val p = pl_nat_mul(t, &t->vstack[a], &t->vstack[a + 1]);
  ASSERT(!pl_is_nat63(p));
  ASSERT_EQ(pl_nat_limb_at(p, 0), UINT64_C(0xfffffffffffffff0));
  ASSERT_EQ(pl_nat_limb_at(p, 1), 7);
  test_rt_free(&rt);
}

TEST(nat, divmod_bignum) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t a = t->vsp;
  /* (2^64 + 5) / 3 and mod */
  pl_vpush(t, 0);
  pl_vpush(t, 3);
  pl_gc_reserve(t, PL_NAT_CELLS(2));
  uint64_t* limbs;
  pl_val big = pl_mk_nat_limbs(t, 2, &limbs);
  limbs[0] = 5;
  limbs[1] = 1;
  t->vstack[a] = pl_nat_trim(t, big);
  pl_val q = pl_nat_div(t, &t->vstack[a], &t->vstack[a + 1]);
  pl_vpush(t, q);
  pl_val m = pl_nat_mod(t, &t->vstack[a], &t->vstack[a + 1]);
  /* 2^64+5 = 18446744073709551621 = 3*6148914691236517207 + 0 */
  ASSERT_EQ(pl_nat_u64_clamp(t->vstack[a + 2]), UINT64_C(6148914691236517207));
  ASSERT_EQ(m, 0);
  test_rt_free(&rt);
}

TEST(nat, divmod_trims_quotient_before_remainder) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_gc_reserve(t, PL_NAT_CELLS(3));
  uint64_t* limbs;
  pl_val big = pl_mk_nat_limbs(t, 3, &limbs);
  limbs[0] = limbs[1] = 0;
  limbs[2] = 1; /* 2^128 / 2 = 2^127, remainder zero */
  pl_vpush(t, pl_nat_trim(t, big));
  pl_vpush(t, 2);
  pl_val q = pl_nat_div(t, &t->vstack[0], &t->vstack[1]);
  pl_vpush(t, q);
  ASSERT_EQ(pl_hdr_cells(pl_ptr(q)[0]), PL_NAT_CELLS(2));
  ASSERT_EQ(pl_nat_limb_at(q, 0), 0);
  ASSERT_EQ(pl_nat_limb_at(q, 1), UINT64_C(1) << 63);
  pl_cell* pad = pl_ptr(q) + PL_NAT_CELLS(2);
  ASSERT_EQ(pl_hdr_kind(pad[0]), PL_K_PAD);
  ASSERT_EQ(pl_hdr_cells(pad[0]), 1);
  ASSERT_EQ(pl_nat_mod(t, &t->vstack[0], &t->vstack[1]), 0);
  pl_gc_collect_now(t);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), PL_NAT_CELLS(3) + PL_NAT_CELLS(2));
  ASSERT_EQ(pl_nat_limb_at(t->vstack[2], 1), UINT64_C(1) << 63);
  test_rt_free(&rt);
}

/* LoadVar reference (Plan.hs op 66): (a >> 8*off) mod 2^(8*width) */
TEST(nat, load_var_small_subject) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t a = t->vsp;
  pl_vpush(t, 1);        /* off */
  pl_vpush(t, 2);        /* width */
  pl_vpush(t, 0xCCBBAA); /* subject */
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      0xCCBB);

  /* width >= 8 bytes covers the whole value */
  t->vstack[a] = 0;
  t->vstack[a + 1] = 8;
  t->vstack[a + 2] = 5;
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      5);

  /* offset past a small nat reads zero (shift count would exceed 63) */
  t->vstack[a] = 8;
  t->vstack[a + 1] = 1;
  t->vstack[a + 2] = 0x1234;
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      0);

  test_rt_free(&rt);
}

TEST(nat, load_var_big_subject) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t a = t->vsp;
  pl_vpush(t, 0); /* off */
  pl_vpush(t, 0); /* width */
  pl_vpush(t, 0); /* subject */
  pl_gc_reserve(t, PL_NAT_CELLS(2));
  uint64_t* limbs;
  pl_val big = pl_mk_nat_limbs(t, 2, &limbs);
  limbs[0] = UINT64_C(0x1122334455667788);
  limbs[1] = UINT64_C(0x99AABBCCDDEEFF00);
  t->vstack[a + 2] = pl_nat_trim(t, big);

  /* unaligned read across the limb boundary: bytes 7..8 = {0x11, 0x00} */
  t->vstack[a] = 7;
  t->vstack[a + 1] = 2;
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      0x11);

  /* aligned full-limb read */
  t->vstack[a] = 8;
  t->vstack[a + 1] = 8;
  pl_val r =
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]);
  ASSERT(!pl_is_nat63(r));
  ASSERT_EQ(pl_nat_limb_at(r, 0), UINT64_C(0x99AABBCCDDEEFF00));
  ASSERT_EQ(pl_nat_limb_at(r, 1), 0);

  /* read extending past the end: missing bytes are zero, result canonical */
  t->vstack[a] = 12;
  t->vstack[a + 1] = 8;
  r = pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]);
  ASSERT(pl_is_nat63(r)); /* trimmed: no garbage in the high limbs */
  ASSERT_EQ(r, 0x99AABBCC);

  /* wide window over the whole value returns it unchanged */
  t->vstack[a] = 0;
  t->vstack[a + 1] = 32;
  r = pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]);
  ASSERT_EQ(pl_nat_limb_at(r, 0), UINT64_C(0x1122334455667788));
  ASSERT_EQ(pl_nat_limb_at(r, 1), UINT64_C(0x99AABBCCDDEEFF00));

  /* offset at/past the end reads zero, even for huge offsets */
  t->vstack[a] = 16;
  t->vstack[a + 1] = 4;
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      0);
  t->vstack[a] = UINT64_C(1) << 40;
  t->vstack[a + 1] = 8;
  ASSERT_EQ(
      pl_nat_load_var(t, &t->vstack[a], &t->vstack[a + 1], &t->vstack[a + 2]),
      0);

  test_rt_free(&rt);
}

TEST(nat, from_decimal_roundtrip) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  const char* dec = "340282366920938463463374607431768211456"; /* 2^128 */
  bool ok = false;
  pl_val v = pl_nat_from_decimal(t, dec, strlen(dec), &ok);
  ASSERT(ok);
  ASSERT_EQ(pl_nat_bit_len(v), 129);
  ASSERT_EQ(pl_nat_limb_at(v, 2), 1);

  ok = true;
  ASSERT_EQ(pl_nat_from_decimal(t, "", 0, &ok), 0);
  ASSERT_FALSE(ok);
  test_rt_free(&rt);
}

/* ── Heap / collector ──────────────────────────────────────────────────── */

/* Fill one reservation with a rooted cyclic row and unreachable garbage.
 * No intervening reserve: exact occupancy also works under GC stress. */
static void gc_fill_live_row(pl_thread* t, size_t live_cells) {
  size_t argc = live_cells - PL_APP_CELLS(0);
  pl_val* args = calloc(argc, sizeof(*args));
  ASSERT_NOT_NULL(args);
  for (size_t i = 0; i < argc; i++)
    args[i] = 42;
  pl_gc_reserve(t, t->heap->cells);
  pl_val row = pl_mk_app_from(t, 0, (uint32_t)argc, args);
  pl_app_args(pl_ptr(row))[0] = row;
  pl_vpush(t, row);
  free(args);
  (void)pl_bump(t, pl_gc_headroom(t));
}

TEST(gc, grows_at_half_survival) {
  const size_t capacities[] = {4096, 4097};
  for (size_t c = 0; c < sizeof(capacities) / sizeof(capacities[0]); c++) {
    size_t capacity = capacities[c];
    size_t threshold = capacity - capacity / 2;
    for (size_t live = threshold - 1; live <= threshold + 1; live++) {
      pl_heap* heap = pl_heap_new(capacity, NULL);
      pl_thread* t = pl_thread_new(heap);
      pl_thread* other = pl_thread_new(heap);
      gc_fill_live_row(t, live);
      pl_vpush(other, t->vstack[0]);
      pl_gc_collect_now(t);
      ASSERT_EQ(heap->cells > capacity, live >= threshold);
      ASSERT_EQ(pl_gc_live_cells(heap), live);
      ASSERT_EQ(t->vstack[0], other->vstack[0]);
      pl_cell* row = pl_ptr(t->vstack[0]);
      ASSERT_EQ(pl_hdr_cells(row[0]), live);
      ASSERT_EQ(pl_app_args(row)[0], t->vstack[0]);
      ASSERT_EQ(pl_app_args(row)[pl_app_n(row) - 1], 42);
      size_t grown = heap->cells;
      pl_gc_collect_now(t);
      ASSERT_EQ(heap->cells, grown);
      ASSERT_EQ(t->vstack[0], other->vstack[0]);
      ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], t->vstack[0]);
      pl_thread_free(other);
      pl_thread_free(t);
      pl_heap_free(heap);
    }
  }
}

TEST(gc, pressure_and_reserve_collections_grow_live_heaps) {
  for (size_t mode = 0; mode < 3; mode++) {
    pl_heap* heap = pl_heap_new(65536, NULL);
    pl_thread* t = pl_thread_new(heap);
    gc_fill_live_row(t, 32768);
    size_t need = mode == 2 ? 3 * heap->cells : 1;
    if (mode == 0)
      ASSERT(pl_gc_collect_if_pressure(t, 1));
    else
      pl_gc_reserve(t, need);
    ASSERT(heap->cells > 65536);
    ASSERT(pl_gc_headroom(t) >= need + pl_gc_live_cells(heap));
    ASSERT_EQ(pl_gc_live_cells(heap), 32768);
    ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], t->vstack[0]);
    pl_thread_free(t);
    pl_heap_free(heap);
  }
}

TEST(gc, trim_preserves_growth_headroom) {
  pl_heap* heap = pl_heap_new(262144, NULL);
  pl_thread* t = pl_thread_new(heap);
  gc_fill_live_row(t, 53248);
  pl_gc_trim(t);
  ASSERT(heap->cells < 262144);
  ASSERT(pl_gc_live_cells(heap) < heap->cells - heap->cells / 2);
  size_t trimmed = heap->cells;
  pl_gc_collect_now(t);
  ASSERT_EQ(heap->cells, trimmed);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], t->vstack[0]);
  pl_thread_free(t);
  pl_heap_free(heap);
}

static pl_val test_pin_proxy(pl_thread* t, pl_val body) {
  size_t base = t->vsp;
  pl_vpush(t, body);
  pl_gc_reserve(t, PL_PIN_CELLS(0));
  PL_GC_FORBID(t);
  pl_cell* p = pl_bump(t, PL_PIN_CELLS(0));
  p[0] =
      pl_hdr_make(PL_K_PIN, PL_F_NORMAL | PL_F_PIN_PROXY, 0, PL_PIN_CELLS(0));
  memset(p + 1, 0, 4 * sizeof(pl_cell));
  p[5] = t->vstack[base];
  __atomic_store_n(&p[6], 0, __ATOMIC_RELAXED);
  pl_val proxy = pl_make(PL_TAG_PIN, p);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return proxy;
}

#ifndef PL_GC_STRESS
TEST(gc, pressure_collection_is_amortized) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  ASSERT_FALSE(pl_gc_collect_if_pressure(t, 8));

  pl_gc_reserve(t, 8);
  (void)pl_bump(t, 8); /* unreachable allocation */
  ASSERT_FALSE(pl_gc_collect_if_pressure(t, 9));
  ASSERT(pl_gc_collect_if_pressure(t, 8));
  ASSERT_EQ(pl_gc_live_cells(rt.heap), 0);

  /* Once there is a live set, require at least that much new allocation
   * before copying it again, even when the caller supplies a tiny floor. */
  pl_val args[14] = {0};
  pl_val row = test_app(t, 0, 14, args); /* 16 cells */
  pl_vpush(t, row);
  pl_gc_collect_now(t);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), 16);

  pl_gc_reserve(t, 15);
  (void)pl_bump(t, 15);
  ASSERT_FALSE(pl_gc_collect_if_pressure(t, 1));
  pl_gc_reserve(t, 1);
  (void)pl_bump(t, 1);
  ASSERT(pl_gc_collect_if_pressure(t, 1));

  pl_cell* p = pl_as(PL_TAG_APP, t->vstack[t->vsp - 1]);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_n(p), 14);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), 16);

  test_rt_free(&rt);
}

TEST(gc, reserve_grows_when_live_set_exceeds_half_heap) {
  pl_store* store = pl_store_new_mem();
  pl_heap* heap = pl_heap_new(4096, store);
  pl_thread* t = pl_thread_new(heap);

  /* Pin ~75% of the initial 4096-cell semispace as live data (750 * 4 = 3000
   * cells). Filling the remaining headroom must grow the semispace rather than
   * staying at 4096 cells and thrashing GC every ~1000 cells. */
  pl_val list = 0;
  pl_vpush(t, list);
  size_t slot = t->vsp - 1;
  for (size_t i = 0; i < 750; i++)
    t->vstack[slot] = test_app2(t, 0, i, t->vstack[slot]);
  pl_gc_collect_now(t);
  ASSERT(pl_gc_live_cells(heap) > 2048);

  /* Exhaust remaining headroom with unreachable scratch to trigger slow path.
   */
  size_t scratch = pl_gc_headroom(t) + 64;
  for (size_t done = 0; done < scratch; done += PL_APP_CELLS(2)) {
    pl_gc_reserve(t, PL_APP_CELLS(2));
    pl_val args[2] = {1, 2};
    (void)pl_mk_app_from(t, 0, 2, args);
  }
  /* After growing to maintain <= 50% occupancy, headroom must exceed 4096. */
  ASSERT(pl_gc_headroom(t) >= 4096);

  /* Verify the surviving list is intact. */
  pl_val cur = t->vstack[slot];
  for (size_t i = 750; i-- > 0;) {
    pl_cell* ap = pl_as(PL_TAG_APP, cur);
    ASSERT_NOT_NULL(ap);
    ASSERT_EQ(pl_app_args(ap)[0], i);
    cur = pl_app_args(ap)[1];
  }
  ASSERT_EQ(cur, 0);

  pl_thread_free(t);
  pl_heap_free(heap);
  pl_store_free(store);
}
#endif

TEST(gc, values_survive_collection) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  pl_val row = test_app2(t, 0, 17, PL_NAT63_MAX);
  pl_vpush(t, row);
  size_t slot = t->vsp - 1;

  /* churn enough garbage to force several collections */
  for (int i = 0; i < 100000; i++) {
    pl_gc_reserve(t, PL_APP_CELLS(2));
    pl_val args[2] = {1, 2};
    (void)pl_mk_app_from(t, 0, 2, args);
  }
  pl_gc_collect_now(t);

  pl_val moved = t->vstack[slot];
  pl_cell* p = pl_as(PL_TAG_APP, moved);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_n(p), 2);
  ASSERT_EQ(pl_app_args(p)[0], 17);
  ASSERT_EQ(pl_app_args(p)[1], (pl_val)PL_NAT63_MAX);

  test_rt_free(&rt);
}

TEST(gc, unresolved_pin_proxy_keeps_its_moving_body) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  size_t base = t->vsp;
  pl_vpush(t, test_app2(t, 0, 17, 23));
  t->vstack[base] = test_pin_proxy(t, t->vstack[base]);
  pl_val before = t->vstack[base];
  ASSERT(pl_pin_is_proxy(pl_ptr(before)));
  ASSERT_EQ(pl_pin_proxy_target(pl_ptr(before)), 0);

  pl_gc_collect_now(t);

  pl_val after = t->vstack[base];
  ASSERT_NEQ(after, before);
  pl_cell* proxy = pl_as(PL_TAG_PIN, after);
  ASSERT_NOT_NULL(proxy);
  ASSERT(pl_pin_is_proxy(proxy));
  ASSERT_EQ(pl_pin_proxy_target(proxy), 0);
  pl_cell* body = pl_as(PL_TAG_APP, pl_pin_body(proxy));
  ASSERT_NOT_NULL(body);
  ASSERT_EQ(pl_app_args(body)[0], 17);
  ASSERT_EQ(pl_app_args(body)[1], 23);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), PL_PIN_CELLS(0) + PL_APP_CELLS(2));

  test_rt_free(&rt);
}

TEST(gc, public_pin_needs_no_store) {
  pl_heap* h = pl_heap_new(4096, NULL);
  pl_thread* t = pl_thread_new(h);

  size_t base = t->vsp;
  pl_vpush(t, test_app2(t, 0, 17, 23));
  t->vstack[base] = pl_pin(t, t->vstack[base]);

  pl_cell* proxy = pl_as(PL_TAG_PIN, t->vstack[base]);
  ASSERT_NOT_NULL(proxy);
  ASSERT(pl_pin_is_proxy(proxy));
  ASSERT_EQ(pl_pin_proxy_target(proxy), 0);
  ASSERT_NULL(pl_pin_hash(t->vstack[base]));

  pl_gc_collect_now(t);
  proxy = pl_as(PL_TAG_PIN, t->vstack[base]);
  ASSERT_NOT_NULL(proxy);
  pl_cell* body = pl_as(PL_TAG_APP, pl_pin_body(proxy));
  ASSERT_NOT_NULL(body);
  ASSERT_EQ(pl_app_args(body)[0], 17);
  ASSERT_EQ(pl_app_args(body)[1], 23);

  pl_thread_free(t);
  pl_heap_free(h);
}

TEST(gc, dropped_unsaved_pins_do_not_reach_the_store) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t arena_before = pl_store_mark(rt.store);
  ptrdiff_t pins_before = ax_arrlen(rt.store->pins);
  ptrdiff_t intern_before = ax_hmlen(rt.store->intern);

  for (uint64_t i = 0; i < 10000; i++)
    (void)pl_pin(t, i);
  pl_gc_collect_now(t);

  ASSERT_EQ(pl_gc_live_cells(rt.heap), 0);
  ASSERT_EQ(pl_store_mark(rt.store), arena_before);
  ASSERT_EQ(ax_arrlen(rt.store->pins), pins_before);
  ASSERT_EQ(ax_hmlen(rt.store->intern), intern_before);
  test_rt_free(&rt);
}

TEST(gc, resolved_pin_proxy_retains_only_its_canonical_target) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  uint8_t hash[32] = {1};
  pl_val canonical = pl_store_mk_pin(rt.store, hash, 99, 0, NULL);
  pl_cell* canonical_p = pl_ptr(canonical);

  size_t base = t->vsp;
  pl_vpush(t, test_app2(t, 0, 17, 23));
  t->vstack[base] = test_pin_proxy(t, t->vstack[base]);
  pl_cell* proxy = pl_ptr(t->vstack[base]);
  pl_pin_set_target(proxy, canonical);

  pl_code code = {0};
  pl_pin_set_code(canonical_p, &code);
  ASSERT_EQ(pl_pin_body(proxy), 99);
  ASSERT_EQ(pl_pin_code(proxy), &code);
  ASSERT_EQ(pl_pin_hash_bytes(proxy), pl_pin_hash_bytes(canonical_p));
  ASSERT_EQ(pl_pin_subpins(proxy), pl_pin_subpins(canonical_p));

  pl_gc_collect_now(t);

  proxy = pl_ptr(t->vstack[base]);
  ASSERT(pl_pin_is_proxy(proxy));
  ASSERT_EQ(pl_pin_proxy_target(proxy), canonical);
  ASSERT_EQ(proxy[5], 0); /* obsolete moving body is no longer an edge */
  ASSERT_EQ(pl_pin_body(proxy), 99);
  ASSERT_EQ(pl_pin_code(proxy), &code);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), PL_PIN_CELLS(0));

  pl_pin_set_code(canonical_p, NULL);
  test_rt_free(&rt);
}

TEST(gc, store_values_are_terminal) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  uint8_t hash[32] = {1};
  pl_val pin = pl_store_mk_pin(rt.store, hash, 42, 0, NULL);
  size_t base = t->vsp;
  pl_vpush(t, pin);
  ASSERT(pl_store_owns(rt.store, pin));

  pl_gc_collect_now(t);
  /* the pin val must be unchanged (non-moving store region) */
  ASSERT_EQ(t->vstack[base], pin);

  test_rt_free(&rt);
}

TEST(gc, ind_short_circuit_on_evacuation) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  /* a thunk that evaluates to 42: expr = (0 42) over an empty env */
  size_t base = t->vsp;
  pl_vpush(t, test_app1(t, 0, 42));
  pl_gc_reserve(t, PL_ENV_CELLS(1) + PL_THUNK_CELLS);
  pl_val env = pl_mk_env(t, 1);
  pl_val thunk = pl_mk_thunk(t, env, t->vstack[base]);
  t->vsp = base;
  pl_vpush(t, thunk);

  ASSERT_EQ(pl_whnf(t, t->vstack[base]), 42);
  /* slot now holds an IND; collection should snap it to the target */
  ASSERT_EQ(pl_tag(t->vstack[base]), PL_TAG_DEFER);
  pl_gc_collect_now(t);
  ASSERT_EQ(t->vstack[base], 42);

  test_rt_free(&rt);
}

TEST(gc, bytecode_thunk_scans_args) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  size_t base = t->vsp;
  pl_vpush(t, test_law(t, 1, 0, 1));
  pl_vpush(t, test_app2(t, 0, 11, 12));

  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val thke = pl_mk_thke(t, PL_BAN_SLOW, 2, &t->vstack[base]);
  t->vsp = base;
  pl_vpush(t, thke);

  pl_gc_collect_now(t);

  pl_cell* p = pl_ptr(t->vstack[base]);
  ASSERT_EQ(pl_hdr_kind(p[0]), PL_K_THKE);
  ASSERT_EQ(pl_hdr_cells(p[0]), PL_THKE_CELLS(2));
  ASSERT_EQ(pl_thke_bane(p), PL_BAN_SLOW);

  pl_val* args = pl_thke_args(p);
  ASSERT_EQ(pl_kind_of(args[0]), PL_K_LAW);
  pl_cell* ap = pl_as(PL_TAG_APP, args[1]);
  ASSERT_NOT_NULL(ap);
  ASSERT_EQ(pl_app_args(ap)[0], 11);
  ASSERT_EQ(pl_app_args(ap)[1], 12);

  test_rt_free(&rt);
}

TEST(value, show_big_nat_decimal_owns_its_digits) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  /* A non-printable two-limb nat forces pl_show_nat's GMP decimal path.
   * The digits must be copied into the builder: ax_sb defers, so a
   * referenced-then-freed digit buffer reads freed memory at build time
   * (rendered as stable-length garbage that varies run to run). */
  pl_gc_reserve(t, PL_NAT_CELLS(2));
  uint64_t* limbs;
  pl_val v = pl_mk_nat_limbs(t, 2, &limbs);
  limbs[0] = 0;
  limbs[1] = 1; /* 2^64 */
  v = pl_nat_trim(t, v);

  char* s = pl_show(ax_allocator_system(), v, NULL);
  ASSERT_STR_EQ(s, "18446744073709551616");
  ax_free(ax_allocator_system(), s);

  test_rt_free(&rt);
}

static pl_val call_op66(pl_thread* t, pl_val name, size_t n,
                        const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, test_app(t, name, n, args));
  pl_vpush(t, test_p66(t));
  pl_val out = pl_apply(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_rat(pl_thread* t, pl_val neg, pl_val mag, pl_val den) {
  pl_val f[3] = {neg, mag, den};
  return test_app(t, 0, 3, f);
}

TEST(value, f32_rat_gcd_matmul_primops) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  /* F32Rat(0, 3, 2) == 1.5f (0x3FC00000) and F32Add(1.5, 1.5) == 3.0f. */
  pl_val f32_args[3] = {0, 3, 2};
  pl_val f15 = call_op66(t, ax_s6('F', '3', '2', 'R', 'a', 't'), 3, f32_args);
  ASSERT_EQ(f15, 0x3fc00000u);
  pl_val add_args[2] = {f15, f15};
  pl_val f30 = call_op66(t, ax_s6('F', '3', '2', 'A', 'd', 'd'), 2, add_args);
  ASSERT_EQ(f30, 0x40400000u);
  pl_val ton = call_op66(t, ax_s6('F', '3', '2', 'T', 'o', 'N'), 1, &f30);
  ASSERT_EQ(ton, 3u);

  /* Big-nat F32Rat: (3 * 2^80) / (2 * 2^80) == 1.5f on both GMP and WASM. */
  size_t base = t->vsp;
  pl_gc_reserve(t, PL_NAT_CELLS(2));
  uint64_t* limbs;
  pl_val big3 = pl_mk_nat_limbs(t, 2, &limbs);
  limbs[0] = 0;
  limbs[1] = 3u << 16;
  pl_vpush(t, pl_nat_trim(t, big3));
  pl_gc_reserve(t, PL_NAT_CELLS(2));
  pl_val big2 = pl_mk_nat_limbs(t, 2, &limbs);
  limbs[0] = 0;
  limbs[1] = 2u << 16;
  pl_vpush(t, pl_nat_trim(t, big2));
  pl_val big_f32[3] = {0, t->vstack[base], t->vstack[base + 1]};
  ASSERT_EQ(call_op66(t, ax_s6('F', '3', '2', 'R', 'a', 't'), 3, big_f32),
            0x3fc00000u);

  /* Gcd on big nats: gcd(3 * 2^80, 2 * 2^80) == 2^80. */
  pl_val gcd_args[2] = {t->vstack[base], t->vstack[base + 1]};
  pl_val g = call_op66(t, ax_s3('G', 'c', 'd'), 2, gcd_args);
  ASSERT_EQ(pl_nat_limb_len(g), 2u);
  ASSERT_EQ(pl_nat_limb_at(g, 0), 0u);
  ASSERT_EQ(pl_nat_limb_at(g, 1), 1u << 16);

  /* RatMul must reduce unreduced 63-bit inputs: (2/4) * (3/5) == 3/10. */
  pl_vpush(t, mk_rat(t, 0, 2, 4));
  pl_vpush(t, mk_rat(t, 0, 3, 5));
  pl_val rm_args[2] = {t->vstack[base + 2], t->vstack[base + 3]};
  pl_val rm = call_op66(t, ax_s6('R', 'a', 't', 'M', 'u', 'l'), 2, rm_args);
  pl_cell* rmp = pl_ptr(rm);
  ASSERT_EQ(pl_app_args(rmp)[0], 0u);
  ASSERT_EQ(pl_app_args(rmp)[1], 3u);
  ASSERT_EQ(pl_app_args(rmp)[2], 10u);

  /* RatAdd must normalize negative zero with non-1 denominator: (-0/5) + 0/1 ==
   * 0/1. */
  pl_vpush(t, mk_rat(t, 1, 0, 5));
  pl_vpush(t, mk_rat(t, 0, 0, 1));
  pl_val ra_args[2] = {t->vstack[base + 4], t->vstack[base + 5]};
  pl_val ra = call_op66(t, ax_s6('R', 'a', 't', 'A', 'd', 'd'), 2, ra_args);
  pl_cell* rap = pl_ptr(ra);
  ASSERT_EQ(pl_app_args(rap)[0], 0u);
  ASSERT_EQ(pl_app_args(rap)[1], 0u);
  ASSERT_EQ(pl_app_args(rap)[2], 1u);

  t->vsp = base;
  test_rt_free(&rt);
}
