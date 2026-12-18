#include "test.h"
#include "test_plan.h"

#include <stdbool.h>
#include <stdint.h>

#include "axsys/util.h"
#include "plan/host.h"
#include "plan/wormhole.h"

typedef struct jplan_state {
  size_t effects;
  size_t interceptor_calls;
  size_t releases;
  uint64_t environments[4];
  uint64_t objects[4];
  size_t object_counts[4];
  pl_val sources[4];
  pl_val rows[4];
} jplan_state;

static jplan_state state;

static uint64_t jplan_open_token(pl_thread* t, pl_val value,
                                 const char* expected) {
  if (!pl_wormhole_has_token(value))
    pl_raise_msg(t, expected);
  if (pl_wormhole_is_closed(value))
    pl_raise_msg(t, "JPLAN Eval received a closed wormhole");
  return pl_wormhole_token(value);
}

static pl_val jplan_effect(void* ctx, void* scope, pl_thread* t, pl_host_op op,
                           size_t ab) {
  (void)scope;
  jplan_state* s = ctx;
  ASSERT_EQ(op, PL_HOST_OP_JPLAN_EVAL);
  ASSERT_LT(s->effects, 4);
  size_t call = s->effects++;

  s->environments[call] = jplan_open_token(
      t, t->vstack[ab], "JPLAN Eval expected an environment wormhole");
  s->sources[call] = t->vstack[ab + 2];
  s->rows[call] = t->vstack[ab + 1];

  if (t->vstack[ab + 1] != 0) {
    pl_cell* row = pl_as(PL_TAG_APP, t->vstack[ab + 1]);
    if (row == NULL || pl_app_head(row) != 0)
      pl_raise_msg(t, "JPLAN Eval expected an object row");
    s->object_counts[call] = pl_app_n(row);
    for (uint32_t i = 0; i < pl_app_n(row); i++) {
      uint64_t token =
          jplan_open_token(t, pl_app_args(row)[i],
                           "JPLAN Eval object row contains a non-wormhole");
      if (i == 0)
        s->objects[call] = token;
    }
  }

  return pl_wormhole_adopt(t, 100 + call);
}

static void jplan_retain(void* ctx, uint64_t token) {
  (void)ctx;
  (void)token;
}

static void jplan_release(void* ctx, uint64_t token) {
  (void)token;
  ((jplan_state*)ctx)->releases++;
}

static const pl_host jplan_host = {
    .ctx = &state,
    .effect = jplan_effect,
    .retain = jplan_retain,
    .release = jplan_release,
};

static void jplan_init(void) {
  state = (jplan_state){0};
  if (!pl_host_is_installed())
    pl_host_install(&jplan_host);
}

TEST_FIXTURE(jplan, jplan_init, NULL)

static pl_val jplan_thunk(pl_thread* t, pl_val expr) {
  size_t base = t->vsp;
  pl_vpush(t, expr);
  pl_gc_reserve(t, PL_ENV_CELLS(1) + PL_THUNK_CELLS);
  pl_val env = pl_mk_env(t, 1);
  pl_val out = pl_mk_thunk(t, env, t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val jplan_pin(pl_thread* t) {
  size_t base = t->vsp;
  pl_vpush(t, 74);
  pl_val out = pl_pin(t, t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val jplan_eval_thunk(pl_thread* t, pl_val environment, pl_val objects,
                               pl_val source) {
  size_t base = t->vsp;
  pl_val args[3] = {environment, objects, source};
  pl_vpush(t, test_app(t, ax_s4('E', 'v', 'a', 'l'), 3, args));
  pl_vpush(t, test_app1(t, 0, t->vstack[base]));
  pl_vpush(t, test_app1(t, 0, jplan_pin(t)));
  pl_val expr = test_app2(t, 0, t->vstack[base + 2], t->vstack[base + 1]);
  t->vsp = base;
  return jplan_thunk(t, expr);
}

static pl_run_status jplan_run(pl_thread* t) {
  pl_run_status status;
  size_t steps = 0;
  do {
    status = pl_thread_run(t, 2);
    ASSERT_LT(++steps, 1u << 20);
  } while (status == PL_RUN_YIELDED);
  return status;
}

static bool reject_interceptor(void* ctx, pl_thread* t, uint32_t op,
                               size_t argbase, pl_val* out) {
  (void)t;
  (void)op;
  (void)argbase;
  (void)out;
  ((jplan_state*)ctx)->interceptor_calls++;
  return false;
}

TEST(jplan, direct_handles_allow_forced_source_and_bypass_interceptor) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 11));
  pl_vpush(t, pl_wormhole_adopt(t, 21));
  pl_val object_args[1] = {t->vstack[base + 1]};
  pl_vpush(t, test_app(t, 0, 1, object_args));
  pl_vpush(t, jplan_thunk(t, 7));

  pl_thread_set_effect_interceptor(t, reject_interceptor, &state);
  pl_thread_start(t, jplan_eval_thunk(t, t->vstack[base], t->vstack[base + 2],
                                      t->vstack[base + 3]));
  pl_run_status status = jplan_run(t);
  ASSERT_EQ(status, PL_RUN_DONE, "status=%d error=%s", (int)status,
            t->exn_msg == NULL ? "<none>" : t->exn_msg);
  ASSERT(pl_wormhole_has_token(pl_thread_result(t)));
  ASSERT_EQ(pl_wormhole_token(pl_thread_result(t)), 100);
  ASSERT_EQ(state.effects, 1);
  ASSERT_EQ(state.interceptor_calls, 0);
  ASSERT_EQ(state.environments[0], 11);
  ASSERT_EQ(state.object_counts[0], 1);
  ASSERT_EQ(state.objects[0], 21);
  ASSERT_EQ(state.sources[0], 7);
  ASSERT(pl_wormhole_has_token(pl_app_args(pl_ptr(state.rows[0]))[0]));
  test_rt_free(&rt);
}

TEST(jplan, empty_row_and_terminal_host_result_work) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 31));
  pl_thread_start(t, jplan_eval_thunk(t, t->vstack[base], 0, 1));
  ASSERT_EQ(jplan_run(t), PL_RUN_DONE);
  ASSERT_EQ(state.effects, 1);
  ASSERT_EQ(state.object_counts[0], 0);
  ASSERT_EQ(state.sources[0], 1);
  ASSERT_EQ(pl_wormhole_token(pl_thread_result(t)), 100);
  test_rt_free(&rt);
}

