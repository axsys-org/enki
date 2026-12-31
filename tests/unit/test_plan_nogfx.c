#include "test.h"
#include "test_plan.h"
#include "plan/nogfx.h"
#include "plan/bytebuffer.h"
#include "enki/actor.h"
#include "../../pkg/plan/src/internal.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#ifdef PL_NOGFX
#include <SDL3/SDL.h>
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
  pl_val result =
      strncmp(name, "Buffer", 6) == 0
          ? pl_buffer_call(t, name, t->vstack[base], t->vstack[base + 1])
          : pl_nogfx_call(t, name, t->vstack[base], t->vstack[base + 1]);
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
static void cleanup(test_rt* rt) {
  pl_nogfx_shutdown(rt->t);
  rt->t->vsp = 0;
  pl_gc_collect_now(rt->t);
  pl_store_gc_collect(rt->store);
  pl_store_gc_wait(rt->store);
  pl_nogfx_poll();
  test_rt_free(rt);
  pl_nogfx_poll();
}
TEST(nogfx, catalog_lookup_preserves_mesa) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
#define NG_OP(name, coordination)                                              \
  {                                                                            \
    pl_val n = pl_nat_from_bytes(t, (const uint8_t*)name, strlen(name));       \
    int ix = pl_op_lookup(83, n, 2);                                           \
    ASSERT(ix >= 0);                                                           \
    ASSERT_EQ(pl_ops[ix].coord, coordination);                                 \
    ASSERT_EQ(pl_ops[ix].caps_mask, 1);                                        \
    ASSERT_EQ(pl_ops[ix].deep_mask, 2);                                        \
    size_t r = call(&rt, name, 0, 42);                                         \
    ASSERT_EQ(field(t->vstack[r], 0), 1);                                      \
    t->vsp = 0;                                                                \
  }
#include "../../pkg/nogfx/include/ops.def"
#include "../../pkg/nogfx/include/buffer_ops.def"
#undef NG_OP
#define MESA_OP(name)                                                          \
  {                                                                            \
    pl_val n = pl_nat_from_bytes(t, (const uint8_t*)name, strlen(name));       \
    int ix = pl_op_lookup(83, n, 2);                                           \
    ASSERT(ix >= 0);                                                           \
    ASSERT(pl_ops[ix].body == pl_op83_mesa);                                   \
  }
#include "../../pkg/mesa/include/ops.def"
#undef MESA_OP
  cleanup(&rt);
}
#ifdef PL_NOGFX
TEST(nogfx, defaults_handles_gc_and_replay) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t desc = call(&rt, "GfxDefaultTextureDesc", 0, 0);
  ok(&rt, desc);
  ASSERT_EQ(field(out(&rt, desc), 0), 1);
  size_t context = call(&rt, "FontCreate", 0, 0);
  pl_val h = handle(&rt, context);
  ASSERT(pl_is_nogfx_handle(h));
  size_t name = call(&rt, "FontBuildId", nr(t, 1, h), 0);
  ok(&rt, name);
  ASSERT(pl_nat_byte_len(out(&rt, name)) > 10);
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(handle(&rt, context), h);
  t->rplan_no_resources = true;
  size_t denied = call(&rt, "FontBuildId", nr(t, 1, h), 0);
  ASSERT_EQ(field(t->vstack[denied], 0), 1);
  t->rplan_no_resources = false;
  size_t closed = call(&rt, "FontDestroy", nr(t, 1, h), 0);
  ok(&rt, closed);
  size_t invalid = call(&rt, "FontBuildId", nr(t, 1, h), 0);
  ASSERT_EQ(field(t->vstack[invalid], 0), 1);
  cleanup(&rt);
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
TEST(nogfx, executor_services_known_and_interpreted_input) {
  for (unsigned mt = 0; mt < 2; mt++)
    for (unsigned known = 0; known < 2; known++) {
      test_rt rt = test_rt_new();
      pl_thread* t = rt.t;
      t->rplan_f = true;
      er_scheduler* sys =
          er_scheduler_new(rt.store, (er_config){.quantum = 32});
      er_actor* actor = er_scheduler_adopt(sys, t);
      er_mt_executor* ex =
          mt ? er_mt_executor_new(sys, (er_mt_config){.workers = 2}) : NULL;
      pl_vpush(t, nr(t, 1, (pl_val)0));
      pl_vpush(t,
               make_call(&rt, "InputSdlCreate", 0, t->vstack[0], known != 0));
      pl_thread_start_host(t, t->vstack[1]);
      er_drive_status result =
          mt ? er_mt_executor_drive(ex, actor) : er_scheduler_drive(sys, actor);
      ASSERT_EQ(result, ER_DRIVE_DONE, "%s", t->exn_msg);
      pl_vpush(t, pl_thread_result(t));
      pl_val host = handle(&rt, 2);
      size_t poll = call(&rt, "InputPoll", nr(t, 1, host), 0);
      ok(&rt, poll);
      pl_val batch = field(out(&rt, poll), 0);
      size_t consume =
          call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, batch, (pl_val)0));
      ok(&rt, consume);
      size_t stale =
          call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, batch, (pl_val)0));
      ASSERT_EQ(field(t->vstack[stale], 0), 1);
      er_mt_executor_free(ex);
      er_scheduler_free(sys);
      cleanup(&rt);
    }
}
/* These actors execute their calls on worker threads; SDL creation must still
 * be serviced by the executor's UI-owner controller. */
