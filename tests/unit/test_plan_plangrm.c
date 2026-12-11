#include "test.h"
#include "test_plan.h"
#include "plan/plangrm.h"
#include "plan/canon.h"

static void expect_code(pl_thread* t, pl_val law, const pl_val* words,
                        size_t n) {
  size_t base = t->vsp;
  pl_vpush(t, law);
  pl_vpush(t, test_app(t, 0, n, words));
  pl_val code = 0;
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[base], &code), PL_PLANGRM_OK);
  ASSERT_EQ(t->vsp, base + 2);
  char* want = pl_show_val(ax_allocator_system(), t->vstack[base + 1], NULL);
  char* got = pl_show_val(ax_allocator_system(), code, NULL);
  ASSERT_STR_EQ(got, want);
  free(want);
  free(got);
  t->vsp = base;
}

TEST(plangrm, variables_quotes_and_opaque_literals) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val var[] = {OP_PUSH_VAR, 1, OP_RET};
  expect_code(t, test_law(t, 1, 0, 1), var, 3);
  pl_vpush(t, test_app1(t, 0, 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  pl_val quote[] = {OP_PUSH_LIT, 1, OP_RET};
  expect_code(t, t->vstack[1], quote, 3);
  /* A literal's children look like syntax; neither is interpreted. */
  pl_vpush(t, test_app2(t, 9, t->vstack[0], 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[2]));
  pl_val opaque[] = {OP_PUSH_LIT, t->vstack[2], OP_RET};
  expect_code(t, t->vstack[3], opaque, 3);
  test_rt_free(&rt);
}

TEST(plangrm, slow_fast_partial_and_overapplied_calls) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_app2(t, 0, 0, 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  pl_val self[] = {OP_PUSH_VAR, 0, OP_PUSH_VAR, 1,
                   OP_MK_THK,   2, PL_BAN_SLOW, OP_RET};
  expect_code(t, t->vstack[1], self, 8);
  pl_vpush(t, test_law(t, 1, 0, 1));
  pl_vpush(t, test_app2(t, 0, t->vstack[2], 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[3]));
  pl_val fast[] = {OP_PUSH_LIT, t->vstack[2], OP_PUSH_VAR, 1, OP_MK_THK,
                   2,           PL_BAN_FAST,  OP_RET};
  expect_code(t, t->vstack[4], fast, 8);
  pl_vpush(t, test_app2(t, 0, t->vstack[3], 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[5]));
  pl_val over[] = {
      OP_PUSH_LIT, t->vstack[2], OP_PUSH_VAR, 1,           OP_PUSH_VAR,
      1,           OP_MK_THK,    3,           PL_BAN_SLOW, OP_RET};
  expect_code(t, t->vstack[6], over, 10);
  pl_vpush(t, test_law(t, 2, 0, 1));
  pl_vpush(t, test_app1(t, t->vstack[7], 5));
  pl_vpush(t, test_app2(t, 0, t->vstack[8], 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[9]));
  pl_val partial[] = {OP_PUSH_LIT, t->vstack[8], OP_PUSH_VAR, 1, OP_MK_THK,
                      2,           PL_BAN_SLOW,  OP_RET};
  expect_code(t, t->vstack[10], partial, 8);
  test_rt_free(&rt);
}

TEST(plangrm, primitive_known_dynamic_and_literal_rows) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  pl_vpush(t, test_app2(t, 0, t->vstack[0], 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[1]));
  pl_val dynamic[] = {OP_PUSH_LIT, t->vstack[0], OP_PUSH_VAR, 1, OP_MK_THK,
                      2,           PL_BAN_PRIM,  OP_RET};
  expect_code(t, t->vstack[2], dynamic, 8);
  pl_val name = ax_s3('I', 'n', 'c');
  pl_vpush(t, test_app2(t, 0, name, 1));
  pl_vpush(t, test_app2(t, 0, t->vstack[0], t->vstack[3]));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[4]));
  pl_val known[] = {OP_PUSH_VAR,  1,    OP_MK_THK, 1, PL_BAN_PRIM_KNOWN,
                    t->vstack[0], name, OP_RET};
  expect_code(t, t->vstack[5], known, 8);
  /* Non-nat, arity-zero row head requires MK_APP, not KNOWN. */
  pl_vpush(t, test_app1(t, 5, 6));
  pl_vpush(t, test_app1(t, 0, t->vstack[6]));
  pl_vpush(t, test_app2(t, 0, t->vstack[7], 1));
  pl_vpush(t, test_app2(t, 0, t->vstack[0], t->vstack[8]));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[9]));
  pl_val row[] = {
      OP_PUSH_LIT, t->vstack[0], OP_PUSH_LIT, t->vstack[6], OP_PUSH_VAR,
      1,           OP_MK_APP,    1,           OP_MK_THK,    2,
      PL_BAN_PRIM, OP_RET};
  expect_code(t, t->vstack[10], row, 12);
  /* Quoted row is already data, even when its head names a primitive. */
  pl_vpush(t, test_app1(t, name, 5));
  pl_vpush(t, test_app1(t, 0, t->vstack[11]));
  pl_vpush(t, test_app2(t, 0, t->vstack[0], t->vstack[12]));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[13]));
  pl_val literal[] = {OP_PUSH_LIT,   t->vstack[0], OP_PUSH_LIT,
                      t->vstack[11], OP_MK_THK,    2,
                      PL_BAN_PRIM,   OP_RET};
  expect_code(t, t->vstack[14], literal, 8);
  test_rt_free(&rt);
}

