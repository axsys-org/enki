#include "test.h"
#include <unistd.h>
#include "test_plan.h"
#include "plan/mesa.h"
#include "../../pkg/plan/src/internal.h"
#ifdef PL_MESA
static pl_val bar(pl_thread* t, const void* bytes, size_t n) {
  uint8_t* b = malloc(n + 1);
  ASSERT_NOT_NULL(b);
  memcpy(b, bytes, n);
  b[n] = 1;
  pl_val v = pl_nat_from_bytes(t, b, n + 1);
  free(b);
  return v;
}
static pl_val field(pl_val v, size_t i) {
  return pl_app_args(pl_ptr(v))[i];
}
/* Each result stays rooted; indices remain valid under gc1 stress. */
static size_t invoke(test_rt* rt, const char* op, pl_val handles, pl_val data) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, handles);
  pl_vpush(t, data);
  pl_vpush(t, pl_mesa_call(t, op, t->vstack[base], t->vstack[base + 1]));
  pl_val out = t->vstack[base + 2];
  t->vsp = base;
  pl_vpush(t, out);
  return base;
}
static pl_val handle(test_rt* rt, size_t result) {
  ASSERT_EQ(field(rt->t->vstack[result], 0), 0);
  return field(field(rt->t->vstack[result], 2), 0);
}
static pl_val one(pl_thread* t, pl_val x) {
  return test_app1(t, 0, x);
}
TEST(mesa, native_handles_move_close_and_collect) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  size_t config = invoke(&rt, "MesaConfig", 0, 0);
  ASSERT(pl_is_mesa_handle(handle(&rt, config)));
  size_t fields =
      invoke(&rt, "MesaConfigFields", one(t, handle(&rt, config)), 0);
  ASSERT_EQ(field(t->vstack[fields], 0), 0);
  pl_val stable = handle(&rt, config);
  pl_gc_collect_now(t);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(handle(&rt, config), stable);
  size_t close = invoke(&rt, "MesaClose", one(t, handle(&rt, config)), 0);
  ASSERT_EQ(field(t->vstack[close], 0), 0);
  size_t invalid = invoke(&rt, "MesaConfigFields", one(t, stable), 0);
  ASSERT_EQ(field(t->vstack[invalid], 0), 1);
  t->vsp = 0;
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 0);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}
TEST(mesa, syscall_host_arguments_and_persistence_boundary) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  t->rplan_f = true;
  pl_vpush(t, pl_pin(t, 83));
  pl_vpush(t, 0);
  size_t config = invoke(&rt, "MesaConfig", 0, 0);
  pl_vpush(t, one(t, handle(&rt, config))); /* 3 */
  pl_vpush(
      t, pl_nat_from_bytes(t, (const uint8_t*)"MesaConfigFields", 16)); /* 4 */
  pl_val args[2] = {t->vstack[3], 0};
  pl_vpush(t, test_app(t, t->vstack[4], 2, args));
  pl_vpush(t, t->vstack[0]);
  pl_vpush(t, t->vstack[5]);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val call = pl_mk_thke(t, PL_BAN_SLOW, 2, &t->vstack[6]);
  t->vsp = 6;
  pl_vpush(t, call);
  pl_thread_start(t, t->vstack[6]);
  pl_run_status s;
  while ((s = pl_thread_run(t, 2)) == PL_RUN_YIELDED) {
    pl_gc_collect_now(t);
    pl_store_gc_collect(rt.store);
    pl_store_gc_wait(rt.store);
  }
  ASSERT_EQ(s, PL_RUN_DONE, "%s", t->exn_msg);
  ASSERT_EQ(field(pl_thread_result(t), 0), 0);
  /* core_config is [wire_limits, bloq, ...]; the bloq of a page is 13. */
  ASSERT_EQ(field(field(pl_thread_result(t), 1), 1), 13);
  /* Handles are NF, so normalizing succeeds, while persistence rejects them. */
  pl_thread_start_nf(t, t->vstack[config]);
  while ((s = pl_thread_run(t, 2)) == PL_RUN_YIELDED) {
  }
  ASSERT_EQ(s, PL_RUN_DONE);
  pl_val pin = pl_pin(t, t->vstack[config]);
  char err[192] = {0};
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, hash, err, sizeof(err)));
  t->rplan_no_resources = true;
  size_t denied = invoke(&rt, "MesaConfigFields", t->vstack[3], 0);
  ASSERT_EQ(field(t->vstack[denied], 0), 1);
  test_rt_free(&rt);
}
TEST(mesa, all_registered_operations_are_lookupable) {
  test_rt rt = test_rt_new();
#define MESA_OP(name)                                                          \
  {                                                                            \
    pl_val n =                                                                 \
        pl_nat_from_bytes(rt.t, (const uint8_t*)name, sizeof(name) - 1);       \
    int i = pl_op_lookup(83, n, 2);                                            \
    ASSERT_GTE(i, 0, "%s", name);                                              \
    ASSERT_EQ(pl_ops[i].strict_mask, 0);                                       \
    ASSERT_EQ(pl_ops[i].deep_mask, 3);                                         \
  }
#include "../../pkg/mesa/include/ops.def"
#undef MESA_OP
  test_rt_free(&rt);
}

