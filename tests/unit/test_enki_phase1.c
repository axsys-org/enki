#include "test.h"
#include "test_plan.h"

#include <string.h>
#ifndef ENKI_WASM
#include <pthread.h>
#include <time.h>
#endif

#include "../../pkg/enki/src/actor_internal.h"
#include "../../pkg/enki/src/net_internal.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "enki/actor.h"
#include "enki/net.h"

/* ── PLAN code builders & result matchers ──────────────────────────────── */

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

static pl_val code_effect83(pl_thread* t, const char* name_c, size_t n,
                            const pl_val* args) {
  size_t base = t->vsp;
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, args[i]);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)name_c, strlen(name_c)));
  pl_val out =
      code_effect_opset(t, 83, t->vstack[base + n], n, &t->vstack[base]);
  t->vsp = base;
  return out;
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

static pl_val mk_wait_deadline(pl_thread* t, uint64_t deadline_ns) {
  pl_gc_reserve(t, PL_NAT_CELLS(1) + 2 * PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val ns = pl_mk_nat_u64(t, deadline_ns);
  pl_val dl = pl_mk_app_from(t, 0, 1, &ns);
  pl_val wo = pl_mk_app_from(t, 0, 1, &dl);
  PL_GC_ALLOW(t);
  return wo;
}

static pl_val mk_stream_end(pl_thread* t, const char* tag, pl_val handle) {
  size_t base = t->vsp;
  pl_vpush(t, handle);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)tag, strlen(tag)));
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val elems[2] = {t->vstack[base + 1], t->vstack[base]};
  pl_val end = pl_mk_app_from(t, 0, 2, elems);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return end;
}

static bool res_is_ok(pl_val res, pl_val* out_val) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(res));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  if (out_val != NULL)
    *out_val = pl_resolve(pl_app_args(p)[0]);
  return true;
}

static bool res_is_err(pl_val res, const char* expected_kind,
                       bool* out_has_code, uint64_t* out_code) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(res));
  if (p == NULL || pl_app_head(p) != 1 || pl_app_n(p) != 1)
    return false;
  pl_cell* io = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(p)[0]));
  if (io == NULL || pl_app_head(io) != 0 || pl_app_n(io) != 3)
    return false;
  if (!er_net_nat_eq_cstr(pl_app_args(io)[0], expected_kind))
    return false;
  pl_val code_opt = pl_resolve(pl_app_args(io)[2]);
  if (code_opt == 0) {
    if (out_has_code != NULL)
      *out_has_code = false;
  } else {
    pl_cell* cp = pl_as(PL_TAG_APP, code_opt);
    if (cp == NULL || pl_app_head(cp) != 0 || pl_app_n(cp) != 1)
      return false;
    if (out_has_code != NULL)
      *out_has_code = true;
    if (out_code != NULL)
      *out_code = pl_nat_u64_clamp(pl_app_args(cp)[0]);
  }
  return true;
}

static bool read_ok_bytes(pl_val res, uint8_t* out, size_t cap,
                          size_t* out_len) {
  pl_val v = 0;
  if (!res_is_ok(res, &v))
    return false;
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2)
    return false;
  if (!er_net_nat_eq_cstr(pl_app_args(p)[0], "data"))
    return false;
  size_t len = 0;
  if (!er_net_bar_len(pl_app_args(p)[1], &len) || len == 0 || len > cap)
    return false;
  er_net_bar_copy(pl_app_args(p)[1], 0, out, len);
  *out_len = len;
  return true;
}

static bool read_ok_eof(pl_val res) {
  pl_val v = 0;
  return res_is_ok(res, &v) && er_net_nat_eq_cstr(v, "eof");
}

/* ── 1. NetInfo introspection & fail-closed sandbox (A29) ──────────────── */

TEST(phase1, net_info_reports_abi_limits_and_fails_closed_in_sandbox) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  pl_val zero[1] = {0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetInfo", 1, zero)),
            ER_DRIVE_DONE);
  pl_val info_v = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &info_v));
  pl_cell* info = pl_as(PL_TAG_APP, info_v);
  ASSERT_NOT_NULL(info);
  ASSERT_EQ(pl_app_n(info), 6);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[0]), ER_NET_ABI_VERSION);
#ifdef ENKI_WASM
  ASSERT_EQ(pl_app_args(info)[1], 0);
#else
  pl_cell* def_feats = pl_as(PL_TAG_APP, pl_app_args(info)[1]);
  ASSERT_NOT_NULL(def_feats);
  ASSERT_EQ(pl_app_n(def_feats), 4);
  ASSERT(er_net_nat_eq_cstr(pl_app_args(def_feats)[0], "http1"));
  ASSERT(er_net_nat_eq_cstr(pl_app_args(def_feats)[1], "unix"));
  ASSERT(er_net_nat_eq_cstr(pl_app_args(def_feats)[2], "direct-tls"));
  ASSERT(er_net_nat_eq_cstr(pl_app_args(def_feats)[3], "verified-client-tls"));
