#pragma once

#include "test.h"
#include "test_plan.h"

/* A lazy thunk whose body expr runs under an empty (1-slot) env. */
static pl_val test_thunk(pl_thread* t, pl_val expr) {
  size_t base = t->vsp;
  pl_vpush(t, expr);
  pl_gc_reserve(t, PL_ENV_CELLS(1) + PL_THUNK_CELLS);
  pl_val env = pl_mk_env(t, 1);
  pl_val out = pl_mk_thunk(t, env, t->vstack[base]);
  t->vsp = base;
  return out;
}

/* A thunk that raises PLAN_EXN(code) when forced: P66 % ("Throw" code). */
static pl_val test_throwing(pl_thread* t, uint64_t code) {
  size_t base = t->vsp;
  pl_val args[1] = {code};
  pl_vpush(t, test_app(t, ax_s5('T', 'h', 'r', 'o', 'w'), 1, args));
  pl_vpush(t, test_app1(t, 0, t->vstack[base])); /* (0 row) literal */
  pl_vpush(t, test_app1(t, 0, test_p66(t)));     /* (0 P66)         */
  pl_val expr = test_app2(t, 0, t->vstack[base + 2], t->vstack[base + 1]);
  t->vsp = base;
  return test_thunk(t, expr);
}

/* Leave the canonical pin rooted on the stack. Use different names for
 * laws that must not share an interned code slot. */
static pl_val test_code_pin_named(test_rt* rt, uint64_t arity, uint64_t name,
                                  pl_code* code) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, test_law(t, arity, name, 0));
  t->vstack[base] = pl_pin(t, t->vstack[base]);
  char err[192] = {0};
  ASSERT(pl_store_save_root(rt->store, t->vstack[base], NULL, err, sizeof(err)),
         "%s", err);
  pl_cell* proxy = pl_as(PL_TAG_PIN, t->vstack[base]);
  ASSERT_NOT_NULL(proxy);
  pl_val pin = pl_pin_proxy_target(proxy);
  ASSERT_NEQ(pin, 0);
  t->vstack[base] = pin;
  pl_pin_set_code(pl_as(PL_TAG_PIN, pin), code);
  return pin;
}

static pl_val test_code_pin(test_rt* rt, uint64_t arity, pl_code* code) {
  return test_code_pin_named(rt, arity, 0, code);
}

static void test_start_call1(pl_thread* t, pl_val pin, pl_val arg) {
  size_t base = t->vsp;
  pl_vpush(t, pin);
  pl_vpush(t, arg);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val thke = pl_mk_thke(t, PL_BAN_FAST, 2, &t->vstack[base]);
  t->vsp = base;
  pl_thread_start(t, thke);
}

static pl_val test_run_call1(pl_thread* t, pl_val pin, pl_val arg) {
  test_start_call1(t, pin, arg);
  pl_run_status s;
  while ((s = pl_thread_run(t, 100000)) == PL_RUN_YIELDED)
    ;
  ASSERT_EQ(s, PL_RUN_DONE);
  return t->result;
}

/* Decode raw instruction vectors through the same validation as installed
 * compiler output. The caller roots any embedded values while constructing. */
static pl_code* test_decode_ops(pl_thread* t, size_t n, const pl_val* ops) {
  pl_val row = test_app(t, 0, (uint32_t)n, ops);
  return pl_bytecode_from_val(row);
}

/* Compare suspension counts with a moving collection at each yield. */
static unsigned test_run_collect(pl_thread* t, uint64_t fuel) {
  unsigned yields = 0;
  pl_run_status status;
  while ((status = pl_thread_run(t, fuel)) == PL_RUN_YIELDED) {
    ASSERT_LT(++yields, 100);
    pl_gc_collect_now(t);
  }
  ASSERT_EQ(status, PL_RUN_DONE);
  return yields;
}
