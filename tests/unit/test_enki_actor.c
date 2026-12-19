#include "test.h"
#include "plan/rplan.h"
#include <limits.h>
#include <poll.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "axsys/fd.h"
#include "enki/actor.h"
#include "test_plan.h"

/* Configuration assertions intentionally inspect the scheduler's resolved
 * values; execution behavior remains covered through the public API below. */
#include "../../pkg/enki/src/actor_internal.h"

/*
 * Actor runtime: er_scheduler drives er_actors — each one
 * deep normalization of (fn 0) — servicing the op-82 coordination
 * effects parked by PL_RUN_BLOCKED.
 *
 * Test programs are arity-1 laws whose body code applies the op-82 pin
 * to effect rows.  In KAL body code under the 2-slot env [self, arg]:
 * (0 f x) is application (operands deferred as thunks), (0 v) is a
 * literal, and nats >= 2 are self-literals.  Effect rows are hand-built
 * APP spines (data by the under-application invariant); rows built *by*
 * the program arise from applying name nats, which have arity 0 and so
 * also accumulate as data.
 *
 * GC discipline: a heap pl_val in a C local must not be a sibling
 * argument of another allocating call — every intermediate is parked on
 * the value stack and re-read from its slot.
 */

static pl_val code_lit(pl_thread* t, pl_val v) {
  return test_app1(t, 0, v);
}

static pl_val code_app(pl_thread* t, pl_val f, pl_val x) {
  return test_app2(t, 0, f, x);
}

/* The pin of nat 82 (rplan I/O). */
static pl_val test_p82(pl_thread* t) {
  size_t base = t->vsp;
  pl_vpush(t, 82);
  pl_val pin = pl_pin(t, t->vstack[base]);
  t->vsp = base;
  return pin;
}

/* The pin of nat 83 (structured request/response drivers). */
static pl_val test_p83(pl_thread* t) {
  size_t base = t->vsp;
  pl_vpush(t, 83);
  pl_val pin = pl_pin(t, t->vstack[base]);
  t->vsp = base;
  return pin;
}

/* Code performing (P82 % row) for a hand-built effect row. */
static pl_val code_effect(pl_thread* t, pl_val name, size_t n,
                          const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, code_lit(t, test_app(t, name, n, args)));
  pl_vpush(t, code_lit(t, test_p82(t)));
  pl_val out = code_app(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

/* Effect whose operands are code expressions, so Spawn/Self can be used
 * directly without forcing their result through Seq or embedding a nat ID. */
static pl_val code_effect_expr(pl_thread* t, pl_val name, size_t n,
                               const pl_val* exprs) {
  size_t base = t->vsp;
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, exprs[i]);
  pl_vpush(t, code_lit(t, name));
  for (size_t i = 0; i < n; i++)
    t->vstack[base + n] = code_app(t, t->vstack[base + n], t->vstack[base + i]);
  pl_vpush(t, code_lit(t, test_p82(t)));
  pl_val out = code_app(t, t->vstack[base + n + 1], t->vstack[base + n]);
  t->vsp = base;
  return out;
}

static pl_val code_close_expr(pl_thread* t, pl_val expr) {
  size_t base = t->vsp;
  pl_vpush(t, expr);
  pl_val name = pl_nat_from_bytes(t, (const uint8_t*)"CloseHandle", 11);
  pl_val out = code_effect_expr(t, name, 1, &t->vstack[base]);
  t->vsp = base;
  return out;
}

/* Code performing (P83 % row) for a hand-built effect row. */
static pl_val code_effect83(pl_thread* t, pl_val name, size_t n,
                            const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, code_lit(t, test_app(t, name, n, args)));
  pl_vpush(t, code_lit(t, test_p83(t)));
  pl_val out = code_app(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

/* Code sequencing a then b: (P66 % (Seq a b)), Seq strict only in a. */
static pl_val code_seq(pl_thread* t, pl_val a, pl_val b) {
  size_t base = t->vsp;
  pl_vpush(t, a);
  pl_vpush(t, b);
  pl_vpush(t, code_lit(t, ax_s3('S', 'e', 'q')));
  pl_vpush(t, code_app(t, t->vstack[base + 2], t->vstack[base]));
  pl_vpush(t, code_app(t, t->vstack[base + 3], t->vstack[base + 1]));
  pl_vpush(t, code_lit(t, test_p66(t)));
  pl_val out = code_app(t, t->vstack[base + 5], t->vstack[base + 4]);
  t->vsp = base;
  return out;
}

/* An arity-1 law (the actor boot fn) with the given body code. */
static pl_val actor_fn(pl_thread* t, pl_val body) {
  return test_law(t, 1, 0, body);
}

static pl_val recv_code(pl_thread* t) {
  pl_val args[1] = {0};
  return code_effect(t, ax_s4('R', 'e', 'c', 'v'), 1, args);
}

static pl_val sleep_code(pl_thread* t, uint64_t seconds) {
  pl_val args[1] = {seconds};
  return code_effect83(t, ax_s5('S', 'l', 'e', 'e', 'p'), 1, args);
}

static pl_val zone_start_code(pl_thread* t, pl_val label) {
  size_t base = t->vsp;
  pl_vpush(t, label);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"ZoneStart", 9));
  pl_val args[1] = {t->vstack[base]};
  pl_val out = code_effect83(t, t->vstack[base + 1], 1, args);
  t->vsp = base;
  return out;
}

/* Arm an adopted root to deep-normalize (actor_fn body % 0). */
static void root_start_body(pl_thread* t, pl_val body) {
  size_t base = t->vsp;
  pl_vpush(t, body);
  pl_val fn = actor_fn(t, t->vstack[base]);
  t->vsp = base;
  pl_thread_start_call_nf(t, fn, 0);
}

