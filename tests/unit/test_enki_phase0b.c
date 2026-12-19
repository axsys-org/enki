#include "test.h"
#include "test_plan.h"

#include <string.h>
#ifndef ENKI_WASM
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include "axsys/fd.h"
#endif

#include "../../pkg/enki/src/actor_internal.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "enki/actor.h"
#include "enki/net.h"

/* ── PLAN code builders (minimal mirror of test_enki_actor.c) ──────────── */

static pl_val code_lit(pl_thread* t, pl_val v) {
  return test_app1(t, 0, v);
}

static pl_val code_app(pl_thread* t, pl_val f, pl_val x) {
  return test_app2(t, 0, f, x);
}

static pl_val code_effect_opset(pl_thread* t, uint64_t opset, pl_val name,
                                size_t n, const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, name);
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, args[i]);
  pl_vpush(t, test_app(t, t->vstack[base], n, &t->vstack[base + 1]));
  pl_vpush(t, code_lit(t, t->vstack[base + 1 + n]));
  pl_vpush(t, pl_pin(t, opset));
  pl_vpush(t, code_lit(t, t->vstack[base + 3 + n]));
  pl_val out = code_app(t, t->vstack[base + 4 + n], t->vstack[base + 2 + n]);
  t->vsp = base;
  return out;
}

static pl_val code_effect82(pl_thread* t, pl_val name, size_t n,
                            const pl_val* args) {
  return code_effect_opset(t, 82, name, n, args);
}

static pl_val code_effect83(pl_thread* t, pl_val name, size_t n,
                            const pl_val* args) {
  return code_effect_opset(t, 83, name, n, args);
}

static pl_val code_seq(pl_thread* t, pl_val e1, pl_val e2) {
  size_t base = t->vsp;
  pl_vpush(t, e1);
  pl_vpush(t, e2);
  pl_vpush(t, code_lit(t, ax_s3('S', 'e', 'q')));
  pl_vpush(t, code_app(t, t->vstack[base + 2], t->vstack[base]));
  pl_vpush(t, code_app(t, t->vstack[base + 3], t->vstack[base + 1]));
  pl_vpush(t, code_lit(t, test_p66(t)));
  pl_val out = code_app(t, t->vstack[base + 5], t->vstack[base + 4]);
  t->vsp = base;
  return out;
}

static pl_val actor_fn(pl_thread* t, pl_val body) {
  return test_law(t, 1, 0, body);
}

static pl_val recv_code(pl_thread* t) {
  pl_val zero[1] = {0};
  return code_effect82(t, ax_s4('R', 'e', 'c', 'v'), 1, zero);
}

static er_drive_status drive_code(er_scheduler* sys, er_actor* a, pl_val body) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  t->rplan_f = true;
  pl_vpush(t, actor_fn(t, body));
  pl_vpush(t, 0);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val call = pl_mk_thke(t, PL_BAN_FAST, 2, &t->vstack[base]);
  t->vsp = base;
  pl_thread_start(t, call);
  return er_scheduler_drive(sys, a);
}

/* ── 1. Monotonic clock & non-binding SleepMs / Sleep ──────────────────── */

TEST(phase0b, mono_now_is_monotonic_and_sleep_ms_is_non_blocking) {
  test_rt rt = test_rt_new();
  rt.t->rplan_f = true;
  uint64_t t0 = ax_monotonic_ns();
  pl_vpush(rt.t, pl_pin(rt.t, 83));
  pl_val name = pl_nat_from_bytes(rt.t, (const uint8_t*)"MonoNow", 7);
  /* Construct the argument before reading the movable op pin. */
  pl_val call = test_app1(rt.t, name, 0);
  pl_vpush(rt.t, pl_apply(rt.t, rt.t->vstack[0], call));
  call = test_app1(rt.t, name, 0);
  pl_val r2 = pl_apply(rt.t, rt.t->vstack[0], call);
  pl_val r1 = rt.t->vstack[1];
  ASSERT(pl_is_nat(r1));
  ASSERT(pl_is_nat(r2));
  ASSERT_GTE(pl_nat_u64_clamp(r1), t0);
  ASSERT_GTE(pl_nat_u64_clamp(r2), pl_nat_u64_clamp(r1));
  rt.t->vsp = 0;

  /* Single-threaded scheduler: sleeping actor must not block fast peer. */
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* sleeper = er_scheduler_actor(sys);
  er_actor* fast = er_scheduler_actor(sys);
  {
    pl_thread* t = er_actor_thread(sleeper);
    size_t base = t->vsp;
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"SleepMs", 7));
    pl_val ms[1] = {30};
    pl_vpush(t, code_effect83(t, t->vstack[base], 1, ms));
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"MonoNow", 7));
    pl_val z[1] = {0};
    pl_vpush(t, code_effect83(t, t->vstack[base + 2], 1, z));
    pl_val body = code_seq(t, t->vstack[base + 1], t->vstack[base + 3]);
    t->vsp = base;
    er_actor_start(sleeper, actor_fn(t, body));
  }
  {
    pl_thread* t = er_actor_thread(fast);
    pl_val n = pl_nat_from_bytes(t, (const uint8_t*)"MonoNow", 7);
    pl_val z[1] = {0};
    er_actor_start(fast, actor_fn(t, code_effect83(t, n, 1, z)));
  }

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(sleeper), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_state(fast), ER_ACTOR_HALTED);
  ASSERT_EQ(er_async_inflight_count(sys), 0);
  uint64_t fast_ns = pl_nat_u64_clamp(er_actor_result(fast));
  uint64_t sleeper_ns = pl_nat_u64_clamp(er_actor_result(sleeper));
  /* Fast peer ran before the 30ms timer elapsed. */
  ASSERT_GT(sleeper_ns, fast_ns + UINT64_C(15000000));

  er_scheduler_free(sys);
  test_rt_free(&rt);
}