TEST(nogfx, worker_requests_are_serviced_on_controller) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 2});
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 4});
  enum { COUNT = 16 };
  er_actor* actors[COUNT];
  for (size_t i = 0; i < COUNT; i++) {
    actors[i] = er_scheduler_actor(sys);
    pl_thread* t = er_actor_thread(actors[i]);
    size_t base = t->vsp;
    bool text = i % 2 != 0;
    pl_vpush(
        t, text ? nr(t, 4, (pl_val)0x161, (pl_val)0x16e65, (pl_val)0, (pl_val)0)
                : nr(t, 1, (pl_val)0));
    const char* operation = text ? "TextAnalyze" : "InputSdlCreate";
    pl_vpush(
        t, pl_nat_from_bytes(t, (const uint8_t*)operation, strlen(operation)));
    pl_val args[] = {0, t->vstack[base]};
    pl_vpush(t, test_app(t, t->vstack[base + 1], 2, args));
    pl_vpush(t, test_app1(t, 0, t->vstack[base + 2]));
    pl_vpush(t, pl_pin(t, 83));
    pl_vpush(t, test_app1(t, 0, t->vstack[base + 4]));
    pl_vpush(t, test_app2(t, 0, t->vstack[base + 5], t->vstack[base + 3]));
    /* Return only status: actor completion normalizes its result, which must
     * not contain a native capability. The session owns the created host. */
    pl_vpush(t, test_app1(t, 0, ax_s3('I', 'x', '0')));
    pl_vpush(t, test_app2(t, 0, t->vstack[base + 7], t->vstack[base + 6]));
    pl_vpush(t, test_p66(t));
    pl_vpush(t, test_app1(t, 0, t->vstack[base + 9]));
    pl_vpush(t, test_app2(t, 0, t->vstack[base + 10], t->vstack[base + 8]));
    pl_vpush(t, test_law(t, 1, 0, t->vstack[base + 11]));
    pl_val fn = t->vstack[base + 12];
    t->vsp = base;
    er_actor_start(actors[i], fn);
  }
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  for (size_t i = 0; i < COUNT; i++) {
    ASSERT_EQ(er_actor_state(actors[i]), ER_ACTOR_HALTED);
    pl_val reply = er_actor_result(actors[i]);
    ASSERT_EQ(reply, 0);
  }
  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  cleanup(&rt);
}
TEST(nogfx, shape_and_export_font_result) {
  const char* path = getenv("ENKI_TEST_FONT");
  if (!path)
    SKIP_TEST("set ENKI_TEST_FONT for font integration");
  FILE* file = fopen(path, "rb");
  ASSERT_NOT_NULL(file);
  ASSERT_EQ(fseek(file, 0, SEEK_END), 0);
  long size = ftell(file);
  ASSERT(size > 0);
  rewind(file);
  uint8_t* bytes = malloc((size_t)size);
  ASSERT_NOT_NULL(bytes);
  ASSERT_EQ(fread(bytes, 1, (size_t)size, file), (size_t)size);
  fclose(file);
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t ctx = call(&rt, "FontCreate", 0, 0);
  pl_vpush(t, bar(t, bytes, (size_t)size));
  free(bytes);
  size_t face = call(&rt, "FontOpenFace", nr(t, 1, handle(&rt, ctx)),
                     nr(t, 2, t->vstack[1], (pl_val)0));
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t font = call(&rt, "FontOpenFont", nr(t, 1, handle(&rt, face)),
                     nr(t, 1, t->vstack[3]));
  pl_vpush(t, bar(t, "Hello", 5));
  pl_vpush(t, bar(t, "en", 2));
  pl_vpush(t, nr(t, 2, (pl_val)0, (pl_val)5));
  pl_vpush(t, nr(t, 9, (pl_val)1, t->vstack[5], t->vstack[7], (pl_val)1,
                 (pl_val)1281455214, t->vstack[6], (pl_val)0, (pl_val)3,
                 (pl_val)0));
  size_t shaped = call(&rt, "FontShape", nr(t, 1, handle(&rt, font)),
                       nr(t, 2, t->vstack[8], (pl_val)1));
  pl_val result = handle(&rt, shaped);
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  size_t exported = call(&rt, "FontResultExport", nr(t, 1, result), 0);
  ok(&rt, exported);
  pl_val run = out(&rt, exported);
  ASSERT_EQ(field(run, 0), 1);
  ASSERT_EQ(pl_app_n(pl_ptr(field(run, 1))), 5);
  size_t release = call(&rt, "FontRelease", nr(t, 1, result), 0);
  ok(&rt, release);
  size_t invalid = call(&rt, "FontResultExport", nr(t, 1, result), 0);
  ASSERT_EQ(field(t->vstack[invalid], 0), 1);
  cleanup(&rt);
}
#define BR(t, ...)                                                             \
  test_app(t, 0, sizeof((pl_val[]){__VA_ARGS__}) / sizeof(pl_val),             \
           (pl_val[]){__VA_ARGS__})
