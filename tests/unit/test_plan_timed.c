#include "test.h"
#include "test_plan.h"

static pl_val timed(pl_thread* t, uint64_t ms, pl_val f, pl_val x) {
  size_t base = t->vsp;
  pl_val args[] = {ms, f, x};
  pl_vpush(t,
           test_app(t, ax_s8('T', 'r', 'y', 'T', 'i', 'm', 'e', 'd'), 3, args));
  pl_vpush(t, pl_pin(t, 83));
  pl_val result = pl_apply(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return result;
}

TEST(timed, success_exception_zero_and_reuse) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_vpush(t, test_law(t, 1, 0, 1));
  pl_val result = timed(t, 1000, t->vstack[0], 42);
  ASSERT_EQ(pl_app_head(pl_ptr(result)), 0);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0], 42);
  result = timed(t, 0, 0, 0);
  ASSERT_EQ(pl_app_head(pl_ptr(result)), 1);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0],
            ax_s7('t', 'i', 'm', 'e', 'o', 'u', 't'));
  ASSERT_EQ(t->timed_top, 0);
  ASSERT_EQ(t->timed_expired, 0);
  result = timed(t, 1000, t->vstack[0], 9);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0], 9);
  test_rt_free(&rt);
}

TEST(timed, infinite_interpreter_unwinds_and_can_run_again) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  /* f x = f x, using the normal law interpreter's self/argument slots. */
  pl_vpush(t, test_app2(t, 0, 0, 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  for (unsigned i = 0; i < 2; i++) {
    size_t base = t->vsp;
    pl_val result = timed(t, 2, t->vstack[1], 0);
    ASSERT_EQ(pl_app_head(pl_ptr(result)), 1);
    ASSERT_EQ(pl_app_args(pl_ptr(result))[0],
              ax_s7('t', 'i', 'm', 'e', 'o', 'u', 't'));
    ASSERT_EQ(t->vsp, base);
    ASSERT_EQ(t->fsp, 0);
    ASSERT_EQ(t->timed_top, 0);
    ASSERT_EQ(t->timed_expired, 0);
    pl_gc_collect_now(t);
  }
  test_rt_free(&rt);
}

TEST(timed, suspended_deadline_and_gc_survive_resumption) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_vpush(t, test_app2(t, 0, 0, 1));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[0]));
  pl_val args[] = {1000, t->vstack[1], 0};
  pl_vpush(t,
           test_app(t, ax_s8('T', 'r', 'y', 'T', 'i', 'm', 'e', 'd'), 3, args));
  pl_vpush(t, pl_pin(t, 83));
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val call[] = {t->vstack[3], t->vstack[2]};
  pl_thread_start(t, pl_mk_thke(t, PL_BAN_PRIM, 2, call));
  for (unsigned i = 0; t->timed_top == 0; i++) {
    ASSERT_LT(i, 100);
    ASSERT_EQ(pl_thread_run(t, 2), PL_RUN_YIELDED);
  }
  pl_gc_collect_now(t);
  /* Advance the captured deadline deterministically without a timing-sensitive
   * sleep. The other test exercises the actual monotonic clock. */
  t->fstack[t->timed_top - 1].a = 0;
  pl_run_status status;
  do {
    status = pl_thread_run(t, 2);
  } while (status == PL_RUN_YIELDED);
  ASSERT_EQ(status, PL_RUN_DONE);
  pl_val result = pl_thread_result(t);
  ASSERT_EQ(pl_app_head(pl_ptr(result)), 1);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0],
            ax_s7('t', 'i', 'm', 'e', 'o', 'u', 't'));
  ASSERT_EQ(t->timed_top, 0);
  ASSERT_EQ(t->timed_expired, 0);
  ASSERT_EQ(t->fsp, 0);
  test_rt_free(&rt);
}