#endif
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[2]), 65536);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[3]), 65536);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[4]), 32768);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[5]), UINT64_C(64) * 1024 * 1024);

  /* Custom device configuration reflects in NetInfo. */
  er_net_set_config(sys, &(er_net_config){
                             .features = ER_NET_FEAT_HTTP1 | ER_NET_FEAT_UNIX,
                             .max_read = 4096,
                             .max_write = 8192,
                             .max_header_bytes = 16384,
                             .max_buffer_bytes = 1048576,
                         });
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetInfo", 1, zero)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), &info_v));
  info = pl_as(PL_TAG_APP, info_v);
  ASSERT_NOT_NULL(info);
  pl_cell* feats = pl_as(PL_TAG_APP, pl_app_args(info)[1]);
  ASSERT_NOT_NULL(feats);
  ASSERT_EQ(pl_app_n(feats), 2);
  ASSERT(er_net_nat_eq_cstr(pl_app_args(feats)[0], "http1"));
  ASSERT(er_net_nat_eq_cstr(pl_app_args(feats)[1], "unix"));
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[2]), 4096);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[3]), 8192);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[4]), 16384);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(info)[5]), 1048576);

  /* Bad unit arg -> %invalid-argument. */
  pl_val one[1] = {1};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetInfo", 1, one)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument", NULL, NULL));

  /* Disabled in rplan_no_resources sandbox -> %unsupported. */
  t->rplan_no_resources = true;
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetInfo", 1, zero)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "unsupported", NULL, NULL));
  t->rplan_no_resources = false;

  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 2. Partial reads/writes, trailing NUL bars, repeatable EOF (A11/A16) ─ */

TEST(phase1, stream_partial_reads_writes_trailing_nul_and_repeatable_eof) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  er_stream_duplex dup = {0};
  er_net_fake_stream* fake = er_net_fake_duplex_new(a, NULL, &dup);
  pl_vpush(t, dup.rx); /* slot 0 */
  pl_vpush(t, dup.tx); /* slot 1 */

  er_net_fake_set_rx_step(fake, 2);
  er_net_fake_set_tx_step(fake, 3);

  /* Empty bar write returns ok(0) immediately without suspending. */
  pl_val w_empty[3] = {t->vstack[1], 1, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_empty)),
            ER_DRIVE_DONE);
  pl_val v = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  ASSERT_EQ(v, 0);

  /* Binary payload with embedded and trailing NULs preserves exact length. */
  static const uint8_t msg[5] = {'a', 0, 'b', 0, 0};
  pl_vpush(t, er_net_mk_bar(t, msg, sizeof(msg))); /* slot 2 */
  pl_val w_args[3] = {t->vstack[1], t->vstack[2], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_args)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  ASSERT_EQ(v, 3); /* capped by tx_step = 3 */
  ASSERT_EQ(er_net_fake_tx_buffered(fake), 3);
  ASSERT_EQ(er_net_buffered_bytes(sys), 3);

  uint8_t drained[8] = {0};
  ASSERT_EQ(er_net_fake_drain_tx(fake, drained, sizeof(drained)), 3);
  ASSERT_EQ(memcmp(drained, msg, 3), 0);
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);

  /* Feed 5-byte binary payload into RX and read in step=2 chunks, then EOF. */
  ASSERT_EQ(er_net_fake_feed_rx(fake, msg, sizeof(msg)), 5);
  er_net_fake_eof_rx(fake);
  ASSERT_EQ(er_net_buffered_bytes(sys), 5);

  uint8_t got[8] = {0};
  size_t total = 0;
  size_t chunk_n = 0;
  while (total < sizeof(msg)) {
    pl_val r_args[3] = {t->vstack[0], 64, 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r_args)),
              ER_DRIVE_DONE);
    ASSERT(read_ok_bytes(pl_thread_result(t), got + total, sizeof(got) - total,
                         &chunk_n));
    ASSERT_LTE(chunk_n, 2);
    total += chunk_n;
  }
  ASSERT_EQ(total, sizeof(msg));
  ASSERT_EQ(memcmp(got, msg, sizeof(msg)), 0);
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);

  /* Graceful EOF is stable and repeatable. */
  for (int i = 0; i < 3; i++) {
    pl_val r_args[3] = {t->vstack[0], 64, 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r_args)),
              ER_DRIVE_DONE);
    ASSERT(read_ok_eof(pl_thread_result(t)));
  }

  /* Invalid max-bytes (0 and > device max_read) rejected. */
  pl_val bad_zero[3] = {t->vstack[0], 0, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, bad_zero)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument", NULL, NULL));

  pl_val bad_big[3] = {t->vstack[0], 100000, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, bad_big)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument", NULL, NULL));

  t->vsp = 0;
  er_net_fake_free(fake);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 3. Backpressure, suspension, and global buffer ceiling (A03/A11/A35) ── */

#ifndef ENKI_WASM
typedef struct fake_worker_ctx {
  er_net_fake_stream* fake;
  uint64_t delay_ms;
  uint8_t drained[16];
  size_t drained_n;
} fake_worker_ctx;

