#include "test.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "axsys/profile.h"
#include "test_plan.h"

/*
 * op 83 (HTTP driver) at the plan layer: Fetch is a coordination
 * effect like Send/Recv — the body rebuilds the request spine
 * [Fetch, req, cfg] and the machine parks it with PL_RUN_BLOCKED.
 * Both args deep-normalize at initiation.  All shape/URL validation
 * happens at service time in pkg/enki; none of it is visible here.
 *
 * Redexes are driven through lazy thunks with KAL body code, as in
 * test_plan_op82.c.
 */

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

/* The pin of nat 83, the HTTP driver op set. */
static pl_val test_p83(pl_thread* t) {
  size_t base = t->vsp;
  pl_vpush(t, 83);
  pl_val pin = pl_pin(t, t->vstack[base]);
  t->vsp = base;
  return pin;
}

/* A thunk forcing (P83 % (name args…)): body (0 (0 P83) (0 row)). */
static pl_val test_op83_thunk(pl_thread* t, pl_val name, size_t n,
                              const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, test_app(t, name, n, args));
  pl_vpush(t, test_app1(t, 0, t->vstack[base])); /* (0 row) */
  pl_vpush(t, test_app1(t, 0, test_p83(t)));     /* (0 P83) */
  pl_val expr = test_app2(t, 0, t->vstack[base + 2], t->vstack[base + 1]);
  t->vsp = base;
  return test_thunk(t, expr);
}

static pl_val test_throwing(pl_thread* t, uint64_t code) {
  size_t base = t->vsp;
  pl_val args[1] = {code};
  pl_vpush(t, test_app(t, ax_s5('T', 'h', 'r', 'o', 'w'), 1, args));
  pl_vpush(t, test_app1(t, 0, t->vstack[base]));
  pl_vpush(t, test_app1(t, 0, test_p66(t)));
  pl_val expr = test_app2(t, 0, t->vstack[base + 2], t->vstack[base + 1]);
  t->vsp = base;
  return test_thunk(t, expr);
}

/* Run until the thread leaves the runnable set (2-fuel quanta). */
static pl_run_status test_run(pl_thread* t) {
  pl_run_status s;
  int quanta = 0;
  do {
    s = pl_thread_run(t, 2);
    ASSERT_LT(++quanta, 1 << 20, "runaway resume loop");
  } while (s == PL_RUN_YIELDED);
  return s;
}

static pl_val test_op83(pl_thread* t, pl_val name, size_t n,
                        const pl_val* args) {
  pl_thread_start(t, test_op83_thunk(t, name, n, args));
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  return pl_thread_result(t);
}

TEST(op83, reaver_string_ops_are_available_through_splan) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  static const uint8_t source[] = {'a', 'a', 'a', 'b'};
  uint8_t mask[32] = {0};
  mask['a' / 8u] = (uint8_t)(1u << ('a' % 8u));
  pl_vpush(t, pl_nat_from_bytes(t, source, sizeof(source)));
  pl_vpush(t, pl_nat_from_bytes(t, mask, sizeof(mask)));
  pl_val scan_args[4] = {
      t->vstack[base],
      0,
      t->vstack[base + 1],
      1,
  };
  pl_val scanned = test_op83(t, ax_s5('s', 'c', 'a', 'n', '8'), 4, scan_args);
  pl_cell* row = pl_as(PL_TAG_APP, scanned);
  ASSERT_NOT_NULL(row);
  ASSERT_EQ(pl_app_head(row), 0);
  ASSERT_EQ(pl_app_n(row), 3);
  ASSERT_EQ(pl_app_args(row)[0], 3);
  ASSERT_EQ(pl_app_args(row)[1], 0);
  ASSERT_EQ(pl_app_args(row)[2], 3);

  static const uint8_t hello[] = {'h', 'e', 'l', 'l', 'o'};
  pl_vpush(t, pl_nat_from_bytes(t, hello, sizeof(hello)));
  pl_val text_args[2] = {
      ax_s4('t', 'e', 'x', 't'),
      t->vstack[t->vsp - 1],
  };
  pl_vpush(t, test_app(t, 0, 2, text_args));
  pl_val tree_args[1] = {t->vstack[t->vsp - 1]};
  ASSERT(pl_nat_eq(
      test_op83(t, ax_s7('S', 't', 'r', 'T', 'r', 'e', 'e'), 1, tree_args),
      t->vstack[t->vsp - 2]));

  t->vsp = base;
  test_rt_free(&rt);
}

#define FETCH ax_s5('F', 'e', 't', 'c', 'h')

static pl_val test_zone_call(pl_thread* t, const char* op_c, pl_val arg,
                             pl_run_status want) {
  size_t base = t->vsp;
  pl_vpush(t, arg);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)op_c, strlen(op_c)));
  pl_val args[1] = {t->vstack[base]};
  pl_thread_start(t, test_op83_thunk(t, t->vstack[base + 1], 1, args));
  ASSERT_EQ(test_run(t), want);
  pl_val result = want == PL_RUN_DONE ? pl_thread_result(t) : 0;
  t->vsp = base;
  return result;
}

static char* test_read_file(const char* path) {
  FILE* f = fopen(path, "rb");
  ASSERT_NOT_NULL(f, "failed to open `%s`", path);
  ASSERT_EQ(fseek(f, 0, SEEK_END), 0);
  long end = ftell(f);
  ASSERT_GTE(end, 0);
  ASSERT_EQ(fseek(f, 0, SEEK_SET), 0);
  char* data = malloc((size_t)end + 1);
  ASSERT_NOT_NULL(data);
  ASSERT_EQ(fread(data, 1, (size_t)end, f), (size_t)end);
  data[end] = '\0';
  ASSERT_EQ(fclose(f), 0);
  return data;
}

static size_t test_count(const char* haystack, const char* needle) {
  size_t count = 0;
  size_t needle_n = strlen(needle);
  for (const char* p = haystack; (p = strstr(p, needle)) != NULL; p += needle_n)
    count++;
  return count;
}

TEST(op83, zones_have_distinct_handles_and_end_non_lifo) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  pl_val one = pl_nat_from_bytes(t, (const uint8_t*)"one", 3);
  pl_val h1 = test_zone_call(t, "ZoneStart", one, PL_RUN_DONE);
  pl_vpush(t, h1);
  pl_val two = pl_nat_from_bytes(t, (const uint8_t*)"two", 3);
  pl_val h2 = test_zone_call(t, "ZoneStart", two, PL_RUN_DONE);
  pl_vpush(t, h2);

  ASSERT_NEQ(t->vstack[base], t->vstack[base + 1]);
  ASSERT_EQ(t->profile_zone_n, 2);
  ASSERT_EQ(test_zone_call(t, "ZoneEnd", t->vstack[base], PL_RUN_DONE), 0);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].handle, t->vstack[base + 1]);
  ASSERT_EQ(test_zone_call(t, "ZoneEnd", t->vstack[base + 1], PL_RUN_DONE), 0);
  ASSERT_EQ(t->profile_zone_n, 0);

  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, zone_handles_reject_duplicate_unknown_and_cross_thread) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_val h = test_zone_call(t, "ZoneStart", 7, PL_RUN_DONE);
  pl_vpush(t, h);
  (void)test_zone_call(t, "ZoneEnd", t->vstack[base], PL_RUN_DONE);
  (void)test_zone_call(t, "ZoneEnd", t->vstack[base], PL_RUN_EXN);
  ASSERT_NOT_NULL(t->exn_msg);

  pl_val h2 = test_zone_call(t, "ZoneStart", 8, PL_RUN_DONE);
  pl_vpush(t, h2);
  pl_thread* other = pl_thread_new(rt.heap);
  other->rplan_f = true;
  (void)test_zone_call(other, "ZoneEnd", t->vstack[base + 1], PL_RUN_EXN);
  ASSERT_NOT_NULL(other->exn_msg);
  ASSERT_EQ(t->profile_zone_n, 1);

  pl_thread_free(other);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, zone_start_requires_nat_label) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_val not_nat = test_app1(t, 0, 1);
  (void)test_zone_call(t, "ZoneStart", not_nat, PL_RUN_EXN);
  ASSERT_NOT_NULL(t->exn_msg);
  ASSERT_EQ(t->profile_zone_n, 0);
  test_rt_free(&rt);
}

TEST(op83, zone_handle_and_copied_label_survive_gc) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  static const uint8_t label[] = "a label longer than an immediate nat";
  pl_val h = test_zone_call(t, "ZoneStart",
                            pl_nat_from_bytes(t, label, sizeof(label) - 1),
                            PL_RUN_DONE);
  ASSERT_NOT_NULL(pl_as(PL_TAG_APP, h));

  pl_gc_collect_now(t);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_EQ(t->profile_zones[0].name_n, sizeof(label) - 1);
  ASSERT_MEM_EQ(t->profile_zones[0].name, label, sizeof(label) - 1);
  (void)test_zone_call(t, "ZoneEnd", t->profile_zones[0].handle, PL_RUN_DONE);
  ASSERT_EQ(t->profile_zone_n, 0);
  test_rt_free(&rt);
}