TEST(nogfx, buffer_uploads_relocations_and_atomic_failure) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t opt = t->vsp;
  pl_vpush(t, BR(t, 0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, BR(t, t->vstack[opt]));
  size_t heap =
      call(&rt, "GfxCreateGpuHeap", BR(t, handle(&rt, dev)), BR(t, 4096, 0));
  size_t cpu = call(&rt, "GfxGpuHeapCpuRange", BR(t, handle(&rt, heap)), 0);
  size_t gpu = call(&rt, "GfxGpuHeapRange", BR(t, handle(&rt, heap)), 0);
  size_t b = call(&rt, "BufferCreate", 0, BR(t, 64));
  ok(&rt, call(&rt, "BufferFill", BR(t, handle(&rt, b)), BR(t, 0, 64, 85)));
  ok(&rt, call(&rt, "GfxUploadBuffer", BR(t, handle(&rt, cpu), handle(&rt, b)),
               BR(t, 0, 8, 32)));
  size_t plain =
      call(&rt, "GfxReadback", BR(t, handle(&rt, cpu)), BR(t, 0, 32));
  ok(&rt, plain);
  for (size_t i = 0; i < 32; i++)
    ASSERT_EQ(pl_nat_byte_at(out(&rt, plain), i), 85);
  size_t patch = t->vsp;
  pl_vpush(t, BR(t, 0, 2));
  size_t patches = t->vsp;
  pl_vpush(t, BR(t, t->vstack[patch]));
  ok(&rt, call(&rt, "GfxUploadBufferRelocated",
               BR(t, handle(&rt, cpu), handle(&rt, b), handle(&rt, gpu)),
               BR(t, 0, 8, 32, t->vstack[patches])));
  size_t relocated =
      call(&rt, "GfxReadback", BR(t, handle(&rt, cpu)), BR(t, 0, 32));
  ok(&rt, relocated);
  ASSERT_FALSE(pl_nat_eq(out(&rt, plain), out(&rt, relocated)));
  size_t source =
      call(&rt, "BufferReadBar", BR(t, handle(&rt, b)), BR(t, 8, 32));
  ASSERT(pl_nat_eq(out(&rt, source), out(&rt, plain)));
  size_t bad = t->vsp;
  pl_vpush(t, BR(t, 32, 2));
  size_t bads = t->vsp;
  pl_vpush(t, BR(t, t->vstack[patch], t->vstack[bad]));
  size_t failed =
      call(&rt, "GfxUploadBufferRelocated",
           BR(t, handle(&rt, cpu), handle(&rt, b), handle(&rt, gpu)),
           BR(t, 0, 8, 32, t->vstack[bads]));
  ASSERT_EQ(field(t->vstack[failed], 0), 1);
  size_t unchanged =
      call(&rt, "GfxReadback", BR(t, handle(&rt, cpu)), BR(t, 0, 32));
  ASSERT(pl_nat_eq(out(&rt, unchanged), out(&rt, relocated)));
  size_t duplicate = t->vsp;
  pl_vpush(t, BR(t, t->vstack[patch], t->vstack[patch]));
  failed = call(&rt, "GfxUploadBufferRelocated",
                BR(t, handle(&rt, cpu), handle(&rt, b), handle(&rt, gpu)),
                BR(t, 0, 8, 32, t->vstack[duplicate]));
  ASSERT_EQ(field(t->vstack[failed], 0), 1);
  failed = call(&rt, "GfxUploadBuffer",
                BR(t, handle(&rt, cpu), handle(&rt, gpu)), BR(t, 0, 0, 32));
  ASSERT_EQ(field(t->vstack[failed], 0), 1);
  ok(&rt, call(&rt, "BufferClose", BR(t, handle(&rt, b)), 0));
  unchanged = call(&rt, "GfxReadback", BR(t, handle(&rt, cpu)), BR(t, 0, 32));
  ASSERT(pl_nat_eq(out(&rt, unchanged), out(&rt, relocated)));
  cleanup(&rt);
}
#undef BR
TEST(nogfx, gpu_copy_submission_and_lifetime) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[0]));
  size_t heap = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                     nr(t, 2, (pl_val)4096, (pl_val)0));
  size_t cpu = call(&rt, "GfxGpuHeapCpuRange", nr(t, 1, handle(&rt, heap)), 0);
  pl_vpush(t, bar(t, "hello\0", 6));
  size_t upload = call(&rt, "GfxUpload", nr(t, 1, handle(&rt, cpu)),
                       nr(t, 2, (pl_val)0, t->vstack[4]));
  ok(&rt, upload);
  size_t slice = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                      nr(t, 2, (pl_val)0, (pl_val)6));
  size_t read = call(&rt, "GfxReadback", nr(t, 1, handle(&rt, slice)),
                     nr(t, 2, (pl_val)0, (pl_val)6));
  ok(&rt, read);
  ASSERT_EQ(pl_nat_byte_len(out(&rt, read)), 7);
  size_t pool = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev)),
                     nr(t, 1, (pl_val)0));
  size_t cmd = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  size_t end = call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, cmd)), 0);
  ok(&rt, end);
  size_t sem = call(&rt, "GfxCreateTimelineSemaphore",
                    nr(t, 1, handle(&rt, dev)), nr(t, 1, (pl_val)0));
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)1));
  pl_vpush(t, nr(t, 1, t->vstack[12]));
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)2));
  pl_vpush(t, nr(t, 3, (pl_val)1, t->vstack[14], (pl_val)1));
  pl_vpush(t, nr(t, 4, (pl_val)1, t->vstack[13], (pl_val)0, t->vstack[15]));
  size_t submit =
      call(&rt, "GfxSubmit",
           nr(t, 3, handle(&rt, dev), handle(&rt, cmd), handle(&rt, sem)),
           nr(t, 2, t->vstack[16], (pl_val)0));
  ok(&rt, submit);
  pl_val result = 0;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  pl_vpush(t, nr(t, 1, (pl_val)1));
  for (size_t tries = 0; !pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[18],
                                           t->vstack[19], &result);
       tries++) {
    ASSERT(tries < 10000);
    usleep(1000);
    pl_nogfx_poll();
  }
  ASSERT_EQ(field(result, 0), 0);
  size_t reset =
      call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool)), 0);
  ok(&rt, reset);
  size_t stale = call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, cmd)), 0);
  ASSERT_EQ(field(t->vstack[stale], 0), 1);
  cleanup(&rt);
}
#endif
#ifdef PL_NOGFX
TEST(nogfx, gpu_copy_retains_closed_heap_until_completion) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[0]));
  size_t heap = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                     nr(t, 2, (pl_val)4096, (pl_val)0));
  size_t cpu = call(&rt, "GfxGpuHeapCpuRange", nr(t, 1, handle(&rt, heap)), 0);
  size_t src = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)0, (pl_val)8));
  size_t dst = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)128, (pl_val)8));
  size_t payload = t->vsp;
  pl_vpush(t, bar(t, "nogfx\0\0\0", 8));
  ok(&rt, call(&rt, "GfxUpload", nr(t, 1, handle(&rt, src)),
               nr(t, 2, (pl_val)0, t->vstack[payload])));
  size_t pool = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev)),
                     nr(t, 1, (pl_val)0));
  size_t cmd = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  ok(&rt,
     call(&rt, "GfxCopyMemory",
          nr(t, 3, handle(&rt, cmd), handle(&rt, src), handle(&rt, dst)), 0));
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, cmd)), 0));
  size_t sem = call(&rt, "GfxCreateTimelineSemaphore",
                    nr(t, 1, handle(&rt, dev)), nr(t, 1, (pl_val)0));
  size_t refs = t->vsp;
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)1));
  size_t commands = t->vsp;
  pl_vpush(t, nr(t, 1, t->vstack[refs]));
  size_t semaphore = t->vsp;
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)2));
  size_t point = t->vsp;
  pl_vpush(t, nr(t, 3, (pl_val)1, t->vstack[semaphore], (pl_val)1));
  size_t desc = t->vsp;
  pl_vpush(
      t, nr(t, 4, (pl_val)1, t->vstack[commands], (pl_val)0, t->vstack[point]));
  ok(&rt, call(&rt, "GfxSubmit",
               nr(t, 3, handle(&rt, dev), handle(&rt, cmd), handle(&rt, sem)),
               nr(t, 2, t->vstack[desc], (pl_val)0)));
  ok(&rt, call(&rt, "GfxDestroyGpuHeap", nr(t, 1, handle(&rt, heap)), 0));
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  size_t hs = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  size_t ds = t->vsp;
  pl_vpush(t, nr(t, 1, (pl_val)1));
  pl_val response = 0;
  for (size_t tries = 0; !pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[hs],
                                           t->vstack[ds], &response);
       tries++) {
    ASSERT(tries < 10000);
    usleep(1000);
    pl_nogfx_poll();
  }
  ASSERT_EQ(field(response, 0), 0);
  size_t read = call(&rt, "GfxReadback", nr(t, 1, handle(&rt, dst)),
                     nr(t, 2, (pl_val)0, (pl_val)8));
  ok(&rt, read);
  ASSERT_EQ(pl_nat_byte_len(out(&rt, read)), 9);
  for (size_t i = 0; i < 8; i++)
    ASSERT_EQ(pl_nat_byte_at(out(&rt, read), i), (uint8_t)"nogfx\0\0\0"[i]);
  cleanup(&rt);
}
#ifdef __APPLE__
TEST(nogfx, metal_heap_capacity_includes_closed_retained_heaps) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[0]));
  size_t heaps[64];
  for (size_t i = 0; i < 64; ++i) {
    heaps[i] = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                    nr(t, 2, (pl_val)256, (pl_val)0));
    ok(&rt, heaps[i]);
  }
  size_t range =
      call(&rt, "GfxGpuHeapRange", nr(t, 1, handle(&rt, heaps[0])), 0);
  ok(&rt, call(&rt, "GfxDestroyGpuHeap", nr(t, 1, handle(&rt, heaps[0])), 0));
  size_t overflow = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                         nr(t, 2, (pl_val)256, (pl_val)0));
  ASSERT_EQ(field(t->vstack[overflow], 0), 1);
  ok(&rt, call(&rt, "GfxRelease", nr(t, 1, handle(&rt, range)), 0));
  pl_nogfx_poll();
  size_t replacement = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                            nr(t, 2, (pl_val)256, (pl_val)0));
  ok(&rt, replacement);
  cleanup(&rt);
}
#endif