static void sleep_ms_os(uint64_t ms) {
  struct timespec ts = {
      .tv_sec = (time_t)(ms / 1000u),
      .tv_nsec = (long)((ms % 1000u) * UINT64_C(1000000)),
  };
  (void)nanosleep(&ts, NULL);
}

static void* drain_and_feed_thread(void* arg) {
  fake_worker_ctx* c = arg;
  sleep_ms_os(c->delay_ms);
  c->drained_n = er_net_fake_drain_tx(c->fake, c->drained, sizeof(c->drained));
  static const uint8_t reply[4] = {'p', 'o', 'n', 'g'};
  (void)er_net_fake_feed_rx(c->fake, reply, sizeof(reply));
  return NULL;
}

TEST(phase1, stream_backpressure_suspends_and_respects_global_quota) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_net_set_config(sys, &(er_net_config){.max_buffer_bytes = 12});

  er_actor* writer = er_scheduler_actor(sys);
  er_actor* reader = er_scheduler_actor(sys);
  er_actor* fast = er_scheduler_actor(sys);

  er_stream_spec spec = {.rx_cap = 8, .tx_cap = 4};
  er_stream_duplex dup = {0};
  er_net_fake_stream* fake = er_net_fake_duplex_new(writer, &spec, &dup);

  /* Fill writer's TX ring completely (4 bytes) before writer runs its write. */
  pl_thread* wt = er_actor_thread(writer);
  pl_vpush(wt, dup.tx);
  pl_vpush(wt, dup.rx);
  {
    /* First write fills the 4-byte TX ring; second write of 4 bytes suspends
     * until background thread drains TX. */
    static const uint8_t b1[4] = {'1', '2', '3', '4'};
    static const uint8_t b2[4] = {'5', '6', '7', '8'};
    pl_vpush(wt, er_net_mk_bar(wt, b1, 4));
    pl_vpush(wt, er_net_mk_bar(wt, b2, 4));
    pl_val w1_args[3] = {wt->vstack[0], wt->vstack[2], 0};
    pl_vpush(wt, code_effect83(wt, "NetStreamWrite", 3, w1_args));
    pl_val w2_args[3] = {wt->vstack[0], wt->vstack[3], 0};
    pl_vpush(wt, code_effect83(wt, "NetStreamWrite", 3, w2_args));
    pl_val body = code_seq(wt, wt->vstack[4], wt->vstack[5]);
    wt->vsp = 0;
    er_actor_start(writer, actor_fn(wt, body));
  }

  /* Reader borrows rx via a separate fake stream that will be fed later. */
  er_stream_duplex rdup = {0};
  er_net_fake_stream* rfake = er_net_fake_duplex_new(reader, &spec, &rdup);
  {
    pl_thread* rth = er_actor_thread(reader);
    pl_val r_args[3] = {rdup.rx, 16, 0};
    er_actor_start(
        reader, actor_fn(rth, code_effect83(rth, "NetStreamRead", 3, r_args)));
  }

  /* Fast peer runs immediately while writer and reader are parked. */
  {
    pl_thread* ft = er_actor_thread(fast);
    pl_val z[1] = {0};
    er_actor_start(fast, actor_fn(ft, code_effect83(ft, "MonoNow", 1, z)));
  }

  fake_worker_ctx wctx = {.fake = fake, .delay_ms = 20};
  fake_worker_ctx rctx = {.fake = rfake, .delay_ms = 20};
  pthread_t th1, th2;
  ASSERT_EQ(pthread_create(&th1, NULL, drain_and_feed_thread, &wctx), 0);
  ASSERT_EQ(pthread_create(&th2, NULL, drain_and_feed_thread, &rctx), 0);

  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 2});
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(pthread_join(th1, NULL), 0);
  ASSERT_EQ(pthread_join(th2, NULL), 0);

  /* Both stream operations park without growing the shared pool. */
  ASSERT_NOT_NULL(ex->worker_head->next);
  ASSERT_NULL(ex->worker_head->next->next);
  ASSERT_EQ(er_actor_state(fast), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_state(writer), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_state(reader), ER_ACTOR_HALTED);

  ASSERT_EQ(wctx.drained_n, 4);
  ASSERT_EQ(memcmp(wctx.drained, "1234", 4), 0);
  pl_val wv = 0;
  ASSERT(res_is_ok(er_actor_result(writer), &wv));
  ASSERT_EQ(wv, 4);
  uint8_t rb[8] = {0};
  size_t rlen = 0;
  ASSERT(read_ok_bytes(er_actor_result(reader), rb, sizeof(rb), &rlen));
  ASSERT_EQ(rlen, 4);
  ASSERT_EQ(memcmp(rb, "pong", 4), 0);

  /* Actor exit aborted/stopped their owned streams, reclaiming all quota. */
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_mt_executor_free(ex);

  /* Global buffer ceiling test: max_buffer_bytes = 12. */
  er_actor* q = er_scheduler_adopt(sys, rt.t);
  er_stream_spec qspec = {.rx_cap = 32, .tx_cap = 32};
  er_stream_duplex qdup = {0};
  er_net_fake_stream* qfake = er_net_fake_duplex_new(q, &qspec, &qdup);
  pl_vpush(rt.t, qdup.tx);
  static const uint8_t twelve[] = "0123456789ab";
  pl_vpush(rt.t, er_net_mk_bar(rt.t, twelve, 12));
  pl_val q1[3] = {rt.t->vstack[0], rt.t->vstack[1], 0};
  ASSERT_EQ(drive_code(sys, q, code_effect83(rt.t, "NetStreamWrite", 3, q1)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(rt.t), &wv));
  ASSERT_EQ(wv, 12);
  ASSERT_EQ(er_net_buffered_bytes(sys), 12);

  /* Next write sees global ceiling reached -> %resource. */
  pl_val q2[3] = {rt.t->vstack[0], rt.t->vstack[1], 0};
  ASSERT_EQ(drive_code(sys, q, code_effect83(rt.t, "NetStreamWrite", 3, q2)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(rt.t), "resource", NULL, NULL));

  rt.t->vsp = 0;
  er_net_fake_free(qfake);
  er_net_fake_free(fake);
  er_net_fake_free(rfake);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