TEST(op83, host_unwind_discards_zones_created_inside_catch) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_catch c;
  pl_catch_init(t, &c);
  if (setjmp(c.jb) == 0) {
    (void)test_zone_call(t, "ZoneStart", 9, PL_RUN_DONE);
    ASSERT_EQ(t->profile_zone_n, 1);
    pl_raise(t, 42);
  }
  pl_catch_unwind(t, &c);
  ASSERT_EQ(t->profile_zone_n, 0);
  test_rt_free(&rt);
}

TEST(op83, zone_pauses_across_yield_block_and_resume) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  (void)test_zone_call(t, "ZoneStart", 10, PL_RUN_DONE);

  pl_val args[2] = {11, 12};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_FALSE(t->profile_zones[0].live);
  pl_thread_deposit(t, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  ASSERT_EQ(t->profile_zone_n, 1);
  ASSERT_FALSE(t->profile_zones[0].live);

  (void)test_zone_call(t, "ZoneEnd", t->profile_zones[0].handle, PL_RUN_DONE);
  test_rt_free(&rt);
}

static pl_val test_start_then_throw_fetch(pl_thread* t) {
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"ZoneStart", 9));
  pl_val start_args[1] = {13};
  pl_vpush(t, test_op83_thunk(t, t->vstack[base], 1, start_args));
  pl_vpush(t, test_throwing(t, 77));
  pl_val fetch_args[2] = {t->vstack[base + 1], t->vstack[base + 2]};
  pl_val out = test_op83_thunk(t, FETCH, 2, fetch_args);
  t->vsp = base;
  return out;
}

TEST(op83, uncaught_exception_discards_zones_from_failed_run) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_thread_start(t, test_start_then_throw_fetch(t));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  ASSERT_NULL(t->exn_msg);
  ASSERT_EQ(t->exn, 77);
  ASSERT_EQ(t->profile_zone_n, 0);
  test_rt_free(&rt);
}

TEST(op83, try_discards_zones_created_inside_caught_region) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, test_start_then_throw_fetch(t));
  pl_vpush(t, test_law(t, 1, 0, t->vstack[base]));
  pl_val args[2] = {t->vstack[base + 1], 0};
  pl_val result = test_op66(t, ax_s3('T', 'r', 'y'), 2, args);
  pl_cell* p = pl_as(PL_TAG_APP, result);
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), 1);
  ASSERT_EQ(pl_app_args(p)[0], 77);
  ASSERT_EQ(t->profile_zone_n, 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, chrome_json_escapes_labels_and_splits_host_entries) {
  char path[] = "/tmp/enki-profile-zone-XXXXXX";
  int fd = mkstemp(path);
  ASSERT_GTE(fd, 0);
  ASSERT_EQ(close(fd), 0);

  ASSERT(ax_profile_json_start(path));
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  const uint8_t label[] = {'a', '"', '\\', '/', '\n', 0x80};
  pl_val h = test_zone_call(
      t, "ZoneStart", pl_nat_from_bytes(t, label, sizeof(label)), PL_RUN_DONE);
  (void)test_zone_call(t, "ZoneEnd", h, PL_RUN_DONE);
  test_rt_free(&rt);
  ASSERT(ax_profile_json_finish());

  char* json = test_read_file(path);
  ASSERT_NOT_NULL(strstr(json, "{\"traceEvents\":["));
  ASSERT_NOT_NULL(strstr(json, "\"cat\":\"splan.zone\""));
  ASSERT_NOT_NULL(strstr(json, "\"ph\":\"M\""));
  ASSERT_NOT_NULL(strstr(json, "PLAN thread "));
  ASSERT_NOT_NULL(strstr(json, "a\\\"\\\\\\/\\n\\u0080"));
  size_t begins = test_count(json, "\"ph\":\"B\"");
  size_t ends = test_count(json, "\"ph\":\"E\"");
  ASSERT_GTE(begins, 2); /* at least one segment per host entry */
  ASSERT_EQ(begins, ends);
  ASSERT_NOT_NULL(strstr(json, "\"args\":{\"zone\":"));
  ASSERT_NOT_NULL(strstr(json, "],\"displayTimeUnit\":\"ms\"}"));
  free(json);
  ASSERT_EQ(unlink(path), 0);
}

typedef struct test_json_worker_args {
  uint64_t tid;
} test_json_worker_args;

static void* test_json_worker(void* arg_v) {
  test_json_worker_args* arg = arg_v;
  char name[32];
  int n = snprintf(name, sizeof(name), "PLAN thread %llu",
                   (unsigned long long)arg->tid);
  ax_profile_json_thread_name(arg->tid, name, (size_t)n);
  for (uint64_t i = 0; i < 100; i++) {
    ax_profile_json_zone_begin(arg->tid, i, (const uint8_t*)"work", 4);
    ax_profile_json_zone_end(arg->tid, i, (const uint8_t*)"work", 4);
  }
  return NULL;
}

TEST(op83, chrome_json_serializes_concurrent_lanes) {
  char path[] = "/tmp/enki-profile-concurrent-XXXXXX";
  int fd = mkstemp(path);
  ASSERT_GTE(fd, 0);
  ASSERT_EQ(close(fd), 0);
  ASSERT(ax_profile_json_start(path));

  pthread_t threads[2];
  test_json_worker_args args[2] = {{.tid = 101}, {.tid = 202}};
  for (size_t i = 0; i < 2; i++)
    ASSERT_EQ(pthread_create(&threads[i], NULL, test_json_worker, &args[i]), 0);
  for (size_t i = 0; i < 2; i++)
    ASSERT_EQ(pthread_join(threads[i], NULL), 0);
  ASSERT(ax_profile_json_finish());

  char* json = test_read_file(path);
  ASSERT_EQ(test_count(json, "\"ph\":\"M\""), 2);
  ASSERT_EQ(test_count(json, "\"ph\":\"B\""), 200);
  ASSERT_EQ(test_count(json, "\"ph\":\"E\""), 200);
  ASSERT_NOT_NULL(strstr(json, "\"tid\":101"));
  ASSERT_NOT_NULL(strstr(json, "\"tid\":202"));
  free(json);
  ASSERT_EQ(unlink(path), 0);
}

TEST(op83, readfolder_parks_then_deposit_resumes) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"ReadFolder", 10));
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"folder", 6));
  pl_val args[1] = {t->vstack[base + 1]};
  pl_thread_start(t, test_op83_thunk(t, t->vstack[base], 1, args));
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);

  pl_cell* p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), t->vstack[base]);
  ASSERT_EQ(pl_app_n(p), 1);
  ASSERT_EQ(pl_app_args(p)[0], t->vstack[base + 1]);

  pl_thread_deposit(t, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, fetch_parks_then_deposit_resumes) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t vsp0 = t->vsp, fsp0 = t->fsp;
  pl_val args[2] = {11, 22}; /* opaque to the plan layer */
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);

  pl_cell* p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), FETCH);
  ASSERT_EQ(pl_app_n(p), 2);
  ASSERT_EQ(pl_app_args(p)[0], 11);
  ASSERT_EQ(pl_app_args(p)[1], 22);

  /* a synthetic (0 resp) result row, as the executor would deposit */
  size_t rb = t->vsp;
  pl_vpush(t, test_app1(t, 0, 200));
  pl_val resp = t->vstack[rb];
  t->vsp = rb;
  pl_thread_deposit(t, resp);
  ASSERT_EQ(t->blocked_on, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  pl_cell* r = pl_as(PL_TAG_APP, pl_thread_result(t));
  ASSERT_NOT_NULL(r);
  ASSERT_EQ(pl_app_head(r), 0);
  ASSERT_EQ(pl_app_args(r)[0], 200);
  ASSERT_EQ(t->vsp, vsp0);
  ASSERT_EQ(t->fsp, fsp0);
  test_rt_free(&rt);
}