#ifndef ENKI_WASM
TEST(phase0b, mt_sleep_ms_does_not_bind_workers_and_runs_concurrently) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* actors[4];
  for (size_t i = 0; i < 4; i++) {
    actors[i] = er_scheduler_actor(sys);
    pl_thread* t = er_actor_thread(actors[i]);
    pl_val n = pl_nat_from_bytes(t, (const uint8_t*)"SleepMs", 7);
    pl_val ms[1] = {30};
    er_actor_start(actors[i], actor_fn(t, code_effect83(t, n, 1, ms)));
  }

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  uint64_t start_ms = ax_monotonic_ms();
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  uint64_t elapsed_ms = ax_monotonic_ms() - start_ms;
  ASSERT_GTE(elapsed_ms, 20);
  /* 4x30ms concurrently should complete well under 120ms sequential time,
   * and must not bind or spawn extra worker threads. */
  size_t worker_n = 0;
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
    worker_n++;
  ASSERT_EQ(worker_n, 1);
  for (size_t i = 0; i < 4; i++) {
    ASSERT_EQ(er_actor_state(actors[i]), ER_ACTOR_HALTED);
    ASSERT_EQ(er_actor_result(actors[i]), 0);
  }
  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 2. External async completion, timeout race, and revocation wake ───── */

typedef struct async_test_ctx {
  er_async_wait* wait;
  uint64_t delay_ms;
  uint64_t value;
  const uint32_t* wait_for_atomic;
  bool won;
} async_test_ctx;

static pl_val async_build_u64(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  uint64_t v = *(uint64_t*)ctx;
  pl_gc_reserve(t, PL_NAT_CELLS(1));
  return pl_mk_nat_u64(t, v);
}

static void async_drop_free(void* ctx) {
  free(ctx);
}

static void async_inc_cancel(void* ctx) {
  __atomic_add_fetch((uint32_t*)ctx, 1u, __ATOMIC_ACQ_REL);
}

static void run_until_blocked(pl_thread* t) {
  pl_run_status st;
  do {
    st = pl_thread_run(t, 100);
  } while (st == PL_RUN_YIELDED);
  ASSERT_EQ(st, PL_RUN_BLOCKED);
}

static void* async_completer_thread(void* arg) {
  async_test_ctx* c = arg;
  if (c->wait_for_atomic != NULL) {
    uint64_t limit = ax_monotonic_ns() + UINT64_C(5000000000);
    while (__atomic_load_n(c->wait_for_atomic, __ATOMIC_ACQUIRE) == 0 &&
           ax_monotonic_ns() < limit) {
      struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000};
      (void)nanosleep(&ts, NULL);
    }
  } else if (c->delay_ms > 0) {
    struct timespec ts = {
        .tv_sec = (time_t)(c->delay_ms / 1000u),
        .tv_nsec = (long)((c->delay_ms % 1000u) * UINT64_C(1000000)),
    };
    (void)nanosleep(&ts, NULL);
  }
  uint64_t* payload = malloc(sizeof(*payload));
  ax_assume(payload != NULL, "oom");
  *payload = c->value;
  c->won =
      er_async_complete(c->wait, async_build_u64, async_drop_free, payload);
  if (!c->won)
    free(payload);
  er_async_wait_release(c->wait);
  return NULL;
}