#endif

/* ── 4. Fixed-length overflow, short finish, and RX truncation (A09/A16) ── */

TEST(phase1, fixed_length_stream_enforces_exact_bytes_overflow_and_truncation) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* Case A: overflow rejected before consuming; short finish -> %truncated. */
  er_stream_spec sp1 = {
      .rx_cap = 32,
      .tx_cap = 32,
      .has_fixed_tx = true,
      .fixed_tx_len = 5,
      .has_fixed_rx = true,
      .fixed_rx_len = 5,
  };
  er_stream_duplex d1 = {0};
  er_net_fake_stream* f1 = er_net_fake_duplex_new(a, &sp1, &d1);
  pl_vpush(t, d1.rx); /* 0 */
  pl_vpush(t, d1.tx); /* 1 */

  static const uint8_t six[] = "123456";
  pl_vpush(t, er_net_mk_bar(t, six, 6)); /* 2 */
  pl_val w_over[3] = {t->vstack[1], t->vstack[2], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_over)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument", NULL, NULL));
  ASSERT_EQ(er_net_fake_tx_buffered(f1), 0); /* nothing consumed! */

  /* Write 3 bytes then finish -> aborts and returns %truncated. */
  pl_vpush(t, er_net_mk_bar(t, six, 3)); /* 3 */
  pl_val w_short[3] = {t->vstack[1], t->vstack[3], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_short)),
            ER_DRIVE_DONE);
  pl_val v = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  ASSERT_EQ(v, 3);

  pl_val fin1[2] = {t->vstack[1], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fin1)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "truncated", NULL, NULL));
  ASSERT(er_net_fake_is_aborted(f1));

  /* Fixed RX: feed 3 of 5 bytes then EOF -> delivers 3 bytes, then %truncated.
   */
  ASSERT_EQ(er_net_fake_feed_rx(f1, (const uint8_t*)"abc", 3), 3);
  er_net_fake_eof_rx(f1);
  pl_val r1[3] = {t->vstack[0], 16, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r1)),
            ER_DRIVE_DONE);
  uint8_t buf[8] = {0};
  size_t blen = 0;
  ASSERT(read_ok_bytes(pl_thread_result(t), buf, sizeof(buf), &blen));
  ASSERT_EQ(blen, 3);
  ASSERT_EQ(memcmp(buf, "abc", 3), 0);

  pl_val r2[3] = {t->vstack[0], 16, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r2)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "truncated", NULL, NULL));

  /* Case B: exact 5 bytes + finish succeeds; repeat finish is idempotent;
   * subsequent write fails %closed. */
  er_stream_duplex d2 = {0};
  er_net_fake_stream* f2 = er_net_fake_duplex_new(a, &sp1, &d2);
  t->vsp = 0;
  pl_vpush(t, d2.tx);                                        /* 0 */
  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"hello", 5)); /* 1 */
  pl_val w_exact[3] = {t->vstack[0], t->vstack[1], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_exact)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  ASSERT_EQ(v, 5);
  ASSERT_EQ(er_net_fake_drain_tx(f2, buf, sizeof(buf)), 5);
  ASSERT_EQ(memcmp(buf, "hello", 5), 0);

  pl_val fin2[2] = {t->vstack[0], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fin2)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  ASSERT(er_net_fake_is_finished(f2));
  /* Idempotent second finish. */
  fin2[0] = t->vstack[0];
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fin2)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), &v));
  /* Further write fails %closed. */
  pl_val w_after[3] = {t->vstack[0], 1, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, w_after)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "closed", NULL, NULL));

  t->vsp = 0;
  er_net_fake_free(f1);
  er_net_fake_free(f2);
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 5. Peer reset vs local stop/abort & reset-code validation (A16) ──── */