TEST(op83, fetch_normalizes_both_args_at_initiation) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, test_thunk(t, 7)); /* req: forced by the deep mask */
  pl_vpush(t, test_thunk(t, 9)); /* cfg: forced by the deep mask */
  pl_val args[2] = {t->vstack[base], t->vstack[base + 1]};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);

  pl_cell* p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), FETCH);
  ASSERT_EQ(pl_app_n(p), 2);
  /* both payloads were deep-normalized before the request parked */
  ASSERT_EQ(pl_app_args(p)[0], 7);
  ASSERT_EQ(pl_app_args(p)[1], 9);

  pl_thread_deposit(t, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, payload_effects_block_before_the_request) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  /* A Fetch whose cfg normalization performs a Recv: the inner effect
   * blocks FIRST, as the caller's own execution, and only then does
   * the Fetch request park with the settled payload. */
  size_t base = t->vsp;
  pl_val rargs[1] = {0};
  pl_vpush(t, test_app(t, ax_s4('R', 'e', 'c', 'v'), 1, rargs));
  pl_vpush(t, test_app1(t, 0, t->vstack[base])); /* (0 recvrow) */
  size_t pb = t->vsp;
  pl_vpush(t, 82);
  pl_vpush(t, pl_pin(t, t->vstack[pb]));
  pl_vpush(t, test_app1(t, 0, t->vstack[pb + 1])); /* (0 P82) */
  pl_vpush(t, test_app2(t, 0, t->vstack[pb + 2], t->vstack[base + 1]));
  pl_val recv = test_thunk(t, t->vstack[pb + 3]);
  t->vsp = base;
  pl_vpush(t, recv);

  pl_val fargs[2] = {5, t->vstack[base]};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, fargs));

  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);
  pl_cell* p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), ax_s4('R', 'e', 'c', 'v')); /* inner first */

  pl_thread_deposit(t, 6);
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);
  p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), FETCH);
  ASSERT_EQ(pl_app_args(p)[0], 5);
  ASSERT_EQ(pl_app_args(p)[1], 6); /* the deposited response */

  pl_thread_deposit(t, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, requires_rplan_mode) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t; /* rplan_f defaults to false */
  pl_val args[2] = {11, 22};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  ASSERT_NOT_NULL(t->exn_msg);
  test_rt_free(&rt);
}

TEST(op83, unknown_op_is_runtime_error) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_val args[2] = {11, 22};
  pl_thread_start(t, test_op83_thunk(t, ax_s4('F', 'r', 'o', 'b'), 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  ASSERT_NOT_NULL(t->exn_msg);
  test_rt_free(&rt);
}

TEST(op83, wrong_arity_is_runtime_error) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  /* Fetch is argc 2; a 1-arg row has no matching bucket entry. */
  pl_val args[1] = {11};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 1, args));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  ASSERT_NOT_NULL(t->exn_msg);
  test_rt_free(&rt);
}

TEST(op83, blocked_request_survives_gc) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, test_thunk(t, 7));
  pl_val args[2] = {t->vstack[base], 3};
  pl_thread_start(t, test_op83_thunk(t, FETCH, 2, args));
  ASSERT_EQ(test_run(t), PL_RUN_BLOCKED);

  pl_gc_collect_now(t); /* moves the request and the parked continuation */
  pl_cell* p = pl_as(PL_TAG_APP, pl_thread_request(t));
  ASSERT_NOT_NULL(p);
  ASSERT_EQ(pl_app_head(p), FETCH);
  ASSERT_EQ(pl_app_args(p)[0], 7);
  ASSERT_EQ(pl_app_args(p)[1], 3);

  pl_thread_deposit(t, 0);
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

/* Hex is in wire order; bars store those bytes little-endian plus 0x01. */
static pl_val test_crypto_bar(pl_thread* t, const char* hex) {
  size_t n = strlen(hex) / 2;
  uint8_t bytes[1025];
  ASSERT_LT(n, sizeof(bytes));
  for (size_t i = 0; i < n; i++) {
    unsigned int byte;
    ASSERT_EQ(sscanf(hex + 2 * i, "%2x", &byte), 1);
    bytes[i] = (uint8_t)byte;
  }
  bytes[n] = 1;
  return pl_nat_from_bytes(t, bytes, n + 1);
}

/* Arguments live in rooted slots; copy them after allocating the long name. */
static pl_val test_crypto_thunk(pl_thread* t, const char* name, size_t n,
                                size_t args_base) {
  pl_val op = pl_nat_from_bytes(t, (const uint8_t*)name, strlen(name));
  pl_val args[3];
  ASSERT_LT(n, 4);
  for (size_t i = 0; i < n; i++)
    args[i] = t->vstack[args_base + i];
  return test_op83_thunk(t, op, n, args);
}

static pl_val test_crypto(pl_thread* t, const char* name, size_t n,
                          size_t args_base) {
  pl_thread_start(t, test_crypto_thunk(t, name, n, args_base));
  ASSERT_EQ(test_run(t), PL_RUN_DONE);
  return pl_thread_result(t);
}

/* Catch crypto failures in the same thread, including across fuel yields.
 * Retrying the same thunk also checks that exception unwind clears blackholes.
 */
static void test_crypto_rejection(pl_thread* t, const char* name, size_t n,
                                  size_t args_base, const char* message) {
  size_t base = t->vsp;
  pl_vpush(t, test_crypto_thunk(t, name, n, args_base));
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)message, strlen(message)));
  pl_vpush(t,
           test_law(t, 1, 0, 1)); /* identity forces the bad call under Try */
  pl_vpush(t, test_app2(t, ax_s3('T', 'r', 'y'), t->vstack[base + 2],
                        t->vstack[base]));
  pl_vpush(t, test_app1(t, 0, t->vstack[base + 3]));
  pl_vpush(t, test_app1(t, 0, test_p66(t)));
  pl_vpush(t, test_app2(t, 0, t->vstack[base + 5], t->vstack[base + 4]));
  for (unsigned attempt = 0; attempt < 2; attempt++) {
    pl_thread_start(t, test_thunk(t, t->vstack[base + 6]));
    ASSERT_EQ(test_run(t), PL_RUN_DONE);
    pl_cell* result = pl_as(PL_TAG_APP, pl_thread_result(t));
    ASSERT_NOT_NULL(result);
    ASSERT_EQ(pl_app_head(result), 1); /* Left: (1 error-message) */
    ASSERT_EQ(pl_app_n(result), 1);
    ASSERT(pl_nat_eq(pl_app_args(result)[0], t->vstack[base + 1]));
  }
  /* Without Try, the same failure is still reported to the host. */
  pl_thread_start(t, t->vstack[base]);
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  ASSERT_NULL(t->exn_msg);
  ASSERT(pl_nat_eq(t->exn, t->vstack[base + 1]));
  t->vsp = base;
}

TEST(op83, crypto_hash_known_answers) {
  const char* messages[] = {"", "616263", "00"};
  const char* blake3_digests[] = {
      "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262",
      "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85",
      "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213"};
  const char* sha256_digests[] = {
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d"};
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  for (size_t msg = 0; msg < 3; msg++) {
    pl_vpush(t, test_crypto_bar(t, messages[msg]));
    pl_vpush(t, test_crypto_bar(t, blake3_digests[msg]));
    pl_val out = test_crypto(t, "Blake3", 1, base);
    ASSERT(pl_nat_eq(out, t->vstack[base + 1]));
    ASSERT_EQ(pl_nat_byte_len(out), 33);
    t->vsp = base;
  }

  /* Sha256 takes (nat, len) and returns a 32-byte digest bar. */
  const pl_val raw_nats[] = {0, 0x636261, 0};
  const pl_val raw_lens[] = {0, 3, 1};
  for (size_t msg = 0; msg < 3; msg++) {
    pl_vpush(t, raw_nats[msg]);
    pl_vpush(t, raw_lens[msg]);
    pl_vpush(t, test_crypto_bar(t, sha256_digests[msg]));
    pl_val out = test_crypto(t, "Sha256", 2, base);
    ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
    ASSERT_EQ(pl_nat_byte_len(out), 33);
    t->vsp = base;
  }

  /* Truncation ("abc" with len=2 -> "ab"), trailing zero-padding ("a\0\0"),
   * multi-chunk zero-padding (1500 zero bytes), and multi-block boxed nat. */
  pl_vpush(t, 0x636261);
  pl_vpush(t, 2);
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "fb8e20fc2e4c3f248c60c39bd652f3c1347298bb977b8b4d5903b85055620603"));
  pl_val out = test_crypto(t, "Sha256", 2, base);
  ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
  t->vsp = base;

  pl_vpush(t, 0x61);
  pl_vpush(t, 3);
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "ea6fde9e840d240a4f5df3d85b5ad6183060057bd18dff9c453ba4061117f83b"));
  out = test_crypto(t, "Sha256", 2, base);
  ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
  t->vsp = base;

  pl_vpush(t, 0);
  pl_vpush(t, 1500);
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "6249da5c681dd8a542b8e38150a3026e02385d590a9dd94f4f83940fd856ee73"));
  out = test_crypto(t, "Sha256", 2, base);
  ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
  t->vsp = base;

  uint8_t seq[100];
  for (size_t i = 0; i < sizeof(seq); i++)
    seq[i] = (uint8_t)i;
  pl_vpush(t, pl_nat_from_bytes(t, seq, sizeof(seq)));
  pl_vpush(t, sizeof(seq));
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "bce0aff19cf5aa6a7469a30d61d04e4376e4bbf6381052ee9e7f33925c954d52"));
  out = test_crypto(t, "Sha256", 2, base);
  ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
  t->vsp = base;

  test_rt_free(&rt);
}