/* Exercise the compiler's known-op path and collect at every yield. */
static size_t vm_call(test_rt* rt, const char* op, size_t n, const size_t* refs,
                      pl_val data) {
  pl_thread* t = rt->t;
  size_t base = t->vsp;
  pl_vpush(t, data);
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, handle(rt, refs[i]));
  pl_val hs = n ? test_app(t, 0, n, t->vstack + base + 1) : 0;
  t->vsp = base + 1;
  pl_vpush(t, hs);
  pl_val name = pl_nat_from_bytes(t, (const uint8_t*)op, strlen(op));
  int idx = pl_op_lookup(83, name, 2);
  ASSERT_GTE(idx, 0);
  pl_gc_reserve(t, PL_THKE_CELLS(3));
  pl_val args[2] = {t->vstack[base + 1], t->vstack[base]};
  pl_val call = pl_mk_thke_known(t, (uint32_t)idx, 2, args);
  pl_vpush(t, call);
  t->rplan_f = true;
  pl_thread_start(t, call);
  pl_run_status status;
  while ((status = pl_thread_run(t, 2)) == PL_RUN_YIELDED) {
    pl_gc_collect_now(t);
    pl_store_gc_collect(rt->store);
    pl_store_gc_wait(rt->store);
  }
  ASSERT_EQ(status, PL_RUN_DONE, "%s", t->exn_msg);
  pl_val result = pl_thread_result(t);
  t->vsp = base;
  pl_vpush(t, result);
  ASSERT_EQ(field(result, 0), 0, "%s", op);
  return base;
}
static bool tag_is(pl_val v, const char* s) {
  size_t n = strlen(s);
  if (!pl_is_nat(v) || pl_nat_byte_len(v) != n + 1 || pl_nat_byte_at(v, n) != 1)
    return false;
  for (size_t i = 0; i < n; i++)
    if (pl_nat_byte_at(v, i) != (uint8_t)s[i])
      return false;
  return true;
}
/* A socket handle made, read and stepped by known operations, with a
 * collection at each yield. The exchange between two worlds is tested in
 * pkg/mesa (host_tests.rs). */
TEST(mesa, an_endpoint_through_plan_syscalls) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_val made[] = {bar(t, "127.0.0.1:0", 11), 1472, 16};
  size_t endpoint =
      vm_call(&rt, "MesaEndpoint", 0, NULL, test_app(t, 0, 3, made));
  ASSERT(pl_is_mesa_handle(handle(&rt, endpoint)));
  size_t socket = vm_call(&rt, "MesaEndpointSocket", 1, &endpoint, 0);
  ASSERT(pl_is_nat(field(field(t->vstack[socket], 1), 1)));
  pl_val receive[] = {bar(t, "Receive", 7), 4};
  size_t step = vm_call(&rt, "MesaEndpointStep", 1, &endpoint,
                        one(t, one(t, test_app(t, 0, 2, receive))));
  /* One result for the one command: [0, packets, discarded, error, knocks]. */
  pl_val got = field(field(t->vstack[step], 1), 0);
  ASSERT_EQ(field(got, 0), 0);
  ASSERT_EQ(field(got, 2), 0);
  test_rt_free(&rt);
}
/* The durable write and the key file obey the file root. */
TEST(mesa, persisted_files_obey_file_root) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  char root[] = "/tmp/enki-mesa-jail-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(root));
  t->rplan_file_root_c = root;
  pl_vpush(t, bar(t, "kept", 4));
  pl_val d = test_app2(t, 0, bar(t, "../escape.mark", 14), t->vstack[0]);
  size_t out = invoke(&rt, "MesaPersist", 0, d);
  ASSERT_EQ(field(t->vstack[out], 0), 1);
  ASSERT(tag_is(field(t->vstack[out], 1),
                "invalid Mesa data, path, or size limit"));
  d = test_app2(t, 0, bar(t, "../escape.ring", 14), 0);
  out = invoke(&rt, "MesaKeysImport", 0, d);
  ASSERT_EQ(field(t->vstack[out], 0), 1);
  ASSERT(tag_is(field(t->vstack[out], 1),
                "invalid Mesa data, path, or size limit"));
  d = test_app2(t, 0, bar(t, "mark", 4), t->vstack[0]);
  out = invoke(&rt, "MesaPersist", 0, d);
  ASSERT_EQ(field(t->vstack[out], 0), 0);
  char path[64];
  snprintf(path, sizeof(path), "%s/mark", root);
  FILE* f = fopen(path, "rb");
  ASSERT_NOT_NULL(f);
  char held[8] = {0};
  ASSERT_EQ(fread(held, 1, sizeof(held), f), 4);
  ASSERT_EQ(memcmp(held, "kept", 4), 0);
  fclose(f);
  /* Remove follows the same rule: not outside the root, and inside it the
   * file is gone. */
  d = test_app2(t, 0, bar(t, "../escape.mark", 14), 0);
  out = invoke(&rt, "MesaRemove", 0, d);
  ASSERT_EQ(field(t->vstack[out], 0), 1);
  ASSERT(tag_is(field(t->vstack[out], 1),
                "invalid Mesa data, path, or size limit"));
  d = test_app2(t, 0, bar(t, "mark", 4), 0);
  out = invoke(&rt, "MesaRemove", 0, d);
  ASSERT_EQ(field(t->vstack[out], 0), 0);
  ASSERT_EQ(access(path, F_OK), -1);
  t->rplan_file_root_c = NULL;
  ASSERT_EQ(rmdir(root), 0);
  test_rt_free(&rt);
}
#endif