TEST(plangrm, recursive_preludes_keep_environment_slots) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  /* f x = let a=b; b=x in a. */
  pl_vpush(t, test_app2(t, 1, 1, 2));
  pl_vpush(t, test_app2(t, 1, 3, t->vstack[0]));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[1]));
  pl_val words[] = {OP_PUSH_VAR, 2, OP_RET};
  expect_code(t, t->vstack[2], words, 3);
  pl_vpush(t, pl_pin(t, t->vstack[2]));
  char error[192];
  ASSERT(pl_store_save_root(rt.store, t->vstack[3], NULL, error, sizeof error));
  expect_code(t, t->vstack[3], words, 3);
  pl_val row;
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[3], &row), PL_PLANGRM_OK);
  pl_code* code = pl_bytecode_from_val(row);
  ASSERT_NOT_NULL(code);
  ASSERT_EQ(code->max_var, 2);
  pl_pin_set_code(pl_ptr(t->vstack[3]), code);
  ASSERT_EQ(pl_whnf(t, pl_apply(t, t->vstack[3], 42)), 42);
  pl_pin_set_code(pl_ptr(t->vstack[3]), NULL);
  pl_bytecode_free(code);
  test_rt_free(&rt);
}

TEST(plangrm, emitted_code_executes_on_frozen_laws) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_p66(t));
  /* f x = Inc (Inc x), exercising nested emission and decoder fusion. */
  pl_vpush(t, 1);
  for (unsigned i = 0; i < 2; ++i) {
    t->vstack[1] = test_app2(t, 0, ax_s3('I', 'n', 'c'), t->vstack[1]);
    t->vstack[1] = test_app2(t, 0, t->vstack[0], t->vstack[1]);
  }
  pl_vpush(t, test_law(t, 1, 0, t->vstack[1]));
  pl_vpush(t, pl_pin(t, t->vstack[2]));
  char error[192];
  ASSERT(pl_store_save_root(rt.store, t->vstack[3], NULL, error, sizeof error));
  pl_val row;
  ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[3], &row), PL_PLANGRM_OK);
  pl_code* code = pl_bytecode_from_val(row);
  ASSERT_NOT_NULL(code);
  for (uint64_t i = 0; i < 100; ++i) {
    /* Suppress automatic native compilation for the reference execution. */
    pl_pin_set_code(pl_ptr(t->vstack[3]), PL_CODE_NONE);
    pl_val expected = pl_whnf(t, pl_apply(t, t->vstack[3], i));
    pl_pin_set_code(pl_ptr(t->vstack[3]), code);
    ASSERT_EQ(pl_whnf(t, pl_apply(t, t->vstack[3], i)), expected);
    ASSERT_EQ(expected, i + 2);
    pl_gc_collect_now(t);
  }
  pl_pin_set_code(pl_ptr(t->vstack[3]), NULL);
  pl_bytecode_free(code);
  test_rt_free(&rt);
}

TEST(plangrm, output_literals_survive_collection_during_compile) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_app1(t, 99, 42));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  size_t cells = pl_gc_headroom(t);
  if (cells >= PL_APP_CELLS(1)) {
    pl_val arg = 0;
    for (size_t i = 0; i < cells / PL_APP_CELLS(1); ++i)
      (void)pl_mk_app_from(t, 0, 1, &arg);
  }
  pl_val old = t->vstack[0];
  pl_val row;
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[1], &row), PL_PLANGRM_OK);
  ASSERT(old != t->vstack[0]); /* the output reserve really collected */
  ASSERT_EQ(pl_app_args(pl_ptr(row))[1], t->vstack[0]);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], 42);
  test_rt_free(&rt);
}

