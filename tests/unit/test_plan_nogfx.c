#include "test.h"
#include "test_plan.h"
#include "plan/nogfx.h"
#include "plan/bytebuffer.h"
#include "enki/actor.h"
#include "../../pkg/plan/src/internal.h"
#include <stdarg.h>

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
    pl_vpush(t, text ? nr(t, 4, (pl_val)0x161, (pl_val)0x16e65,
                         (pl_val)0, (pl_val)0)
                    : nr(t, 1, (pl_val)0));
    const char* operation = text ? "TextAnalyze" : "InputSdlCreate";
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)operation,
                                 strlen(operation)));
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
#endif
