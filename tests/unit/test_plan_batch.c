#include "test.h"
#include "test_plan.h"
#include "../../pkg/plan/src/batch.h"
#include "../../pkg/plan/src/jit.h"

static bool batching_enabled(void) {
  const char* v = getenv("PL_BATCH");
  return v == NULL || strcmp(v, "0") != 0;
}

static pl_code* decode(pl_thread* t, const pl_val* ops, size_t n) {
  return pl_bytecode_from_val(test_app(t, 0, n, ops));
}

TEST(batch, unary_slot_keeps_moving_argument_and_head_alias) {
  for (unsigned alias = 0; alias < 2; alias++) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    pl_val ops[] = {OP_PUSH_VAR, 1,         OP_PUSH_LIT, 42,    OP_PUSH_SLOT,
                    alias,       OP_MK_APP, 1,           OP_RET};
    pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(c->nbatches, 0);
    ASSERT_EQ(c->ops[2], OP_PUSH_LIT);
#ifndef PL_CACHE_STATS
    ASSERT_EQ(pl_batch_ops(c)[2], OP_LIT_SLOT_APP);
#endif
    pl_vpush(t, pl_pin(t, test_law(t, 1, 0, 0)));
    char error[192];
    ASSERT(
        pl_store_save_root(rt.store, t->vstack[0], NULL, error, sizeof error));
    pl_pin_set_code(pl_ptr(t->vstack[0]), c);
#ifdef PL_SLJIT
    pl_op_t* native = c->jit_ops;
    c->jit_ops = NULL;
#endif
    pl_vpush(t, test_app1(t, 0, 777));
    pl_vpush(t, t->vstack[0]);
    pl_vpush(t, t->vstack[1]);
    pl_gc_reserve(t, PL_THKE_CELLS(2));
    pl_val call = pl_mk_thke(t, PL_BAN_FAST, 2, t->vstack + 2);
    t->vsp = 2;
    pl_thread_start(t, call);
    (void)pl_bump(t, pl_gc_headroom(t));
    ASSERT_EQ(pl_thread_run(t, 100), PL_RUN_DONE);
    pl_gc_collect_now(t);
    pl_cell* row = pl_as(PL_TAG_APP, t->result);
    ASSERT_NOT_NULL(row);
    ASSERT_EQ(pl_app_head(row), 42);
    ASSERT_EQ(pl_app_need(row), 0);
    ASSERT_EQ(pl_app_args(row)[0], alias ? 42 : t->vstack[1]);
#ifdef PL_SLJIT
    c->jit_ops = native;
#endif
    pl_pin_set_code(pl_ptr(t->vstack[0]), NULL);
    pl_bytecode_free(c);
    test_rt_free(&rt);
  }
}