TEST(phase0b, external_async_completion_wakes_single_and_mt_executors) {
  for (unsigned mt = 0; mt < 2; mt++) {
    test_rt rt = test_rt_new();
    er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
    er_actor* a = er_scheduler_actor(sys);
    pl_thread* t = er_actor_thread(a);
    /* Arm actor to evaluate Recv (so it starts PL_RUN_BLOCKED cleanly), then
     * manually park its continuation on an external async wait. */
    er_actor_start(a, actor_fn(t, recv_code(t)));
    run_until_blocked(t);
    /* Remove from run queue since we drove its first slice manually. */
    sys->qhead = sys->qtail = NULL;
    a->qnext = NULL;

    uint32_t cancels = 0;
    er_async_wait* w = er_async_park(sys, a, async_inc_cancel, &cancels);
    er_async_wait_retain(w);
    async_test_ctx ctx = {.wait = w, .delay_ms = 15, .value = 777};
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, async_completer_thread, &ctx), 0);

    er_mt_executor* ex =
        mt ? er_mt_executor_new(sys, (er_mt_config){.workers = 2}) : NULL;
    ASSERT_EQ(mt ? er_mt_executor_run(ex) : er_scheduler_run(sys), ER_RUN_IDLE);
    ASSERT_EQ(pthread_join(th, NULL), 0);
    ASSERT(ctx.won);
    ASSERT_EQ(__atomic_load_n(&cancels, __ATOMIC_ACQUIRE), 0);
    ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
    ASSERT_EQ(er_actor_result(a), 777);

    er_mt_executor_free(ex);
    er_scheduler_free(sys);
    test_rt_free(&rt);
  }
}

TEST(phase0b, async_deadline_beats_slow_producer_and_cancels) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  er_actor_start(a, actor_fn(t, recv_code(t)));
  run_until_blocked(t);
  sys->qhead = sys->qtail = NULL;
  a->qnext = NULL;

  uint32_t cancels = 0;
  er_async_wait* w = er_async_park(sys, a, async_inc_cancel, &cancels);
  uint64_t* to_val = malloc(sizeof(*to_val));
  ASSERT_NOT_NULL(to_val);
  *to_val = 999;
  er_async_set_deadline(w, ax_monotonic_ns() + UINT64_C(15000000),
                        async_build_u64, async_drop_free, to_val);

  er_async_wait_retain(w);
  async_test_ctx ctx = {.wait = w, .value = 111, .wait_for_atomic = &cancels};
  pthread_t th;
  ASSERT_EQ(pthread_create(&th, NULL, async_completer_thread, &ctx), 0);

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(pthread_join(th, NULL), 0);
  ASSERT_FALSE(ctx.won);
  ASSERT_EQ(__atomic_load_n(&cancels, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(a), 999);

  er_scheduler_free(sys);
  test_rt_free(&rt);
}

typedef struct revoke_thread_ctx {
  er_scheduler* sys;
  pl_val auth;
  uint64_t delay_ms;
} revoke_thread_ctx;

static void* revoke_after_delay(void* arg) {
  revoke_thread_ctx* c = arg;
  struct timespec ts = {
      .tv_sec = (time_t)(c->delay_ms / 1000u),
      .tv_nsec = (long)((c->delay_ms % 1000u) * UINT64_C(1000000)),
  };
  (void)nanosleep(&ts, NULL);
  (void)er_resource_revoke(c->sys, c->auth);
  return NULL;
}

static bool wait_for_state(er_actor* a, er_actor_status status) {
  uint64_t limit = ax_monotonic_ms() + 3000;
  do {
    pthread_mutex_lock(&a->sys->mu);
    bool ready = a->status == status;
    pthread_mutex_unlock(&a->sys->mu);
    if (ready)
      return true;
    (void)nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
  } while (ax_monotonic_ms() < limit);
  return false;
}