static double monotonic_seconds(void) {
  struct timespec ts;
  ASSERT_EQ(clock_gettime(CLOCK_MONOTONIC, &ts), 0);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

typedef struct mt_run_task {
  er_mt_executor* ex;
  er_run_reason reason;
} mt_run_task;

static void* mt_run_task_main(void* arg) {
  mt_run_task* task = arg;
  task->reason = er_mt_executor_run(task->ex);
  return NULL;
}

static bool nat_text_eq(pl_val value, const char* text) {
  size_t n = strlen(text);
  if (!pl_is_nat(value) || pl_nat_byte_len(value) != n)
    return false;
  for (size_t i = 0; i < n; i++)
    if (pl_nat_byte_at(value, i) != (uint8_t)text[i])
      return false;
  return true;
}

static pl_cell* folder_entry(pl_val row, const char* name) {
  pl_cell* row_p = pl_as(PL_TAG_APP, row);
  if (row_p == NULL || pl_app_head(row_p) != 0)
    return NULL;
  for (uint32_t i = 0; i < pl_app_n(row_p); i++) {
    pl_cell* entry = pl_as(PL_TAG_APP, pl_app_args(row_p)[i]);
    if (entry != NULL && pl_app_head(entry) == 0 && pl_app_n(entry) == 2 &&
        nat_text_eq(pl_app_args(entry)[1], name))
      return entry;
  }
  return NULL;
}

TEST(actor, named_file_mounts_expose_virtual_parent_directories) {
  test_rt rt = test_rt_new();
  char dir[] = "/tmp/enki-virtual-folder-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(dir));
  char root_dir[PATH_MAX];
  ASSERT_NOT_NULL(realpath(dir, root_dir));
  const pl_file_mount entries[] = {
      {"/src/lib", root_dir}, {"/src/app", root_dir}, {"/assets", root_dir}};
  er_scheduler* sys =
      er_scheduler_new(rt.store, (er_config){.file_mounts = {entries, 3}});
  pl_thread* t = er_actor_thread(er_scheduler_actor(sys));
  pl_val root;
  ASSERT(pl_rplan_read_folder(t, '/', &root));
  ASSERT_NOT_NULL(pl_as(PL_TAG_APP, root));
  ASSERT_EQ(pl_app_n(pl_ptr(root)), 2);
  ASSERT_NOT_NULL(folder_entry(root, "src"));
  ASSERT_NOT_NULL(folder_entry(root, "assets"));
  pl_val src;
  ASSERT(pl_rplan_read_folder(t, ax_s3('s', 'r', 'c'), &src));
  ASSERT_NOT_NULL(pl_as(PL_TAG_APP, src));
  ASSERT_EQ(pl_app_n(pl_ptr(src)), 2);
  ASSERT_NOT_NULL(folder_entry(src, "app"));
  ASSERT_NOT_NULL(folder_entry(src, "lib"));
  ASSERT(!pl_rplan_read_folder(t, ax_s3('s', 'r', 'x'), &src));
  ASSERT_EQ(rmdir(dir), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, readfolder_lists_entries_and_honors_file_root) {
  char dir[] = "/tmp/enki-read-folder-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(dir));
  char root[512], listing[512], child[512], file[512];
  int n = snprintf(root, sizeof(root), "%s/files", dir);
  ASSERT(n >= 0 && (size_t)n < sizeof(root));
  n = snprintf(listing, sizeof(listing), "%s/listing", root);
  ASSERT(n >= 0 && (size_t)n < sizeof(listing));
  n = snprintf(child, sizeof(child), "%s/subdir", listing);
  ASSERT(n >= 0 && (size_t)n < sizeof(child));
  n = snprintf(file, sizeof(file), "%s/plain.txt", listing);
  ASSERT(n >= 0 && (size_t)n < sizeof(file));
  ASSERT_EQ(mkdir(root, 0700), 0);
  ASSERT_EQ(mkdir(listing, 0700), 0);
  ASSERT_EQ(mkdir(child, 0700), 0);
  FILE* f = fopen(file, "wb");
  ASSERT_NOT_NULL(f);
  fputs("contents", f);
  fclose(f);

  test_rt rt = test_rt_new();
  er_scheduler* sys =
      er_scheduler_new(rt.store, (er_config){.file_root_c = root});
  er_actor* inside = er_scheduler_actor(sys);
  pl_thread* inside_t = er_actor_thread(inside);
  size_t base = inside_t->vsp;
  pl_vpush(inside_t,
           pl_nat_from_bytes(inside_t, (const uint8_t*)"ReadFolder", 10));
  pl_vpush(inside_t, pl_nat_from_bytes(inside_t, (const uint8_t*)"listing", 7));
  pl_val args[1] = {inside_t->vstack[base + 1]};
  pl_val body = code_effect83(inside_t, inside_t->vstack[base], 1, args);
  inside_t->vsp = base;
  er_actor_start(inside, actor_fn(inside_t, body));

  er_actor* outside = er_scheduler_actor(sys);
  pl_thread* outside_t = er_actor_thread(outside);
  base = outside_t->vsp;
  pl_vpush(outside_t,
           pl_nat_from_bytes(outside_t, (const uint8_t*)"ReadFolder", 10));
  pl_vpush(outside_t, pl_nat_from_bytes(outside_t, (const uint8_t*)"../", 3));
  args[0] = outside_t->vstack[base + 1];
  body = code_effect83(outside_t, outside_t->vstack[base], 1, args);
  outside_t->vsp = base;
  er_actor_start(outside, actor_fn(outside_t, body));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(inside), ER_ACTOR_HALTED);
  pl_val row = er_actor_result(inside);
  pl_cell* row_p = pl_as(PL_TAG_APP, row);
  ASSERT_NOT_NULL(row_p);
  ASSERT_EQ(pl_app_head(row_p), 0);
  ASSERT_EQ(pl_app_n(row_p), 2);
  pl_cell* subdir = folder_entry(row, "subdir");
  ASSERT_NOT_NULL(subdir);
  ASSERT_EQ(pl_app_args(subdir)[0], 1);
  pl_cell* plain = folder_entry(row, "plain.txt");
  ASSERT_NOT_NULL(plain);
  ASSERT_EQ(pl_app_args(plain)[0], 0);

  ASSERT_EQ(er_actor_state(outside), ER_ACTOR_CRASHED);
  er_scheduler_free(sys);
  test_rt_free(&rt);

  ASSERT_EQ(unlink(file), 0);
  ASSERT_EQ(rmdir(child), 0);
  ASSERT_EQ(rmdir(listing), 0);
  ASSERT_EQ(rmdir(root), 0);
  ASSERT_EQ(rmdir(dir), 0);
}

TEST(actor, single_actor_halts_with_result) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  er_actor_start(a, actor_fn(t, 7)); /* body: self-literal 7 */
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(a), 7);
  ASSERT_EQ(er_actor_id(a), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, crash_is_isolated) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  er_actor* b = er_scheduler_actor(sys);
  {
    /* a: (P66 % (Throw 9)) */
    pl_thread* t = er_actor_thread(a);
    size_t base = t->vsp;
    pl_vpush(t, code_lit(t, ax_s5('T', 'h', 'r', 'o', 'w')));
    pl_vpush(t, code_lit(t, 9));
    pl_vpush(t, code_app(t, t->vstack[base], t->vstack[base + 1]));
    pl_vpush(t, code_lit(t, test_p66(t)));
    pl_val body = code_app(t, t->vstack[base + 3], t->vstack[base + 2]);
    t->vsp = base;
    er_actor_start(a, actor_fn(t, body));
  }
  {
    pl_thread* t = er_actor_thread(b);
    er_actor_start(b, actor_fn(t, 7));
  }
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_CRASHED);
  ASSERT_EQ(er_actor_state(b), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(b), 7);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* Send 42 to self (handle 0), then Recv it: result [42, 0]. */