TEST(op83, ed25519_rfc8032_and_tampering) {
  /* RFC 8032 section 7.1, test 1 (empty message). */
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"));
  pl_vpush(t, 1);
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
          "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"));
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"));
  pl_val pk = test_crypto(t, "Ed25519PublicKey", 1, base);
  ASSERT(pl_nat_eq(pk, t->vstack[base + 3]));
  pl_val sig = test_crypto(t, "Ed25519Sign", 2, base);
  ASSERT(pl_nat_eq(sig, t->vstack[base + 2]));
  ASSERT_EQ(pl_nat_byte_len(sig), 65);
  t->vstack[base] = t->vstack[base + 3];
  ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 1);
  t->vstack[base + 1] = 256; /* one zero byte, distinct from empty */
  ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 0);
  t->vstack[base + 1] = 1;
  t->vstack[base + 2] = pl_nat_inc(t, &t->vstack[base + 2]);
  ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 0);
  t->vstack[base + 2] = 1; /* wrong signature length */
  ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 0);
  t->vstack[base] = 1; /* wrong key length */
  ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, crypto_rejects_malformed_bars_and_wrong_seed_lengths) {
  const char* names[] = {"Blake3", "Ed25519PublicKey", "Ed25519Sign"};
  const char* messages[] = {
      "Blake3: expected a byte bar",
      "Ed25519PublicKey: expected a 32-byte seed bar",
      "Ed25519Sign: expected a 32-byte seed bar and message bar"};
  for (size_t op = 0; op < 3; op++) {
    for (size_t input = 0; input < 4; input++) {
      test_rt rt = test_rt_new();
      pl_thread* t = rt.t;
      t->rplan_f = true;
      size_t base = t->vsp;
      pl_val malformed[] = {0, 2, 0x0261};
      pl_vpush(t, input < 3 ? malformed[input] : test_app1(t, 0, 1));
      pl_vpush(t, 1);
      test_crypto_rejection(t, names[op], op == 2 ? 2 : 1, base, messages[op]);
      t->vsp = base;
      test_rt_free(&rt);
    }
  }
  for (size_t len = 31; len <= 33; len += 2) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    t->rplan_f = true;
    uint8_t bytes[34] = {0};
    bytes[len] = 1;
    size_t base = t->vsp;
    pl_vpush(t, pl_nat_from_bytes(t, bytes, len + 1));
    pl_vpush(t, 1);
    test_crypto_rejection(t, "Ed25519PublicKey", 1, base, messages[1]);
    test_crypto_rejection(t, "Ed25519Sign", 2, base, messages[2]);
    t->vsp = base;
    test_rt_free(&rt);
  }

  /* Sha256 rejects non-nat arguments, oversized lengths, and wrong arity. */
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, test_app1(t, 0, 1));
  pl_vpush(t, 0);
  test_crypto_rejection(t, "Sha256", 2, base,
                        "Sha256: expected a nat buffer and byte length");
  t->vstack[base + 0] = 0;
  t->vstack[base + 1] = test_app1(t, 0, 1);
  test_crypto_rejection(t, "Sha256", 2, base,
                        "Sha256: expected a nat buffer and byte length");
  t->vstack[base + 1] = (pl_val)((uint64_t)PL_HDR_META_MAX * 8 + 1);
  test_crypto_rejection(t, "Sha256", 2, base, "Sha256: length too large");
  uint8_t huge_len[16] = {0};
  huge_len[15] = 1;
  t->vstack[base + 1] = pl_nat_from_bytes(t, huge_len, sizeof(huge_len));
  test_crypto_rejection(t, "Sha256", 2, base, "Sha256: length too large");
  pl_thread_start(t, test_crypto_thunk(t, "Sha256", 1, base));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, crypto_requires_rplan_mode_and_correct_arity) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t base = t->vsp;
  pl_vpush(t, 1);
  pl_vpush(t, 1);
  pl_thread_start(t, test_crypto_thunk(t, "Blake3", 1, base));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  t->rplan_f = true;
  pl_thread_start(t, test_crypto_thunk(t, "Blake3", 2, base));
  ASSERT_EQ(test_run(t), PL_RUN_EXN);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, keyed_hash_known_answers) {
  /* BLAKE3 upstream vectors (input bytes 0..250 repeated), plus HMAC
   * RFC 4231 cases 1, 2, and 6. Empty/binary cases use Python hmac vectors. */
  static const struct {
    const char* op;
    const char* key;
    const char* message;
    const char* digest;
  } vectors[] = {
      {"Blake3Keyed",
       "77686174732074686520456c7669736820776f726420666f7220667269656e64", "",
       "92b2b75604ed3c761f9d6f62392c8a9227ad0ea3f09573e783f1498a4ed60d26"},
      {"Blake3Keyed",
       "77686174732074686520456c7669736820776f726420666f7220667269656e64", "00",
       "6d7878dfff2f485635d39013278ae14f1454b8c0a3a2d34bc1ab38228a80c95b"},
      {"HmacSha256", "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b",
       "4869205468657265",
       "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"},
      {"HmacSha256", "4a656665",
       "7768617420646f2079612077616e7420666f72206e6f7468696e673f",
       "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"},
      {"HmacSha256",
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
       "54657374205573696e67204c6172676572205468616e20426c6f636b2d53697a65204b6"
       "579202d2048617368204b6579204669727374",
       "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"},
      {"HmacSha256", "", "",
       "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad"},
      {"HmacSha256", "6b00", "6d00",
       "64d1bce3a9b3c4ed8db8a6c6e63765ca9fcdbe82484c230d9cc92e7fec2ad326"},
  };
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, vectors[i].key));
    pl_vpush(t, test_crypto_bar(t, vectors[i].message));
    pl_vpush(t, test_crypto_bar(t, vectors[i].digest));
    pl_val out = test_crypto(t, vectors[i].op, 2, base);
    ASSERT(pl_nat_eq(out, t->vstack[base + 2]));
    ASSERT_EQ(pl_nat_byte_len(out), 33);
    t->vsp = base;
  }
  test_rt_free(&rt);
}

TEST(op83, keyed_hash_rejects_malformed_arguments) {
  const char* names[] = {"Blake3Keyed", "HmacSha256", "Ed25519Sign"};
  const char* messages[] = {
      "Blake3Keyed: expected a 32-byte key bar and message bar",
      "HmacSha256: expected key and message byte bars",
      "Ed25519Sign: expected a 32-byte seed bar and message bar"};
  for (size_t op = 0; op < 3; op++) {
    for (size_t arg = 0; arg < 2; arg++) {
      for (size_t bad = 0; bad < 4; bad++) {
        test_rt rt = test_rt_new();
        pl_thread* t = rt.t;
        t->rplan_f = true;
        size_t base = t->vsp;
        uint8_t key[33] = {0};
        key[32] = 1;
        pl_vpush(t, pl_nat_from_bytes(t, key, sizeof(key)));
        pl_vpush(t, 1);
        pl_val malformed[] = {0, 2, 0x0261};
        t->vstack[base + arg] = bad < 3 ? malformed[bad] : test_app1(t, 0, 1);
        test_crypto_rejection(t, names[op], 2, base, messages[op]);
        t->vsp = base;
        test_rt_free(&rt);
      }
    }
  }
  const size_t lengths[] = {0, 31, 33, 64};
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
    test_rt rt = test_rt_new();
    pl_thread* t = rt.t;
    t->rplan_f = true;
    size_t base = t->vsp;
    uint8_t key[65] = {0};
    key[lengths[i]] = 1;
    pl_vpush(t, pl_nat_from_bytes(t, key, lengths[i] + 1));
    pl_vpush(t, 1);
    test_crypto_rejection(t, "Blake3Keyed", 2, base, messages[0]);
    t->vsp = base;
    test_rt_free(&rt);
  }
}

TEST(op83, bathash_validation_is_catchable) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, 0);
  test_crypto_rejection(t, "BatHash", 1, base, "BatHash: malformed BAT");
  t->vsp = base;
  test_rt_free(&rt);
}