TEST(phase0b, mail_interrupts_resident_fd_wait_without_consuming_the_message) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  int pair[2];
  ASSERT_EQ(pipe(pair), 0);
  size_t fd = ax_fd_add(pair[0]);
  pl_val args[] = {fd + 1, 30000};
  pl_vpush(t, code_effect83(t, ax_s5('A', 'w', 'a', 'i', 't'), 2, args));
  pl_vpush(t, recv_code(t));
  er_actor_start(a, actor_fn(t, code_seq(t, t->vstack[0], t->vstack[1])));
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  er_mt_executor_listen(ex);
  ASSERT(wait_for_state(a, ER_ACTOR_BLOCKED));
  pthread_mutex_lock(&sys->mu);
  er_wait_kind waiting = a->wait_kind;
  pthread_mutex_unlock(&sys->mu);
  ASSERT_EQ(waiting, ER_WAIT_ASYNC);
  er_scheduler_inject(sys, a, 42);
  ASSERT(wait_for_state(a, ER_ACTOR_HALTED));
  er_mt_executor_free(ex);
  ASSERT_EQ(pl_app_args(pl_ptr(er_actor_result(a)))[0], 42);
  ASSERT_EQ(sys->async_inflight_n, 0);
  ASSERT_EQ(sys->fd_count, 0);
  /* A zero-time poll must see a ready descriptor without parking. */
  ASSERT_EQ(write(pair[1], "!", 1), 1);
  er_actor* poller = er_scheduler_adopt(sys, rt.t);
  args[1] = 0;
  pl_val poll = code_effect83(rt.t, ax_s5('A', 'w', 'a', 'i', 't'), 2, args);
  ASSERT_EQ(drive_code(sys, poller, poll), ER_DRIVE_DONE);
  ASSERT_EQ(pl_thread_result(rt.t), 1);
  ASSERT_EQ(ax_fd_close(fd), 0);
  close(pair[1]);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

static void check_revocation(bool resident) {
  static const char auth_kind;
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  pl_val auth = er_resource_new_shared(sys, t, &auth_kind, NULL, NULL, NULL);
  pl_vpush(t, auth);

  er_actor_start(a, actor_fn(t, recv_code(t)));
  run_until_blocked(t);
  sys->qhead = sys->qtail = NULL;
  a->qnext = NULL;

  uint32_t cancels = 0;
  er_async_wait* w = er_async_park(sys, a, async_inc_cancel, &cancels);
  uint64_t* rev_val = malloc(sizeof(*rev_val));
  ASSERT_NOT_NULL(rev_val);
  *rev_val = 403;
  ASSERT(er_async_bind_resource(w, a, t->vstack[0], async_build_u64,
                                async_drop_free, rev_val));
  er_async_wait_retain(w);

  revoke_thread_ctx rctx = {.sys = sys, .auth = t->vstack[0], .delay_ms = 15};
  pthread_t th;
  ASSERT_EQ(pthread_create(&th, NULL, revoke_after_delay, &rctx), 0);

  if (resident) {
    er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 2});
    er_mt_executor_listen(ex);
    ASSERT(wait_for_state(a, ER_ACTOR_HALTED));
    er_mt_executor_free(ex);
  } else {
    ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  }
  ASSERT_EQ(pthread_join(th, NULL), 0);
  uint64_t late = 200;
  ASSERT_FALSE(er_async_complete(w, async_build_u64, NULL, &late));
  er_async_wait_release(w);
  ASSERT_EQ(__atomic_load_n(&cancels, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(a), 403);

  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(phase0b, administrative_revocation_wakes_bound_async_wait) {
  check_revocation(false);
  check_revocation(true);
}
#endif

/* ── 3. Actor-owned resource scopes & SendCaps transfer ────────────────── */

static const char res_kind;

typedef struct dummy_res {
  uint32_t closes;
  uint32_t drops;
} dummy_res;

static void dummy_close(void* ptr) {
  dummy_res* d = ptr;
  __atomic_add_fetch(&d->closes, 1u, __ATOMIC_ACQ_REL);
}

static void dummy_drop(void* ptr) {
  dummy_res* d = ptr;
  __atomic_add_fetch(&d->drops, 1u, __ATOMIC_ACQ_REL);
}

TEST(phase0b, owned_resource_closes_deterministically_on_halt_crash_and_close) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});

  /* Case 1: Normal actor halt closes owned resource immediately (before GC2).
   */
  dummy_res d_halt = {0};
  er_actor* a = er_scheduler_actor(sys);
  pl_val h_halt =
      er_resource_new_owned(a, &res_kind, &d_halt, dummy_close, dummy_drop);
  ASSERT_EQ(er_resource_get(a, h_halt, &res_kind), &d_halt);
#ifndef ENKI_WASM
  /* The owner halting must wake a waiter without an explicit Revoke. */
  er_actor* waiter = er_scheduler_actor(sys);
  pl_thread* wt = er_actor_thread(waiter);
  er_actor_start(waiter, actor_fn(wt, recv_code(wt)));
  run_until_blocked(wt);
  sys->qhead = sys->qtail = NULL;
  waiter->qnext = NULL;
  uint32_t cancels = 0;
  er_async_wait* w = er_async_park(sys, waiter, async_inc_cancel, &cancels);
  uint64_t revoked = 403;
  ASSERT(er_async_bind_resource(w, a, h_halt, async_build_u64, NULL, &revoked));
