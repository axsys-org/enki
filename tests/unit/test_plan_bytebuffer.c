#include "test.h"
#include "test_plan.h"
#include "plan/bytebuffer.h"
#include "enki/actor.h"
#include "../../pkg/plan/src/internal.h"
#include <stdarg.h>
#ifndef ENKI_WASM
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>
#endif

static pl_val field(pl_val v, size_t i) {
  ASSERT_EQ(pl_tag(v), PL_TAG_APP);
  ASSERT(i < pl_app_n(pl_ptr(v)));
  return pl_app_args(pl_ptr(v))[i];
}
static pl_val nr(pl_thread* t, size_t n, ...) {
  size_t base = t->vsp;
  va_list ap;
  va_start(ap, n);
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, va_arg(ap, pl_val));
  va_end(ap);
  if (!n)
    return 0;
  pl_gc_reserve(t, PL_APP_CELLS(n));
  pl_val v = pl_mk_app_from(t, 0, (uint32_t)n, t->vstack + base);
  t->vsp = base;
  return v;
}
static pl_val bar(pl_thread* t, const void* p, size_t n) {
  uint8_t* b = malloc(n + 1);
  ASSERT_NOT_NULL(b);
  if (n)
    memcpy(b, p, n);
  b[n] = 1;
  pl_val v = pl_nat_from_bytes(t, b, n + 1);
  free(b);
  return v;
}
static size_t call_impl(test_rt* rt, const char* name, pl_val h, pl_val d) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, h);
  pl_vpush(t, d);
  pl_val result = pl_buffer_call(t, name, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, result);
  return base;
}
/* Evaluate and root the handle expression before building the data row. */
#define call(RT, NAME, HANDLES, DATA)                                          \
  __extension__({                                                              \
    test_rt* call_rt = (RT);                                                   \
    pl_thread* call_t = call_rt->t;                                            \
    size_t call_base = call_t->vsp;                                            \
    pl_vpush(call_t, (HANDLES));                                               \
    pl_val call_data = (DATA);                                                 \
    size_t call_result =                                                       \
        call_impl(call_rt, (NAME), call_t->vstack[call_base], call_data);      \
    pl_val call_value = call_t->vstack[call_result];                           \
    call_t->vsp = call_base;                                                   \
    pl_vpush(call_t, call_value);                                              \
    call_base;                                                                 \
  })
static pl_val out(test_rt* rt, size_t ix) {
  return field(rt->t->vstack[ix], 1);
}
static pl_val handle(test_rt* rt, size_t ix) {
  if (field(rt->t->vstack[ix], 0) != 0) {
    size_t n;
    char* s = pl_show(ax_allocator_system(), rt->t->vstack[ix], &n);
    fprintf(stderr, "native failure: %.*s\n", (int)n, s);
    free(s);
  }
  ASSERT_EQ(field(rt->t->vstack[ix], 0), 0);
  return field(field(rt->t->vstack[ix], 2), 0);
}
static void ok(test_rt* rt, size_t ix) {
  ASSERT_EQ(field(rt->t->vstack[ix], 0), 0);
}
static pl_val name(pl_thread* t, const char* s) {
  return pl_nat_from_bytes(t, (const uint8_t*)s, strlen(s));
}
static void failed(test_rt* rt, size_t ix, const char* code) {
  ASSERT_EQ(field(rt->t->vstack[ix], 0), 1);
  pl_val got = field(out(rt, ix), 1);
  ASSERT_EQ(pl_nat_byte_len(got), strlen(code));
  for (size_t i = 0; code[i]; i++)
    ASSERT_EQ(pl_nat_byte_at(got, i), (uint8_t)code[i]);
}
#define R(t, ...)                                                              \
  test_app(t, 0, sizeof((pl_val[]){__VA_ARGS__}) / sizeof(pl_val),             \
           (pl_val[]){__VA_ARGS__})
#define V(i)                     (t->vstack[i])
#define H(i)                     handle(&rt, i)
#define B(name, i, data)         call(&rt, name, R(t, H(i)), data)
#define OK(name, i, data)        ok(&rt, B(name, i, data))
#define BAD(name, i, data, code) failed(&rt, B(name, i, data), code)