static void run_self_ping(pl_store* store, uint64_t quantum) {
  er_scheduler* sys = er_scheduler_new(store, (er_config){.quantum = quantum});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_val sargs[2] = {0, 42};
  pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, sargs));
  pl_vpush(t, recv_code(t));
  pl_val body = code_seq(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  er_actor_start(a, actor_fn(t, body));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(a));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_head(r), 0);
  ASSERT_EQ(pl_app_n(r), 2);
  ASSERT_EQ(pl_app_args(r)[0], 42);
  ASSERT_EQ(pl_app_args(r)[1], 0); /* no caps: the empty row is 0 */
  er_scheduler_free(sys);
}

TEST(actor, send_to_self_then_recv) {
  test_rt rt = test_rt_new();
  run_self_ping(rt.store, 0);
  test_rt_free(&rt);
}

TEST(actor, mt_multiple_actors_halt) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
  er_actor* a = er_scheduler_actor(sys);
  er_actor* b = er_scheduler_actor(sys);
  er_actor_start(a, actor_fn(er_actor_thread(a), 7));
  er_actor_start(b, actor_fn(er_actor_thread(b), 9));

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 2});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(a), 7);
  ASSERT_EQ(er_actor_state(b), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(b), 9);
  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, mt_profile_only_actor_does_not_bind_worker) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, zone_start_code(t, 21));
  pl_val fn = actor_fn(t, t->vstack[base]);
  t->vsp = base;
  er_actor_start(a, fn);

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  size_t worker_n = 0;
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
    worker_n++;
  ASSERT_EQ(worker_n, 1, "profiling-only actor grew the executor worker pool");

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, mt_spawn_after_blocking_read_returns_to_general_pool) {
  int pipe_fd[2];
  ASSERT_EQ(pipe(pipe_fd), 0);
  size_t read_handle = ax_fd_add(pipe_fd[0]);
  size_t write_handle = ax_fd_add(pipe_fd[1]);
  ASSERT_NEQ(read_handle, AX_FD_INVALID);
  ASSERT_NEQ(write_handle, AX_FD_INVALID);

  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* parent = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(parent);
  size_t base = t->vsp;
  pl_vpush(t, recv_code(t));
  pl_val read_args[2] = {read_handle, 1};
  pl_vpush(t, code_effect(t, ax_s4('R', 'e', 'a', 'd'), 2, read_args));
  pl_vpush(t, actor_fn(t, 7));
  pl_val spawn_args[1] = {t->vstack[base + 2]};
  pl_vpush(t, code_effect(t, ax_s5('S', 'p', 'a', 'w', 'n'), 1, spawn_args));
  t->vstack[base + 3] = code_close_expr(t, t->vstack[base + 3]);
  pl_vpush(t, code_seq(t, t->vstack[base + 1], t->vstack[base + 3]));
  pl_val body = code_seq(t, t->vstack[base], t->vstack[base + 4]);
  t->vsp = base;
  er_actor_start(parent, actor_fn(t, body));

  /* Recv suspends the parent without expanding the pool. */
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_QUIESCENT);
  ASSERT_EQ(er_actor_state(parent), ER_ACTOR_BLOCKED);
  ASSERT_NULL(ex->worker_head->next);

  /* Put the parent first so the sentinel needs the replacement worker. */
  er_scheduler_inject(sys, parent, 123);
  er_actor* sentinel = er_scheduler_actor(sys);
  er_actor_start(sentinel, actor_fn(er_actor_thread(sentinel), 9));
  mt_run_task task = {.ex = ex};
  pthread_t runner;
  ASSERT_EQ(pthread_create(&runner, NULL, mt_run_task_main, &task), 0);

  for (;;) {
    pthread_mutex_lock(&sys->mu);
    if (sentinel->status == ER_ACTOR_HALTED)
      break;
    pthread_mutex_unlock(&sys->mu);
    struct timespec pause = {.tv_sec = 0, .tv_nsec = 1000000};
    (void)nanosleep(&pause, NULL);
  }
  ASSERT(ex->running);
  ASSERT_NULL(sys->qhead);
  uint8_t byte = 42;
  ASSERT_EQ(write(pipe_fd[1], &byte, 1), 1);
  pthread_mutex_unlock(&sys->mu);

  ASSERT_EQ(pthread_join(runner, NULL), 0);
  ASSERT_EQ(task.reason, ER_RUN_IDLE);
  ASSERT_EQ(ex->general_workers, 1);
  ASSERT_NOT_NULL(ex->worker_head->next);
  ASSERT_NULL(ex->worker_head->next->next);
  ASSERT_EQ(er_actor_state(parent), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(parent), 0);
  ASSERT_EQ(er_actor_state(sentinel), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(sentinel), 9);
  er_actor* child = er_scheduler_actor_by_id(sys, 2);
  ASSERT_NOT_NULL(child);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(child), 7);

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
  ASSERT_EQ(ax_fd_close(read_handle), 0);
  ASSERT_EQ(ax_fd_close(write_handle), 0);
}