TEST(plangrm, failures_are_bounded_and_leave_the_machine_unchanged) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val out = 777;
  ASSERT_EQ(pl_plangrm_compile(t, 9, &out), PL_PLANGRM_INVALID);
  ASSERT_EQ(pl_plangrm_compile_p6(t, 9, &out), PL_PLANGRM_INVALID);
  ASSERT_EQ(out, 777);
  ASSERT_EQ(t->vsp, 0);
  pl_vpush(t, test_law(t, UINT32_MAX, 0, 1));
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[0], &out), PL_PLANGRM_LIMIT);
  ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[0], &out), PL_PLANGRM_LIMIT);
  pl_vpush(t, 1);
  for (unsigned i = 0; i < 600; ++i)
    t->vstack[1] = test_app2(t, 0, 0, t->vstack[1]);
  pl_vpush(t, test_law(t, 1, 0, t->vstack[1]));
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[2], &out), PL_PLANGRM_LIMIT);
  /* The native P6 driver admits deeper syntax than the baseline emitter. */
  for (unsigned i = 0; i < 2400; ++i)
    t->vstack[1] = test_app2(t, 0, 0, t->vstack[1]);
  t->vstack[2] = test_law(t, 1, 0, t->vstack[1]);
  ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[2], &out), PL_PLANGRM_LIMIT);
  ASSERT_EQ(out, 777);
  ASSERT_EQ(t->vsp, 3);
  pl_gc_reserve(t, PL_THUNK_CELLS);
  pl_vpush(t, pl_mk_thunk(t, 0, 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[3]));
  ASSERT_EQ(pl_plangrm_compile(t, t->vstack[4], &out), PL_PLANGRM_INVALID);
  ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[4], &out), PL_PLANGRM_INVALID);
  ASSERT_EQ(pl_kind_of(t->vstack[3]), PL_K_THUNK); /* never forced */
  ASSERT_EQ(out, 777);
  ASSERT_EQ(t->vsp, 5);
  test_rt_free(&rt);
}

TEST(plangrm, p6_output_reserve_roots_moving_literals) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, test_app1(t, 99, 42));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  /* Leave enough for P6's primitive-pin scratch, but not its output row. */
  size_t remaining = PL_PIN_CELLS(0) + 4;
  size_t fill = pl_gc_headroom(t) - remaining;
  ASSERT_LT(fill, UINT32_MAX);
  pl_cell* pad = pl_bump(t, fill);
  pad[0] = pl_hdr_make(PL_K_PAD, 0, 0, (uint32_t)fill);
  pl_val row;
  t->result = 867;
  ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[1], &row), PL_PLANGRM_OK);
  ASSERT_EQ(t->result, 867);
  /* The pad was reclaimed. Stress GC can move the literal twice and
   * return it to its original address. */
  ASSERT_GT(pl_gc_headroom(t), remaining);
  ASSERT_EQ(t->vsp, 2);
  ASSERT_EQ(pl_app_args(pl_ptr(row))[1], t->vstack[0]);
  ASSERT_EQ(pl_app_args(pl_ptr(t->vstack[0]))[0], 42);
  test_rt_free(&rt);
}

TEST(plangrm, p6_preserves_63bit_direct_nats) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  const pl_val cases[] = {
      ax_s6('T', 'C', '_', 'A', 'P', 'P'),
      PL_NAT63_MAX,
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    size_t base = t->vsp;
    /* f x = <literal direct nat> (quoted with (0 lit) so P6 treats it as data).
     */
    pl_vpush(t, test_app1(t, 0, cases[i]));
    pl_vpush(t, test_law(t, 1, 0, t->vstack[base]));
    pl_vpush(t, pl_pin(t, t->vstack[base + 1]));
    char error[192];
    ASSERT(pl_store_save_root(rt.store, t->vstack[base + 2], NULL, error,
                              sizeof error));
    pl_val row = 0;
    ASSERT_EQ(pl_plangrm_compile_p6(t, t->vstack[base + 2], &row),
              PL_PLANGRM_OK);
    pl_code* code = pl_bytecode_from_val(row);
    ASSERT_NOT_NULL(code);
    pl_pin_set_code(pl_ptr(t->vstack[base + 2]), code);
    ASSERT_EQ(pl_whnf(t, pl_apply(t, t->vstack[base + 2], 0)), cases[i]);
    pl_pin_set_code(pl_ptr(t->vstack[base + 2]), NULL);
    pl_bytecode_free(code);
    t->vsp = base;
  }
  test_rt_free(&rt);
}

/* Opt-in real-module differential; generated by integration/plangrm.py.
 * Kept separate from the fast unit fixtures, with no compiler boot in tests. */