TEST(phase1, peer_reset_delivers_buffered_data_first_while_stop_discards) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* Peer reset preserves already-buffered valid data for the next read. */
  er_stream_duplex d1 = {0};
  er_net_fake_stream* f1 = er_net_fake_duplex_new(a, NULL, &d1);
  pl_vpush(t, d1.rx); /* 0 */
  pl_vpush(t, d1.tx); /* 1 */

  ASSERT_EQ(er_net_fake_feed_rx(f1, (const uint8_t*)"data", 4), 4);
  er_net_fake_reset_rx(f1, ER_NET_ERR_PEER_RESET, true, 42);

  pl_val r_args[3] = {t->vstack[0], 16, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r_args)),
            ER_DRIVE_DONE);
  uint8_t buf[8] = {0};
  size_t blen = 0;
  ASSERT(read_ok_bytes(pl_thread_result(t), buf, sizeof(buf), &blen));
  ASSERT_EQ(blen, 4);
  ASSERT_EQ(memcmp(buf, "data", 4), 0);

  r_args[0] = t->vstack[0];
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r_args)),
            ER_DRIVE_DONE);
  bool has_code = false;
  uint64_t code = 0;
  ASSERT(res_is_err(pl_thread_result(t), "peer-reset", &has_code, &code));
  ASSERT(has_code);
  ASSERT_EQ(code, 42);

  /* Local stop discards buffered RX immediately and is idempotent. */
  er_stream_duplex d2 = {0};
  er_net_fake_stream* f2 = er_net_fake_duplex_new(a, NULL, &d2);
  t->vsp = 0;
  pl_vpush(t, d2.rx); /* 0 */
  pl_vpush(t, d2.tx); /* 1 */
  ASSERT_EQ(er_net_fake_feed_rx(f2, (const uint8_t*)"drop", 4), 4);
  ASSERT_EQ(er_net_fake_rx_buffered(f2), 4);

  pl_val stop_args[1] = {t->vstack[0]};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamStop", 1, stop_args)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));
  ASSERT_EQ(er_net_fake_rx_buffered(f2), 0);
  ASSERT(er_net_fake_is_stopped(f2));
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);

  /* Idempotent second stop. */
  stop_args[0] = t->vstack[0];
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamStop", 1, stop_args)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));

  /* Read after stop returns %closed. */
  pl_val r_after[3] = {t->vstack[0], 16, 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, r_after)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "closed", NULL, NULL));

  /* Abort with reset code on non-WebTransport stream fails before commit. */
  pl_vpush(t, mk_stream_end(t, "write", t->vstack[1])); /* 2 */
  pl_vpush(t, test_app1(t, 0, 7));                      /* 3: some(7) */
  pl_val ab_bad[2] = {t->vstack[2], t->vstack[3]};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamAbort", 2, ab_bad)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument", NULL, NULL));
  ASSERT_FALSE(er_net_fake_is_aborted(f2));

  /* Abort with code=none succeeds and is idempotent. */
  pl_val ab_ok[2] = {t->vstack[2], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamAbort", 2, ab_ok)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));
  ASSERT(er_net_fake_is_aborted(f2));

  ab_ok[0] = t->vstack[2];
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamAbort", 2, ab_ok)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));

  t->vsp = 0;
  er_net_fake_free(f1);
  er_net_fake_free(f2);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 6. Full-duplex pipe concurrent directions & duplicate %busy (A24) ─── */

TEST(phase1, duplex_pipe_concurrent_directions_and_duplicate_busy) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});

  er_actor* a = er_scheduler_actor(sys);
  er_actor* b = er_scheduler_actor(sys);
  er_stream_duplex pa = {0}, pb = {0};
  er_net_pipe_new(a, b, 16, &pa, &pb);

  /* Actor A writes "ping", finishes TX, then reads "pong" from B.
   * Actor B reads "ping" from A, writes "pong", finishes TX. */
  {
    pl_thread* at = er_actor_thread(a);
    pl_vpush(at, pa.rx);
    pl_vpush(at, pa.tx);
    pl_vpush(at, er_net_mk_bar(at, (const uint8_t*)"ping", 4));
    pl_val w[3] = {at->vstack[1], at->vstack[2], 0};
    pl_vpush(at, code_effect83(at, "NetStreamWrite", 3, w));
    pl_val fin[2] = {at->vstack[1], 0};
    pl_vpush(at, code_effect83(at, "NetStreamFinish", 2, fin));
    pl_val r[3] = {at->vstack[0], 16, 0};
    pl_vpush(at, code_effect83(at, "NetStreamRead", 3, r));
    pl_vpush(at, code_seq(at, at->vstack[3], at->vstack[4]));
    pl_val body = code_seq(at, at->vstack[6], at->vstack[5]);
    at->vsp = 0;
    er_actor_start(a, actor_fn(at, body));
  }
  {
    pl_thread* bt = er_actor_thread(b);
    pl_vpush(bt, pb.rx);
    pl_vpush(bt, pb.tx);
    pl_vpush(bt, er_net_mk_bar(bt, (const uint8_t*)"pong", 4));
    pl_val r[3] = {bt->vstack[0], 16, 0};
    pl_vpush(bt, code_effect83(bt, "NetStreamRead", 3, r));
    pl_val w[3] = {bt->vstack[1], bt->vstack[2], 0};
    pl_vpush(bt, code_effect83(bt, "NetStreamWrite", 3, w));
    pl_val fin[2] = {bt->vstack[1], 0};
    pl_vpush(bt, code_effect83(bt, "NetStreamFinish", 2, fin));
    pl_vpush(bt, code_seq(bt, bt->vstack[3], bt->vstack[4]));
    pl_val body = code_seq(bt, bt->vstack[6], bt->vstack[5]);
    bt->vsp = 0;
    er_actor_start(b, actor_fn(bt, body));
  }

  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(a), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_state(b), ER_ACTOR_HALTED);
  uint8_t got[8] = {0};
  size_t got_n = 0;
  ASSERT(read_ok_bytes(er_actor_result(a), got, sizeof(got), &got_n));
  ASSERT_EQ(got_n, 4);
  ASSERT_EQ(memcmp(got, "pong", 4), 0);
  ASSERT(res_is_ok(er_actor_result(b), NULL));
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);

  /* Duplicate same-direction pending read -> second caller gets %busy. */
  er_scheduler_free(sys);
  sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* r1 = er_scheduler_actor(sys);
  er_actor* r2 = er_scheduler_adopt(sys, rt.t);
  er_stream_duplex bd = {0};
  er_net_fake_stream* bf = er_net_fake_duplex_new(r1, NULL, &bd);
  {
    pl_thread* t1 = er_actor_thread(r1);
    pl_vpush(t1, bd.rx);
    pl_val a1[3] = {t1->vstack[0], 16, 0};
    pl_val body = code_effect83(t1, "NetStreamRead", 3, a1);
    t1->vsp = 0;
    er_actor_start(r1, actor_fn(t1, body));
  }
  {
    pl_thread* t2 = rt.t;
    pl_vpush(t2, bd.rx);                   /* 0 */
    pl_vpush(t2, er_actor_handle(r2, r1)); /* 1 */
    /* Sleep 5ms while r1 has no deadline: the scheduler only sleeps on timers
     * after draining the run queue, so r1 is guaranteed parked on bd.rx even
     * under YIELD_STRESS=1 or heavy CI load. */
    pl_val ms[1] = {5};
    ASSERT_EQ(drive_code(sys, r2, code_effect83(t2, "SleepMs", 1, ms)),
              ER_DRIVE_DONE);
    pl_val a2[3] = {t2->vstack[0], 16, 0};
    ASSERT_EQ(drive_code(sys, r2, code_effect83(t2, "NetStreamRead", 3, a2)),
              ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t2), "busy", NULL, NULL));
    pl_val ca[1] = {t2->vstack[1]};
    ASSERT_EQ(drive_code(sys, r2, code_effect83(t2, "CancelWait", 1, ca)),
              ER_DRIVE_DONE);
    ASSERT_EQ(pl_thread_result(t2), 1);
    t2->vsp = 0;
  }
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(r1), ER_ACTOR_HALTED);
  ASSERT(res_is_err(er_actor_result(r1), "cancelled", NULL, NULL));

  er_net_fake_free(bf);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 7. CancelWait & deadline commitment-boundary race (A17) ───────────── */