TEST(actor, root_quantum_config_environment_and_precedence) {
  const char* old_c = getenv("ENKI_ROOT_QUANTUM");
  char* old = old_c == NULL ? NULL : strdup(old_c);
  ASSERT(old_c == NULL || old != NULL);
  ASSERT_EQ(unsetenv("ENKI_ROOT_QUANTUM"), 0);

  test_rt rt = test_rt_new();
  er_scheduler* inherited =
      er_scheduler_new(rt.store, (er_config){.quantum = 17});
  ASSERT_EQ(inherited->cfg.quantum, 17);
  ASSERT_EQ(inherited->cfg.root_quantum, 17);
  er_scheduler_free(inherited);

  ASSERT_EQ(setenv("ENKI_ROOT_QUANTUM", "257", 1), 0);
  er_scheduler* from_env =
      er_scheduler_new(rt.store, (er_config){.quantum = 17});
  ASSERT_EQ(from_env->cfg.quantum, 17);
  ASSERT_EQ(from_env->cfg.root_quantum, 257);
  er_scheduler_free(from_env);

  er_scheduler* explicit = er_scheduler_new(
      rt.store, (er_config){.quantum = 17, .root_quantum = 33});
  ASSERT_EQ(explicit->cfg.quantum, 17);
  ASSERT_EQ(explicit->cfg.root_quantum, 33);
  er_scheduler_free(explicit);
  test_rt_free(&rt);

  if (old != NULL) {
    ASSERT_EQ(setenv("ENKI_ROOT_QUANTUM", old, 1), 0);
    free(old);
  } else {
    ASSERT_EQ(unsetenv("ENKI_ROOT_QUANTUM"), 0);
  }
}

TEST(actor, mt_blocking_effect_replenishes_shared_pool) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  er_actor* b = er_scheduler_actor(sys);
  pl_thread* at = er_actor_thread(a);
  pl_thread* bt = er_actor_thread(b);
  er_actor_start(a, actor_fn(at, sleep_code(at, 1)));
  er_actor_start(b, actor_fn(bt, sleep_code(bt, 1)));

  /* Even with one worker the two waits must overlap. */
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  double before = monotonic_seconds();
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  double elapsed = monotonic_seconds() - before;
  ASSERT_LT(elapsed, 1.95,
            "blocking effects serialized across the shared pool: %.3fs",
            elapsed);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_state(b), ER_ACTOR_HALTED);

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, mt_direct_read_replenishes_before_blocking) {
  int pipe_fd[2];
  ASSERT_EQ(pipe(pipe_fd), 0);
  size_t read_handle = ax_fd_add(pipe_fd[0]);
  size_t write_handle = ax_fd_add(pipe_fd[1]);
  ASSERT_NEQ(read_handle, AX_FD_INVALID);
  ASSERT_NEQ(write_handle, AX_FD_INVALID);

  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* reader = er_scheduler_actor(sys);
  er_actor* writer = er_scheduler_actor(sys);
  pl_thread* reader_t = er_actor_thread(reader);
  pl_thread* writer_t = er_actor_thread(writer);
  pl_val read_args[2] = {read_handle, 1};
  pl_val write_args[2] = {write_handle, ((pl_val)1 << 8) | 42};
  er_actor_start(
      reader,
      actor_fn(reader_t,
               code_effect(reader_t, ax_s4('R', 'e', 'a', 'd'), 2, read_args)));
  er_actor_start(
      writer,
      actor_fn(writer_t, code_effect(writer_t, ax_s5('W', 'r', 'i', 't', 'e'),
                                     2, write_args)));

  /* The reader is first in the queue and blocks in read(2).  With one
   * shared worker, the writer can run only if the effect hook binds the
   * reader and replenishes the pool before entering the direct-op body. */
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(reader), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(reader), ((pl_val)1 << 8) | 42);
  ASSERT_EQ(er_actor_state(writer), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(writer), 0);

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
  ASSERT_EQ(ax_fd_close(read_handle), 0);
  ASSERT_EQ(ax_fd_close(write_handle), 0);
}

TEST(actor, mt_recv_blocks_until_injection) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  er_actor_start(a, actor_fn(t, recv_code(t)));

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 2});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_QUIESCENT);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_BLOCKED);

  er_scheduler_inject(sys, a, 123);
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(a));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_args(r)[0], 123);
  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

static er_drive_status drive_adopted(er_scheduler* sys, er_mt_executor* ex,
                                     er_actor* root) {
  return ex == NULL ? er_scheduler_drive(sys, root)
                    : er_mt_executor_drive(ex, root);
}

static void run_adopted_root_abandon_zones(bool mt) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  er_scheduler* sys =
      er_scheduler_new(rt.store, (er_config){.quantum = 2, .root_quantum = 2});
  er_mt_executor* ex =
      mt ? er_mt_executor_new(sys, (er_mt_config){.workers = 1}) : NULL;
  er_actor* root = er_scheduler_adopt(sys, t);

  /* A zone from a completed run is host-scoped and must survive abandoning
   * either of the later runs.  Root its handle across all allocations. */
  size_t outer_slot = t->vsp;
  root_start_body(t, zone_start_code(t, 11));
  ASSERT_EQ(drive_adopted(sys, ex, root), ER_DRIVE_DONE);
  pl_vpush(t, pl_thread_result(t));
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].handle, t->vstack[outer_slot]);

  /* Deadlock abandons a continuation parked on Recv. */
  size_t run_vsp = t->vsp;
  size_t run_fsp = t->fsp;
  pl_vpush(t, zone_start_code(t, 12));
  pl_vpush(t, recv_code(t));
  pl_val body = code_seq(t, t->vstack[run_vsp], t->vstack[run_vsp + 1]);
  t->vsp = run_vsp;
  root_start_body(t, body);
  ASSERT_EQ(drive_adopted(sys, ex, root), ER_DRIVE_DEADLOCK);
  ASSERT_EQ(t->vsp, run_vsp);
  ASSERT_EQ(t->fsp, run_fsp);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].handle, t->vstack[outer_slot]);

  /* A service-detected crash abandons the same kind of parked continuation. */
  pl_vpush(t, zone_start_code(t, 13));
  pl_val send_args[2] = {99, 7};
  pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, send_args));
  body = code_seq(t, t->vstack[run_vsp], t->vstack[run_vsp + 1]);
  t->vsp = run_vsp;
  root_start_body(t, body);
  ASSERT_EQ(drive_adopted(sys, ex, root), ER_DRIVE_EXN);
  ASSERT_STR_EQ(t->exn_msg, "invalid actor handle");
  ASSERT_EQ(t->vsp, run_vsp);
  ASSERT_EQ(t->fsp, run_fsp);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].handle, t->vstack[outer_slot]);

  /* The embedder can immediately re-arm the adopted root after either
   * abandonment path; no discarded zone may reopen on this run. */
  pl_thread_start(t, 42);
  ASSERT_EQ(drive_adopted(sys, ex, root), ER_DRIVE_DONE);
  ASSERT_EQ(pl_thread_result(t), 42);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].handle, t->vstack[outer_slot]);

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, adopted_root_abandon_drops_current_run_zones) {
  run_adopted_root_abandon_zones(false);
}