static uint64_t lane_b_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static size_t lane_b_submit_cmd(test_rt* rt, pl_val dev, pl_val cmd, pl_val sem,
                                uint64_t signal_val) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)1));
  pl_vpush(t, nr(t, 1, t->vstack[base]));
  pl_vpush(t, nr(t, 2, (pl_val)1, (pl_val)2));
  pl_vpush(t, nr(t, 3, (pl_val)1, t->vstack[base + 2], (pl_val)signal_val));
  pl_vpush(t, nr(t, 4, (pl_val)1, t->vstack[base + 1], (pl_val)0,
                 t->vstack[base + 3]));
  size_t sub = call(rt, "GfxSubmit", nr(t, 3, dev, cmd, sem),
                    nr(t, 2, t->vstack[base + 4], (pl_val)0));
  pl_val res = t->vstack[sub];
  t->vsp = base;
  pl_vpush(t, res);
  return base;
}

static void lane_b_wait_timeline_poll(test_rt* rt, pl_val sem, uint64_t val) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, nr(t, 1, sem));
  pl_vpush(t, nr(t, 1, (pl_val)val));
  pl_val response = 0;
  for (size_t tries = 0;
       !pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[base],
                         t->vstack[base + 1], &response);
       tries++) {
    ASSERT(tries < 10000);
    usleep(500);
    pl_nogfx_poll();
  }
  ASSERT_EQ(field(response, 0), 0);
  t->vsp = base;
}

static int lane_b_cmp_u64(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return (x > y) - (x < y);
}

TEST(nogfx, lane_b_pool_reset_stress_no_gc) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t dev_opt = t->vsp;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[dev_opt]));
  size_t pool = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev)),
                     nr(t, 1, (pl_val)0));
  size_t heap = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                     nr(t, 2, (pl_val)4096, (pl_val)0));
  size_t cpu = call(&rt, "GfxGpuHeapCpuRange", nr(t, 1, handle(&rt, heap)), 0);
  size_t src = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)0, (pl_val)16));
  size_t dst = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)64, (pl_val)16));
  size_t sem = call(&rt, "GfxCreateTimelineSemaphore",
                    nr(t, 1, handle(&rt, dev)), nr(t, 1, (pl_val)0));

  enum { N = 2000 };
  uint64_t reset_ns[N];
  size_t saved_old_cmd = 0;
  size_t loop_base = t->vsp;

  /* No GC calls anywhere in this loop: transient Commands must retire on reset.
   */
  for (uint64_t i = 1; i <= N; i++) {
    t->vsp = loop_base;
    size_t cmd = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
    if (i == 1) {
      /* Retain one stale handle across the entire run. */
      pl_val c0 = handle(&rt, cmd);
      t->vsp = loop_base;
      pl_vpush(t, c0);
      saved_old_cmd = loop_base;
      loop_base = t->vsp;
      cmd = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
      ok(&rt,
         call(&rt, "GfxEndCommands", nr(t, 1, t->vstack[saved_old_cmd]), 0));
    }
    ok(&rt,
       call(&rt, "GfxCopyMemory",
            nr(t, 3, handle(&rt, cmd), handle(&rt, src), handle(&rt, dst)), 0));
    ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, cmd)), 0));
    ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev), handle(&rt, cmd),
                              handle(&rt, sem), i));
    lane_b_wait_timeline_poll(&rt, handle(&rt, sem), i);

    uint64_t t0 = lane_b_now_ns();
    ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool)), 0));
    reset_ns[i - 1] = lane_b_now_ns() - t0;
    pl_nogfx_poll();
  }

  /* Verify retained pre-reset command handle still produces a stale-generation
   * error. */
  t->vsp = loop_base;
  size_t stale =
      call(&rt, "GfxEndCommands", nr(t, 1, t->vstack[saved_old_cmd]), 0);
  ASSERT_EQ(field(t->vstack[stale], 0), 1);

  /* Check late-quarter p95 < 0.5 ms (500,000 ns) even with 2,000 uncollected
   * cycles. */
  uint64_t late[500];
  memcpy(late, reset_ns + 1500, sizeof(late));
  qsort(late, 500, sizeof(uint64_t), lane_b_cmp_u64);
  uint64_t late_p50 = late[250];
  uint64_t late_p95 = late[475];
  uint64_t late_max = late[499];
  fprintf(stderr,
          "[lane_b_pool_reset_stress_no_gc] N=%d late_p50=%.3fms "
          "late_p95=%.3fms late_max=%.3fms\n",
          N, (double)late_p50 / 1e6, (double)late_p95 / 1e6,
          (double)late_max / 1e6);
  ASSERT(late_p95 < 500000ULL);

  uint64_t td0 = lane_b_now_ns();
  ok(&rt, call(&rt, "GfxDestroyCommandPool", nr(t, 1, handle(&rt, pool)), 0));
  uint64_t td_ns = lane_b_now_ns() - td0;
  fprintf(stderr, "[lane_b_pool_reset_stress_no_gc] destroy_pool=%.3fms\n",
          (double)td_ns / 1e6);
  ASSERT(td_ns < 5000000ULL);
  cleanup(&rt);
}