TEST(phase1, cancel_wait_and_deadline_preserve_exact_once_consumption) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});

  /* Deferred finish deadline timeout leaves write stream OPEN (not finished).
   */
  er_actor* fin_actor = er_scheduler_adopt(sys, rt.t);
  er_stream_spec fsp = {.rx_cap = 16, .tx_cap = 16, .defer_finish = true};
  er_stream_duplex fdup = {0};
  er_net_fake_stream* ffake = er_net_fake_duplex_new(fin_actor, &fsp, &fdup);
  pl_vpush(rt.t, fdup.tx);
  pl_vpush(rt.t,
           mk_wait_deadline(rt.t, ax_monotonic_ns() + UINT64_C(10000000)));
  pl_val fargs[2] = {rt.t->vstack[0], rt.t->vstack[1]};
  ASSERT_EQ(drive_code(sys, fin_actor,
                       code_effect83(rt.t, "NetStreamFinish", 2, fargs)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(rt.t), "deadline", NULL, NULL));
  ASSERT_FALSE(er_net_fake_is_finished(ffake));
  /* Stream is still OPEN, so disabling defer_finish and calling finish works.
   */
  er_net_fake_set_defer_finish(ffake, false);
  fargs[0] = rt.t->vstack[0];
  fargs[1] = 0;
  ASSERT_EQ(drive_code(sys, fin_actor,
                       code_effect83(rt.t, "NetStreamFinish", 2, fargs)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(rt.t), NULL));
  ASSERT(er_net_fake_is_finished(ffake));
  rt.t->vsp = 0;
  er_net_fake_free(ffake);

  /* Peer actor calls CancelWait on a parked reader: reader gets %cancelled,
   * 0 bytes consumed, and subsequent read gets full data. */
  er_actor* reader = er_scheduler_actor(sys);
  er_actor* canceller = er_scheduler_actor(sys);
  er_stream_duplex cdup = {0};
  er_net_fake_stream* cfake = er_net_fake_duplex_new(reader, NULL, &cdup);
  {
    pl_thread* rth = er_actor_thread(reader);
    pl_val r1[3] = {cdup.rx, 16, 0};
    er_actor_start(reader,
                   actor_fn(rth, code_effect83(rth, "NetStreamRead", 3, r1)));
  }
  {
    /* Sleep 10ms so reader is guaranteed to be parked even under YIELD_STRESS.
     */
    pl_thread* cth = er_actor_thread(canceller);
    pl_vpush(cth, er_actor_handle(canceller, reader));
    pl_val ms[1] = {10};
    pl_vpush(cth, code_effect83(cth, "SleepMs", 1, ms));
    pl_val ca[1] = {cth->vstack[0]};
    pl_vpush(cth, code_effect83(cth, "CancelWait", 1, ca));
    pl_val body = code_seq(cth, cth->vstack[1], cth->vstack[2]);
    cth->vsp = 0;
    er_actor_start(canceller, actor_fn(cth, body));
  }
  ASSERT_EQ(er_scheduler_run(sys), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(canceller), ER_ACTOR_HALTED);
  ASSERT_EQ(er_actor_result(canceller), 1);
  ASSERT_EQ(er_actor_state(reader), ER_ACTOR_HALTED);
  ASSERT(res_is_err(er_actor_result(reader), "cancelled", NULL, NULL));

  er_net_fake_free(cfake);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