TEST(actor, mt_adopted_root_abandon_drops_current_run_zones) {
  run_adopted_root_abandon_zones(true);
}

#ifdef __linux__
typedef struct mt_deadlock_window {
  er_scheduler* sys;
  er_mt_executor* ex;
  er_actor* root;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  bool reached, resume;
  er_drive_status result;
} mt_deadlock_window;

static _Thread_local mt_deadlock_window* deadlock_window;
void __real_pl_store_mutator_enter(pl_store* store);
void __wrap_pl_store_mutator_enter(pl_store* store);

/* The Linux test executable wraps entry so delivery happens after the first
 * deadlock check and before reacquisition, without timing-dependent sleeps. */
void __wrap_pl_store_mutator_enter(pl_store* store) {
  mt_deadlock_window* window = deadlock_window;
  if (window != NULL) {
    pthread_mutex_lock(&window->sys->mu);
    bool blocked = window->root->status == ER_ACTOR_BLOCKED;
    pthread_mutex_unlock(&window->sys->mu);
    if (blocked) {
      deadlock_window = NULL; /* intercept this handoff only once */
      pthread_mutex_lock(&window->mu);
      window->reached = true;
      pthread_cond_signal(&window->cv);
      while (!window->resume)
        pthread_cond_wait(&window->cv, &window->mu);
      pthread_mutex_unlock(&window->mu);
    }
  }
  __real_pl_store_mutator_enter(store);
}

static void* mt_deadlock_drive(void* arg) {
  mt_deadlock_window* window = arg;
  deadlock_window = window;
  window->result = er_mt_executor_drive(window->ex, window->root);
  deadlock_window = NULL;
  return NULL;
}

TEST(actor, mt_deadlock_rechecks_after_concurrent_injection) {
  test_rt rt = test_rt_new();
  rt.t->rplan_f = true;
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  er_actor* root = er_scheduler_adopt(sys, rt.t);
  root_start_body(rt.t, recv_code(rt.t));
  mt_deadlock_window window = {.sys = sys, .ex = ex, .root = root};
  ASSERT_EQ(pthread_mutex_init(&window.mu, NULL), 0);
  ASSERT_EQ(pthread_cond_init(&window.cv, NULL), 0);
  pthread_t driver;
  ASSERT_EQ(pthread_create(&driver, NULL, mt_deadlock_drive, &window), 0);
  pthread_mutex_lock(&window.mu);
  while (!window.reached)
    pthread_cond_wait(&window.cv, &window.mu);
  pthread_mutex_unlock(&window.mu);

  er_scheduler_inject(sys, root, 123);
  pthread_mutex_lock(&sys->mu);
  bool delivered = root->status == ER_ACTOR_RUNNABLE && root->mbox_head == NULL;
  pthread_mutex_unlock(&sys->mu);
  /* Also cross a collection while the controller is outside its scope. */
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  pthread_mutex_lock(&window.mu);
  window.resume = true;
  pthread_cond_signal(&window.cv);
  pthread_mutex_unlock(&window.mu);
  ASSERT_EQ(pthread_join(driver, NULL), 0);
  ASSERT(delivered);
  ASSERT_EQ(window.result, ER_DRIVE_DONE);
  pl_cell* response = pl_as(PL_TAG_APP, pl_thread_result(rt.t));
  ASSERT_NOT_NULL(response);
  ASSERT_EQ(pl_app_args(response)[0], 123);
  /* A leaked nested mutator scope would prevent this collection. */
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pthread_cond_destroy(&window.cv), 0);
  ASSERT_EQ(pthread_mutex_destroy(&window.mu), 0);
  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
#endif

TEST(actor, parked_recv_survives_executor_teardown) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  er_actor_start(a, actor_fn(t, recv_code(t)));

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_QUIESCENT);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_BLOCKED);
  er_mt_executor_free(ex);

  er_scheduler_inject(sys, a, 77);
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(a));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_args(r)[0], 77);

  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, results_independent_of_quantum) {
  /* results must not depend on the quantum: one step per quantum and a huge
   * quantum agree */
  test_rt rt = test_rt_new();
  run_self_ping(rt.store, 2);
  run_self_ping(rt.store, 1 << 20);
  test_rt_free(&rt);
}

TEST(actor, tiny_heaps_collect_through_service) {
  /* 256-cell semispaces force collection (and growth) inside pinning
   * and response building — a GC-pressure pass over the service paths
   * without the PL_GC_STRESS build flag. */
  test_rt rt = test_rt_new();
  er_scheduler* sys =
      er_scheduler_new(rt.store, (er_config){.quantum = 2, .heap_cells = 256});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_val sargs[2] = {0, 42};
  pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, sargs));
  pl_vpush(t, recv_code(t));
  pl_val body = code_seq(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  er_actor_start(a, actor_fn(t, body));
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(a));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_args(r)[0], 42);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, recv_blocks_until_injection) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  er_actor_start(a, actor_fn(t, recv_code(t)));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_QUIESCENT);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_BLOCKED);

  er_scheduler_inject(sys, a, 99);
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(a));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_args(r)[0], 99);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, spawn_handle_is_normal_value) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* parent = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(parent);
  size_t base = t->vsp;
  pl_vpush(t, actor_fn(t, 7)); /* child halts with 7 */
  pl_val spargs[1] = {t->vstack[base]};
  pl_val body = code_effect(t, ax_s5('S', 'p', 'a', 'w', 'n'), 1, spargs);
  t->vsp = base;
  er_actor_start(parent, actor_fn(t, body));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(parent), ER_ACTOR_HALTED);
  ASSERT(pl_is_handle(er_actor_result(parent)));
  er_actor* child = er_scheduler_actor_by_id(sys, 1);
  ASSERT_NOT_NULL(child);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(child), 7);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* Run an expression under the scheduler with effect suspension. */