TEST(nogfx, lane_b_pool_reset_multi_device_inflight_and_unrelated) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t dev_opt = t->vsp;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev1 = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[dev_opt]));
  size_t dev2 = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[dev_opt]));

  size_t pool1a = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev1)),
                       nr(t, 1, (pl_val)0));
  size_t pool1b = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev1)),
                       nr(t, 1, (pl_val)0));
  size_t pool2 = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev2)),
                      nr(t, 1, (pl_val)0));

  /* Unrelated live resources: GpuHeap, TextureHeap, Texture, RenderView. */
  size_t heap1 = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev1)),
                      nr(t, 2, (pl_val)4096, (pl_val)0));
  size_t cpu1 =
      call(&rt, "GfxGpuHeapCpuRange", nr(t, 1, handle(&rt, heap1)), 0);
  size_t tex_desc = call(&rt, "GfxDefaultTextureDesc", 0, 0);
  ok(&rt, tex_desc);
  size_t sa = call(&rt, "GfxGetTextureSizeAlign", nr(t, 1, handle(&rt, dev1)),
                   nr(t, 1, out(&rt, tex_desc)));
  ok(&rt, sa);
  pl_val tex_size = field(out(&rt, sa), 0);
  size_t theap = call(&rt, "GfxCreateTextureHeap", nr(t, 1, handle(&rt, dev1)),
                      nr(t, 1, tex_size));
  size_t tex = call(&rt, "GfxCreateTexture",
                    nr(t, 2, handle(&rt, dev1), handle(&rt, theap)),
                    nr(t, 2, out(&rt, tex_desc), (pl_val)0));
  size_t rview_opt = t->vsp;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t rview = call(&rt, "GfxCreateRenderView", nr(t, 1, handle(&rt, tex)),
                      nr(t, 1, t->vstack[rview_opt]));
  ok(&rt, rview);

  size_t sem1 = call(&rt, "GfxCreateTimelineSemaphore",
                     nr(t, 1, handle(&rt, dev1)), nr(t, 1, (pl_val)0));
  size_t sem2 = call(&rt, "GfxCreateTimelineSemaphore",
                     nr(t, 1, handle(&rt, dev2)), nr(t, 1, (pl_val)0));

  /* Record on pool1a, pool1b, pool2. */
  size_t c1a = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool1a)), 0);
  size_t c1b = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool1b)), 0);
  size_t c2 = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool2)), 0);

  /* Failed submit of un-ended c1a must fail cleanly and leave pool1a
   * resettable. */
  size_t bad_sub = lane_b_submit_cmd(&rt, handle(&rt, dev1), handle(&rt, c1a),
                                     handle(&rt, sem1), 1);
  ASSERT_EQ(field(t->vstack[bad_sub], 0), 1);

  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c1a)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev1), handle(&rt, c1a),
                            handle(&rt, sem1), 1));
  lane_b_wait_timeline_poll(&rt, handle(&rt, sem1), 1);

  /* Resetting pool1a must invalidate c1a with "stale resource generation"
   * while leaving c1b, c2, heap1, tex, rview completely intact. */
  ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool1a)), 0));
  size_t stale = call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c1a)), 0);
  ASSERT_EQ(field(t->vstack[stale], 0), 1);
  pl_val err_msg = field(field(t->vstack[stale], 1), 2);
  ASSERT(pl_nat_byte_len(err_msg) >= 23);
  char msg_buf[64] = {0};
  size_t mlen = pl_nat_byte_len(err_msg);
  if (mlen > sizeof(msg_buf) - 1)
    mlen = sizeof(msg_buf) - 1;
  for (size_t i = 0; i < mlen; i++)
    msg_buf[i] = (char)pl_nat_byte_at(err_msg, i);
  ASSERT(strstr(msg_buf, "stale resource generation") != NULL);

  /* c1b and c2 must still end & submit cleanly! */
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c1b)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev1), handle(&rt, c1b),
                            handle(&rt, sem1), 2));
  lane_b_wait_timeline_poll(&rt, handle(&rt, sem1), 2);
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c2)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev2), handle(&rt, c2),
                            handle(&rt, sem2), 1));
  lane_b_wait_timeline_poll(&rt, handle(&rt, sem2), 1);

  /* Unrelated cpu1 heap range and rview still alive and valid. */
  size_t rd = call(&rt, "GfxReadback", nr(t, 1, handle(&rt, cpu1)),
                   nr(t, 2, (pl_val)0, (pl_val)8));
  ok(&rt, rd);
  ok(&rt, call(&rt, "GfxDestroyRenderView", nr(t, 1, handle(&rt, rview)), 0));

  /* Out-of-order release & delayed finalization: create 2 commands on pool1a,
   * reset pool1a without running GC, then create another and submit. */
  size_t c_early =
      call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool1a)), 0);
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c_early)), 0));
  size_t c_late =
      call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool1a)), 0);
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c_late)), 0));
  ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool1a)), 0));
  ASSERT_EQ(field(t->vstack[call(&rt, "GfxEndCommands",
                                 nr(t, 1, handle(&rt, c_early)), 0)],
                  0),
            1);
  ASSERT_EQ(field(t->vstack[call(&rt, "GfxEndCommands",
                                 nr(t, 1, handle(&rt, c_late)), 0)],
                  0),
            1);

  size_t c_after =
      call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool1a)), 0);
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c_after)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev1), handle(&rt, c_after),
                            handle(&rt, sem1), 3));
  lane_b_wait_timeline_poll(&rt, handle(&rt, sem1), 3);

  cleanup(&rt);
}

static pthread_mutex_t g_lb_wake_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_lb_wake_cv = PTHREAD_COND_INITIALIZER;
static _Atomic uint64_t g_lb_wake_count = 0;
static _Atomic uint64_t g_lb_wake_ts_ns = 0;

static void lane_b_wake_cb(void) {
  atomic_store_explicit(&g_lb_wake_ts_ns, lane_b_now_ns(),
                        memory_order_release);
  atomic_fetch_add_explicit(&g_lb_wake_count, 1, memory_order_acq_rel);
  pthread_mutex_lock(&g_lb_wake_mu);
  pthread_cond_broadcast(&g_lb_wake_cv);
  pthread_mutex_unlock(&g_lb_wake_mu);
}

static bool lane_b_wait_for_wake(uint64_t prev_count, uint64_t timeout_ms) {
  struct timespec abs_ts;
  clock_gettime(CLOCK_REALTIME, &abs_ts);
  abs_ts.tv_sec += (time_t)(timeout_ms / 1000);
  abs_ts.tv_nsec += (long)((timeout_ms % 1000) * 1000000ULL);
  if (abs_ts.tv_nsec >= 1000000000L) {
    abs_ts.tv_sec += 1;
    abs_ts.tv_nsec -= 1000000000L;
  }
  pthread_mutex_lock(&g_lb_wake_mu);
  while (atomic_load_explicit(&g_lb_wake_count, memory_order_acquire) ==
         prev_count) {
    if (pthread_cond_timedwait(&g_lb_wake_cv, &g_lb_wake_mu, &abs_ts) != 0)
      break;
  }
  pthread_mutex_unlock(&g_lb_wake_mu);
  return atomic_load_explicit(&g_lb_wake_count, memory_order_acquire) >
         prev_count;
}