TEST(jplan, lazy_environment_is_rejected_at_host_boundary) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 31));
  pl_vpush(t, jplan_thunk(t, t->vstack[base]));
  pl_thread_start(t, jplan_eval_thunk(t, t->vstack[base + 1], 0, 1));
  ASSERT_EQ(jplan_run(t), PL_RUN_EXN);
  ASSERT_STR_EQ(t->exn_msg, "JPLAN Eval expected an environment wormhole");
  test_rt_free(&rt);
}

TEST(jplan, lazy_row_entry_is_rejected_at_host_boundary) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 31));
  pl_vpush(t, pl_wormhole_adopt(t, 32));
  pl_vpush(t, jplan_thunk(t, t->vstack[base + 1]));
  pl_val object_args[1] = {t->vstack[base + 2]};
  pl_vpush(t, test_app(t, 0, 1, object_args));
  pl_thread_start(t,
                  jplan_eval_thunk(t, t->vstack[base], t->vstack[base + 3], 1));
  ASSERT_EQ(jplan_run(t), PL_RUN_EXN);
  ASSERT_STR_EQ(t->exn_msg, "JPLAN Eval object row contains a non-wormhole");
  test_rt_free(&rt);
}

TEST(jplan, malformed_row_and_closed_handle_are_rejected) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 51));
  pl_thread_start(t, jplan_eval_thunk(t, t->vstack[base], 9, 1));
  ASSERT_EQ(jplan_run(t), PL_RUN_EXN);
  ASSERT_STR_EQ(t->exn_msg, "JPLAN Eval expected an object row");

  t->exn_msg = NULL;
  pl_wormhole_close(t->vstack[base]);
  pl_thread_start(t, jplan_eval_thunk(t, t->vstack[base], 0, 1));
  ASSERT_EQ(jplan_run(t), PL_RUN_EXN);
  ASSERT_STR_EQ(t->exn_msg, "JPLAN Eval received a closed wormhole");
  test_rt_free(&rt);
}

TEST(jplan, ordinary_strict_continuations_coerce_handles_and_reject_save) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, pl_wormhole_adopt(t, 41));
  pl_vpush(t, jplan_eval_thunk(t, t->vstack[base], 0, 1));
  pl_val add_args[2] = {t->vstack[base + 1], 1};

  /* Opaque handles are WHNF and coerce to 0 in nat arithmetic. */
  ASSERT_EQ(test_op66(t, ax_s3('A', 'd', 'd'), 2, add_args), 1);
  ASSERT_EQ(state.effects, 1);

  /* Persisting a JPLAN handle fails closed. */
  pl_val pin = pl_pin(t, t->vstack[base]);
  char err[192] = {0};
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, hash, err, sizeof(err)));
  t->vsp = base + 1;
  test_rt_free(&rt);
}