static er_drive_status drive_host_code(er_scheduler* sys, er_actor* a,
                                       pl_val body) {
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

TEST(actor, passive_mailbox_readiness_and_gc_loan) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* inbox = er_scheduler_adopt(sys, rt.t);
  pl_store_mutator_enter(rt.store);
  pl_val bytes = pl_nat_from_bytes(rt.t, (const uint8_t*)"immutable", 9);
  pl_val msg = pl_store_snapshot_normal(rt.t, bytes);
  er_scheduler_inject(sys, inbox, msg);
  pl_store_mutator_leave(rt.store);
  struct pollfd fd = {.fd = er_mailbox_watch(inbox), .events = POLLIN};
  ASSERT(fd.fd >= 0);
  ASSERT_EQ(poll(&fd, 1, 0), 1);
  er_scheduler_inject(sys, inbox, inbox->self_handle);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  pl_val got;
  ASSERT(er_mailbox_take(inbox, &got));
  ASSERT_EQ(poll(&fd, 1, 0), 1);
  /* A rejected capability neither escapes nor releases the data loan. */
  ASSERT_FALSE(er_mailbox_take(inbox, &got));
  ASSERT_EQ(poll(&fd, 1, 0), 0);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT(pl_store_owns(rt.store, got));
  ASSERT_EQ(got, msg);
  er_mailbox_release(inbox);
  er_scheduler_inject(sys, inbox, 99);
  er_mailbox_unwatch(inbox);
  fd.fd = er_mailbox_watch(inbox);
  ASSERT_EQ(poll(&fd, 1, 0), 1);
  ASSERT(er_mailbox_take(inbox, &got));
  ASSERT_EQ(got, 99);
  ASSERT_EQ(poll(&fd, 1, 0), 0);
  ASSERT_FALSE(er_mailbox_take(inbox, &got));
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

static pl_val scope_effect(er_scheduler* sys, er_actor* a, const char* name,
                           size_t n, const pl_val* args) {
  pl_thread* t = er_actor_thread(a);
  pl_val op = pl_nat_from_bytes(t, (const uint8_t*)name, strlen(name));
  er_drive_status status =
      drive_host_code(sys, a, code_effect83(t, op, n, args));
  ax_assume(status == ER_DRIVE_DONE, "scope effect failed");
  return pl_thread_result(t);
}

TEST(actor, send_authority_does_not_confer_lifecycle_rights) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  pl_thread* t = rt.t;
  er_actor* parent = er_scheduler_adopt(sys, t);
  pl_val fn = actor_fn(t, recv_code(t));
  pl_val spawn = code_effect(t, ax_s5('S', 'p', 'a', 'w', 'n'), 1, &fn);
  ASSERT_EQ(drive_host_code(sys, parent, spawn), ER_DRIVE_DONE);
  pl_vpush(t, pl_thread_result(t));
  er_actor* child = er_scheduler_actor_by_id(sys, 1);
  ASSERT_NOT_NULL(child);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_BLOCKED);
  pl_heap* heap = pl_heap_new(256, rt.store);
  pl_thread* ot = pl_thread_new(heap);
  er_actor* other = er_scheduler_adopt(sys, ot);
  pl_vpush(ot, er_actor_handle(other, child));
  pl_val foreign[] = {0, ot->vstack[0]};
  ASSERT_EQ(scope_effect(sys, other, "JoinScope", 2, foreign), 0);
  ASSERT_EQ(scope_effect(sys, other, "RevokeFetch", 1, foreign + 1), 0);
  ASSERT_EQ(scope_effect(sys, other, "StopParked", 1, foreign + 1), 0);

  /* The old tagged CloseHandle envelope must be inert. */
  pl_val stop = pl_nat_from_bytes(t, (const uint8_t*)"StopParked", 10);
  pl_vpush(t, test_app1(t, stop, t->vstack[0]));
  pl_val close = pl_nat_from_bytes(t, (const uint8_t*)"CloseHandle", 11);
  ASSERT_EQ(
      drive_host_code(sys, parent, code_effect(t, close, 1, t->vstack + 1)),
      ER_DRIVE_DONE);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_BLOCKED);
  pl_val pair[] = {0, t->vstack[0]};
  pl_val ticket = scope_effect(sys, parent, "JoinScope", 2, pair);
  ASSERT(ticket > 0);
  pl_vpush(ot, er_actor_handle(other, parent));
  ASSERT_EQ(scope_effect(sys, other, "CancelScope", 1, ot->vstack + 1), 0);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_BLOCKED);
  ASSERT_EQ(scope_effect(sys, parent, "CancelScope", 1, pair), ticket);
  er_scheduler_wait_cleanup(sys);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_HALTED);
  fn = actor_fn(t, recv_code(t));
  spawn = code_effect(t, ax_s5('S', 'p', 'a', 'w', 'n'), 1, &fn);
  ASSERT_EQ(drive_host_code(sys, parent, spawn), ER_DRIVE_DONE);
  pl_vpush(t, pl_thread_result(t));
  ASSERT_EQ(scope_effect(sys, parent, "StopParked", 1, t->vstack + 2), 1);
  ASSERT_EQ(scope_effect(sys, parent, "StopParked", 1, t->vstack + 2), 0);
  er_scheduler_free(sys);
  pl_thread_free(ot);
  pl_heap_free(heap);
  test_rt_free(&rt);
}

TEST(actor, sendcaps_reminted_in_receiver) {
  test_rt rt = test_rt_new();
  pl_store_gc_set_threshold(rt.store, 1);
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
  er_actor* parent = er_scheduler_adopt(sys, rt.t);
  pl_heap* heap = pl_heap_new(256, rt.store);
  pl_thread* ct = pl_thread_new(heap);
  er_actor* child = er_scheduler_adopt(sys, ct);
  pl_thread* t = rt.t;
  pl_vpush(t, er_actor_handle(parent, child));
  pl_vpush(t, test_app1(t, 0, parent->self_handle));
  pl_val args[3] = {t->vstack[0], 5, t->vstack[1]};
  ASSERT_EQ(drive_host_code(
                sys, parent,
                code_effect(t, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'), 3,
                            args)),
            ER_DRIVE_DONE, "%s", t->exn_msg);
  ASSERT_EQ(drive_host_code(sys, child, recv_code(ct)), ER_DRIVE_DONE);
  pl_vpush(ct, pl_thread_result(ct));
  pl_cell* row = pl_ptr(ct->vstack[0]);
  ASSERT_EQ(pl_app_args(row)[0], 5);
  pl_val cap = pl_app_args(pl_ptr(pl_app_args(row)[1]))[0];
  ASSERT(pl_is_handle(cap));
  ASSERT(pl_store_owns(rt.store, cap));
  pl_vpush(ct, cap);
  pl_gc_collect_now(ct);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(ct->vstack[1], cap);
  /* Closing the sender's original does not revoke the transferred cap. */
  pl_val close_name = pl_nat_from_bytes(t, (const uint8_t*)"CloseHandle", 11);
  pl_val self[1] = {0};
  ASSERT_EQ(drive_host_code(sys, parent, code_effect(t, close_name, 1, self)),
            ER_DRIVE_DONE);
  pl_val send[2] = {ct->vstack[1], 42};
  ASSERT_EQ(
      drive_host_code(sys, child,
                      code_effect(ct, ax_s4('S', 'e', 'n', 'd'), 2, send)),
      ER_DRIVE_DONE);
  ASSERT_EQ(drive_host_code(sys, parent, recv_code(t)), ER_DRIVE_DONE);
  ASSERT_EQ(pl_app_args(pl_ptr(pl_thread_result(t)))[0], 42);
  /* Closing a wrapper revokes all aliases of that wrapper. */
  close_name = pl_nat_from_bytes(ct, (const uint8_t*)"CloseHandle", 11);
  pl_val close_cap[1] = {ct->vstack[1]};
  ASSERT_EQ(
      drive_host_code(sys, child, code_effect(ct, close_name, 1, close_cap)),
      ER_DRIVE_DONE);
  send[0] = ct->vstack[1];
  ASSERT_EQ(
      drive_host_code(sys, child,
                      code_effect(ct, ax_s4('S', 'e', 'n', 'd'), 2, send)),
      ER_DRIVE_EXN);
  er_scheduler_free(sys);
  pl_thread_free(ct);
  pl_heap_free(heap);
  test_rt_free(&rt);
}