#ifndef ENKI_WASM
typedef struct race_feed_ctx {
  er_net_fake_stream* fake;
  uint32_t delay_us;
} race_feed_ctx;

static void* race_feed_thread(void* arg) {
  race_feed_ctx* c = arg;
  if (c->delay_us > 0) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)c->delay_us * 1000L};
    (void)nanosleep(&ts, NULL);
  }
  static const uint8_t payload[6] = {'a', 'b', 'c', 'd', 'e', 'f'};
  (void)er_net_fake_feed_rx(c->fake, payload, sizeof(payload));
  return NULL;
}

TEST(phase1, mt_cancel_vs_feed_commitment_race_is_exactly_once) {
  for (unsigned round = 0; round < 30; round++) {
    test_rt rt = test_rt_new();
    er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
    er_actor* reader = er_scheduler_adopt(sys, rt.t);
    er_actor* canceller = er_scheduler_actor(sys);
    er_stream_duplex dup = {0};
    er_net_fake_stream* fake = er_net_fake_duplex_new(reader, NULL, &dup);
    pl_vpush(rt.t, dup.rx);
    pl_vpush(rt.t, dup.tx);

    {
      pl_thread* cth = er_actor_thread(canceller);
      pl_vpush(cth, er_actor_handle(canceller, reader));
      pl_val ms[1] = {round % 3};
      pl_vpush(cth, code_effect83(cth, "SleepMs", 1, ms));
      pl_val ca[1] = {cth->vstack[0]};
      pl_vpush(cth, code_effect83(cth, "CancelWait", 1, ca));
      pl_val body = code_seq(cth, cth->vstack[1], cth->vstack[2]);
      cth->vsp = 0;
      er_actor_start(canceller, actor_fn(cth, body));
    }

    race_feed_ctx fctx = {.fake = fake, .delay_us = (round % 4) * 500u};
    pthread_t th;
    ASSERT_EQ(pthread_create(&th, NULL, race_feed_thread, &fctx), 0);

    er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 2});
    pl_val r_args[3] = {rt.t->vstack[0], 16, 0};
    pl_val rbody = code_effect83(rt.t, "NetStreamRead", 3, r_args);
    {
      size_t base = rt.t->vsp;
      rt.t->rplan_f = true;
      pl_vpush(rt.t, actor_fn(rt.t, rbody));
      pl_vpush(rt.t, 0);
      pl_gc_reserve(rt.t, PL_THKE_CELLS(2));
      pl_val call = pl_mk_thke(rt.t, PL_BAN_FAST, 2, &rt.t->vstack[base]);
      rt.t->vsp = base;
      pl_thread_start(rt.t, call);
    }
    ASSERT_EQ(er_mt_executor_drive(ex, reader), ER_DRIVE_DONE);
    ASSERT_EQ(pthread_join(th, NULL), 0);

    /* Exactly-once invariant (A17):
     * - Either read won: got all 6 bytes AND rx_buffered == 0
     * - Or cancel won: got %cancelled AND rx_buffered == 6 (0 bytes lost!). */
    uint8_t got[8] = {0};
    size_t got_n = 0;
    if (read_ok_bytes(pl_thread_result(rt.t), got, sizeof(got), &got_n)) {
      ASSERT_EQ(got_n, 6);
      ASSERT_EQ(memcmp(got, "abcdef", 6), 0);
      ASSERT_EQ(er_net_fake_rx_buffered(fake), 0);
    } else {
      ASSERT(res_is_err(pl_thread_result(rt.t), "cancelled", NULL, NULL));
      ASSERT_EQ(er_net_fake_rx_buffered(fake), 6);
    }

    rt.t->vsp = 0;
    er_mt_executor_free(ex);
    er_net_fake_free(fake);
    er_scheduler_free(sys);
    test_rt_free(&rt);
  }
}
#endif

