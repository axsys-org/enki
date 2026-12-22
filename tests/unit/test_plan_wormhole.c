#include "test.h"
#include "test_plan.h"
#include "axsys/util.h"
#include "plan/plangrm.h"
#include "../../pkg/plan/src/gc2_internal.h"
#ifndef ENKI_WASM
#include <unistd.h>
#endif

static const char worm_type;
static const char other_type;

static pl_val worm(pl_thread* t) {
  uint64_t bytes = UINT64_C(0xffffffffffffffff);
  return pl_mk_handle(t, &worm_type, &bytes, sizeof(bytes));
}

static pl_val lazy_call(pl_thread* t, pl_val f, pl_val x) {
  size_t base = t->vsp;
  pl_vpush(t, f);
  pl_vpush(t, x);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val out = pl_mk_thke(t, PL_BAN_SLOW, 2, &t->vstack[base]);
  t->vsp = base;
  return out;
}

static void collect_shared(pl_store* s) {
  pl_store_gc_collect(s);
  pl_store_gc_wait(s);
}

static void host_root(pl_root_visit visit, void* ctx, void* src) {
  visit(src, ctx);
}

static pl_run_status drive(pl_thread* t) {
  pl_run_status s;
  unsigned steps = 0;
  while ((s = pl_thread_run(t, 2)) == PL_RUN_YIELDED) {
    ASSERT_LT(++steps, 1000);
    pl_gc_collect_now(t);
    collect_shared(pl_heap_store(t->heap));
  }
  return s;
}

TEST(wormhole, variable_bytes_are_opaque_and_stable_in_gc2) {
  test_rt rt = test_rt_new();
  const size_t lengths[] = {0, 1, 7, 8, 9, 65537};
  unsigned char bytes[65537];
  memset(bytes, 0xff, sizeof(bytes)); /* would be invalid GC edges */
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
    size_t n = lengths[i];
    size_t headroom = pl_gc_headroom(rt.t);
    pl_vpush(rt.t, pl_mk_handle(rt.t, &worm_type, bytes, n));
    ASSERT_EQ(pl_gc_headroom(rt.t), headroom);
    pl_val before = rt.t->vstack[i];
    void* data = pl_handle_data(before, &worm_type);
    ASSERT(pl_store_owns(rt.store, before));
    pl_gc_collect_now(rt.t);
    collect_shared(rt.store);
    pl_val v = rt.t->vstack[i];
    ASSERT_EQ(v, before);
    ASSERT_EQ((uintptr_t)pl_handle_data(v, &worm_type), (uintptr_t)data);
    ASSERT(pl_is_handle(v));
    ASSERT(pl_is_whnf(v));
    ASSERT_EQ(pl_kind_of(v), PL_K_HANDLE);
    ASSERT_EQ(pl_arity(v), 0);
    ASSERT_EQ(pl_handle_size(v), n);
    ASSERT_MEM_EQ(pl_handle_data(v, &worm_type), bytes, n);
    ASSERT_NULL(pl_handle_data(v, &other_type));
  }
  ASSERT_GT(pl_store_gc_stats(rt.store).allocated_bytes, 65537);
  rt.t->vsp = 0;
  collect_shared(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  ASSERT_EQ(pl_store_gc_stats(rt.store).span_bytes, 0);
  ASSERT_EQ(pl_handle_cells(SIZE_MAX), 0);
  ASSERT_NULL(pl_handle_data(42, &worm_type));
  test_rt_free(&rt);
}