TEST(actor, send_to_closed_handle_crashes_sender) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(a);
  /* Seq(CloseHandle 0, Send 0 9): the self handle is revocable; the
   * send through the closed handle is the reference's host error. */
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"CloseHandle", 11));
  pl_val cargs[1] = {0};
  pl_vpush(t, code_effect(t, t->vstack[base], 1, cargs));
  pl_val sargs[2] = {0, 9};
  pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, sargs));
  pl_val body = code_seq(t, t->vstack[base + 1], t->vstack[base + 2]);
  t->vsp = base;
  er_actor_start(a, actor_fn(t, body));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_CRASHED);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, cross_actor_payload_is_store_resident) {
  /* Send a structured payload (a law) to a recv-blocked child: it must
   * arrive intact through the store, forced at send. */
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* parent = er_scheduler_actor(sys);
  pl_thread* t = er_actor_thread(parent);
  size_t base = t->vsp;
  pl_vpush(t, actor_fn(t, recv_code(t)));     /* child: Recv, halt */
  pl_vpush(t, test_law(t, 2, ax_s1('K'), 1)); /* payload: the K law */
  pl_val spargs[1] = {t->vstack[base]};
  pl_vpush(t, code_effect(t, ax_s5('S', 'p', 'a', 'w', 'n'), 1, spargs));
  pl_vpush(t, code_lit(t, t->vstack[base + 1]));
  pl_val sargs[2] = {t->vstack[base + 2], t->vstack[base + 3]};
  pl_val body = code_effect_expr(t, ax_s4('S', 'e', 'n', 'd'), 2, sargs);
  t->vsp = base;
  er_actor_start(parent, actor_fn(t, body));

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  er_actor* child = er_scheduler_actor_by_id(sys, 1);
  ASSERT_NOT_NULL(child);
  ASSERT_EQ(er_actor_state(child), ER_ACTOR_HALTED);
  pl_cell* r = pl_as(PL_TAG_APP, er_actor_result(child));
  ASSERT_NOT_NULL(r);
  pl_cell* law = pl_as(PL_TAG_LAW, pl_app_args(r)[0]);
  ASSERT_NOT_NULL(law);
  ASSERT_EQ(pl_law_arity(law), 2);
  ASSERT_EQ(pl_law_name(law), ax_s1('K'));
  ASSERT(pl_store_owns(rt.store, pl_app_args(r)[0]),
         "payload must live in the shared store");
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, halted_actor_releases_unreachable_scratch) {
  test_rt rt = test_rt_new();
  er_scheduler* sys =
      er_scheduler_new(rt.store, (er_config){.heap_cells = 262144});
  for (size_t i = 0; i < 16; i++) {
    er_actor* a = er_scheduler_actor(sys);
    pl_thread* t = er_actor_thread(a);
    size_t capacity = pl_gc_headroom(t);
    size_t base = t->vsp;
    pl_vpush(t, 0);
    for (size_t j = 0; j < 4096; j++)
      t->vstack[base] = test_app2(t, 0, j, t->vstack[base]);
    ASSERT(pl_gc_headroom(t) < capacity - 4096, "fixture allocates scratch");
    t->vsp = base;
    er_actor_start(a, actor_fn(t, 42));
    ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
    ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
    ASSERT_EQ(er_actor_result(a), 42);
    ASSERT(er_actor_thread(a) == NULL,
           "terminated actor releases its thread and semispaces entirely");
  }
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

static size_t resident_kib(void) {
  FILE* f = fopen("/proc/self/statm", "r");
  if (f == NULL)
    return 0;
  unsigned long size = 0, resident = 0;
  int got = fscanf(f, "%lu %lu", &size, &resident);
  fclose(f);
  return got == 2 ? resident * (size_t)sysconf(_SC_PAGESIZE) / 1024 : 0;
}

/* A program that spawns an actor per request (a connection, a read) must not
 * keep each finished actor: thousands of actors that grew their heaps and
 * halted leave only their results, under both executors. */
TEST(actor, halted_actors_do_not_accumulate) {
  for (unsigned mt = 0; mt < 2; mt++) {
    test_rt rt = test_rt_new();
    er_scheduler* sys =
        er_scheduler_new(rt.store, (er_config){.heap_cells = 65536});
    er_mt_executor* ex =
        mt ? er_mt_executor_new(sys, (er_mt_config){.workers = 4}) : NULL;
    size_t before = 0;
    enum { ROUNDS = 20, PER = 50 };
    for (unsigned r = 0; r < ROUNDS; r++) {
      er_actor* actors[PER];
      for (unsigned i = 0; i < PER; i++) {
        er_actor* a = actors[i] = er_scheduler_actor(sys);
        pl_thread* t = er_actor_thread(a);
        size_t base = t->vsp;
        pl_vpush(t, 0);
        for (size_t j = 0; j < 64; j++)
          t->vstack[base] = test_app2(t, 0, j, t->vstack[base]);
        t->vsp = base;
        er_actor_start(a, actor_fn(t, 1000 + r * PER + i));
      }
      ASSERT_EQ(mt ? er_mt_executor_run(ex) : er_scheduler_run(sys),
                ER_RUN_IDLE);
      for (unsigned i = 0; i < PER; i++) {
        ASSERT_EQ(er_actor_state(actors[i]), ER_ACTOR_HALTED);
        ASSERT_EQ(er_actor_result(actors[i]), 1000 + r * PER + i);
        ASSERT(er_actor_thread(actors[i]) == NULL,
               "a halted actor keeps its thread");
      }
      if (r == 1)
        before = resident_kib();
    }
    size_t after = resident_kib();
    /* 900 actors past the baseline: kept, each holds at least its trimmed
     * semispace pair (64 KiB) and its stacks, over 60 MB in all.  Few
     * allocations each, so the test stays cheap under GC_STRESS. */
    ASSERT(after < before + 24 * 1024,
           "finished actors accumulate resident memory");
    er_mt_executor_free(ex);
    er_scheduler_free(sys);
    test_rt_free(&rt);
  }
}

/* GC2 must see messages and suspended roots while different workers take
 * turns requesting collections. Keep the allocation budget deliberately tiny.
 */
TEST(actor, gc2_collections_during_message_slices) {
  for (unsigned mt = 0; mt < 2; mt++) {
    test_rt rt = test_rt_new();
    pl_store_gc_set_threshold(rt.store, 1);
    er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
    enum { COUNT = 12 };
    er_actor* actors[COUNT];
    for (unsigned i = 0; i < COUNT; i++) {
      er_actor* a = actors[i] = er_scheduler_actor(sys);
      pl_thread* t = er_actor_thread(a);
      size_t base = t->vsp;
      pl_vpush(t, test_app1(t, 0, 100 + i));
      pl_val sargs[] = {0, t->vstack[base]};
      pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, sargs));
      pl_vpush(t, recv_code(t));
      pl_val body = code_seq(t, t->vstack[base + 1], t->vstack[base + 2]);
      t->vsp = base;
      er_actor_start(a, actor_fn(t, body));
    }
    er_mt_executor* ex =
        mt ? er_mt_executor_new(sys, (er_mt_config){.workers = 4}) : NULL;
    ASSERT_EQ(mt ? er_mt_executor_run(ex) : er_scheduler_run(sys), ER_RUN_IDLE);
    for (unsigned i = 0; i < COUNT; i++) {
      ASSERT_EQ(er_actor_state(actors[i]), ER_ACTOR_HALTED);
      pl_val payload = pl_app_args(pl_ptr(er_actor_result(actors[i])))[0];
      ASSERT_EQ(pl_app_args(pl_ptr(payload))[0], 100 + i);
    }
    ASSERT(pl_store_gc_stats(rt.store).collections > 0);
    er_mt_executor_free(ex);
    er_scheduler_free(sys);
    pl_store_gc_collect(rt.store);
    pl_store_gc_wait(rt.store);
    ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
    test_rt_free(&rt);
  }
}