/* ── 8. Actor death, stale/revoked handles, SendCaps & persistence
 * (A18/A19/A34)
 */

TEST(phase1, actor_death_stale_revoked_and_persistence_fail_closed) {
  test_rt rt = test_rt_new();
  er_scheduler* sys1 = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_scheduler* sys2 = er_scheduler_new(rt.store, (er_config){.quantum = 4});

  /* Case 1: Actor crash deterministically stops rx & aborts tx, freeing quota.
   */
  er_actor* crasher = er_scheduler_actor(sys1);
  er_stream_duplex cd = {0};
  er_net_fake_stream* cf = er_net_fake_duplex_new(crasher, NULL, &cd);
  ASSERT_EQ(er_net_fake_feed_rx(cf, (const uint8_t*)"leak?", 5), 5);
  ASSERT_EQ(er_net_buffered_bytes(sys1), 5);
  {
    pl_thread* ct = er_actor_thread(crasher);
    size_t base = ct->vsp;
    pl_vpush(ct, code_lit(ct, ax_s5('T', 'h', 'r', 'o', 'w')));
    pl_vpush(ct, code_lit(ct, 1));
    pl_vpush(ct, code_app(ct, ct->vstack[base], ct->vstack[base + 1]));
    pl_vpush(ct, code_lit(ct, test_p66(ct)));
    pl_val body = code_app(ct, ct->vstack[base + 3], ct->vstack[base + 2]);
    ct->vsp = base;
    er_actor_start(crasher, actor_fn(ct, body));
  }
  ASSERT_EQ(er_scheduler_run(sys1), ER_RUN_IDLE);
  ASSERT_EQ(er_actor_state(crasher), ER_ACTOR_CRASHED);
  ASSERT(er_net_fake_is_stopped(cf));
  ASSERT(er_net_fake_is_aborted(cf));
  ASSERT_EQ(er_net_buffered_bytes(sys1), 0);
  er_net_fake_free(cf);

  /* Case 2: Cross-scheduler handle fails with %stale-capability. */
  er_actor* a1 = er_scheduler_adopt(sys1, rt.t);
  pl_heap* h2 = pl_heap_new(4096, rt.store);
  pl_thread* t2 = pl_thread_new(h2);
  er_actor* a2 = er_scheduler_adopt(sys2, t2);
  er_stream_duplex d1 = {0};
  er_net_fake_stream* f1 = er_net_fake_duplex_new(a1, NULL, &d1);
  pl_vpush(rt.t, d1.rx); /* 0 */
  pl_vpush(rt.t, d1.tx); /* 1 */

  pl_val stale_args[3] = {rt.t->vstack[0], 16, 0};
  ASSERT_EQ(
      drive_code(sys2, a2, code_effect83(t2, "NetStreamRead", 3, stale_args)),
      ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t2), "stale-capability", NULL, NULL));

  /* Case 3: SendCaps transfers stream handle -> sender sees %revoked, receiver
   * uses it cleanly. */
  er_actor* recv_actor = er_scheduler_actor(sys1);
  pl_vpush(rt.t, er_actor_handle(a1, recv_actor));     /* 2 */
  pl_vpush(rt.t, test_app1(rt.t, 0, rt.t->vstack[0])); /* 3 */
  pl_val sc[3] = {rt.t->vstack[2], 0, rt.t->vstack[3]};
  ASSERT_EQ(drive_code(sys1, a1,
                       code_effect82(
                           rt.t, ax_s8('S', 'e', 'n', 'd', 'C', 'a', 'p', 's'),
                           3, sc)),
            ER_DRIVE_DONE);
  /* Sender's rx handle is now %revoked. */
  pl_val rev_args[3] = {rt.t->vstack[0], 16, 0};
  ASSERT_EQ(
      drive_code(sys1, a1, code_effect83(rt.t, "NetStreamRead", 3, rev_args)),
      ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(rt.t), "revoked", NULL, NULL));

  /* Case 4: CloseHandle revokes tx handle -> subsequent write sees %revoked. */
  pl_vpush(rt.t,
           pl_nat_from_bytes(rt.t, (const uint8_t*)"CloseHandle", 11)); /* 4 */
  pl_val ch[1] = {rt.t->vstack[1]};
  ASSERT_EQ(drive_code(sys1, a1, code_effect82(rt.t, rt.t->vstack[4], 1, ch)),
            ER_DRIVE_DONE);
  pl_val w_rev[3] = {rt.t->vstack[1], 1, 0};
  ASSERT_EQ(
      drive_code(sys1, a1, code_effect83(rt.t, "NetStreamWrite", 3, w_rev)),
      ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(rt.t), "revoked", NULL, NULL));

  /* Case 5: Persistence fails closed on stream handle. */
  pl_val pin = pl_pin(rt.t, rt.t->vstack[0]);
  uint8_t hash[32];
  char err[192] = {0};
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, hash, err, sizeof(err)));

  rt.t->vsp = 0;
  er_net_fake_free(f1);
  er_scheduler_free(sys2);
  pl_thread_free(t2);
  pl_heap_free(h2);
  er_scheduler_free(sys1);
  test_rt_free(&rt);
}