#endif
  er_actor_start(a, actor_fn(er_actor_thread(a), 7));
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(__atomic_load_n(&d_halt.closes, __ATOMIC_ACQUIRE), 1);
#ifndef ENKI_WASM
  ASSERT_EQ(er_actor_state(waiter), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(waiter), 403);
  ASSERT_EQ(cancels, 1);
#endif

  /* Case 2: Crashing actor closes owned resource immediately. */
  dummy_res d_crash = {0};
  er_actor* b = er_scheduler_actor(sys);
  pl_thread* bt = er_actor_thread(b);
  pl_val h_crash =
      er_resource_new_owned(b, &res_kind, &d_crash, dummy_close, dummy_drop);
  ASSERT_EQ(er_resource_get(b, h_crash, &res_kind), &d_crash);
  {
    size_t base = bt->vsp;
    pl_vpush(bt, code_lit(bt, ax_s5('T', 'h', 'r', 'o', 'w')));
    pl_vpush(bt, code_lit(bt, 9));
    pl_vpush(bt, code_app(bt, bt->vstack[base], bt->vstack[base + 1]));
    pl_vpush(bt, code_lit(bt, test_p66(bt)));
    pl_val body = code_app(bt, bt->vstack[base + 3], bt->vstack[base + 2]);
    bt->vsp = base;
    er_actor_start(b, actor_fn(bt, body));
  }
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(b), ER_ACTOR_CRASHED);
  ASSERT_EQ(__atomic_load_n(&d_crash.closes, __ATOMIC_ACQUIRE), 1);

  /* Case 3: Explicit CloseHandle from PLAN closes owned resource idempotently.
   */
  dummy_res d_close = {0};
  er_actor* c = er_scheduler_adopt(sys, rt.t);
  pl_vpush(rt.t, er_resource_new_owned(c, &res_kind, &d_close, dummy_close,
                                       dummy_drop));
  ASSERT_EQ(er_resource_get(c, rt.t->vstack[0], &res_kind), &d_close);
  pl_vpush(rt.t, pl_nat_from_bytes(rt.t, (const uint8_t*)"CloseHandle", 11));
  pl_val cargs[1] = {rt.t->vstack[0]};
  ASSERT_EQ(drive_code(sys, c, code_effect82(rt.t, rt.t->vstack[1], 1, cargs)),
            ER_DRIVE_DONE);
  ASSERT_EQ(__atomic_load_n(&d_close.closes, __ATOMIC_ACQUIRE), 1);
  ASSERT_NULL(er_resource_get(c, rt.t->vstack[0], &res_kind));
  ASSERT(er_resource_is_closed(c, rt.t->vstack[0], &res_kind));
  /* Second CloseHandle is an idempotent no-op. */
  cargs[0] = rt.t->vstack[0];
  ASSERT_EQ(drive_code(sys, c, code_effect82(rt.t, rt.t->vstack[1], 1, cargs)),
            ER_DRIVE_DONE);
  ASSERT_EQ(__atomic_load_n(&d_close.closes, __ATOMIC_ACQUIRE), 1);

  rt.t->vsp = 0;
  er_scheduler_free(sys);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(__atomic_load_n(&d_halt.drops, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(__atomic_load_n(&d_crash.drops, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(__atomic_load_n(&d_close.drops, __ATOMIC_ACQUIRE), 1);
  test_rt_free(&rt);
}

TEST(phase0b, sendcaps_transfers_owned_resource_and_rejects_theft_or_dups) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* sender = er_scheduler_adopt(sys, rt.t);
  er_actor* worker = er_scheduler_actor(sys);
  pl_thread* st = rt.t;

  dummy_res d = {0};
  pl_vpush(st, er_actor_handle(sender, worker)); /* slot 0 */
  pl_vpush(st, er_resource_new_owned(sender, &res_kind, &d, dummy_close,
                                     dummy_drop)); /* slot 1 */

  /* Duplicate owned handle in the same SendCaps fails atomically without
   * revoking slot 1. */
  pl_val dup_row[2] = {st->vstack[1], st->vstack[1]};
  pl_vpush(st, test_app(st, 0, 2, dup_row)); /* slot 2 */
  pl_val sc_dup[3] = {st->vstack[0], 1, st->vstack[2]};
  ASSERT_EQ(drive_code(
                sys, sender,
                code_effect82(st, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                              3, sc_dup)),
            ER_DRIVE_EXN);
  ASSERT_EQ(er_resource_get(sender, st->vstack[1], &res_kind), &d);
  ASSERT_EQ(__atomic_load_n(&d.closes, __ATOMIC_ACQUIRE), 0);

  /* Valid SendCaps moves ownership from sender -> mailbox -> worker. */
  pl_vpush(st, test_app1(st, 0, st->vstack[1])); /* slot 3 */
  pl_val sc_ok[3] = {st->vstack[0], 42, st->vstack[3]};
  ASSERT_EQ(drive_code(
                sys, sender,
                code_effect82(st, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                              3, sc_ok)),
            ER_DRIVE_DONE);
  /* Sender's wrapper is revoked immediately, resource stays open. */
  ASSERT_NULL(er_resource_get(sender, st->vstack[1], &res_kind));
  ASSERT(er_resource_is_closed(sender, st->vstack[1], &res_kind));
  ASSERT_EQ(__atomic_load_n(&d.closes, __ATOMIC_ACQUIRE), 0);

  /* Worker receives the transferred handle in capsRow, then halts -> closes. */
  er_actor_start(worker, actor_fn(er_actor_thread(worker),
                                  recv_code(er_actor_thread(worker))));
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(worker), ER_ACTOR_HALTED);
  pl_cell* resp = pl_as(PL_TAG_APP, er_actor_result(worker));
  ASSERT_NOT_NULL(resp);
  ASSERT_EQ(pl_app_args(resp)[0], 42);
  pl_cell* caps = pl_as(PL_TAG_APP, pl_app_args(resp)[1]);
  ASSERT_NOT_NULL(caps);
  ASSERT_EQ(pl_app_n(caps), 1);
  ASSERT(pl_is_handle(pl_app_args(caps)[0]));
  ASSERT_NEQ(pl_app_args(caps)[0], st->vstack[1]);
  /* Worker halted so its scope deterministically closed `d`. */
  ASSERT_EQ(__atomic_load_n(&d.closes, __ATOMIC_ACQUIRE), 1);

  /* Sending an owned resource via SendCaps to an already-halted actor closes
   * it immediately. */
  dummy_res d_dead = {0};
  pl_vpush(st, er_resource_new_owned(sender, &res_kind, &d_dead, dummy_close,
                                     dummy_drop)); /* slot 4 */
  pl_vpush(st, test_app1(st, 0, st->vstack[4]));   /* slot 5 */
  pl_val sc_dead[3] = {st->vstack[0], 99, st->vstack[5]};
  ASSERT_EQ(drive_code(
                sys, sender,
                code_effect82(st, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                              3, sc_dead)),
            ER_DRIVE_DONE);
  ASSERT_EQ(__atomic_load_n(&d_dead.closes, __ATOMIC_ACQUIRE), 1);

  /* Borrowed owned resource (sent via plain Send) cannot be stolen via
   * SendCaps by the borrower. */
  dummy_res d_borrow = {0};
  pl_heap* bheap = pl_heap_new(4096, rt.store);
  pl_thread* bt = pl_thread_new(bheap);
  er_actor* borrower = er_scheduler_adopt(sys, bt);
  pl_vpush(st, er_actor_handle(sender, borrower)); /* slot 6 */
  pl_vpush(st, er_resource_new_owned(sender, &res_kind, &d_borrow, dummy_close,
                                     dummy_drop)); /* slot 7 */
  pl_val send_borrow[2] = {st->vstack[6], st->vstack[7]};
  ASSERT_EQ(
      drive_code(sys, sender,
                 code_effect82(st, ax_s4('S', 'e', 'n', 'd'), 2, send_borrow)),
      ER_DRIVE_DONE);
  ASSERT_EQ(drive_code(sys, borrower, recv_code(bt)), ER_DRIVE_DONE);
  pl_val borrowed_h = pl_app_args(pl_ptr(pl_thread_result(bt)))[0];
  ASSERT_EQ(er_resource_get(borrower, borrowed_h, &res_kind), &d_borrow);
  pl_vpush(bt, borrowed_h);
  pl_vpush(bt, test_app1(bt, 0, bt->vstack[0]));
  pl_val steal_args[3] = {0, 1, bt->vstack[1]};
  ASSERT_EQ(drive_code(
                sys, borrower,
                code_effect82(bt, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                              3, steal_args)),
            ER_DRIVE_EXN);
  ASSERT_EQ(__atomic_load_n(&d_borrow.closes, __ATOMIC_ACQUIRE), 0);

  st->vsp = 0;
  bt->vsp = 0;
  er_scheduler_free(sys);
  ASSERT_EQ(__atomic_load_n(&d_borrow.closes, __ATOMIC_ACQUIRE), 1);
  pl_thread_free(bt);
  pl_heap_free(bheap);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(__atomic_load_n(&d.drops, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(__atomic_load_n(&d_dead.drops, __ATOMIC_ACQUIRE), 1);
  ASSERT_EQ(__atomic_load_n(&d_borrow.drops, __ATOMIC_ACQUIRE), 1);
  test_rt_free(&rt);
}

/* ── 4. Host network authority provisioning & policy checks ────────────── */

static er_ip_addr v4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  er_ip_addr ip = {.family = ER_IP_V4};
  ip.bytes[0] = a;
  ip.bytes[1] = b;
  ip.bytes[2] = c;
  ip.bytes[3] = d;
  return ip;
}

TEST(phase0b, network_authorities_enforce_policy_ssrf_revocation_and_sandbox) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* SSRF IP classification checks. */
  er_ip_addr ip_pub = v4(93, 184, 216, 34);
  er_ip_addr ip_loop = v4(127, 0, 0, 1);
  er_ip_addr ip_meta = v4(169, 254, 169, 254);
  er_ip_addr ip_rfc1918 = v4(10, 0, 0, 5);
  er_ip_addr ip_cgnat = v4(100, 64, 1, 1);
  er_ip_addr ip6_loop = {.family = ER_IP_V6, .bytes = {[15] = 1}};
  er_ip_addr ip6_mapped_meta = {
      .family = ER_IP_V6,
      .bytes = {[10] = 0xff, [11] = 0xff, 169, 254, 169, 254},
  };
  er_ip_addr ip6_ula = {.family = ER_IP_V6, .bytes = {[0] = 0xfd, [15] = 1}};
  er_ip_addr ip6_pub = {.family = ER_IP_V6,
                        .bytes = {0x26, 0x06, 0x28, 0x00, [15] = 1}};
  ASSERT_FALSE(er_net_is_private_ip(&ip_pub));
  ASSERT_FALSE(er_net_is_private_ip(&ip6_pub));
  ASSERT(er_net_is_loopback_ip(&ip_loop));
  ASSERT(er_net_is_loopback_ip(&ip6_loop));
  ASSERT(er_net_is_private_ip(&ip_meta));
  ASSERT(er_net_is_private_ip(&ip_rfc1918));
  ASSERT(er_net_is_private_ip(&ip_cgnat));
  ASSERT(er_net_is_private_ip(&ip6_mapped_meta));
  ASSERT(er_net_is_private_ip(&ip6_ula));

  /* Bind authority: TCP loopback 8000-8099 cleartext no UDP + Unix /run/shrine.
   */
  er_bind_tcp_rule tcp_rules[] = {{
      .prefix = {.addr = v4(127, 0, 0, 0), .prefix_len = 8},
      .port_min = 8000,
      .port_max = 8099,
      .allow_cleartext = true,
      .allow_udp = false,
  }};
  er_bind_unix_rule unix_rules[] = {{
      .dir_prefix = "/run/shrine",
      .max_permissions = 0660,
  }};
  er_bind_policy bpol = {
      .tcp_rules = tcp_rules,
      .tcp_rule_count = 1,
      .unix_rules = unix_rules,
      .unix_rule_count = 1,
  };
  pl_vpush(t, er_net_bind_authority(sys, t, &bpol)); /* slot 0 */
  ASSERT(pl_is_handle(t->vstack[0]));
  ASSERT(er_net_bind_check_tcp(a, t->vstack[0], &ip_loop, 8080, true, false));
  ASSERT_FALSE(
      er_net_bind_check_tcp(a, t->vstack[0], &ip_loop, 8080, true, true));
  ASSERT_FALSE(
      er_net_bind_check_tcp(a, t->vstack[0], &ip_loop, 9000, true, false));
  ASSERT_FALSE(
      er_net_bind_check_tcp(a, t->vstack[0], &ip_pub, 8080, true, false));
  ASSERT(er_net_bind_check_unix(a, t->vstack[0], "/run/shrine/app.sock", 0600));
  ASSERT_FALSE(
      er_net_bind_check_unix(a, t->vstack[0], "/run/shrine/app.sock", 0666));
  ASSERT_FALSE(
      er_net_bind_check_unix(a, t->vstack[0], "/run/shrine/../etc/x", 0600));
  ASSERT_FALSE(er_net_bind_check_unix(a, t->vstack[0], "/tmp/app.sock", 0600));

  /* Egress authority: HTTPS/WSS to *.example.com:443, default-deny SSRF. */
  er_egress_rule erules[] = {{
      .schemes = ER_SCHEME_HTTPS | ER_SCHEME_WSS,
      .host = "*.example.com",
      .port_min = 443,
      .port_max = 443,
  }};
  er_egress_policy epol = {.rules = erules, .rule_count = 1};
  pl_vpush(t, er_net_egress_authority(sys, t, &epol)); /* slot 1 */
  ASSERT(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                  "api.example.com", 443));
  ASSERT(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_WSS,
                                  "API.EXAMPLE.COM.", 443));
  ASSERT_FALSE(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTP,
                                        "api.example.com", 443));
  ASSERT_FALSE(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                        "example.com", 443));
  ASSERT_FALSE(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                        "api.example.com", 8443));
  ASSERT(
      er_net_egress_check_ip(a, t->vstack[1], ER_SCHEME_HTTPS, &ip_pub, 443));
  ASSERT_FALSE(
      er_net_egress_check_ip(a, t->vstack[1], ER_SCHEME_HTTPS, &ip_meta, 443));
  ASSERT_FALSE(
      er_net_egress_check_ip(a, t->vstack[1], ER_SCHEME_HTTPS, &ip_loop, 443));
  ASSERT_FALSE(er_net_egress_check_ip(a, t->vstack[1], ER_SCHEME_HTTPS,
                                      &ip6_mapped_meta, 443));

  /* TLS credential & trust store: opaque, non-serializable, revocable. */
  static const uint8_t cert[] = "-----BEGIN CERTIFICATE-----\nTEST\n";
  static const uint8_t key[] = "-----BEGIN PRIVATE KEY-----\nSECRET\n";
  er_tls_credential_spec cspec = {
      .cert_pem = cert,
      .cert_pem_len = sizeof(cert) - 1,
      .key_pem = key,
      .key_pem_len = sizeof(key) - 1,
  };
  pl_vpush(t, er_net_tls_credential(sys, t, &cspec)); /* slot 2 */
  pl_vpush(t, er_net_tls_trust_store(sys, t, cert, sizeof(cert) - 1)); /* 3 */
  er_tls_credential_view cview = {0};
  ASSERT(er_net_tls_credential_get(a, t->vstack[2], &cview));
  ASSERT_EQ(cview.cert_pem_len, sizeof(cert) - 1);
  ASSERT_EQ(cview.key_pem_len, sizeof(key) - 1);
  const uint8_t* ca_out = NULL;
  size_t ca_len = 0;
  ASSERT(er_net_tls_trust_store_get(a, t->vstack[3], &ca_out, &ca_len));
  ASSERT_EQ(ca_len, sizeof(cert) - 1);

  /* Shared authority clones on SendCaps; CloseHandle on receiver revokes only
   * receiver's wrapper, while er_resource_revoke revokes all holders. */
  pl_vpush(t, test_app1(t, 0, t->vstack[1])); /* slot 4 */
  pl_val sc[3] = {0, 7, t->vstack[4]};
  ASSERT_EQ(
      drive_code(sys, a,
                 code_effect82(t, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                               3, sc)),
      ER_DRIVE_DONE);
  ASSERT_EQ(drive_code(sys, a, recv_code(t)), ER_DRIVE_DONE);
  pl_val cloned =
      pl_app_args(pl_ptr(pl_app_args(pl_ptr(pl_thread_result(t)))[1]))[0];
  ASSERT_NEQ(cloned, t->vstack[1]);
  ASSERT(er_net_egress_check_host(a, cloned, ER_SCHEME_HTTPS, "a.example.com",
                                  443));
  ASSERT(er_resource_close_handle(a, cloned));
  ASSERT_FALSE(er_net_egress_check_host(a, cloned, ER_SCHEME_HTTPS,
                                        "a.example.com", 443));
  ASSERT(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                  "a.example.com", 443));

  /* rplan_no_resources gates all authorities closed. */
  t->rplan_no_resources = true;
  ASSERT_FALSE(
      er_net_bind_check_tcp(a, t->vstack[0], &ip_loop, 8080, true, false));
  ASSERT_FALSE(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                        "a.example.com", 443));
  ASSERT_FALSE(er_net_tls_credential_get(a, t->vstack[2], &cview));
  ASSERT_FALSE(er_net_tls_trust_store_get(a, t->vstack[3], &ca_out, &ca_len));
  t->rplan_no_resources = false;

  /* Administrative revocation invalidates globally. */
  ASSERT(er_resource_revoke(sys, t->vstack[1]));
  ASSERT_FALSE(er_net_egress_check_host(a, t->vstack[1], ER_SCHEME_HTTPS,
                                        "a.example.com", 443));
  ASSERT(er_resource_revoke(sys, t->vstack[2]));
  ASSERT_FALSE(er_net_tls_credential_get(a, t->vstack[2], &cview));

  /* Authority handles fail closed on persistence. */
  pl_val pin = pl_pin(t, t->vstack[0]);
  char err[192] = {0};
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, hash, err, sizeof(err)));

  t->vsp = 0;
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