TEST(nogfx, lane_b_gpu_wake_before_during_after_and_unsubmitted) {
  if (!getenv("ENKI_TEST_GPU"))
    SKIP_TEST("set ENKI_TEST_GPU=1 for hardware integration");
  atomic_store(&g_lb_wake_count, 0);
  pl_nogfx_set_wake_callback(lane_b_wake_cb);

  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t dev_opt = t->vsp;
  pl_vpush(t, nr(t, 1, (pl_val)0));
  size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[dev_opt]));
  size_t pool = call(&rt, "GfxCreateCommandPool", nr(t, 1, handle(&rt, dev)),
                     nr(t, 1, (pl_val)0));
  size_t heap = call(&rt, "GfxCreateGpuHeap", nr(t, 1, handle(&rt, dev)),
                     nr(t, 2, (pl_val)1024 * 1024, (pl_val)0));
  size_t cpu = call(&rt, "GfxGpuHeapCpuRange", nr(t, 1, handle(&rt, heap)), 0);
  size_t src = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)0, (pl_val)(256 * 1024)));
  size_t dst = call(&rt, "GfxRangeSlice", nr(t, 1, handle(&rt, cpu)),
                    nr(t, 2, (pl_val)(256 * 1024), (pl_val)(256 * 1024)));
  size_t sem = call(&rt, "GfxCreateTimelineSemaphore",
                    nr(t, 1, handle(&rt, dev)), nr(t, 1, (pl_val)0));

  /* 1. Completion BEFORE wait: submit, wait 15ms so GPU finishes, verify
   * immediate ready. */
  size_t c1 = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  ok(&rt,
     call(&rt, "GfxCopyMemory",
          nr(t, 3, handle(&rt, c1), handle(&rt, src), handle(&rt, dst)), 0));
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c1)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev), handle(&rt, c1),
                            handle(&rt, sem), 1));
  usleep(15000);
  pl_nogfx_poll();
  uint64_t wakes_before = atomic_load(&g_lb_wake_count);
  pl_val res = 0;
  size_t b = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  pl_vpush(t, nr(t, 1, (pl_val)1));
  ASSERT(pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b], t->vstack[b + 1],
                          &res));
  ASSERT_EQ(field(res, 0), 0);
  ASSERT_EQ(atomic_load(&g_lb_wake_count), wakes_before);
  t->vsp = b;
  ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool)), 0));

  /* 2. Completion DURING wait: submit heavy copies and wait purely via
   * event-driven wake! */
  size_t c2 = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  for (int k = 0; k < 64; k++) {
    ok(&rt,
       call(&rt, "GfxCopyMemory",
            nr(t, 3, handle(&rt, c2), handle(&rt, src), handle(&rt, dst)), 0));
  }
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c2)), 0));
  uint64_t prev_w = atomic_load(&g_lb_wake_count);
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev), handle(&rt, c2),
                            handle(&rt, sem), 2));
  b = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  pl_vpush(t, nr(t, 1, (pl_val)2));
  if (!pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b], t->vstack[b + 1],
                        &res)) {
    ASSERT(lane_b_wait_for_wake(prev_w, 2000));
    uint64_t wake_ts = atomic_load(&g_lb_wake_ts_ns);
    pl_nogfx_poll();
    ASSERT(pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b],
                            t->vstack[b + 1], &res));
    uint64_t resume_ns = lane_b_now_ns() - wake_ts;
    fprintf(stderr, "[lane_b_gpu_wake] event-driven wake-to-service=%.3fms\n",
            (double)resume_ns / 1e6);
  }
  ASSERT_EQ(field(res, 0), 0);
  t->vsp = b;
  ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool)), 0));

  /* 3. Unsubmitted wait (target=3) armed BEFORE submit, then promoted on
   * submit! */
  b = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  pl_vpush(t, nr(t, 1, (pl_val)3));
  ASSERT_FALSE(pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b],
                                t->vstack[b + 1], &res));
  prev_w = atomic_load(&g_lb_wake_count);
  size_t c3 = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  for (int k = 0; k < 32; k++) {
    ok(&rt,
       call(&rt, "GfxCopyMemory",
            nr(t, 3, handle(&rt, c3), handle(&rt, src), handle(&rt, dst)), 0));
  }
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c3)), 0));
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev), handle(&rt, c3),
                            handle(&rt, sem), 3));
  ASSERT(lane_b_wait_for_wake(prev_w, 2000));
  pl_nogfx_poll();
  ASSERT(pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b], t->vstack[b + 1],
                          &res));
  ASSERT_EQ(field(res, 0), 0);
  t->vsp = b;
  ok(&rt, call(&rt, "GfxResetCommandPool", nr(t, 1, handle(&rt, pool)), 0));

  /* 4. GfxWaitIdle wakes via callback when device is busy. */
  size_t c4 = call(&rt, "GfxBeginCommands", nr(t, 1, handle(&rt, pool)), 0);
  for (int k = 0; k < 64; k++) {
    ok(&rt,
       call(&rt, "GfxCopyMemory",
            nr(t, 3, handle(&rt, c4), handle(&rt, src), handle(&rt, dst)), 0));
  }
  ok(&rt, call(&rt, "GfxEndCommands", nr(t, 1, handle(&rt, c4)), 0));
  prev_w = atomic_load(&g_lb_wake_count);
  ok(&rt, lane_b_submit_cmd(&rt, handle(&rt, dev), handle(&rt, c4),
                            handle(&rt, sem), 4));
  b = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, dev)));
  if (!pl_nogfx_service(t, "GfxWaitIdle", t->vstack[b], 0, &res)) {
    ASSERT(lane_b_wait_for_wake(prev_w, 2000));
    pl_nogfx_poll();
    while (!pl_nogfx_service(t, "GfxWaitIdle", t->vstack[b], 0, &res)) {
      usleep(200);
      pl_nogfx_poll();
    }
  }
  ASSERT_EQ(field(res, 0), 0);
  t->vsp = b;

  /* 5. Teardown with a pending unsubmitted wait (target=999) must not hang! */
  b = t->vsp;
  pl_vpush(t, nr(t, 1, handle(&rt, sem)));
  pl_vpush(t, nr(t, 1, (pl_val)999));
  ASSERT_FALSE(pl_nogfx_service(t, "GfxWaitTimeline", t->vstack[b],
                                t->vstack[b + 1], &res));
  t->vsp = b;

  cleanup(&rt);
  pl_nogfx_set_wake_callback(NULL);
}