TEST(bytebuffer, sizes_zeroing_bounds_and_alias_close) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferCreate", 0, R(t, 8));
  OK("BufferFill", b, R(t, 0, 8, 255));
  OK("BufferResize", b, R(t, 3));
  OK("BufferResize", b, R(t, 8));
  size_t snap = B("BufferReadBar", b, R(t, 0, 8));
  for (size_t i = 0; i < 8; i++)
    ASSERT_EQ(pl_nat_byte_at(out(&rt, snap), i), i < 3 ? 255 : 0);
  OK("BufferReserve", b, R(t, 1024));
  size_t info = B("BufferInfo", b, 0);
  ASSERT_EQ(field(out(&rt, info), 0), 8);
  ASSERT(field(out(&rt, info), 1) >= 1024);
  OK("BufferFill", b, R(t, 8, 0, 0));
  BAD("BufferFill", b, R(t, 9, 0, 0), "bounds");
  BAD("BufferFill", b, R(t, 0, 9, 0), "bounds");
  BAD("BufferFill", b, R(t, 0, 1, 256), "argument");
  OK("BufferClear", b, 0);
  OK("BufferResize", b, R(t, 8));
  ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 0, 4))), 0);
  size_t alias = t->vsp;
  pl_vpush(t, H(b));
  OK("BufferClose", b, 0);
  ok(&rt, call(&rt, "BufferClose", R(t, V(alias)), 0));
  failed(&rt, call(&rt, "BufferInfo", R(t, V(alias)), 0), "closed");
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 0);
  test_rt_free(&rt);
}
TEST(bytebuffer, bytes_uints_and_memmove) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferFromBar", 0, R(t, bar(t, "a\0bc\0", 5)));
  ok(&rt, call(&rt, "BufferCopy", R(t, H(b), H(b)), R(t, 0, 1, 4)));
  size_t snap = B("BufferReadBar", b, R(t, 0, 5));
  const uint8_t expected[] = {'a', 'a', 0, 'b', 'c', 1};
  for (size_t i = 0; i < sizeof(expected); i++)
    ASSERT_EQ(pl_nat_byte_at(out(&rt, snap), i), expected[i]);
  OK("BufferResize", b, R(t, 16));
  for (size_t width = 1; width <= 8; width *= 2) {
    size_t value = t->vsp;
    uint8_t raw[8];
    memset(raw, 255, sizeof(raw));
    pl_vpush(t, pl_nat_from_bytes(t, raw, width));
    OK("BufferWriteUint", b, R(t, 1, width, V(value)));
    ASSERT(
        pl_nat_eq(out(&rt, B("BufferReadUint", b, R(t, 1, width))), V(value)));
  }
  BAD("BufferWriteUint", b, R(t, 0, 1, 256), "argument");
  BAD("BufferReadUint", b, R(t, 0, 3), "argument");
  BAD("BufferWriteBar", b, R(t, 0, 0, 0, 0), "argument");
  BAD("BufferWriteBar", b, R(t, 0, 2, 0, 0), "argument");
  OK("BufferWriteBar", b, R(t, 16, 1, 0, 0));
  OK("BufferClose", b, 0);
  test_rt_free(&rt);
}
TEST(bytebuffer, limits_ownership_replay_and_finalization) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  ASSERT(pl_buffer_set_limits(t, 32, 48));
  size_t b = call(&rt, "BufferCreate", 0, R(t, 32));
  failed(&rt, call(&rt, "BufferCreate", 0, R(t, 17)), "limit");
  BAD("BufferReserve", b, R(t, 33), "limit");
  ASSERT_EQ(field(out(&rt, B("BufferInfo", b, 0)), 0), 32);
  pl_thread* other = pl_thread_new(rt.heap);
  size_t roots = t->vsp;
  pl_vpush(t, R(t, H(b)));
  pl_val failure = pl_buffer_call(other, "BufferInfo", V(roots), 0);
  ASSERT_EQ(field(failure, 0), 1);
  pl_thread_free(other);
  t->rplan_no_resources = true;
  BAD("BufferClear", b, 0, "unavailable");
  t->rplan_no_resources = false;
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(field(out(&rt, B("BufferInfo", b, 0)), 0), 32);
  t->vsp = 0;
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 0);
  test_rt_free(&rt);
}
TEST(bytebuffer, pack_is_atomic_and_preserves_padding) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferCreate", 0, R(t, 16));
  OK("BufferFill", b, R(t, 0, 16, 170));
  size_t type = t->vsp;
  pl_vpush(t, name(t, "u32le"));
  size_t f = t->vsp;
  pl_vpush(t, R(t, 0, V(type)));
  size_t fields = t->vsp;
  pl_vpush(t, R(t, V(f)));
  size_t r = t->vsp;
  pl_vpush(t, R(t, 42));
  size_t badrow = t->vsp;
  pl_vpush(t, R(t, 0x100000000ULL));
  size_t rows = t->vsp;
  pl_vpush(t, R(t, V(r), V(badrow)));
  BAD("BufferPack", b, R(t, 0, 8, V(fields), V(rows)), "argument");
  ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 0, 4))), 0xaaaaaaaaULL);
  V(rows) = R(t, V(r), V(r));
  OK("BufferPack", b, R(t, 0, 8, V(fields), V(rows)));
  ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 0, 4))), 42);
  ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 8, 4))), 42);
  ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 4, 4))), 0xaaaaaaaaULL);
  OK("BufferPack", b, R(t, 16, 8, V(fields), 0));
  size_t duplicate = t->vsp;
  pl_vpush(t, R(t, V(f), V(f)));
  BAD("BufferPack", b, R(t, 0, 8, V(duplicate), 0), "argument");
  test_rt_free(&rt);
}
static pl_val power(pl_thread* t, size_t bit) {
  uint8_t bytes[40] = {0};
  ASSERT_LT(bit, 320);
  bytes[bit / 8] = (uint8_t)(1u << (bit % 8));
  return pl_nat_from_bytes(t, bytes, bit / 8 + 1);
}
TEST(bytebuffer, exact_float_rounding_and_subnormals) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferCreate", 0, R(t, 4));
  size_t type = t->vsp;
  pl_vpush(t, name(t, "f32le"));
  size_t field_slot = t->vsp;
  pl_vpush(t, R(t, 0, V(type)));
  size_t fields = t->vsp;
  pl_vpush(t, R(t, V(field_slot)));
  struct {
    uint64_t sign, n, d;
    int ns, ds;
    uint32_t bits;
    const char* error;
  } cases[] = {
      {0, 1, 1, 0, 0, 0x3f800000, NULL},
      {1, 3, 2, 0, 0, 0xbfc00000, NULL},
      {0, 16777217, 16777216, 0, 0, 0x3f800000, NULL},
      {0, 16777219, 16777216, 0, 0, 0x3f800002, NULL},
      {0, 33554431, 16777216, 0, 0, 0x40000000, NULL},
      {0, 1, 0, 0, 149, 1, NULL},
      {0, 1, 0, 0, 150, 0, NULL},
      {1, 1, 0, 0, 151, 0x80000000, NULL},
      {0, 3, 0, 0, 150, 2, NULL},
      {0, 16777215, 0, 0, 150, 0x800000, NULL},
      {1, 0, 1, 0, 0, 0, NULL},
      {0, 0, 1, 128, 0, 0, "float-overflow"},
      {0, 1, 0, 0, 0, 0, "argument"},
      {0, 0, 0, 200, 200, 0x3f800000, NULL},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
    size_t base = t->vsp;
    pl_vpush(t, cases[i].ns ? power(t, (size_t)cases[i].ns) : cases[i].n);
    pl_vpush(t, cases[i].ds ? power(t, (size_t)cases[i].ds) : cases[i].d);
    pl_vpush(t, R(t, cases[i].sign, V(base), V(base + 1)));
    pl_vpush(t, R(t, V(base + 2)));
    pl_vpush(t, R(t, V(base + 3)));
    size_t result = B("BufferPack", b, R(t, 0, 4, V(fields), V(base + 4)));
    if (cases[i].error)
      failed(&rt, result, cases[i].error);
    else {
      ok(&rt, result);
      ASSERT_EQ(out(&rt, B("BufferReadUint", b, R(t, 0, 4))), cases[i].bits);
    }
    t->vsp = base;
  }
  test_rt_free(&rt);
}
static pl_val make_call(test_rt* rt, const char* name, pl_val h, pl_val d,
                        bool known) {
  pl_thread* t = rt->t;
  size_t b = t->vsp;
  pl_vpush(t, h);
  pl_vpush(t, d);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)name, strlen(name)));
  if (known) {
    int ix = pl_op_lookup(83, t->vstack[b + 2], 2);
    ASSERT(ix >= 0);
    pl_val a[3] = {(pl_val)ix, t->vstack[b], t->vstack[b + 1]};
    for (size_t i = 0; i < 3; i++)
      pl_vpush(t, a[i]);
    pl_gc_reserve(t, PL_THKE_CELLS(3));
    pl_val v = pl_mk_thke(t, PL_BAN_PRIM_KNOWN, 3, t->vstack + b + 3);
    t->vsp = b;
    return v;
  }
  pl_val a[2] = {t->vstack[b], t->vstack[b + 1]};
  pl_vpush(t, test_app(t, t->vstack[b + 2], 2, a));
  pl_vpush(t, pl_pin(t, 83));
  pl_vpush(t, t->vstack[b + 3]);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val v = pl_mk_thke(t, PL_BAN_SLOW, 2, t->vstack + b + 4);
  t->vsp = b;
  return v;
}
TEST(bytebuffer, descriptors_and_evaluator_calls) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
#define BB_OP(n)                                                               \
  {                                                                            \
    int ix = pl_op_lookup(83, name(t, n), 2);                                  \
    ASSERT(ix >= 0);                                                           \
    ASSERT(pl_ops[ix].host_effect);                                            \
    ASSERT_FALSE(pl_ops[ix].coord);                                            \
    ASSERT_EQ(pl_ops[ix].caps_mask, 1);                                        \
    ASSERT_EQ(pl_ops[ix].deep_mask, 2);                                        \
  }