/* Exercise the evaluator path (including deep forcing), not direct C calls. */
static void test_pin_observations(test_rt* rt, bool native) {
  pl_thread* t = rt->t;
  t->rplan_f = true;
  size_t base = t->vsp;
  pl_vpush(t, 0);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"abcdefghijk", 11));
  pl_vpush(t, test_law(t, 1, 0, 1));
  pl_vpush(t, pl_pin(t, 42));
  pl_vpush(t, test_app2(t, 0, t->vstack[base + 3], t->vstack[base + 3]));
  pl_vpush(t, pl_pin(t, t->vstack[base + 3])); /* explicitly nested pin */
  pl_vpush(t, test_thunk(t, test_app1(t, 0, 17)));
  pl_vpush(t, test_app1(t, 0, t->vstack[base + 6]));
  size_t end = t->vsp;
  uint8_t root[32];
  ASSERT_FALSE(pl_store_get_root(rt->store, root));
  for (size_t i = base; i < end; i++) {
    pl_vpush(t, test_crypto(t, "PinBytes", 1, i));
    pl_vpush(t, test_crypto(t, "PinHash", 1, i));
    size_t sha_base = t->vsp;
    pl_vpush(t, t->vstack[end]);
    pl_vpush(t, pl_nat_byte_len(t->vstack[end]) - 1);
    pl_val digest = test_crypto(t, "Sha256", 2, sha_base);
    t->vsp = sha_base;
    ASSERT(pl_nat_eq(digest, t->vstack[end + 1]));
    ASSERT_EQ(pl_nat_byte_len(t->vstack[end + 1]), 33);
    ASSERT_EQ(pl_nat_byte_at(t->vstack[end + 1], 32), 1);
    if (pl_as(PL_TAG_PIN, t->vstack[i]) == NULL) {
      pl_vpush(t, pl_pin(t, t->vstack[i]));
      pl_val hash = test_crypto(t, "PinHash", 1, end + 2);
      ASSERT(pl_nat_eq(hash, t->vstack[end + 1]));
      pl_val bytes = test_crypto(t, "PinBytes", 1, end + 2);
      ASSERT(pl_nat_eq(bytes, t->vstack[end]));
    } else {
      const uint8_t* hash = pl_pin_hash(t->vstack[i]);
      ASSERT_NOT_NULL(hash);
      for (size_t j = 0; j < 32; j++)
        ASSERT_EQ(pl_nat_byte_at(t->vstack[end + 1], j), hash[j]);
    }
    t->vsp = end;
  }
  pl_vpush(t, test_crypto(t, "PinHash", 1, base + 3));
  pl_val nested = test_crypto(t, "PinHash", 1, base + 5);
  if (native)
    ASSERT_FALSE(pl_nat_eq(nested, t->vstack[end]));
  ASSERT_FALSE(pl_store_get_root(rt->store, root));
  t->vsp = base;
}

TEST(op83, pin_observations_legacy) {
  test_rt rt = test_rt_new();
  test_pin_observations(&rt, false);
  test_rt_free(&rt);
}

TEST(op83, pin_observations_native) {
  char dir[] = "/tmp/enki-pin-observe-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(dir));
  char err[192] = {0};
  test_rt rt;
  rt.store = pl_store_new_native(dir, err, sizeof(err));
  ASSERT_NOT_NULL(rt.store);
  rt.heap = pl_heap_new(1 << 16, rt.store);
  rt.t = pl_thread_new(rt.heap);
  test_pin_observations(&rt, true);
  test_rt_free(&rt);
  const char* files[] = {"arena.dat", "arena.writer.lock", "arena.commit.lock"};
  for (size_t i = 0; i < sizeof(files) / sizeof(*files); i++) {
    char path[256];
    (void)snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
    (void)unlink(path);
  }
  (void)rmdir(dir);
}