TEST(plangrm, reference_corpus) {
  const char* path = getenv("PL_PLANGRM_CORPUS_STORE");
  if (!path)
    SKIP_TEST(
        "run tests/integration/plangrm.py to generate the reference corpus");
  char error[256];
  pl_store* store = pl_store_new_native_ro(path, error, sizeof error);
  ASSERT_NOT_NULL(store, "%s", error);
  pl_heap* heap = pl_heap_new(1 << 16, store);
  pl_thread* t = pl_thread_new(heap);
  uint8_t hash[32];
  ASSERT(pl_store_get_root(store, hash));
  pl_vpush(t, pl_store_load(t, hash));
  pl_val corpus = pl_pin_body(pl_ptr(t->vstack[0]));
  pl_cell* pairs = pl_as(PL_TAG_APP, corpus);
  ASSERT_NOT_NULL(pairs);
  uint32_t count = pl_app_n(pairs);
  ASSERT_GT(count, 100, "expected a real-module corpus, got %u entries", count);
  pl_code** codes = calloc(count, sizeof(*codes));
  ASSERT_NOT_NULL(codes);
  unsigned optimized = 0, executed = 0;
  for (uint32_t i = 0; i < count; ++i) {
    pl_cell* pair = pl_ptr(pl_app_args(pairs)[i]);
    pl_val law = pl_app_args(pair)[0];
    pl_val expected = pl_app_args(pair)[1];
    pl_val actual;
    ASSERT_EQ(pl_plangrm_compile(t, law, &actual), PL_PLANGRM_OK);
    /* Canonical serialization includes dependency hashes: pretty names alone
     * could hide a wrong literal pin with the same law name. */
    char* want = pl_canonize(ax_allocator_system(), expected, NULL);
    char* got = pl_canonize(ax_allocator_system(), actual, NULL);
    ASSERT_STR_EQ(got, want, "law %u of %u differs", i, count);
    free(want);
    free(got);
    if (getenv("PL_PLANGRM_TRACE")) {
      pl_val l = pl_tag(law) == PL_TAG_PIN ? pl_pin_body(pl_ptr(law)) : law;
      char* name =
          pl_show_val(ax_allocator_system(), pl_law_name(pl_ptr(l)), NULL);
      fprintf(stderr, "P6 corpus law %u: %s\n", i, name);
      free(name);
    }
    pl_plangrm_status status = pl_plangrm_compile_p6(t, law, &actual);
    ASSERT_EQ(status, PL_PLANGRM_OK,
              "native P6 failed on corpus law %u: status %d", i, status);
    want = pl_canonize(ax_allocator_system(), pl_app_args(pair)[2], NULL);
    got = pl_canonize(ax_allocator_system(), actual, NULL);
    ASSERT_STR_EQ(got, want,
                  "P6 law %u of %u differs\nexpected: %s\nactual: %s", i, count,
                  want, got);
    char* baseline = pl_canonize(ax_allocator_system(), expected, NULL);
    optimized += strcmp(got, baseline) != 0;
    free(baseline);
    free(want);
    free(got);
    if (pl_tag(law) == PL_TAG_PIN) {
      codes[i] = pl_bytecode_from_val(actual);
      ASSERT_NOT_NULL(codes[i], "P6 law %u did not decode", i);
      pl_pin_set_code(pl_ptr(law), codes[i]);
    }
  }
  ASSERT_GT(optimized, 100);
  for (uint32_t i = 0; i < count; ++i) {
    pl_cell* pair = pl_ptr(pl_app_args(pairs)[i]);
    if (pl_app_n(pair) < 4)
      continue;
    pl_val cases = pl_app_args(pair)[3];
    if (cases == 0)
      continue;
    ASSERT_NOT_NULL(codes[i]);
    pl_val result = pl_nf(t, pl_apply(t, pl_app_args(pair)[0], 0));
    char* got = pl_canonize(ax_allocator_system(), result, NULL);
    char* want =
        pl_canonize(ax_allocator_system(), pl_app_args(pl_ptr(cases))[0], NULL);
    ASSERT_STR_EQ(got, want, "native P6 execution regression");
    free(got);
    free(want);
    executed++;
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (!codes[i])
      continue;
    pl_val law = pl_app_args(pl_ptr(pl_app_args(pairs)[i]))[0];
    pl_pin_set_code(pl_ptr(law), NULL);
    pl_bytecode_free(codes[i]);
  }
  free(codes);
  if (getenv("PL_PLANGRM_FULL_CORPUS")) {
    ASSERT_GT(count, 400);
    ASSERT_EQ(executed, 1);
  }
  printf("native PlanGrm: %u reference laws matched (%u optimized), %u "
         "execution suites\n",
         count, optimized, executed);
  pl_thread_free(t);
  pl_heap_free(heap);
  pl_store_free(store);
}