static void lane_b_feed_sdl(test_rt* rt, pl_val host, SDL_Event* ev) {
  pl_thread* t = rt->t;
  ASSERT_EQ(SDL_PeepEvents(ev, 1, SDL_ADDEVENT, 0, 0), 1);
  /* Drain until we feed our pushed event (SDL3 may return false once at an
   * SDL_EVENT_POLL_SENTINEL boundary before delivering newly-added events). */
  for (int guard = 0; guard < 128; guard++) {
    size_t b = t->vsp;
    size_t next = call(rt, "InputNextSdlEvent", nr(t, 1, host), 0);
    ok(rt, next);
    pl_val opt = out(rt, next);
    if (field(opt, 0) == 0) {
      t->vsp = b;
      if (SDL_HasEvent(ev->type))
        continue;
      break;
    }
    pl_val sev = field(field(t->vstack[next], 2), 0);
    size_t info = call(rt, "InputSdlEventInfo", nr(t, 1, sev), 0);
    ok(rt, info);
    uint64_t etype = (uint64_t)field(out(rt, info), 0);
    if (etype == (uint64_t)ev->type) {
      ok(rt, call(rt, "InputSdlFeed", nr(t, 2, host, sev), 0));
      t->vsp = b;
      return;
    }
    t->vsp = b;
  }
  ASSERT(false);
}

TEST(nogfx, lane_b_input_wait_no_batch_freeze_on_stall) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  /* Create manual InputHost (flags=0) and hidden window. */
  size_t host_c = call(&rt, "InputSdlCreate", 0, nr(t, 1, (pl_val)0));
  pl_val host = handle(&rt, host_c);
  size_t title = t->vsp;
  pl_vpush(t, bar(t, "lane_b_test", 11));
  size_t win_c = call(&rt, "InputOpenWindow", 0,
                      nr(t, 4, t->vstack[title], (pl_val)320, (pl_val)240,
                         (pl_val)SDL_WINDOW_HIDDEN));
  if (field(t->vstack[win_c], 0) != 0) {
    cleanup(&rt);
    SKIP_TEST("headless host without SDL video driver");
  }
  pl_val win = handle(&rt, win_c);
  size_t surf_c = call(&rt, "InputSdlAttach", nr(t, 2, host, win), 0);
  ok(&rt, surf_c);

  int win_count = 0;
  SDL_Window** wins = SDL_GetWindows(&win_count);
  ASSERT_NOT_NULL(wins);
  ASSERT(win_count >= 1);
  SDL_WindowID wid = SDL_GetWindowID(wins[win_count - 1]);
  SDL_free(wins);

  /* Drain any initial SDL window creation events and si_sdl_attach surface
   * events. */
  {
    SDL_Event dummy;
    while (SDL_PollEvent(&dummy)) {
    }
    size_t p0 = call(&rt, "InputPoll", nr(t, 1, host), 0);
    ok(&rt, p0);
    pl_val b0 = field(out(&rt, p0), 0);
    pl_val evs0 = field(out(&rt, p0), 1);
    size_t n0 = evs0 == 0 ? 0 : pl_app_n(pl_ptr(evs0));
    ok(&rt,
       call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, b0, (pl_val)n0)));
  }

  /* 1. Feed down + move_1. */
  SDL_Event e_down = {0};
  e_down.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
  e_down.button.windowID = wid;
  e_down.button.which = 1;
  e_down.button.button = SDL_BUTTON_LEFT;
  e_down.button.down = true;
  e_down.button.x = 100.0f;
  e_down.button.y = 100.0f;
  e_down.button.timestamp = 1000000;
  lane_b_feed_sdl(&rt, host, &e_down);

  SDL_Event e_m1 = {0};
  e_m1.type = SDL_EVENT_MOUSE_MOTION;
  e_m1.motion.windowID = wid;
  e_m1.motion.which = 1;
  e_m1.motion.x = 110.0f;
  e_m1.motion.y = 100.0f;
  e_m1.motion.timestamp = 2000000;
  lane_b_feed_sdl(&rt, host, &e_m1);

  /* 2. Call InputWait: must return ready AND must NOT freeze
   * si_host::batch_out! */
  pl_val wres = 0;
  size_t wb = t->vsp;
  pl_vpush(t, nr(t, 1, host));
  pl_vpush(t, nr(t, 1, (pl_val)50));
  ASSERT(pl_nogfx_service(t, "InputWait", t->vstack[wb], t->vstack[wb + 1],
                          &wres));
  ASSERT_EQ(field(wres, 0), 0);
  t->vsp = wb;

  /* 3. Simulate stall: feed move_2, button UP, and Escape BEFORE InputPoll! */
  SDL_Event e_m2 = {0};
  e_m2.type = SDL_EVENT_MOUSE_MOTION;
  e_m2.motion.windowID = wid;
  e_m2.motion.which = 1;
  e_m2.motion.x = 140.0f;
  e_m2.motion.y = 105.0f;
  e_m2.motion.timestamp = 3000000;
  lane_b_feed_sdl(&rt, host, &e_m2);

  SDL_Event e_up = {0};
  e_up.type = SDL_EVENT_MOUSE_BUTTON_UP;
  e_up.button.windowID = wid;
  e_up.button.which = 1;
  e_up.button.button = SDL_BUTTON_LEFT;
  e_up.button.down = false;
  e_up.button.x = 140.0f;
  e_up.button.y = 105.0f;
  e_up.button.timestamp = 4000000;
  lane_b_feed_sdl(&rt, host, &e_up);

  SDL_Event e_esc = {0};
  e_esc.type = SDL_EVENT_KEY_DOWN;
  e_esc.key.windowID = wid;
  e_esc.key.scancode = SDL_SCANCODE_ESCAPE;
  e_esc.key.key = SDLK_ESCAPE;
  e_esc.key.down = true;
  e_esc.key.timestamp = 5000000;
  lane_b_feed_sdl(&rt, host, &e_esc);

  /* 4. Single InputPoll MUST return ALL events including up and Escape (count
   * >= 4, counting move coalescing or 5 uncoalesced)! */
  size_t poll1 = call(&rt, "InputPoll", nr(t, 1, host), 0);
  ok(&rt, poll1);
  pl_val batch1 = field(out(&rt, poll1), 0);
  pl_val evs1 = field(out(&rt, poll1), 1);
  size_t n1 = pl_app_n(pl_ptr(evs1));
  fprintf(stderr,
          "[lane_b_input_wait] single InputPoll after InputWait+stall returned "
          "%zu events\n",
          n1);
  /* Without Fix 3A, InputWait froze batch_out=true at [down, move_1] (n1 == 2),
   * trapping move_2, up, and Escape! With Fix 3A, all 5 arrive in one batch. */
  ASSERT(n1 >= 4);
  /* Verify strict monotonic seq, and that last event is key (kind 2) and
   * second-to-last is pointer UP (kind 1, payload phase 5)! */
  for (size_t i = 1; i < n1; i++) {
    ASSERT((uint64_t)field(field(evs1, i), 3) >
           (uint64_t)field(field(evs1, i - 1), 3));
  }
  pl_val last_ev = field(evs1, n1 - 1);
  pl_val prev_ev = field(evs1, n1 - 2);
  ASSERT_EQ(field(last_ev, 4), 2);           /* SI_EV_KEY */
  ASSERT_EQ(field(prev_ev, 4), 1);           /* SI_EV_POINTER */
  ASSERT_EQ(field(field(prev_ev, 5), 3), 5); /* SI_UP */

  /* 5. Partial consume of 2 events -> InputWait must stay immediately ready and
   *    preserve remaining events in strict order. */
  ok(&rt,
     call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, batch1, (pl_val)2)));
  wb = t->vsp;
  pl_vpush(t, nr(t, 1, host));
  pl_vpush(t, nr(t, 1, (pl_val)50));
  ASSERT(pl_nogfx_service(t, "InputWait", t->vstack[wb], t->vstack[wb + 1],
                          &wres));
  ASSERT_EQ(field(wres, 0), 0);
  t->vsp = wb;

  size_t poll2 = call(&rt, "InputPoll", nr(t, 1, host), 0);
  ok(&rt, poll2);
  pl_val batch2 = field(out(&rt, poll2), 0);
  pl_val evs2 = field(out(&rt, poll2), 1);
  size_t n2 = pl_app_n(pl_ptr(evs2));
  ASSERT_EQ(n2, n1 - 2);
  ASSERT_EQ(field(field(evs2, n2 - 1), 4), 2);
  ASSERT_EQ(field(field(field(evs2, n2 - 2), 5), 3), 5);
  ok(&rt,
     call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, batch2, (pl_val)n2)));

  /* 6. Empty InputPoll (unconsumed, size=0) + new event -> InputWait must still
   * wake! */
  size_t poll_empty = call(&rt, "InputPoll", nr(t, 1, host), 0);
  ok(&rt, poll_empty);
  ASSERT_EQ(field(out(&rt, poll_empty), 1), 0);

  SDL_Event e_m3 = {0};
  e_m3.type = SDL_EVENT_MOUSE_MOTION;
  e_m3.motion.windowID = wid;
  e_m3.motion.which = 1;
  e_m3.motion.x = 150.0f;
  e_m3.motion.y = 110.0f;
  e_m3.motion.timestamp = 6000000;
  lane_b_feed_sdl(&rt, host, &e_m3);

  wb = t->vsp;
  pl_vpush(t, nr(t, 1, host));
  pl_vpush(t, nr(t, 1, (pl_val)50));
  ASSERT(pl_nogfx_service(t, "InputWait", t->vstack[wb], t->vstack[wb + 1],
                          &wres));
  ASSERT_EQ(field(wres, 0), 0);
  t->vsp = wb;

  size_t poll3 = call(&rt, "InputPoll", nr(t, 1, host), 0);
  ok(&rt, poll3);
  pl_val batch3 = field(out(&rt, poll3), 0);
  pl_val evs3 = field(out(&rt, poll3), 1);
  ASSERT_EQ(pl_app_n(pl_ptr(evs3)), 1);
  ok(&rt,
     call(&rt, "InputConsume", nr(t, 1, host), nr(t, 2, batch3, (pl_val)1)));

  cleanup(&rt);
}