TEST(op83, bip340_vectors_and_tampering) {
  /* Official BIP-340 test vectors 0..3 (covers even-Y key, non-zero aux_rand,
   * odd-Y secret key negation, and odd-Y nonce R negation). */
  static const struct {
    const char* seckey;
    const char* pubkey;
    const char* aux_rand;
    const char* message;
    const char* sig;
  } vectors[] = {
      {"0000000000000000000000000000000000000000000000000000000000000003",
       "F9308A019258C31049344F85F89D5229B531C845836F99B08601F113BCE036F9",
       "0000000000000000000000000000000000000000000000000000000000000000",
       "0000000000000000000000000000000000000000000000000000000000000000",
       "E907831F80848D1069A5371B402410364BDF1C5F8307B0084C55F1CE2DCA8215"
       "25F66A4A85EA8B71E482A74F382D2CE5EBEEE8FDB2172F477DF4900D310536C0"},
      {"B7E151628AED2A6ABF7158809CF4F3C762E7160F38B4DA56A784D9045190CFEF",
       "DFF1D77F2A671C5F36183726DB2341BE58FEAE1DA2DECED843240F7B502BA659",
       "0000000000000000000000000000000000000000000000000000000000000001",
       "243F6A8885A308D313198A2E03707344A4093822299F31D0082EFA98EC4E6C89",
       "6896BD60EEAE296DB48A229FF71DFE071BDE413E6D43F917DC8DCF8C78DE3341"
       "8906D11AC976ABCCB20B091292BFF4EA897EFCB639EA871CFA95F6DE339E4B0A"},
      {"C90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B14E5C9",
       "DD308AFEC5777E13121FA72B9CC1B7CC0139715309B086C960E18FD969774EB8",
       "C87AA53824B4D7AE2EB035A2B5BBBCCC080E76CDC6D1692C4B0B62D798E6D906",
       "7E2D58D8B3BCDF1ABADEC7829054F90DDA9805AAB56C77333024B9D0A508B75C",
       "5831AAEED7B44BB74E5EAB94BA9D4294C49BCF2A60728D8B4C200F50DD313C1B"
       "AB745879A5AD954A72C45A91C3A51D3C7ADEA98D82F8481E0E1E03674A6F3FB7"},
      {"0B432B2677937381AEF05BB02A66ECD012773062CF3FA2549E44F58ED2401710",
       "25D1DFF95105F5253C4022F628A996AD3A0D95FBF21D468A1B33F8C160D8F517",
       "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF",
       "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF",
       "7EB0509757E246F19449885651611CB965ECC1A187DD51B64FDA1EDC9637D5EC"
       "97582B9CB13DB3933705B32BA982AF5AF25FD78881EBB32771FC5922EFC66EA3"},
  };

  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, vectors[i].seckey));   /* base + 0 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].message));  /* base + 1 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].aux_rand)); /* base + 2 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].pubkey));   /* base + 3 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].sig));      /* base + 4 */

    pl_val pk = test_crypto(t, "Bip340PublicKey", 1, base);
    ASSERT(pl_nat_eq(pk, t->vstack[base + 3]));
    ASSERT_EQ(pl_nat_byte_len(pk), 33);

    pl_val sig = test_crypto(t, "Bip340Sign", 3, base);
    ASSERT(pl_nat_eq(sig, t->vstack[base + 4]));
    ASSERT_EQ(pl_nat_byte_len(sig), 65);

    /* Verify valid signature: (pk, message, sig). */
    t->vstack[base + 0] = t->vstack[base + 3];
    t->vstack[base + 2] = t->vstack[base + 4];
    ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 1);

    /* Tampered message fails. */
    t->vstack[base + 1] = 256; /* 0x00 bar */
    ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);

    /* Tampered signature fails. */
    t->vstack[base + 1] = test_crypto_bar(t, vectors[i].message);
    t->vstack[base + 2] = pl_nat_inc(t, &t->vstack[base + 4]);
    ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);

    t->vsp = base;
  }

  /* Variable-length messages (empty and arbitrary bytes with trailing 0). */
  const char* msgs[] = {"", "616263", "00", "deadbeef00"};
  for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, vectors[1].seckey));
    pl_vpush(t, test_crypto_bar(t, msgs[i]));
    pl_vpush(t, test_crypto_bar(t, vectors[0].aux_rand));
    pl_val sig = test_crypto(t, "Bip340Sign", 3, base);
    ASSERT_EQ(pl_nat_byte_len(sig), 65);
    t->vstack[base + 2] = sig; /* root sig before allocating pubkey */
    t->vstack[base + 0] = test_crypto_bar(t, vectors[1].pubkey);
    ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 1);
    t->vsp = base;
  }

  /* Bip340Verify returns 0 for unparseable pubkey (BIP-340 vector 5: x not on
   * curve), out-of-range pubkey (x == p), and malformed bars / non-nats. */
  const char* bad_pks[] = {
      "EEFDEA4CDB677750A420FEE807EACF21EB9898AE79B9768766E4FAA04A2D4A34",
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC2F",
  };
  for (size_t i = 0; i < sizeof(bad_pks) / sizeof(bad_pks[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, bad_pks[i]));
    pl_vpush(t, test_crypto_bar(t, vectors[0].message));
    pl_vpush(t, test_crypto_bar(t, vectors[0].sig));
    ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);
    t->vsp = base;
  }
  pl_vpush(t, 1); /* wrong pk length */
  pl_vpush(t, 1);
  pl_vpush(t, test_crypto_bar(t, vectors[0].sig));
  ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);
  t->vstack[base + 0] = test_crypto_bar(t, vectors[0].pubkey);
  t->vstack[base + 1] = 0; /* malformed message bar */
  ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);
  t->vstack[base + 1] = 1;
  t->vstack[base + 2] = test_app1(t, 0, 1); /* non-nat sig */
  ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, base), 0);
  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, bip340_keygen_roundtrip_and_laziness) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  /* Dummy argument is non-strict: a throwing thunk is never forced. */
  pl_vpush(t, test_app1(t, ax_s5('T', 'h', 'r', 'o', 'w'), 99));
  t->vstack[base] = test_app1(t, 0, t->vstack[base]);
  pl_vpush(t, test_p66(t));
  t->vstack[base + 1] = test_app1(t, 0, t->vstack[base + 1]);
  t->vstack[base] = test_app2(t, 0, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base + 1;
  pl_vpush(t, test_crypto(t, "Bip340Keygen", 1, base));
  pl_vpush(t, test_crypto(t, "Bip340Keygen", 1, base));

  pl_cell* pair1 = pl_as(PL_TAG_APP, t->vstack[base + 1]);
  pl_cell* pair2 = pl_as(PL_TAG_APP, t->vstack[base + 2]);
  ASSERT_NOT_NULL(pair1);
  ASSERT_NOT_NULL(pair2);
  ASSERT_EQ(pl_app_head(pair1), 0);
  ASSERT_EQ(pl_app_n(pair1), 2);
  ASSERT_EQ(pl_app_head(pair2), 0);
  ASSERT_EQ(pl_app_n(pair2), 2);

  pl_vpush(t, pl_app_args(pair1)[0]); /* base + 3: sk1 */
  pl_vpush(t, pl_app_args(pair1)[1]); /* base + 4: pk1 */
  pl_vpush(t, pl_app_args(pair2)[0]); /* base + 5: sk2 */
  pl_vpush(t, pl_app_args(pair2)[1]); /* base + 6: pk2 */

  ASSERT_EQ(pl_nat_byte_len(t->vstack[base + 3]), 33);
  ASSERT_EQ(pl_nat_byte_at(t->vstack[base + 3], 32), 1);
  ASSERT_EQ(pl_nat_byte_len(t->vstack[base + 4]), 33);
  ASSERT_EQ(pl_nat_byte_at(t->vstack[base + 4], 32), 1);
  ASSERT_FALSE(pl_nat_eq(t->vstack[base + 3], t->vstack[base + 5]));
  ASSERT_FALSE(pl_nat_eq(t->vstack[base + 4], t->vstack[base + 6]));

  /* Derived pubkey matches keygen's pubkey, and sign/verify round-trips. */
  pl_val derived = test_crypto(t, "Bip340PublicKey", 1, base + 3);
  ASSERT(pl_nat_eq(derived, t->vstack[base + 4]));

  size_t sign_base = t->vsp;
  pl_vpush(t, t->vstack[base + 3]);
  pl_vpush(t, test_crypto_bar(t, "68656c6c6f"));
  pl_vpush(
      t,
      test_crypto_bar(
          t,
          "0000000000000000000000000000000000000000000000000000000000000000"));
  pl_val sig = test_crypto(t, "Bip340Sign", 3, sign_base);
  t->vstack[sign_base + 0] = t->vstack[base + 4];
  t->vstack[sign_base + 2] = sig;
  ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, sign_base), 1);
  t->vstack[sign_base + 0] = t->vstack[base + 6]; /* wrong pubkey */
  ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, sign_base), 0);

  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, bip340_tweak_even_odd_and_taproot_parity) {
  /* G (seckey=1) has even Y (0x...b8); -G (seckey=n-1) has odd Y (p - G.y).
   * Both share the same x-only pubkey, and zero-tweaking n-1 must negate it
   * back to 1. */
  const char* keys[] = {
      "0000000000000000000000000000000000000000000000000000000000000001",
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140",
  };
  const char* tweaks[] = {
      "0000000000000000000000000000000000000000000000000000000000000000",
      "0000000000000000000000000000000000000000000000000000000000000001",
      "0000000000000000000000000000000000000000000000000000000000000002",
      "0000000000000000000000000000000000000000000000000000000000000003",
      "0000000000000000000000000000000000000000000000000000000000000004",
      "11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff",
  };

  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  bool saw_even = false;
  bool saw_odd = false;

  for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
    for (size_t tw = 0; tw < sizeof(tweaks) / sizeof(tweaks[0]); tw++) {
      pl_vpush(t, test_crypto_bar(t, keys[k]));    /* base + 0: sk */
      pl_vpush(t, test_crypto_bar(t, tweaks[tw])); /* base + 1: tweak */
      pl_vpush(t, test_crypto(t, "Bip340PublicKey", 1, base)); /* base + 2 */
      pl_vpush(t, test_crypto(t, "Bip340TweakSecretKey", 2,
                              base)); /* base + 3: sk' */
      ASSERT_EQ(pl_nat_byte_len(t->vstack[base + 3]), 33);

      /* Tweak public key with same tweak. */
      size_t pk_base = t->vsp;
      pl_vpush(t, t->vstack[base + 2]);
      pl_vpush(t, t->vstack[base + 1]);
      pl_vpush(t, test_crypto(t, "Bip340TweakPublicKey", 2, pk_base));
      pl_cell* res = pl_as(PL_TAG_APP, t->vstack[pk_base + 2]);
      ASSERT_NOT_NULL(res);
      ASSERT_EQ(pl_app_head(res), 0);
      ASSERT_EQ(pl_app_n(res), 2);
      pl_vpush(t, pl_app_args(res)[0]); /* pk_base + 3: pk' */
      pl_val parity = pl_app_args(res)[1];
      ASSERT(parity == 0 || parity == 1);
      if (parity == 0)
        saw_even = true;
      else
        saw_odd = true;

      /* Pubkey of tweaked secret key equals tweaked public key. */
      pl_val pk_from_sk = test_crypto(t, "Bip340PublicKey", 1, base + 3);
      ASSERT(pl_nat_eq(pk_from_sk, t->vstack[pk_base + 3]));

      /* Zero tweak leaves pubkey unchanged (parity 0) and normalizes odd-Y sk
       * (n-1) by negating it mod n back to 1. */
      if (tw == 0) {
        ASSERT(pl_nat_eq(t->vstack[pk_base + 3], t->vstack[base + 2]));
        ASSERT_EQ(parity, 0);
        if (k == 0) {
          ASSERT(pl_nat_eq(t->vstack[base + 3], t->vstack[base + 0]));
        } else {
          ASSERT_FALSE(pl_nat_eq(t->vstack[base + 3], t->vstack[base + 0]));
          pl_val one = test_crypto_bar(t, keys[0]);
          ASSERT(pl_nat_eq(t->vstack[base + 3], one));
        }
      }

      /* Signature made with tweaked sk verifies under tweaked pk. */
      size_t sbase = t->vsp;
      pl_vpush(t, t->vstack[base + 3]);
      pl_vpush(t, test_crypto_bar(t, "746170726f6f74"));
      pl_vpush(t, test_crypto_bar(t, tweaks[0]));
      pl_val sig = test_crypto(t, "Bip340Sign", 3, sbase);
      t->vstack[sbase + 0] = t->vstack[pk_base + 3];
      t->vstack[sbase + 2] = sig;
      ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, sbase), 1);
      if (tw > 0) {
        t->vstack[sbase + 0] = t->vstack[base + 2]; /* untweaked pk fails */
        ASSERT_EQ(test_crypto(t, "Bip340Verify", 3, sbase), 0);
      }
      t->vsp = base;
    }
  }
  ASSERT(saw_even && saw_odd);
  test_rt_free(&rt);
}