TEST(batch, slot_arithmetic_after_construction_preserves_fuel) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  pl_val ops[] = {OP_PUSH_VAR,   1,
                  OP_PUSH_LIT,   0,
                  OP_PUSH_SLOT,  0,
                  OP_MK_APP,     1,
                  OP_PUSH_LIT,   0,
                  OP_PUSH_SLOT,  1,
                  OP_MK_APP,     1,
                  OP_PUSH_SLOT,  0,
                  OP_PUSH_LIT,   1,
                  OP_CALL_KNOWN, 2,
                  t->vstack[0],  ax_s3('S', 'u', 'b'),
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  ASSERT(c->batches[0].slot_math);
  ASSERT_EQ(c->batches[0].slot_rows, 0);
  ASSERT_EQ(c->batches[0].end, 18);
  ASSERT_EQ(pl_batch_ops(c)[14], OP_SLOT_SUB_LIT);
  pl_vpush(t, pl_pin(t, test_law(t, 1, 0, 0)));
  char error[192];
  ASSERT(pl_store_save_root(rt.store, t->vstack[1], NULL, error, sizeof error));
  pl_pin_set_code(pl_ptr(t->vstack[1]), c);
#ifdef PL_SLJIT
  pl_op_t* native = c->jit_ops;
  c->jit_ops = NULL;
#endif
  pl_op_t* overlay = c->batch_ops;
  for (unsigned fuel = 2; fuel <= 12; fuel++) {
    unsigned reference = 0;
    for (unsigned fast = 0; fast < 2; fast++) {
      c->batch_ops = fast ? overlay : NULL;
      pl_vpush(t, t->vstack[1]);
      pl_vpush(t, 43);
      pl_gc_reserve(t, PL_THKE_CELLS(2));
      pl_val call = pl_mk_thke(t, PL_BAN_FAST, 2, t->vstack + 2);
      t->vsp = 2;
      pl_thread_start(t, call);
      unsigned yields = 0;
      pl_run_status status;
      while ((status = pl_thread_run(t, fuel)) == PL_RUN_YIELDED) {
        ASSERT_LT(++yields, 64);
        pl_gc_collect_now(t);
      }
      ASSERT_EQ(status, PL_RUN_DONE);
      ASSERT_EQ(t->result, 42);
      ASSERT_EQ(t->vsp, 2);
      if (!fast)
        reference = yields;
      ASSERT_EQ(yields, reference);
    }
  }
#ifdef PL_SLJIT
  c->jit_ops = native;
#endif
  pl_pin_set_code(pl_ptr(t->vstack[1]), NULL);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, sharing_gc_and_fuel_match_unbatched) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  /* One delayed application, shared both directly and through a row. */
  pl_val ops[] = {OP_PUSH_LIT, 0,
                  OP_PUSH_VAR, 1,
                  OP_MK_THK,   2,
                  PL_BAN_SLOW, OP_PUSH_LIT,
                  0,           OP_PUSH_SLOT,
                  0,           OP_MK_APP,
                  1,           OP_PUSH_LIT,
                  0,           OP_PUSH_SLOT,
                  0,           OP_PUSH_SLOT,
                  1,           OP_MK_APP,
                  2,           OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  ASSERT_EQ(c->batches[0].cells,
            PL_THKE_CELLS(2) + PL_APP_CELLS(1) + PL_APP_CELLS(2));
  pl_vpush(t, pl_pin(t, test_law(t, 1, 0, 0)));
  char error[192];
  ASSERT(pl_store_save_root(rt.store, t->vstack[0], NULL, error, sizeof error));
  pl_pin_set_code(pl_ptr(t->vstack[0]), c);
  pl_op_t* batch = c->batch_ops;
#ifdef PL_SLJIT
  pl_op_t* native = c->jit_ops;
  if (native) {
    pl_frame frame = {.code = c, .argc = 1, .argbase = 1};
    for (unsigned k = 0; k < 1000; k++)
      ASSERT_EQ(pl_jit_run(t, &frame, 0), 0); /* invalid var: no effects */
    ASSERT(pl_jit_compiled(c));
  }
  c->jit_ops = NULL;
#endif
  for (unsigned env = 0; env < 2; env++) {
    c->max_var = env ? UINT32_MAX : 1;
    for (unsigned fuel = 2; fuel <= 9; fuel++) {
      unsigned expected = 0;
      unsigned modes = 2;
#ifdef PL_SLJIT
      if (native)
        modes = 3;
#endif
      for (unsigned mode = 0; mode < modes; mode++) {
#ifdef PL_SLJIT
        c->jit_ops = mode == 2 ? native : NULL;
#endif
        c->batch_ops = mode ? batch : NULL;
        t->vsp = 1;
        /* A moving input, including collections between every suspension. */
        pl_vpush(t, test_app1(t, 0, 777));
        pl_vpush(t, t->vstack[0]);
        pl_vpush(t, t->vstack[1]);
        pl_gc_reserve(t, PL_THKE_CELLS(2));
        pl_val call = pl_mk_thke(t, PL_BAN_FAST, 2, t->vstack + 2);
        t->vsp = 2;
        pl_thread_start(t, call);
        unsigned yields = 0;
        pl_run_status status;
        while ((status = pl_thread_run(t, fuel)) == PL_RUN_YIELDED) {
          ASSERT_LT(++yields, 100);
          pl_gc_collect_now(t);
        }
        ASSERT_EQ(status, PL_RUN_DONE);
        if (!mode)
          expected = yields;
        ASSERT_EQ(yields, expected);
        pl_gc_collect_now(t);
        pl_cell* result = pl_as(PL_TAG_APP, t->result);
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(pl_app_n(result), 2);
        pl_val thunk = pl_app_args(result)[0];
        pl_cell* row = pl_as(PL_TAG_APP, pl_app_args(result)[1]);
        ASSERT_NOT_NULL(row);
        ASSERT_EQ(pl_app_args(row)[0], thunk);
        ASSERT_EQ(pl_hdr_kind(pl_ptr(thunk)[0]), PL_K_THKE);
        ASSERT_EQ(pl_thke_args(pl_ptr(thunk))[1], t->vstack[1]);
      }
    }
  }
  c->batch_ops = batch;
#ifdef PL_SLJIT
  c->jit_ops = native;
#endif
  pl_pin_set_code(pl_ptr(t->vstack[0]), NULL);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, guard_failure_is_transactional_and_stack_can_grow) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val ops[] = {OP_PUSH_LIT,  0, OP_PUSH_VAR, 1, OP_MK_APP, 1, OP_PUSH_LIT, 0,
                  OP_PUSH_SLOT, 0, OP_MK_APP,   1, OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  pl_frame fr = {.code = c, .argc = 1};
  size_t room = pl_gc_headroom(t);
  ASSERT_EQ(pl_batch_run(t, &fr, 0), 0);
  ASSERT_EQ(t->vsp, 0);
  ASSERT_EQ(pl_gc_headroom(t), room);
  while (t->vsp < t->vcap)
    pl_vpush(t, 42);
  fr.argc = 2;
  fr.argbase = (uint32_t)t->vsp;
  size_t cap = t->vcap;
  ASSERT_EQ(pl_batch_run(t, &fr, 0), c->batches[0].end);
  ASSERT_GT(t->vcap, cap);
  ASSERT_EQ(t->vsp, cap + 2);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[cap]))[0], 42);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[cap + 1]))[0], t->vstack[cap]);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