TEST(nogfx, vulkan_abi_defaults_and_backend) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;

  size_t be = call(&rt, "GfxGetBackend", 0, 0);
  ok(&rt, be);
#if defined(__APPLE__)
  ASSERT_EQ(out(&rt, be), (pl_val)1);
#else
  ASSERT_EQ(out(&rt, be), (pl_val)0);
#endif

  /* Updated DeviceDesc: [1, window, swapchain_format, swapchain_color_space,
   * vsync, desired_swapchain_image_count, steam_overlay_compatibility,
   * desired_queue_count, desired_compute_queue_count, desired_copy_queue_count,
   * timestamp_query_count, allow_descriptor_buffer_fallback] -> 12 elements. */
  size_t dd = call(&rt, "GfxDefaultDeviceDesc", 0, 0);
  ok(&rt, dd);
  ASSERT_EQ(pl_app_n(pl_ptr(out(&rt, dd))), 12);
  ASSERT_EQ(field(out(&rt, dd), 0), 1);
  ASSERT_EQ(field(out(&rt, dd), 4), 1);  /* vsync default true */
  ASSERT_EQ(field(out(&rt, dd), 11), 0); /* allow_descriptor_buffer_fallback */

  /* Updated TextureDesc: 9 elements (version + 8 fields incl. srgb_views). */
  size_t td = call(&rt, "GfxDefaultTextureDesc", 0, 0);
  ok(&rt, td);
  ASSERT_EQ(pl_app_n(pl_ptr(out(&rt, td))), 9);
  ASSERT_EQ(field(out(&rt, td), 7), 0); /* srgb_views default false */

  /* Updated RenderViewDesc: 4 elements (version + format, mip_level, slice). */
  size_t rvd = call(&rt, "GfxDefaultRenderViewDesc", 0, 0);
  ok(&rt, rvd);
  ASSERT_EQ(pl_app_n(pl_ptr(out(&rt, rvd))), 4);

  /* New ops registered and reject malformed handle args cleanly. */
  size_t bad_vsync = call(&rt, "GfxSetSwapchainVsync", 0, nr(t, 1, (pl_val)1));
  ASSERT(field(t->vstack[bad_vsync], 0) != 0);
  size_t bad_pi = call(&rt, "GfxSetPresentInterval", 0, nr(t, 1, (pl_val)0));
  ASSERT(field(t->vstack[bad_pi], 0) != 0);

  if (getenv("ENKI_TEST_GPU")) {
    size_t opt = t->vsp;
    pl_vpush(t, nr(t, 1, (pl_val)0));
    size_t dev = call(&rt, "GfxCreateDevice", 0, nr(t, 1, t->vstack[opt]));
    ok(&rt, dev);
    size_t caps = call(&rt, "GfxGetDeviceCaps", nr(t, 1, handle(&rt, dev)), 0);
    ok(&rt, caps);
    /* Updated DeviceCaps: version + 18 fields (19 elements). */
    ASSERT_EQ(pl_app_n(pl_ptr(out(&rt, caps))), 19);
    ASSERT(field(out(&rt, caps), 8) >= 16); /* root_alignment >= 16 */
    ok(&rt, call(&rt, "GfxDestroyDevice", nr(t, 1, handle(&rt, dev)), 0));
  }

  cleanup(&rt);
}
#endif