TEST(actor, self_handle_can_be_sent_as_payload_and_rejected_by_ice) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;
  pl_val zero[1] = {0};
  ASSERT_EQ(drive_host_code(sys, a,
                            code_effect(t, ax_s4('S', 'e', 'l', 'f'), 1, zero)),
            ER_DRIVE_DONE);
  pl_vpush(t, pl_thread_result(t));
  ASSERT(pl_is_handle(t->vstack[0]));
  pl_gc_collect_now(t);
  /* Handles are normal values: Send can carry them directly in payloads. */
  pl_val args[2] = {t->vstack[0], t->vstack[0]};
  ASSERT_EQ(drive_host_code(sys, a,
                            code_effect(t, ax_s4('S', 'e', 'n', 'd'), 2, args)),
            ER_DRIVE_DONE);
  ASSERT_EQ(drive_host_code(sys, a, recv_code(t)), ER_DRIVE_DONE);
  pl_cell* resp = pl_as(PL_TAG_APP, pl_thread_result(t));
  ASSERT_NOT_NULL(resp);
  ASSERT_EQ(pl_app_args(resp)[0], t->vstack[0]);
  ASSERT_EQ(pl_app_args(resp)[1], 0);
  /* Persisting a PIN containing the handle still fails closed. */
  pl_val pin = pl_pin(t, t->vstack[0]);
  char err[192] = {0};
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, hash, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "handle"));
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, stale_capability_rejected_after_scheduler_teardown) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_vpush(rt.t, er_actor_handle(a, a));
  er_scheduler_free(sys);
  /* The adopted heap outlives the old actor. Never dereference its pointer
   * when the receiving scheduler has a different lifetime scope. */
  sys = er_scheduler_new(rt.store, (er_config){0});
  a = er_scheduler_adopt(sys, rt.t);
  pl_val args[2] = {rt.t->vstack[0], 42};
  ASSERT_EQ(drive_host_code(
                sys, a, code_effect(rt.t, ax_s4('S', 'e', 'n', 'd'), 2, args)),
            ER_DRIVE_EXN);
  ASSERT_STR_EQ(rt.t->exn_msg, "invalid actor handle");
  ASSERT_NULL(a->mbox_head);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

TEST(actor, capability_elements_can_suspend_for_self) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;
  pl_val zero[1] = {0};
  pl_vpush(t, code_effect(t, ax_s4('S', 'e', 'l', 'f'), 1, zero));
  pl_vpush(t, code_lit(t, 0));
  pl_vpush(t, code_app(t, t->vstack[1], t->vstack[0])); /* row [Self 0] */
  pl_vpush(t, code_lit(t, 7));
  pl_val exprs[3] = {t->vstack[1], t->vstack[3], t->vstack[2]};
  ASSERT_EQ(
      drive_host_code(
          sys, a,
          code_effect_expr(t, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'), 3,
                           exprs)),
      ER_DRIVE_DONE);
  ASSERT_EQ(drive_host_code(sys, a, recv_code(t)), ER_DRIVE_DONE);
  pl_cell* response = pl_ptr(pl_thread_result(t));
  ASSERT_EQ(pl_app_args(response)[0], 7);
  pl_cell* caps = pl_ptr(pl_app_args(response)[1]);
  ASSERT_EQ(pl_app_n(caps), 1);
  ASSERT(pl_is_handle(pl_app_args(caps)[0]));
  ASSERT_NEQ(pl_app_args(caps)[0], a->self_handle);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