#include "plan/bytebuffer_ops.def"
#undef BB_OP
  ASSERT(pl_op_lookup(83, name(t, "TryRecv"), 1) >= 0);
  ASSERT(pl_op_lookup(83, name(t, "TryTimed"), 3) >= 0);
  for (unsigned known = 0; known < 2; known++) {
    pl_val expr = make_call(&rt, "BufferCreate", 0, R(t, 16), known != 0);
    pl_thread_start(t, expr);
    pl_run_status status;
    while ((status = pl_thread_run(t, 100)) == PL_RUN_YIELDED) {
    }
    ASSERT_EQ(status, PL_RUN_DONE);
    ASSERT_EQ(field(pl_thread_result(t), 0), 0);
    ASSERT(pl_is_wormhole(field(field(pl_thread_result(t), 2), 0)));
  }
  test_rt_free(&rt);
}

TEST(bytebuffer, pack_primitives_atomicity_and_bar_limit) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferCreate", 0, R(t, 16));
  OK("BufferFill", b, R(t, 0, 16, 0xAB));

  /* Helper to build a minimal valid scalar [0, num, den]. */
  pl_val s0 = R(t, 0, 0, 1);
  pl_vpush(t, s0);
  pl_val s1 = R(t, 0, 1, 1);
  pl_vpush(t, s1);
  size_t s0_slot = t->vsp - 2, s1_slot = t->vsp - 1;
  pl_val mat = R(t, V(s1_slot), V(s0_slot), V(s0_slot), V(s1_slot), V(s0_slot),
                 V(s0_slot));
  pl_vpush(t, mat);
  size_t mat_slot = t->vsp - 1;
  pl_val box4 = R(t, V(s0_slot), V(s0_slot), V(s1_slot), V(s1_slot));
  pl_vpush(t, box4);
  size_t box_slot = t->vsp - 1;
  /* A primitive with mode=3 (no inline blob), 10 fields:
   * [mode, mat, bds, col, blob, p5, p6, clips, pw, ph]. */
  pl_val good_pr =
      R(t, 3, V(mat_slot), V(box_slot), V(box_slot), 1, 0, 0, 0, 10, 20);
  pl_vpush(t, good_pr);
  size_t good_slot = t->vsp - 1;
  /* Second primitive has an invalid scalar (zero denominator) in Pass 2. */
  pl_val bad_s = R(t, 0, 1, 0);
  pl_vpush(t, bad_s);
  size_t bad_s_slot = t->vsp - 1;
  pl_val bad_bds = R(t, V(bad_s_slot), V(s0_slot), V(s1_slot), V(s1_slot));
  pl_vpush(t, bad_bds);
  size_t bad_bds_slot = t->vsp - 1;
  pl_val bad_pr =
      R(t, 3, V(mat_slot), V(bad_bds_slot), V(box_slot), 1, 0, 0, 0, 10, 20);
  pl_vpush(t, bad_pr);
  size_t bad_slot = t->vsp - 1;

  /* Pass 2 failure must leave buffer length (16) and bytes (0xAB) unchanged. */
  BAD("BufferPackPrimitives", b, R(t, 0, R(t, V(good_slot), V(bad_slot)), 0),
      "argument");
  size_t info = B("BufferInfo", b, 0);
  ASSERT_EQ(field(out(&rt, info), 0), 16u);
  size_t rd = B("BufferReadUint", b, R(t, 0, 1));
  ASSERT_EQ(out(&rt, rd), 0xABu);

  /* Reject mode > UINT32_MAX instead of silently truncating. */
  pl_val big_mode = R(t, (pl_val)(UINT64_C(1) << 33), V(mat_slot), V(box_slot),
                      V(box_slot), 1, 0, 0, 0, 10, 20);
  pl_vpush(t, big_mode);
  size_t big_mode_slot = t->vsp - 1;
  BAD("BufferPackPrimitives", b, R(t, 0, R(t, V(big_mode_slot)), 0),
      "argument");

  /* Successful pack extends length atomically and writes expected header. */
  size_t packed = B("BufferPackPrimitives", b, R(t, 16, R(t, V(good_slot)), 0));
  ASSERT_EQ(field(out(&rt, packed), 0), 144u);
  size_t rd_mode = B("BufferReadUint", b, R(t, 16 + 116, 4));
  ASSERT_EQ(out(&rt, rd_mode), 3u);
  size_t rd_pw = B("BufferReadUint", b, R(t, 16 + 120, 4));
  ASSERT_EQ(out(&rt, rd_pw), 10u);

  /* BufferReadBar > BB_BAR_LIMIT (8,388,599 bytes) must return "limit", never
   * abort inside pl_mk_nat_limbs. */
  OK("BufferResize", b, R(t, 8400000));
  BAD("BufferReadBar", b, R(t, 0, 8400000), "limit");

  test_rt_free(&rt);
}