TEST(wormhole, reachable_gc1_edges_keep_buffer_alive) {
  test_rt rt = test_rt_new();
  pl_vpush(rt.t, test_app1(rt.t, 0, worm(rt.t)));
  collect_shared(rt.store);
  pl_gc_collect_now(rt.t);
  collect_shared(rt.store);
  pl_val v = pl_app_args(pl_ptr(rt.t->vstack[0]))[0];
  uint64_t bytes = UINT64_MAX;
  ASSERT_MEM_EQ(pl_handle_data(v, &worm_type), &bytes, sizeof(bytes));
  rt.t->vsp = 0; /* dead gc1 objects must not retain their gc2 edges */
  collect_shared(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

TEST(wormhole, host_root_outlives_allocating_heap) {
  test_rt rt = test_rt_new();
  pl_heap* heap = pl_heap_new(4096, rt.store);
  pl_thread* t = pl_thread_new(heap);
  pl_val v = worm(t);
  void* data = pl_handle_data(v, &worm_type);
  pl_store_gc_add_roots(rt.store, host_root, &v);
  pl_thread_free(t);
  pl_heap_free(heap);
  collect_shared(rt.store);
  ASSERT_EQ((uintptr_t)pl_handle_data(v, &worm_type), (uintptr_t)data);
  uint64_t bytes = UINT64_MAX;
  ASSERT_MEM_EQ(data, &bytes, sizeof(bytes));
  pl_store_gc_del_roots(rt.store, host_root, &v);
  collect_shared(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

TEST(wormhole, handle_is_whnf_normal_and_fifth_type) {
  test_rt rt = test_rt_new();
  pl_thread* t = rt.t;
  pl_vpush(t, worm(t)); /* slot 0: handle a */
  pl_vpush(t, worm(t)); /* slot 1: handle b (same bytes, distinct) */
  pl_vpush(t, test_law(t, 1, 0, 1));                     /* slot 2: identity */
  pl_vpush(t, lazy_call(t, t->vstack[2], t->vstack[0])); /* slot 3 */

  /* Ordinary WHNF and NF evaluation succeed on handles and rows containing
   * them. */
  pl_thread_start(t, t->vstack[3]);
  ASSERT_EQ(drive(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), t->vstack[0]);
  ASSERT_EQ(pl_whnf(t, t->vstack[3]), t->vstack[0]);

  pl_vpush(t, test_app1(t, 0, t->vstack[0])); /* slot 4: (0 a) */
  pl_thread_start_nf(t, t->vstack[4]);
  ASSERT_EQ(drive(t), PL_RUN_DONE);
  ASSERT_EQ(pl_app_args(pl_ptr(pl_thread_result(t)))[0], t->vstack[0]);

  /* Seq, DeepSeq, Force, Pin, Type, predicates, coercion, Equal, Show. */
  ASSERT_EQ(test_op66_2(t, ax_s3('S', 'e', 'q'), t->vstack[0], 42), 42);
  ASSERT_EQ(test_op66_2(t, ax_s7('D', 'e', 'e', 'p', 'S', 'e', 'q'),
                        t->vstack[4], 42),
            42);
  pl_val one_a[1] = {t->vstack[0]};
  ASSERT_EQ(test_op66(t, ax_s5('F', 'o', 'r', 'c', 'e'), 1, one_a),
            t->vstack[0]);
  ASSERT_EQ(test_op66(t, ax_s4('T', 'y', 'p', 'e'), 1, one_a), 4);
  ASSERT_EQ(test_op66(t, ax_s5('I', 's', 'N', 'a', 't'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s5('I', 's', 'P', 'i', 'n'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s5('I', 's', 'L', 'a', 'w'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s5('I', 's', 'A', 'p', 'p'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s3('N', 'a', 't'), 1, one_a), 0);
  ASSERT_EQ(test_op66_2(t, ax_s3('A', 'd', 'd'), t->vstack[0], 1), 1);
  ASSERT_EQ(test_op66(t, ax_s5('A', 'r', 'i', 't', 'y'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s4('N', 'a', 'm', 'e'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s4('B', 'o', 'd', 'y'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s5('U', 'n', 'p', 'i', 'n'), 1, one_a), 0);
  ASSERT_EQ(test_op66(t, ax_s2('S', 'z'), 1, one_a), 0);

  /* Pointer-identity equality: identical handle == 1, distinct handle == 0. */
  ASSERT_EQ(test_op66_2(t, ax_s5('E', 'q', 'u', 'a', 'l'), t->vstack[0],
                        t->vstack[0]),
            1);
  ASSERT_EQ(test_op66_2(t, ax_s5('E', 'q', 'u', 'a', 'l'), t->vstack[0],
                        t->vstack[1]),
            0);
  pl_vpush(t, test_app1(t, 0, t->vstack[1])); /* slot 5: (0 b) */
  ASSERT_EQ(test_op66_2(t, ax_s5('E', 'q', 'u', 'a', 'l'), t->vstack[4],
                        t->vstack[4]),
            1);
  ASSERT_EQ(test_op66_2(t, ax_s5('E', 'q', 'u', 'a', 'l'), t->vstack[4],
                        t->vstack[5]),
            0);

  /* Elim on an opaque handle raises a runtime error instead of aborting. */
  pl_val elim_args[6] = {1, 2, 3, 4, 5, t->vstack[0]};
  pl_catch c;
  pl_catch_init(t, &c);
  if (pl_setjmp(c.jb) == 0) {
    (void)test_op66(t, ax_s4('E', 'l', 'i', 'm'), 6, elim_args);
    FAIL_TEST("Elim on opaque handle should raise");
  }
  pl_catch_unwind(t, &c);
  ASSERT_STR_EQ(t->exn_msg, "Elim: opaque handle");

  /* pl_show renders handles as "<handle>". */
  char* shown = pl_show(ax_allocator_system(), t->vstack[0], NULL);
  ASSERT_STR_EQ(shown, "<handle>");
  ax_free(ax_allocator_system(), shown);

  /* Compilers reject laws containing opaque handles cleanly. */
  pl_val bad_law = test_law(t, 1, 0, t->vstack[0]);
  pl_val compiled = 0;
  ASSERT_EQ(pl_plangrm_compile(t, bad_law, &compiled), PL_PLANGRM_INVALID);
  ASSERT_EQ(pl_plangrm_compile_p6(t, bad_law, &compiled), PL_PLANGRM_INVALID);
  test_rt_free(&rt);
}

static void assert_op83_rejects_handle(pl_thread* t, const char* op_name) {
  pl_val name = pl_nat_from_bytes(t, (const uint8_t*)op_name, strlen(op_name));
  pl_val req = test_app1(t, name, t->vstack[2]);
  pl_catch c;
  pl_catch_init(t, &c);
  if (pl_setjmp(c.jb) == 0) {
    (void)pl_apply(t, t->vstack[3], req);
    FAIL_TEST("%s should reject opaque handle", op_name);
  }
  pl_catch_unwind(t, &c);
  ASSERT_NOT_NULL(t->exn_msg);
  ASSERT_NOT_NULL(strstr(t->exn_msg, "handle"));
}

static void assert_persistence_rejects_handle(pl_store* store) {
  pl_heap* heap = pl_heap_new(1 << 16, store);
  pl_thread* t = pl_thread_new(heap);
  t->rplan_f = true;
  pl_vpush(t, worm(t));
  pl_vpush(t, test_app1(t, 0, t->vstack[0]));
  pl_vpush(t, pl_pin(t, t->vstack[1]));
  /* Deep normalization of a PIN containing a handle succeeds (handles are NF),
   * while persistence, hashing, and serialization fail closed. */
  pl_thread_start_nf(t, t->vstack[2]);
  ASSERT_EQ(drive(t), PL_RUN_DONE);
  ASSERT_EQ(pl_thread_result(t), t->vstack[2]);
  ASSERT_FALSE(pl_pin_is_hashed(t->vstack[2]));
  /* Passing an opaque value through an immutable row or a PIN does
   * not make it admissible to the data-only host inbox. */
  for (size_t i = 0; i < 3; i++) {
    pl_val v = pl_store_snapshot_normal(t, t->vstack[i]);
    ASSERT_FALSE(pl_store_is_data(v));
    ASSERT_FALSE(pl_store_is_data(pl_store_snapshot_normal(t, v)));
  }
  ASSERT(pl_store_is_data(0));
  ASSERT(
      pl_store_is_data(pl_store_snapshot_normal(t, pl_nf(t, pl_pin(t, 12)))));

  char err[256] = {0};
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_save_pin(store, t->vstack[2], hash, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "handle"));
  err[0] = '\0';
  ASSERT_FALSE(pl_store_save_root(store, t->vstack[2], hash, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "handle"));
  ASSERT_FALSE(pl_pin_is_hashed(t->vstack[2]));

  /* Ice, Save, PinHash, PinBytes, PinParts all fail closed with a message. */
  pl_val one_pin[1] = {t->vstack[2]};
  pl_catch c;
  pl_catch_init(t, &c);
  if (pl_setjmp(c.jb) == 0) {
    (void)test_op66(t, ax_s3('I', 'c', 'e'), 1, one_pin);
    FAIL_TEST("Ice should reject opaque handle");
  }
  pl_catch_unwind(t, &c);
  ASSERT_NOT_NULL(t->exn_msg);
  ASSERT_NOT_NULL(strstr(t->exn_msg, "handle"));

  pl_catch_init(t, &c);
  if (pl_setjmp(c.jb) == 0) {
    (void)test_op66(t, ax_s4('S', 'a', 'v', 'e'), 1, one_pin);
    FAIL_TEST("Save should reject opaque handle");
  }
  pl_catch_unwind(t, &c);
  ASSERT_NOT_NULL(t->exn_msg);
  ASSERT_NOT_NULL(strstr(t->exn_msg, "handle"));

  pl_vpush(t, pl_pin(t, 83)); /* slot 3: op83 pin */
  const char* op83_names[] = {"PinHash", "PinBytes", "PinParts"};
  for (size_t i = 0; i < sizeof(op83_names) / sizeof(op83_names[0]); i++)
    assert_op83_rejects_handle(t, op83_names[i]);
  pl_thread_free(t);
  pl_heap_free(heap);
}

TEST(wormhole, pin_and_persistence_reject_reachable_host_bytes) {
  pl_store* mem = pl_store_new_mem();
  assert_persistence_rejects_handle(mem);
  uint8_t root_hash[32];
  ASSERT_FALSE(mem->be.get_root(mem->be.ctx, root_hash));
  pl_store_free(mem);

#ifndef ENKI_WASM
  char silo_dir[] = "/tmp/enki-handle-silo-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(silo_dir));
  pl_store* silo = pl_store_new_silo(silo_dir, 16u << 20);
  ASSERT_NOT_NULL(silo);
  assert_persistence_rejects_handle(silo);
  pl_store_free(silo);

  char native_dir[] = "/tmp/enki-handle-native-XXXXXX";
  ASSERT_NOT_NULL(mkdtemp(native_dir));
  char err[256] = {0};
  pl_store* native = pl_store_new_native(native_dir, err, sizeof(err));
  ASSERT_NOT_NULL(native, "%s", err);
  assert_persistence_rejects_handle(native);
  pl_store_free(native);
#endif
}

static void count_drop(void* context) {
  ++*(unsigned*)context;
}

TEST(wormhole, resource_finalization_and_foreign_pressure) {
  test_rt rt = test_rt_new();
  unsigned drops = 0;
  void* pointer = &drops;
  pl_vpush(rt.t, pl_mk_resource(rt.t, &worm_type, &pointer, sizeof(pointer),
                                count_drop, &drops));
  pl_store_gc_set_threshold(rt.store, 1024);
  pl_store_gc_charge(rt.store, rt.t->vstack[0], 4096);
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 4096);
  ASSERT(pl_store_gc_poll(rt.store));
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(drops, 0);
  pl_gc_collect_now(rt.t);
  ASSERT_EQ(pl_handle_size(rt.t->vstack[0]), sizeof(pointer));
  rt.t->vsp = 0;
  collect_shared(rt.store);
  ASSERT_EQ(drops, 1);
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 0);
  collect_shared(rt.store);
  ASSERT_EQ(drops, 1);
  (void)pl_mk_resource(rt.t, &worm_type, NULL, 0, count_drop, &drops);
  test_rt_free(&rt);
  ASSERT_EQ(drops, 2); /* live resources also close at store teardown */
}

TEST(wormhole, resource_rollback_queues_finalizer_once) {
  test_rt rt = test_rt_new();
  unsigned drops = 0;
  pl_store_gc_wait(rt.store);
  size_t checkpoint = pl_gc2_checkpoint(rt.store);
  pl_val v = pl_mk_resource(rt.t, &worm_type, NULL, 0, count_drop, &drops);
  pl_store_gc_charge(rt.store, v, 8192);
  pl_gc2_rollback(rt.store, checkpoint);
  ASSERT_EQ(drops, 0); /* rollback only queues native destruction */
  pl_store_gc_run_finalizers(rt.store);
  ASSERT_EQ(drops, 1);
  ASSERT_EQ(pl_store_gc_stats(rt.store).external_bytes, 0);
  test_rt_free(&rt);
  ASSERT_EQ(drops, 1);
}