static void check_unary_rows(pl_thread* t) {
  ASSERT_EQ(t->vsp, 2);
  ASSERT_EQ(pl_app_head(pl_ptr(t->vstack[0])), 17);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], 17);
  ASSERT_EQ(pl_app_head(pl_ptr(t->vstack[1])), 19);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[1]))[0], 23);
}

TEST(batch, slot_rows_preserve_sharing_and_head_alias_after_gc) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val ops[] = {OP_PUSH_LIT, 17, OP_PUSH_SLOT, 0, OP_MK_APP, 1,
                  OP_PUSH_LIT, 19, OP_PUSH_SLOT, 1, OP_MK_APP, 1,
                  OP_PUSH_LIT, 23, OP_PUSH_SLOT, 3, OP_MK_APP, 1,
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  ASSERT_EQ(c->batches[0].slot_rows, 3);
  pl_frame fr = {.code = c, .argbase = 1};
  pl_vpush(t, 99);
  ASSERT_EQ(pl_batch_run(t, &fr, 0), 0);
  ASSERT_EQ(t->vsp, 1);
  pl_vpush(t, test_app1(t, 42, 7));
  (void)pl_bump(t, pl_gc_headroom(t));
  ASSERT_EQ(pl_batch_run(t, &fr, 0), c->nops - 1);
  ASSERT_EQ(t->vsp, 5);
  pl_gc_collect_now(t);
  ASSERT_EQ(t->vstack[0], 99);
  ASSERT_EQ(pl_app_head(pl_ptr(t->vstack[1])), 42);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[2]))[0], t->vstack[1]);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[3]))[0], t->vstack[2]);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[4]))[0], 23);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, unary_rows_can_read_their_own_head) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val ops[] = {OP_PUSH_LIT, 17, OP_PUSH_SLOT, 0,  OP_MK_APP, 1,
                  OP_PUSH_LIT, 19, OP_PUSH_LIT,  23, OP_MK_APP, 1,
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  pl_frame fr = {.code = c};
  ASSERT_EQ(pl_batch_run(t, &fr, 0), c->nops - 1);
  check_unary_rows(t);
#if defined(PL_SLJIT) && !defined(PL_GC_STRESS) && !defined(PL_CACHE_STATS)
  if (c->jit_ops) {
    t->vsp = 0;
    t->vstack[0] = 0; /* stale stack data must not supply the argument */
    t->fuel = 100;
    uint32_t pc = 0;
    for (unsigned k = 0; k < 128 && !pl_jit_compiled(c); k++)
      pc = pl_jit_run(t, &fr, 0);
    ASSERT_EQ(pc, PL_JIT_RETURN);
    check_unary_rows(t);
  }
#endif
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, unary_application_between_thunk_and_plain_pushes) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  /* Thunk flags and the fused header share storage. The interpreter must
   * still execute the ordinary pushes after the application. */
  pl_val ops[] = {OP_PUSH_LIT,
                  42,
                  OP_MK_THK,
                  1,
                  PL_BAN_SLOW | PL_BAN_NOUPD,
                  OP_PUSH_LIT,
                  0,
                  OP_PUSH_SLOT,
                  0,
                  OP_MK_APP,
                  1,
                  OP_PUSH_SLOT,
                  1,
                  OP_PUSH_LIT,
                  17,
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  pl_frame fr = {.code = c};
  ASSERT_EQ(pl_batch_run(t, &fr, 0), c->nops - 1);
  ASSERT_EQ(t->vsp, 4);
  pl_gc_collect_now(t);
  pl_cell* thunk = pl_as(PL_TAG_DEFER, t->vstack[0]);
  ASSERT_NOT_NULL(thunk);
  ASSERT_EQ(thunk[1], PL_BAN_SLOW | PL_BAN_NOUPD);
  ASSERT_EQ(thunk[2], 42);
  pl_cell* row = pl_as(PL_TAG_APP, t->vstack[1]);
  ASSERT_NOT_NULL(row);
  ASSERT_EQ(pl_app_args(row)[0], t->vstack[0]);
  ASSERT_EQ(t->vstack[2], t->vstack[1]);
  ASSERT_EQ(t->vstack[3], 17);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, interpreted_known_thunk_shared_in_wide_row) {
  if (!batching_enabled())
    SKIP_TEST("PL_BATCH=0");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* Div by zero must stay lazy. Two row slots share the same thunk. */
  pl_val ops[] = {OP_PUSH_VAR,
                  1,
                  OP_PUSH_LIT,
                  0,
                  OP_MK_THK,
                  2,
                  PL_BAN_PRIM_KNOWN | PL_BAN_NOUPD,
                  t->vstack[0],
                  ax_s3('D', 'i', 'v'),
                  OP_PUSH_LIT,
                  0,
                  OP_PUSH_SLOT,
                  0,
                  OP_PUSH_LIT,
                  5,
                  OP_PUSH_VAR,
                  1,
                  OP_PUSH_SLOT,
                  0,
                  OP_PUSH_LIT,
                  7,
                  OP_MK_APP,
                  5,
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  pl_vpush(t, test_app1(t, 0, 42));
  pl_frame fr = {.code = c, .argc = 2, .argbase = 2};
  ASSERT_EQ(pl_batch_run(t, &fr, 0), c->nops - 1);
  ASSERT_EQ(t->vsp, 4);
  pl_gc_collect_now(t);
  pl_cell* row = pl_as(PL_TAG_APP, t->vstack[3]);
  ASSERT_NOT_NULL(row);
  ASSERT_EQ(pl_app_n(row), 5);
  ASSERT_EQ(pl_app_head(row), 0);
  pl_val* args = pl_app_args(row);
  ASSERT_EQ(args[0], t->vstack[2]);
  ASSERT_EQ(args[1], 5);
  ASSERT_EQ(args[2], t->vstack[1]);
  ASSERT_EQ(args[3], args[0]);
  ASSERT_EQ(args[4], 7);
  pl_cell* th = pl_as(PL_TAG_DEFER, args[0]);
  ASSERT_NOT_NULL(th);
  ASSERT_EQ(th[0], pl_hdr_make(PL_K_THKE, 0, 0, PL_THKE_CELLS(3)));
  ASSERT_EQ(th[1], PL_BAN_PRIM_KNOWN | PL_BAN_NOUPD);
  ASSERT_EQ(th[2], c->ops[7]);
  ASSERT_EQ(th[3], t->vstack[1]);
  ASSERT_EQ(th[4], 0);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, respects_targets_and_eager_shortcuts) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  /* A target between the two constructions prevents grouping them. */
  pl_val ops[] = {OP_JMP,      2,         OP_PUSH_LIT, 0,           OP_PUSH_LIT,
                  7,           OP_MK_APP, 1,           OP_PUSH_LIT, 0,
                  OP_PUSH_LIT, 8,         OP_MK_APP,   1,           OP_PUSH_LIT,
                  0,           OP_BR,     1,           8,           OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 0);
  pl_bytecode_free(c);
  pl_vpush(t, test_p66(t));
  pl_val eager[] = {OP_PUSH_VAR,
                    1,
                    OP_PUSH_VAR,
                    2,
                    OP_MK_THK,
                    2,
                    PL_BAN_PRIM_KNOWN,
                    t->vstack[0],
                    ax_s3('A', 'd', 'd'),
                    OP_PUSH_LIT,
                    0,
                    OP_PUSH_SLOT,
                    0,
                    OP_MK_APP,
                    1,
                    OP_RET};
  c = decode(t, eager, sizeof eager / sizeof eager[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 0);
  pl_bytecode_free(c);
  /* Leave an invalid empty thunk to the ordinary handler's error path. */
  pl_val empty[] = {OP_MK_THK,    0, PL_BAN_SLOW, OP_PUSH_LIT, 0,
                    OP_PUSH_SLOT, 0, OP_MK_APP,   1,           OP_RET};
  c = decode(t, empty, sizeof empty / sizeof empty[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 0);
  pl_bytecode_free(c);
  pl_val private_op[] = {OP_BUILD, 0, OP_RET};
  ASSERT_EQ(decode(t, private_op, 3), NULL);
  test_rt_free(&rt);
}

#if defined(PL_SLJIT) && !defined(PL_GC_STRESS) && !defined(PL_CACHE_STATS)
TEST(batch, native_single_rows_preserve_lazy_fields_and_guard_before_stores) {
  if (getenv("PL_JIT") && strcmp(getenv("PL_JIT"), "1") != 0)
    SKIP_TEST("native code disabled");
  const unsigned sizes[] = {1, 2, 11, 32, 33};
  for (unsigned si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    unsigned fields = sizes[si], count = fields + 1;
    pl_val ops[80];
    size_t n = 0;
    for (unsigned k = 1; k <= count; k++) {
      ops[n++] = OP_PUSH_VAR;
      ops[n++] = k;
    }
    uint32_t build = (uint32_t)n;
    ops[n++] = OP_MK_APP;
    ops[n++] = fields;
    uint32_t ret = (uint32_t)n;
    ops[n++] = OP_RET;
    pl_code* c = decode(t, ops, n);
    ASSERT_NOT_NULL(c);
    ASSERT_EQ(c->nbatches, 0); /* dynamic head, no batching dependency */
    ASSERT_NOT_NULL(c->jit_ops);
    pl_vpush(t, 0);  /* function head */
    pl_vpush(t, 77); /* arbitrary direct-nat row head */
    pl_vpush(t, test_p66(t));
    pl_vpush(t, test_app1(t, ax_s5('T', 'h', 'r', 'o', 'w'), 99));
    pl_gc_reserve(t, PL_THKE_CELLS(2));
    pl_val lazy = pl_mk_thke(t, PL_BAN_PRIM, 2, &t->vstack[2]);
    t->vsp = 2;
    pl_vpush(t, lazy);
    for (unsigned k = 1; k < fields; k++)
      pl_vpush(t, t->vstack[2]);
    size_t base = t->vsp;
    pl_frame frame = {.kind = PL_F_EXECV,
                      .code = c,
                      .argc = count + 1,
                      .argbase = (uint32_t)base};
    pl_gc_reserve(t, PL_APP_CELLS(fields));
    pl_cell* limit = t->heap->limit;
    pl_cell* before = t->heap->free;
    *before = UINT64_C(0x123456789abcdef0);
    t->heap->limit = before;
    for (unsigned warm = 0; warm < 128 && !pl_jit_compiled(c); warm++) {
      t->vsp = base;
      t->fuel = 100;
      (void)pl_jit_run(t, &frame, 0);
    }
    ASSERT(pl_jit_compiled(c));
    t->vsp = base;
    t->fuel = 100;
    ASSERT_EQ(pl_jit_run(t, &frame, 0), build);
    ASSERT_EQ(t->heap->free, before);
    ASSERT_EQ(*before, UINT64_C(0x123456789abcdef0));
    ASSERT_EQ(t->vsp, base + count);
    ASSERT_EQ(t->fuel, 100);
    ASSERT_EQ(t->vstack[base], 77);
    for (unsigned k = 1; k < count; k++)
      ASSERT_EQ(t->vstack[base + k], t->vstack[2]);
    t->heap->limit = limit;
    if (fields > 32) {
      t->vsp = base;
      ASSERT_EQ(pl_jit_run(t, &frame, 0), build);
      ASSERT_EQ(t->heap->free, before); /* bounded code size: large row in C */
    } else {
      t->vsp = base;
      t->fuel = 1;
      t->heap->limit = before + PL_APP_CELLS(fields);
      ASSERT_EQ(pl_jit_run(t, &frame, 0),
                ret); /* construction, then fuel exit */
      ASSERT_EQ(t->heap->free,
                t->heap->limit); /* exact-fit native allocation */
      ASSERT_EQ(t->vsp, base + 1);
      ASSERT_EQ(t->fuel, 1);
      t->heap->limit = limit;
      pl_gc_collect_now(t);
      pl_cell* row = pl_as(PL_TAG_APP, t->vstack[base]);
      ASSERT_NOT_NULL(row);
      ASSERT_EQ(row[0], pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(fields)));
      ASSERT_EQ(pl_app_head(row), 77);
      for (unsigned k = 0; k < fields; k++)
        ASSERT_EQ(pl_app_args(row)[k], t->vstack[2]);
      ASSERT_EQ(pl_hdr_kind(pl_ptr(t->vstack[2])[0]), PL_K_THKE);
      before = t->heap->free;
      t->fuel = 2;
      ASSERT_EQ(pl_jit_run(t, &frame, ret), PL_JIT_RETURN);
      ASSERT_EQ(t->fuel, 1);
      ASSERT_EQ(t->heap->free, before);
      /* Partial applications need arity metadata: leave their head intact. */
      t->vsp = base;
      t->vstack[1] = test_law(t, count + 2, 0, 0);
      before = t->heap->free;
      t->fuel = 100;
      ASSERT_EQ(pl_jit_run(t, &frame, 0), build);
      ASSERT_EQ(t->heap->free, before);
      ASSERT_EQ(t->vsp, base + count);
      ASSERT_EQ(t->vstack[base], t->vstack[1]);
      ASSERT_EQ(t->fuel, 100);
      /* A direct entry cannot consume fewer operands than the row needs. */
      t->vsp = base + count - 1;
      ASSERT_EQ(pl_jit_run(t, &frame, build), build);
      ASSERT_EQ(t->heap->free, before);
      ASSERT_EQ(t->vsp, base + count - 1);
    }
    pl_bytecode_free(c);
    test_rt_free(&rt);
  }
}

TEST(batch, native_arithmetic_after_batch_preserves_operands_on_exit) {
  if (!batching_enabled() ||
      (getenv("PL_JIT") && strcmp(getenv("PL_JIT"), "1") != 0))
    SKIP_TEST("native batches disabled");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* The final slot aliases the preceding push. */
  pl_val ops[] = {OP_PUSH_LIT,   0,  OP_PUSH_LIT,  7,
                  OP_MK_APP,     1,  OP_PUSH_LIT,  0,
                  OP_PUSH_SLOT,  0,  OP_MK_APP,    1,
                  OP_PUSH_LIT,   21, OP_PUSH_SLOT, 2,
                  OP_CALL_KNOWN, 2,  t->vstack[0], ax_s3('A', 'd', 'd'),
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_NOT_NULL(c->jit_ops);
  ASSERT_EQ(c->nbatches, 1);
  uint32_t add = c->batches[0].end;
  ASSERT_EQ(add, 16);
  ASSERT_EQ(c->ops[add], OP_ADD);
  pl_frame frame = {.code = c, .argbase = 1};
  for (unsigned k = 0; k < 128 && !pl_jit_compiled(c); k++)
    ASSERT_EQ(pl_jit_run(t, &frame, add), add); /* missing operands */
  ASSERT(pl_jit_compiled(c));
  t->fuel = 3;
  ASSERT_EQ(pl_jit_run(t, &frame, 0), add);
  ASSERT_EQ(t->fuel, 3);
  ASSERT_EQ(t->vsp, 5);
  ASSERT_EQ(t->vstack[3], 21);
  ASSERT_EQ(t->vstack[4], 21);
  pl_cell* cursor = t->heap->free;
  /* Enter the arithmetic directly with different materialized operands. */
  t->vstack[3] = 11;
  t->vstack[4] = 13;
  t->fuel = 5;
  ASSERT_EQ(pl_jit_run(t, &frame, add), PL_JIT_RETURN);
  ASSERT_EQ(t->heap->free, cursor);
  ASSERT_EQ(t->vsp, 4);
  ASSERT_EQ(t->vstack[3], 24);
  t->vsp = 1;
  t->fuel = 5;
  ASSERT_EQ(pl_jit_run(t, &frame, 0), PL_JIT_RETURN);
  ASSERT_EQ(t->vsp, 4);
  ASSERT_EQ(t->vstack[3], 42);
  ASSERT_EQ(t->fuel, 1);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

TEST(batch, native_guards_and_known_thunk_layout) {
  if (!batching_enabled() ||
      (getenv("PL_JIT") && strcmp(getenv("PL_JIT"), "1") != 0))
    SKIP_TEST("native batches disabled");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  pl_val ops[] = {OP_PUSH_VAR,
                  1,
                  OP_PUSH_LIT,
                  0,
                  OP_MK_THK,
                  2,
                  PL_BAN_PRIM_KNOWN | PL_BAN_NOUPD,
                  t->vstack[0],
                  ax_s3('D', 'i', 'v'),
                  OP_PUSH_LIT,
                  0,
                  OP_PUSH_SLOT,
                  0,
                  OP_MK_APP,
                  1,
                  OP_RET};
  pl_code* c = decode(t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  ASSERT_NOT_NULL(c->jit_ops);
  ASSERT_EQ(c->ops[0], OP_PUSH_VAR);
  ASSERT_EQ(c->jit_ops[0], OP_JIT);
  for (uint32_t k = 2; k < c->batches[0].end;
       k += (uint32_t)pl_bytecode_width(c->ops + k))
    ASSERT(c->jit_ops[k] != OP_JIT); /* no entry after partial construction */
  pl_vpush(t, test_app1(t, 0, 777));
  pl_frame frame = {.code = c, .argc = 2, .argbase = 2, .b = 0};
  pl_cell* limit = t->heap->limit;
  t->heap->limit =
      t->heap->free; /* compile with a deliberately failing guard */
  t->fuel = 123;
  for (unsigned k = 0; k < 1000; k++) {
    ASSERT_EQ(pl_jit_run(t, &frame, 0), 0);
    ASSERT_EQ(t->vsp, 2);
    ASSERT_EQ(t->heap->free, t->heap->limit);
    ASSERT_EQ(t->fuel, 123);
  }
  t->heap->limit = limit;
  ASSERT(pl_jit_compiled(c));
  pl_cell* before = t->heap->free;
  size_t capacity = t->vcap;
  t->vcap = t->vsp + c->batches[0].extra - 1;
  ASSERT_EQ(pl_jit_run(t, &frame, 0), 0);
  ASSERT_EQ(t->heap->free, before);
  ASSERT_EQ(t->vsp, 2);
  t->vcap = capacity;
  frame.argc = 1;
  ASSERT_EQ(pl_jit_run(t, &frame, 0), 0);
  ASSERT_EQ(t->heap->free, before);
  ASSERT_EQ(t->vsp, 2);
  frame.argc = 2;
  /* An exact fit must work; this must execute the native stores. */
  t->heap->limit = before + c->batches[0].cells;
  ASSERT_EQ(pl_jit_run(t, &frame, 0), PL_JIT_RETURN);
  ASSERT_EQ(t->heap->free, t->heap->limit);
  ASSERT_EQ(t->vsp, 4);
  ASSERT_EQ(t->fuel, 122);
  t->heap->limit = limit;
  pl_gc_collect_now(t);
  pl_val thunk = t->vstack[2];
  pl_cell* th = pl_ptr(thunk);
  ASSERT_EQ(pl_tag(thunk), PL_TAG_DEFER);
  ASSERT_EQ(th[0], pl_hdr_make(PL_K_THKE, 0, 0, PL_THKE_CELLS(3)));
  ASSERT_EQ(th[1], PL_BAN_PRIM_KNOWN | PL_BAN_NOUPD);
  ASSERT_EQ(th[2], c->ops[7]);
  ASSERT_EQ(th[3], t->vstack[1]);
  ASSERT_EQ(th[4], 0); /* Div-by-zero remains lazy, and was never executed. */
  pl_cell* row = pl_as(PL_TAG_APP, t->vstack[3]);
  ASSERT_NOT_NULL(row);
  ASSERT_EQ(row[0], pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(1)));
  ASSERT_EQ(pl_app_args(row)[0], thunk);
  pl_bytecode_free(c);
  test_rt_free(&rt);
}

typedef struct {
  pl_store* store;
  pl_code* code;
  bool ok;
} batch_worker;

static void* native_batch_worker(void* opaque) {
  batch_worker* w = opaque;
  pl_heap* heap = pl_heap_new(4096, w->store);
  pl_thread* t = pl_thread_new(heap);
  pl_frame frame = {.code = w->code};
  w->ok = true;
  unsigned ran = 0;
  for (unsigned k = 0; k < 1000; k++) {
    t->vsp = 0;
    t->fuel = 100;
    pl_gc_reserve(t, w->code->batches[0].cells);
    uint32_t pc = pl_jit_run(t, &frame, 0);
    if (pc == 0) {
      w->ok &= t->vsp == 0;
      continue;
    }
    ran++;
    w->ok &= pc == PL_JIT_RETURN && t->vsp == 2 && t->fuel == 99;
    pl_gc_collect_now(t);
    pl_cell* row = pl_as(PL_TAG_APP, t->vstack[1]);
    pl_cell* partial = pl_as(PL_TAG_APP, t->vstack[0]);
    w->ok &= row && pl_app_args(row)[0] == t->vstack[0];
    w->ok &= partial && pl_app_need(partial) == 2 &&
             pl_pin_resolved(pl_ptr(pl_app_head(partial))) ==
                 pl_pin_resolved(pl_ptr(w->code->ops[1])) &&
             pl_app_args(partial)[0] == 7;
  }
  w->ok &= ran != 0;
  pl_thread_free(t);
  pl_heap_free(heap);
  return NULL;
}

TEST(batch, native_concurrent_heaps) {
  if (!batching_enabled() ||
      (getenv("PL_JIT") && strcmp(getenv("PL_JIT"), "1") != 0))
    SKIP_TEST("native batches disabled");
  test_rt rt = test_rt_new();
  pl_vpush(rt.t, pl_pin(rt.t, test_law(rt.t, 3, 0, 0)));
  char error[192];
  ASSERT(
      pl_store_save_root(rt.store, rt.t->vstack[0], NULL, error, sizeof error));
  pl_val ops[] = {OP_PUSH_LIT,  0, OP_PUSH_LIT, 7, OP_MK_APP, 1, OP_PUSH_LIT, 0,
                  OP_PUSH_SLOT, 0, OP_MK_APP,   1, OP_RET};
  /* Shared code literals must be store-resident, not a proxy in rt's heap. */
  ops[1] = pl_make(PL_TAG_PIN, pl_pin_resolved(pl_ptr(rt.t->vstack[0])));
  pl_code* c = decode(rt.t, ops, sizeof ops / sizeof ops[0]);
  ASSERT_NOT_NULL(c);
  ASSERT_EQ(c->nbatches, 1);
  ASSERT_NOT_NULL(c->jit_ops);
  batch_worker warm = {.store = rt.store, .code = c};
  (void)native_batch_worker(&warm);
  ASSERT(warm.ok);
  pthread_t threads[4];
  batch_worker workers[4];
  for (unsigned k = 0; k < 4; k++) {
    workers[k] = (batch_worker){.store = rt.store, .code = c};
    ASSERT_EQ(
        pthread_create(&threads[k], NULL, native_batch_worker, &workers[k]), 0);
  }
  for (unsigned k = 0; k < 4; k++) {
    ASSERT_EQ(pthread_join(threads[k], NULL), 0);
    ASSERT(workers[k].ok);
  }
  ASSERT(pl_jit_compiled(c));
  pl_bytecode_free(c);
  test_rt_free(&rt);
}
#endif