#ifndef ENKI_WASM
typedef struct {
  pl_thread* t;
  pl_val handle, handles, reply;
  atomic_bool borrowed, closing;
  bool valid;
} borrow_race;
static void* hold_bytes(void* arg) {
  borrow_race* race = arg;
  const uint8_t* bytes = NULL;
  const char* err = pl_buffer_borrow(race->t, race->handle, 0, 16, &bytes);
  atomic_store(&race->borrowed, true);
  if (err)
    return NULL;
  while (!atomic_load(&race->closing))
    sched_yield();
  /* Give close a chance to race the borrowed access; it must block. */
  struct timespec delay = {0, 10000000};
  nanosleep(&delay, NULL);
  race->valid = bytes[0] == 42 && bytes[15] == 42;
  pl_buffer_release();
  return NULL;
}
static void* close_bytes(void* arg) {
  borrow_race* race = arg;
  atomic_store(&race->closing, true);
  race->reply = pl_buffer_call(race->t, "BufferClose", race->handles, 0);
  return NULL;
}
TEST(bytebuffer, close_waits_for_native_borrow) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t b = call(&rt, "BufferCreate", 0, R(t, 16));
  OK("BufferFill", b, R(t, 0, 16, 42));
  size_t row_slot = t->vsp;
  pl_vpush(t, R(t, H(b)));
  borrow_race race = {.t = t, .handle = H(b), .handles = V(row_slot)};
  pthread_t borrower, closer;
  ASSERT_EQ(pthread_create(&borrower, NULL, hold_bytes, &race), 0);
  while (!atomic_load(&race.borrowed))
    sched_yield();
  ASSERT_EQ(pthread_create(&closer, NULL, close_bytes, &race), 0);
  ASSERT_EQ(pthread_join(borrower, NULL), 0);
  ASSERT_EQ(pthread_join(closer, NULL), 0);
  ASSERT(race.valid);
  ASSERT_EQ(field(race.reply, 0), 0);
  BAD("BufferInfo", b, 0, "closed");
  test_rt_free(&rt);
}
#endif