TEST(op83, bip340_rejects_malformed_and_invalid_inputs) {
  const char* valid_sk =
      "0000000000000000000000000000000000000000000000000000000000000003";
  const char* valid_pk =
      "F9308A019258C31049344F85F89D5229B531C845836F99B08601F113BCE036F9";
  const char* zero32 =
      "0000000000000000000000000000000000000000000000000000000000000000";
  /* secp256k1 group order n. */
  const char* order_n =
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141";
  /* -3 mod n (negation of valid_sk=3, whose tweak hits point at infinity). */
  const char* neg_three =
      "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD036413E";
  const char* bad_pk_off_curve =
      "EEFDEA4CDB677750A420FEE807EACF21EB9898AE79B9768766E4FAA04A2D4A34";

  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  /* Malformed bar / wrong length rejections. */
  pl_vpush(t, 0);
  test_crypto_rejection(t, "Bip340PublicKey", 1, base,
                        "Bip340PublicKey: expected a 32-byte secret key bar");
  t->vstack[base] = 1;
  test_crypto_rejection(t, "Bip340PublicKey", 1, base,
                        "Bip340PublicKey: expected a 32-byte secret key bar");
  t->vsp = base;

  pl_vpush(t, test_crypto_bar(t, valid_sk));
  pl_vpush(t, 0); /* invalid msg bar */
  pl_vpush(t, test_crypto_bar(t, zero32));
  test_crypto_rejection(t, "Bip340Sign", 3, base,
                        "Bip340Sign: expected a 32-byte secret key bar, "
                        "message bar, and 32-byte aux_rand bar");
  t->vstack[base + 1] = 1;
  t->vstack[base + 2] = 1; /* wrong aux_rand length */
  test_crypto_rejection(t, "Bip340Sign", 3, base,
                        "Bip340Sign: expected a 32-byte secret key bar, "
                        "message bar, and 32-byte aux_rand bar");
  t->vsp = base;

  pl_vpush(t, test_crypto_bar(t, valid_sk));
  pl_vpush(t, 1); /* wrong tweak length */
  test_crypto_rejection(
      t, "Bip340TweakSecretKey", 2, base,
      "Bip340TweakSecretKey: expected a 32-byte secret key bar and "
      "32-byte tweak bar");
  t->vstack[base] = test_crypto_bar(t, valid_pk);
  test_crypto_rejection(
      t, "Bip340TweakPublicKey", 2, base,
      "Bip340TweakPublicKey: expected a 32-byte public key bar and "
      "32-byte tweak bar");
  t->vsp = base;

  /* Invalid secret keys (0 and n) are rejected as catchable PLAN exceptions. */
  const char* bad_sks[] = {zero32, order_n};
  for (size_t i = 0; i < sizeof(bad_sks) / sizeof(bad_sks[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, bad_sks[i]));
    pl_vpush(t, 1);
    pl_vpush(t, test_crypto_bar(t, zero32));
    test_crypto_rejection(t, "Bip340PublicKey", 1, base,
                          "Bip340PublicKey: invalid secret key");
    test_crypto_rejection(t, "Bip340Sign", 3, base,
                          "Bip340Sign: invalid secret key");
    t->vstack[base + 1] = test_crypto_bar(t, zero32);
    test_crypto_rejection(t, "Bip340TweakSecretKey", 2, base,
                          "Bip340TweakSecretKey: invalid secret key");
    t->vsp = base;
  }

  /* Invalid public key for tweak. */
  pl_vpush(t, test_crypto_bar(t, bad_pk_off_curve));
  pl_vpush(t, test_crypto_bar(t, zero32));
  test_crypto_rejection(t, "Bip340TweakPublicKey", 2, base,
                        "Bip340TweakPublicKey: invalid public key");
  t->vsp = base;

  /* Invalid tweaks: tweak == n (out of range) and tweak == -sk (infinity). */
  const char* bad_tweaks[] = {order_n, neg_three};
  for (size_t i = 0; i < sizeof(bad_tweaks) / sizeof(bad_tweaks[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, valid_sk));
    pl_vpush(t, test_crypto_bar(t, bad_tweaks[i]));
    test_crypto_rejection(t, "Bip340TweakSecretKey", 2, base,
                          "Bip340TweakSecretKey: tweak failed");
    t->vstack[base] = test_crypto_bar(t, valid_pk);
    test_crypto_rejection(t, "Bip340TweakPublicKey", 2, base,
                          "Bip340TweakPublicKey: tweak failed");
    t->vsp = base;
  }

  test_rt_free(&rt);
}

TEST(op83, gc_collect_manual_and_threshold) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;

  /* Allocate transient garbage on the local semispace without rooting it. */
  for (int i = 0; i < 64; i++)
    (void)test_app2(t, 0, (pl_val)i, (pl_val)(i + 1));

  /* Threshold far above current heap usage skips collection and returns 0. */
  size_t used_before =
      (size_t)(t->heap->free - t->heap->from) * sizeof(pl_cell);
  ASSERT(used_before > 0);
  pl_vpush(t, (pl_val)(1ULL << 30));
  pl_val skipped = test_crypto(t, "GCCollect", 1, base);
  ASSERT_EQ(skipped, 0u);
  t->vsp = base;

  /* Threshold == 0 forces collection, reclaims garbage, returns live > 0. */
  pl_vpush(t, 0);
  pl_val live_bytes = test_crypto(t, "GCCollect", 1, base);
  ASSERT(pl_is_nat63(live_bytes) && live_bytes > 0);
#ifndef PL_GC_STRESS
  size_t used_after = (size_t)(t->heap->free - t->heap->from) * sizeof(pl_cell);
  ASSERT(used_after < used_before);
#endif
  t->vsp = base;

#ifndef PL_GC_STRESS
  /* Threshold <= used_bytes triggers collection too. Under PL_GC_STRESS,
   * intermediate reserves in test_app2/test_crypto already collect before
   * GCCollect runs, leaving alloc_cells below used_again. */
  for (int i = 0; i < 64; i++)
    (void)test_app2(t, 0, (pl_val)i, (pl_val)(i + 1));
  size_t used_again = (size_t)(t->heap->free - t->heap->from) * sizeof(pl_cell);
  pl_vpush(t, (pl_val)used_again);
  pl_val live2 = test_crypto(t, "GCCollect", 1, base);
  ASSERT(pl_is_nat63(live2) && live2 > 0);
  ASSERT((size_t)(t->heap->free - t->heap->from) * sizeof(pl_cell) <
         used_again);
  t->vsp = base;
#endif

  test_rt_free(&rt);
}

TEST(op83, ed25519_add_scalar_vectors_and_verify) {
  /* Independent vectors computed from zuse.hoon ++scap / ++scas on RFC 8032
   * test 1 keypair (seed 9d61b19d...).  Covers zero scalar, scalar=1,
   * bit-255-only (cleared for n, preserved in SHA-512 for ns1), all-0xff,
   * exact group order L (reduces to 0 mod L), and an arbitrary scalar with
   * bit 255 set.  Each tweaked (pub', sek') also signs "tweaked", verified via
   * Ed25519Verify against pub'. */
  const char* pub =
      "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
  const char* sek =
      "307c83864f2833cb427a2ef1c00a013cfdff2768d980c0a3a520f006904de94f"
      "9b4f0afe280b746a778684e75442502057b7473a03f08f96f5a38e9287e01f8f";
  const char* msg = "747765616b6564"; /* "tweaked" */
  static const struct {
    const char* sca;
    const char* pub_out;
    const char* sek_out;
    const char* sig;
  } vectors[] = {
      {"0000000000000000000000000000000000000000000000000000000000000000",
       "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
       "7c2cac12e69be96ae9065065462385e8fcff2768d980c0a3a520f006904de90f"
       "29dc2068e1e80f76f5027a7cdec3d8f6bfa20c8fec6a796eebbe429f355c0ab9",
       "50684d6b824b95ccb51abf0ddffc56b762354a1b9b1bcc42e504ab3fc5bee029"
       "b8e2beeaa029915960dbe552b94eddff480bd6d0ed42455fdf5b0d1889437f0f"},
      {"0100000000000000000000000000000000000000000000000000000000000000",
       "ae8d21d1c64e2c6fec7956ed2587d5827060119fe93ea4ac3a9431a7d7c9c4e9",
       "7d2cac12e69be96ae9065065462385e8fcff2768d980c0a3a520f006904de90f"
       "f5b1eeeb52bd52e8f3bc28927f0d2d22678ef390a803630748eef46d8821c15f",
       "3c4844ec0e7e2dec8221d80cced7071f40c55c3d5d621a069d3fc5030966826e"
       "0c02cb07d2b02b3ba296dbf7fe58988e6fb83d25462d1fba15e7b4435d82640e"},
      {"0000000000000000000000000000000000000000000000000000000000000080",
       "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
       "7c2cac12e69be96ae9065065462385e8fcff2768d980c0a3a520f006904de90f"
       "fd996001f649afdeda952874f8d18be5edfab6eb370bb84d163d4802ef1f7e4f",
       "5989d4648868749c23c1e5498725f447be7752bc8398f9483d69212c7f9da411"
       "e4b191460e60cf0b5bdb74a4a1f19fcb2ad1eb2bd8fa3d5d2a08c3a7702bf109"},
      {"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
       "55e46e711fa0aaa03e7bcfed45ebfdb0d0ab9a0eac90cfe5388dc2bf9555c9ab",
       "138dfd2a138356aa3620934d51548d41fcff2768d980c0a3a520f006904de90f"
       "d2bb897041d019af42c12f26377393f29d36099040fff78dee1230f3442c60d4",
       "62573a430947fc51efc6980be5659f0cc4802da1d0ddb6b7e2ea695dcb0e2b02"
       "66e5a214cee8531ca4b8d6b45e0b11d6df04422b7355a4d75a12d3c0731c900b"},
      {"edd3f55c1a631258d69cf7a2def9de1400000000000000000000000000000010",
       "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
       "7c2cac12e69be96ae9065065462385e8fcff2768d980c0a3a520f006904de90f"
       "7519a6c86fe551f11a449686202fe4c3ec092d48fb18075da0b5cbe1effad99c",
       "09b748de1d2caf6e5fb9a5a60b6e3d89308944ae2b6d49187e806b40c5e7e6e1"
       "8745853b9298bb938e2b4ffb14807df7d70bb88783dc38c869172ec90d1d5605"},
      {"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
       "2c9bf5c730d267bdc0aefbe68683c454c63fa5b3fa9292060e52e758048e959b",
       "028438efb69136f20ee0cf57b9f93946fe226dcf622c8e93a743356e19f9b60f"
       "c009909089a73a1c0dbaca959ac6d929a8dcc29b2a4dbb8a4fa2d851e8111903",
       "590ba5ad0f37a66b671fd966de7679cd9377846d6a0b909e6c16d289dc5039a0"
       "d07c8b96f7e4c9e0598ac5246dcac02bafd0581d6f96a8a08e1d340a0669b50f"},
  };

  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
    pl_vpush(t, test_crypto_bar(t, pub));                /* base + 0 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].sca));     /* base + 1 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].pub_out)); /* base + 2 */
    pl_vpush(t, test_crypto_bar(t, sek));                /* base + 3 */
    pl_vpush(t, test_crypto_bar(t, vectors[i].sek_out)); /* base + 4 */

    pl_val p_out = test_crypto(t, "Ed25519AddScalarPub", 2, base);
    ASSERT(pl_nat_eq(p_out, t->vstack[base + 2]));
    ASSERT_EQ(pl_nat_byte_len(p_out), 33);

    t->vstack[base + 0] = t->vstack[base + 3];
    pl_val s_out = test_crypto(t, "Ed25519AddScalarSec", 2, base);
    ASSERT(pl_nat_eq(s_out, t->vstack[base + 4]));
    ASSERT_EQ(pl_nat_byte_len(s_out), 65);

    /* Signature made with tweaked (pub', sek') verifies under pub'. */
    t->vstack[base + 0] = t->vstack[base + 2];
    t->vstack[base + 1] = test_crypto_bar(t, msg);
    t->vstack[base + 2] = test_crypto_bar(t, vectors[i].sig);
    ASSERT_EQ(test_crypto(t, "Ed25519Verify", 3, base), 1);

    t->vsp = base;
  }

  /* Repeated tweaking composes: pub + 1*B + 1*B == pub + 2*B. */
  const char* one =
      "0100000000000000000000000000000000000000000000000000000000000000";
  const char* two =
      "0200000000000000000000000000000000000000000000000000000000000000";
  pl_vpush(t, test_crypto_bar(t, pub));
  pl_vpush(t, test_crypto_bar(t, one));
  pl_val p1 = test_crypto(t, "Ed25519AddScalarPub", 2, base);
  t->vstack[base + 0] = p1;
  pl_val p11 = test_crypto(t, "Ed25519AddScalarPub", 2, base);
  pl_vpush(t, p11); /* base + 2 */
  t->vstack[base + 0] = test_crypto_bar(t, pub);
  t->vstack[base + 1] = test_crypto_bar(t, two);
  pl_val p2 = test_crypto(t, "Ed25519AddScalarPub", 2, base);
  ASSERT(pl_nat_eq(p2, t->vstack[base + 2]));

  /* Canceling a public key with -a mod L yields the identity point (0, 1),
   * and adding 1 to the identity yields the basepoint B. */
  const char* neg_a =
      "71a7494a34c728edec95a73d98d6592c0300d897267f3f5c5adf0ff96fb21600";
  const char* identity =
      "0100000000000000000000000000000000000000000000000000000000000000";
  const char* basepoint =
      "5866666666666666666666666666666666666666666666666666666666666666";
  t->vstack[base + 0] = test_crypto_bar(t, pub);
  t->vstack[base + 1] = test_crypto_bar(t, neg_a);
  t->vstack[base + 2] = test_crypto_bar(t, identity);
  pl_val id_out = test_crypto(t, "Ed25519AddScalarPub", 2, base);
  ASSERT(pl_nat_eq(id_out, t->vstack[base + 2]));
  t->vstack[base + 0] = t->vstack[base + 2];
  t->vstack[base + 1] = test_crypto_bar(t, one);
  t->vstack[base + 2] = test_crypto_bar(t, basepoint);
  pl_val b_out = test_crypto(t, "Ed25519AddScalarPub", 2, base);
  ASSERT(pl_nat_eq(b_out, t->vstack[base + 2]));

  /* Canceling sek with -a mod L zeroes the lower 32 scalar bytes (ns0 == 0). */
  t->vstack[base + 0] = test_crypto_bar(t, sek);
  t->vstack[base + 1] = test_crypto_bar(t, neg_a);
  pl_val s_zero = test_crypto(t, "Ed25519AddScalarSec", 2, base);
  ASSERT_EQ(pl_nat_byte_len(s_zero), 65);
  for (size_t j = 0; j < 32; j++)
    ASSERT_EQ(pl_nat_byte_at(s_zero, j), 0);

  t->vsp = base;
  test_rt_free(&rt);
}

TEST(op83, ed25519_add_scalar_rejects_malformed_and_invalid_inputs) {
  const char* valid_pub =
      "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
  const char* valid_sek =
      "307c83864f2833cb427a2ef1c00a013cfdff2768d980c0a3a520f006904de94f"
      "9b4f0afe280b746a778684e75442502057b7473a03f08f96f5a38e9287e01f8f";
  const char* zero32 =
      "0000000000000000000000000000000000000000000000000000000000000000";
  const char* one32 =
      "0100000000000000000000000000000000000000000000000000000000000000";
  /* y = 2 is not a valid compressed Ed25519 point (x^2 is non-residue). */
  const char* bad_pub_off_curve =
      "0200000000000000000000000000000000000000000000000000000000000000";
  /* y = 2^255 - 19 (non-canonical y == p). */
  const char* bad_pub_noncanon =
      "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f";
  /* x == 0 with negative sign bit (y == 1 and y == p - 1 with bit 255 set). */
  const char* bad_pub_neg_zero_1 =
      "0100000000000000000000000000000000000000000000000000000000000080";
  const char* bad_pub_neg_zero_pm1 =
      "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
  const char* pub_msg =
      "Ed25519AddScalarPub: expected a 32-byte public key bar and 32-byte "
      "scalar bar";
  const char* sec_msg =
      "Ed25519AddScalarSec: expected a 64-byte secret key bar and 32-byte "
      "scalar bar";

  /* Malformed bars and non-nats in each argument position. */
  for (size_t arg = 0; arg < 2; arg++) {
    for (size_t bad = 0; bad < 4; bad++) {
      test_rt rt = test_rt_new();
      pl_thread* t = rt.t;
      t->rplan_f = true;
      size_t base = t->vsp;
      pl_val malformed[] = {0, 2, 0x0261};

      pl_vpush(t, test_crypto_bar(t, valid_pub));
      pl_vpush(t, test_crypto_bar(t, zero32));
      t->vstack[base + arg] = bad < 3 ? malformed[bad] : test_app1(t, 0, 1);
      test_crypto_rejection(t, "Ed25519AddScalarPub", 2, base, pub_msg);

      t->vstack[base + 0] = test_crypto_bar(t, valid_sek);
      t->vstack[base + 1] = test_crypto_bar(t, zero32);
      t->vstack[base + arg] = bad < 3 ? malformed[bad] : test_app1(t, 0, 1);
      test_crypto_rejection(t, "Ed25519AddScalarSec", 2, base, sec_msg);

      t->vsp = base;
      test_rt_free(&rt);
    }
  }

  /* Wrong bar lengths (including swapped 32-byte / 64-byte keys). */
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  size_t base = t->vsp;
  const size_t bad_32[] = {0, 31, 33, 64};
  for (size_t i = 0; i < sizeof(bad_32) / sizeof(bad_32[0]); i++) {
    uint8_t b[65] = {0};
    b[bad_32[i]] = 1;
    pl_vpush(t, pl_nat_from_bytes(t, b, bad_32[i] + 1));
    pl_vpush(t, test_crypto_bar(t, zero32));
    test_crypto_rejection(t, "Ed25519AddScalarPub", 2, base, pub_msg);
    t->vstack[base + 1] = t->vstack[base + 0];
    t->vstack[base + 0] = test_crypto_bar(t, valid_pub);
    test_crypto_rejection(t, "Ed25519AddScalarPub", 2, base, pub_msg);
    t->vstack[base + 0] = test_crypto_bar(t, valid_sek);
    test_crypto_rejection(t, "Ed25519AddScalarSec", 2, base, sec_msg);
    t->vsp = base;
  }
  const size_t bad_64[] = {0, 32, 63, 65};
  for (size_t i = 0; i < sizeof(bad_64) / sizeof(bad_64[0]); i++) {
    uint8_t b[66] = {0};
    b[bad_64[i]] = 1;
    pl_vpush(t, pl_nat_from_bytes(t, b, bad_64[i] + 1));
    pl_vpush(t, test_crypto_bar(t, zero32));
    test_crypto_rejection(t, "Ed25519AddScalarSec", 2, base, sec_msg);
    t->vsp = base;
  }

  /* Invalid public keys are rejected for both zero and non-zero scalars. */
  const char* bad_pubs[] = {bad_pub_off_curve, bad_pub_noncanon,
                            bad_pub_neg_zero_1, bad_pub_neg_zero_pm1};
  const char* test_scas[] = {zero32, one32};
  for (size_t i = 0; i < sizeof(bad_pubs) / sizeof(bad_pubs[0]); i++) {
    for (size_t j = 0; j < sizeof(test_scas) / sizeof(test_scas[0]); j++) {
      pl_vpush(t, test_crypto_bar(t, bad_pubs[i]));
      pl_vpush(t, test_crypto_bar(t, test_scas[j]));
      test_crypto_rejection(t, "Ed25519AddScalarPub", 2, base,
                            "Ed25519AddScalarPub: invalid public key");
      t->vsp = base;
    }
  }

  test_rt_free(&rt);
}
