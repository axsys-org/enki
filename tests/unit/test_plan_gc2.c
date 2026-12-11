#include "test.h"
#include "test_plan.h"
#include "axsys/ds.h"
#include "enki/actor.h"
#include "../../pkg/plan/src/store_internal.h"
#ifndef ENKI_WASM
#include <pthread.h>
#endif
#include <stdatomic.h>
#include <time.h>

static pl_val app(pl_store* s, pl_val child) {
  pl_cell* p = pl_store_alloc(s, PL_APP_CELLS(1));
  p[0] = pl_hdr_make(PL_K_APP, PL_F_NORMAL, 0, PL_APP_CELLS(1));
  p[1] = 0;
  p[2] = child;
  return pl_make(PL_TAG_APP, p);
}
static void root(pl_root_visit visit, void* ctx, void* src) {
  visit(src, ctx);
}
static void collect_wait(pl_store* s) {
  pl_store_gc_collect(s);
  pl_store_gc_wait(s);
}

#ifdef __linux__
TEST(gc2, address_window_does_not_reserve_commit) {
  FILE* policy = fopen("/proc/sys/vm/overcommit_memory", "r");
  ASSERT_NOT_NULL(policy);
  int overcommit = -1;
  int scanned = fscanf(policy, "%d", &overcommit);
  ASSERT_EQ(fclose(policy), 0);
  ASSERT_EQ(scanned, 1);
  if (overcommit == 2)
    SKIP_TEST("strict overcommit ignores MAP_NORESERVE");

  test_rt rt = test_rt_new();
  uintptr_t address = (uintptr_t)rt.store->lo;
  FILE* smaps = fopen("/proc/self/smaps", "r");
  ASSERT_NOT_NULL(smaps);
  char line[1024];
  bool found = false, flags = false, noreserve = false, accounted = false;
  while (fgets(line, sizeof(line), smaps) != NULL) {
    unsigned long long start, end;
    if (sscanf(line, "%llx-%llx", &start, &end) == 2) {
      if (found)
        break;
      found = address >= start && address < end;
      if (found)
        ASSERT_GTE(end, (uintptr_t)rt.store->hi);
    } else if (found && strncmp(line, "VmFlags:", 8) == 0) {
      flags = true;
      for (char* flag = strtok(line + 8, " \t\n"); flag != NULL;
           flag = strtok(NULL, " \t\n")) {
        noreserve |= strcmp(flag, "nr") == 0;
        accounted |= strcmp(flag, "ac") == 0;
      }
    }
  }
  ASSERT_EQ(fclose(smaps), 0);
  test_rt_free(&rt);
  ASSERT(found && flags);
  ASSERT(noreserve);
  ASSERT_FALSE(accounted);
}
#endif

TEST(gc2, reachable_actor_graph_and_dead_gc1_edges) {
  test_rt rt = test_rt_new();
  pl_val shared = app(rt.store, 42);
  pl_vpush(rt.t, test_app1(rt.t, 0, shared));
  pl_val addr = shared;
  for (unsigned i = 0; i < 100; i++)
    (void)app(rt.store, i);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 32);
  ASSERT_EQ(pl_app_args(pl_ptr(rt.t->vstack[0]))[0], addr);
  pl_gc_collect_now(rt.t);
  collect_wait(rt.store);
  ASSERT_EQ(pl_app_args(pl_ptr(addr))[0], 42);
  rt.t->vsp = 0; /* old gc1 object still exists, but is unreachable */
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  ASSERT_EQ(pl_store_gc_stats(rt.store).span_bytes, 0);
  test_rt_free(&rt);
}

TEST(gc2, shared_cycles_and_multiple_heaps) {
  test_rt rt = test_rt_new();
  pl_heap* h = pl_heap_new(4096, rt.store);
  pl_thread* t = pl_thread_new(h);
  pl_val a = app(rt.store, 0), b = app(rt.store, a);
  pl_ptr(a)[2] = b; /* construct the cycle before publication */
  pl_vpush(t, a);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 64);
  t->vsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  pl_thread_free(t);
  pl_heap_free(h);
  test_rt_free(&rt);
}

TEST(gc2, resolved_proxy_discards_old_body) {
  test_rt rt = test_rt_new();
  pl_val body = app(rt.store, 23);
  pl_val proxy = pl_store_mk_proxy(rt.store, body);
  uint8_t hash[32] = {1};
  pl_val canonical = pl_store_mk_pin(rt.store, hash, 99, 0, NULL);
  pl_vpush(rt.t, proxy);
  collect_wait(rt.store);
  /* The otherwise unrooted canonical was reclaimed; construct it anew. */
  canonical = pl_store_mk_pin(rt.store, hash, 99, 0, NULL);
  pl_pin_set_target(pl_ptr(proxy), canonical);
  collect_wait(rt.store);
  ASSERT_EQ(pl_pin_body(pl_ptr(proxy)), 99);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 128);
  rt.t->vsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  ASSERT_EQ(ax_hmlen(rt.store->intern), 0);
  test_rt_free(&rt);
}

TEST(gc2, weak_intern_eviction_and_reload) {
  test_rt rt = test_rt_new();
  pl_vpush(rt.t, pl_pin(rt.t, 678));
  uint8_t hash[32];
  char err[192];
  ASSERT(pl_store_save_pin(rt.store, rt.t->vstack[0], hash, err, sizeof(err)));
  collect_wait(rt.store);
  ASSERT(ax_hmlen(rt.store->intern) > 0);
  rt.t->vsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(ax_hmlen(rt.store->intern), 0);
  ASSERT_EQ(ax_arrlen(rt.store->pins), 0);
  pl_vpush(rt.t, pl_store_load(rt.t, hash));
  collect_wait(rt.store);
  ASSERT_EQ(pl_pin_body(pl_ptr(rt.t->vstack[0])), 678);
  test_rt_free(&rt);
}

TEST(gc2, code_literal_survives_without_its_pin) {
  test_rt rt = test_rt_new();
  pl_val literal = app(rt.store, 91);
  pl_code* c = calloc(1, sizeof(*c));
  c->nops = 3;
  c->ops = malloc(3 * sizeof(*c->ops));
  c->ops[0] = OP_PUSH_LIT;
  c->ops[1] = literal;
  c->ops[2] = OP_RET;
  ax_arrpush(rt.store->codes, c); /* retired code retains its literal roots */
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 32);
  ASSERT_EQ(pl_app_args(pl_ptr(literal))[0], 91);
  test_rt_free(&rt);
}

TEST(gc2, active_frame_keeps_external_code_literals) {
  test_rt rt = test_rt_new();
  pl_op_t ops[] = {OP_PUSH_LIT, app(rt.store, 73), OP_RET};
  pl_code c = {.ops = ops, .nops = 3};
  rt.t->fstack[rt.t->fsp++] = (pl_frame){.kind = PL_F_EXEC, .code = &c};
  collect_wait(rt.store);
  ASSERT_EQ(pl_app_args(pl_ptr(ops[1]))[0], 73);
  rt.t->fstack[0].kind = PL_F_EXECV;
  collect_wait(rt.store);
  ASSERT_EQ(pl_app_args(pl_ptr(ops[1]))[0], 73);
  rt.t->fsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

TEST(gc2, host_roots_and_mailboxes) {
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_actor(sys);
  size_t handles = pl_store_gc_stats(rt.store).allocated_bytes;
  pl_val host = app(rt.store, 101);
  pl_store_gc_add_roots(rt.store, root, &host);
  er_scheduler_inject(sys, a, host);
  pl_store_gc_del_roots(rt.store, root, &host);
  collect_wait(rt.store); /* only the unstarted actor's mailbox owns it */
  ASSERT_EQ(pl_app_args(pl_ptr(host))[0], 101);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, handles + 32);
  er_scheduler_free(sys);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

TEST(gc2, rollback_and_large_extent_reuse) {
  test_rt rt = test_rt_new();
  pl_store_lock(rt.store);
  size_t checkpoint = pl_store_mark(rt.store);
  pl_cell* large = pl_store_alloc(rt.store, 12000);
  (void)app(rt.store, 5);
  pl_store_release(rt.store, checkpoint);
  ASSERT_EQ(pl_store_mark(rt.store), checkpoint);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  pl_cell* again = pl_store_alloc(rt.store, 12000);
  ASSERT_EQ((uintptr_t)again, (uintptr_t)large);
  pl_store_release(rt.store, checkpoint);
  pl_store_unlock(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).span_bytes, 0);
  test_rt_free(&rt);
}

TEST(gc2, allocations_after_mark_survive_concurrent_sweep) {
  test_rt rt = test_rt_new();
  for (unsigned cycle = 0; cycle < 4; cycle++) {
    for (unsigned i = 0; i < 30000; i++)
      (void)app(rt.store, i);
    pl_store_gc_collect(rt.store);
    pl_val chain = 0;
    for (unsigned i = 0; i < 3000; i++)
      chain = app(rt.store, chain);
    pl_vpush(rt.t, chain);
    pl_store_gc_wait(rt.store);
    ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 3000 * 32);
    collect_wait(rt.store);
    ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 3000 * 32);
    for (unsigned i = 0; i < 3000; i++)
      chain = pl_app_args(pl_ptr(chain))[0];
    ASSERT_EQ(chain, 0);
    rt.t->vsp = 0;
  }
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

#ifndef ENKI_WASM
typedef struct handshake {
  pl_store* s;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  bool ready, release;
  atomic_bool collecting, done;
  pl_val value;
  pl_thread* t;
} handshake;
static void* mutator(void* arg) {
  handshake* h = arg;
  pl_store_mutator_enter(h->s);
  pl_store_mutator_enter(h->s); /* nested scope must not release the world */
  pl_store_mutator_leave(h->s);
  pl_val a = app(h->s, 8);
  pthread_mutex_lock(&h->mu);
  h->ready = true;
  pthread_cond_broadcast(&h->cv);
  while (!h->release)
    pthread_cond_wait(&h->cv, &h->mu);
  h->value = a; /* publish the root before leaving the active scope */
  pthread_mutex_unlock(&h->mu);
  pl_store_mutator_leave(h->s);
  return NULL;
}
static void* collector(void* arg) {
  handshake* h = arg;
  atomic_store(&h->collecting, true);
  collect_wait(h->s);
  atomic_store(&h->done, true);
  return NULL;
}
TEST(gc2, handshake_waits_for_publication) {
  test_rt rt = test_rt_new();
  handshake h = {.s = rt.store};
  pthread_mutex_init(&h.mu, NULL);
  pthread_cond_init(&h.cv, NULL);
  pl_store_gc_add_roots(rt.store, root, &h.value);
  pthread_t mut, col;
  ASSERT_EQ(pthread_create(&mut, NULL, mutator, &h), 0);
  pthread_mutex_lock(&h.mu);
  while (!h.ready)
    pthread_cond_wait(&h.cv, &h.mu);
  pthread_mutex_unlock(&h.mu);
  ASSERT_EQ(pthread_create(&col, NULL, collector, &h), 0);
  while (!atomic_load(&h.collecting))
    sched_yield();
  struct timespec delay = {.tv_nsec = 10000000};
  nanosleep(&delay, NULL);
  ASSERT_FALSE(atomic_load(&h.done));
  pthread_mutex_lock(&h.mu);
  h.release = true;
  pthread_cond_broadcast(&h.cv);
  pthread_mutex_unlock(&h.mu);
  ASSERT_EQ(pthread_join(mut, NULL), 0);
  ASSERT_EQ(pthread_join(col, NULL), 0);
  ASSERT(atomic_load(&h.done));
  ASSERT_EQ(pl_app_args(pl_ptr(h.value))[0], 8);
  pl_store_gc_del_roots(rt.store, root, &h.value);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  pthread_cond_destroy(&h.cv);
  pthread_mutex_destroy(&h.mu);
  test_rt_free(&rt);
}
#endif

TEST(gc2, threshold_requests_only_at_safe_poll) {
  test_rt rt = test_rt_new();
  pl_store_gc_set_threshold(rt.store, 32);
  pl_vpush(rt.t, app(rt.store, 44));
  ASSERT_EQ(pl_store_gc_stats(rt.store).collections, 0);
  ASSERT(pl_store_gc_poll(rt.store));
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).collections, 1);
  ASSERT_FALSE(pl_store_gc_poll(rt.store));
  ASSERT_EQ(pl_app_args(pl_ptr(rt.t->vstack[0]))[0], 44);
  test_rt_free(&rt);
}

#ifndef ENKI_WASM
static void* blocking_mutator(void* arg) {
  handshake* h = arg;
  pl_store_mutator_enter(h->s);
  pl_store_mutator_blocking(h->s);
  pthread_mutex_lock(&h->mu);
  h->ready = true;
  pthread_cond_broadcast(&h->cv);
  while (!h->release)
    pthread_cond_wait(&h->cv, &h->mu);
  pthread_mutex_unlock(&h->mu);
  pl_store_mutator_leave(h->s);
  return NULL;
}
static void* parked_mutator(void* arg) {
  handshake* h = arg;
  pl_store_mutator_enter(h->s);
  pl_store_mutator_blocking(h->s);
  pl_store_mutator_park(h->s); /* as in Accept: waiting in the syscall */
  pthread_mutex_lock(&h->mu);
  h->ready = true;
  pthread_cond_broadcast(&h->cv);
  while (!h->release)
    pthread_cond_wait(&h->cv, &h->mu);
  pthread_mutex_unlock(&h->mu);
  pl_store_mutator_unpark(h->s);
  pl_vpush(h->t, app(h->s, 31)); /* allocates again after the collection */
  pl_store_mutator_leave(h->s);
  return NULL;
}
/* A server always has some actor waiting in Accept or Read.  Parked inside
 * the syscall it must not defer collection, or the store keeps every answer
 * a world ever sent (garbage allocated while it waits comes back). */
TEST(gc2, parked_blocking_mutator_does_not_defer_collection) {
  test_rt rt = test_rt_new();
  handshake h = {.s = rt.store, .t = rt.t};
  pthread_mutex_init(&h.mu, NULL);
  pthread_cond_init(&h.cv, NULL);
  pthread_t mut;
  ASSERT_EQ(pthread_create(&mut, NULL, parked_mutator, &h), 0);
  pthread_mutex_lock(&h.mu);
  while (!h.ready)
    pthread_cond_wait(&h.cv, &h.mu);
  pthread_mutex_unlock(&h.mu);
  pl_store_mutator_enter(rt.store);
  for (unsigned i = 0; i < 4096; i++)
    (void)app(rt.store, i); /* answer-sized garbage, unrooted */
  pl_store_mutator_leave(rt.store);
  ASSERT(pl_store_gc_stats(rt.store).allocated_bytes > 0);
  pl_store_gc_request(rt.store);
  ASSERT(pl_store_gc_poll(rt.store));
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  pthread_mutex_lock(&h.mu);
  h.release = true;
  pthread_cond_broadcast(&h.cv);
  pthread_mutex_unlock(&h.mu);
  ASSERT_EQ(pthread_join(mut, NULL), 0);
  ASSERT_EQ(pl_app_args(pl_ptr(rt.t->vstack[rt.t->vsp - 1]))[0], 31);
  rt.t->vsp = 0;
  pthread_cond_destroy(&h.cv);
  pthread_mutex_destroy(&h.mu);
  test_rt_free(&rt);
}

TEST(gc2, blocking_effect_defers_gc_without_stopping_other_mutators) {
  test_rt rt = test_rt_new();
  handshake h = {.s = rt.store};
  pthread_mutex_init(&h.mu, NULL);
  pthread_cond_init(&h.cv, NULL);
  pthread_t mut;
  ASSERT_EQ(pthread_create(&mut, NULL, blocking_mutator, &h), 0);
  pthread_mutex_lock(&h.mu);
  while (!h.ready)
    pthread_cond_wait(&h.cv, &h.mu);
  pthread_mutex_unlock(&h.mu);
  pl_store_gc_request(rt.store);
  ASSERT_FALSE(pl_store_gc_poll(rt.store));
  pl_store_mutator_enter(rt.store); /* the actor completing the blocked I/O */
  pthread_mutex_lock(&h.mu);
  h.release = true;
  pthread_cond_broadcast(&h.cv);
  pthread_mutex_unlock(&h.mu);
  pl_store_mutator_leave(rt.store);
  ASSERT_EQ(pthread_join(mut, NULL), 0);
  ASSERT(pl_store_gc_poll(rt.store));
  pthread_cond_destroy(&h.cv);
  pthread_mutex_destroy(&h.mu);
  test_rt_free(&rt);
}

TEST(gc2, satb_weak_intern_resurrection_and_alloc_black) {
  test_rt rt = test_rt_new();
  /* Build a large live chain so concurrent marking stays busy while the
   * mutator resurrects a weak intern entry and allocates new objects. */
  pl_val live = 0;
  for (unsigned i = 0; i < 40000; i++)
    live = app(rt.store, live);
  pl_vpush(rt.t, live);

  /* Create an unrooted canonical PIN whose body is a multi-node store chain. */
  pl_val body = 777;
  for (unsigned i = 0; i < 16; i++)
    body = app(rt.store, body);
  uint8_t hash[32] = {0x5a, 0xa5, 0x11, 0x22};
  pl_val weak_pin = pl_store_mk_pin(rt.store, hash, body, 0, NULL);
  ASSERT(weak_pin != 0);

  /* Trigger non-forced collection: returns right after Pause 1 while the
   * background worker concurrently marks the 40k chain. */
  pl_store_gc_request(rt.store);
  ASSERT(pl_store_gc_poll(rt.store));

  /* Resurrect the weak PIN through s->intern (SATB read barrier) and allocate
   * new objects (allocate-black) during the concurrent mark window. */
  pl_store_mutator_enter(rt.store);
  pl_val resurrected = pl_store_intern_get(rt.store, hash);
  pl_val fresh = 999;
  for (unsigned i = 0; i < 2000; i++)
    fresh = app(rt.store, fresh);
  if (resurrected)
    pl_vpush(rt.t, resurrected);
  pl_vpush(rt.t, fresh);
  pl_store_mutator_leave(rt.store);

  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).collections, 1);

  /* If resurrected before Pause 2 pruned s->intern, its entire body chain must
   * have been retained by SATB remark; verify with another full GC cycle. */
  collect_wait(rt.store);
  if (resurrected) {
    pl_val b = pl_pin_body(pl_ptr(resurrected));
    for (unsigned i = 0; i < 16; i++)
      b = pl_app_args(pl_ptr(b))[0];
    ASSERT_EQ(b, 777);
  }
  pl_val f = fresh;
  for (unsigned i = 0; i < 2000; i++)
    f = pl_app_args(pl_ptr(f))[0];
  ASSERT_EQ(f, 999);

  rt.t->vsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

typedef struct satb_stress {
  pl_store* s;
  atomic_bool stop;
  uint8_t hashes[8][32];
} satb_stress;

static void* satb_mutator_thread(void* arg) {
  satb_stress* st = arg;
  pl_heap* h = pl_heap_new(65536, st->s);
  pl_thread* t = pl_thread_new(h);
  unsigned iter = 0;
  while (!atomic_load(&st->stop)) {
    pl_store_mutator_enter(st->s);
    pl_val c = iter;
    for (unsigned i = 0; i < 64; i++)
      c = app(st->s, c);
    t->vsp = 0;
    pl_vpush(t, c);
    pl_val p = pl_store_intern_get(st->s, st->hashes[iter & 7]);
    if (p)
      pl_vpush(t, p);
    pl_store_mutator_leave(st->s);
    /* Verify the chain is still valid across pauses. */
    pl_store_mutator_enter(st->s);
    pl_val cur = t->vstack[0];
    for (unsigned i = 0; i < 64; i++)
      cur = pl_app_args(pl_ptr(cur))[0];
    ax_assume(cur == iter, "satb stress chain corrupted");
    if (t->vsp > 1) {
      pl_val body = pl_pin_body(pl_ptr(t->vstack[1]));
      ax_assume(pl_app_args(pl_ptr(body))[0] == 1234, "satb pin corrupted");
    }
    pl_store_mutator_leave(st->s);
    iter++;
  }
  t->vsp = 0;
  pl_thread_free(t);
  pl_heap_free(h);
  return NULL;
}

TEST(gc2, concurrent_satb_mutator_stress) {
  test_rt rt = test_rt_new();
  satb_stress st = {.s = rt.store};
  for (unsigned k = 0; k < 8; k++) {
    memset(st.hashes[k], (int)(0x30 + k), 32);
    (void)pl_store_mk_pin(rt.store, st.hashes[k], app(rt.store, 1234), 0, NULL);
  }
  pthread_t mut;
  ASSERT_EQ(pthread_create(&mut, NULL, satb_mutator_thread, &st), 0);
  for (unsigned c = 0; c < 12; c++) {
    pl_store_gc_request(rt.store);
    (void)pl_store_gc_poll(rt.store);
    struct timespec delay = {.tv_nsec = 2000000};
    nanosleep(&delay, NULL);
    pl_store_gc_wait(rt.store);
  }
  atomic_store(&st.stop, true);
  ASSERT_EQ(pthread_join(mut, NULL), 0);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

static pl_val app_n(pl_store* s, pl_val head, uint32_t n, const pl_val* args) {
  pl_cell* p = pl_store_alloc(s, PL_APP_CELLS(n));
  p[0] = pl_hdr_make(PL_K_APP, PL_F_NORMAL, 0, PL_APP_CELLS(n));
  p[1] = head;
  for (uint32_t i = 0; i < n; i++)
    p[2 + i] = args[i];
  return pl_make(PL_TAG_APP, p);
}

TEST(gc2, freeze_loaded_immortal_spans) {
  test_rt rt = test_rt_new();
  uint8_t h[32];
  memset(h, 0x77, sizeof(h));
  /* Allocate across multiple size classes (including div3 classes 48, 96, 192).
   */
  pl_val args[20];
  for (uint32_t i = 0; i < 20; i++)
    args[i] = i + 1;
  pl_val big = app_n(rt.store, 0, 20, args);
  pl_val mid = app_n(rt.store, big, 4, args);
  pl_val frozen = pl_store_mk_pin(rt.store, h, mid, 0, NULL);
  ASSERT(frozen != 0);
  size_t frozen_bytes = pl_store_gc_stats(rt.store).allocated_bytes;
  ASSERT(frozen_bytes > 0);

  pl_store_gc_freeze_loaded(rt.store);

  /* Allocate dynamic unrooted garbage after freezing. */
  for (unsigned i = 0; i < 128; i++)
    (void)app_n(rt.store, 0, 5, args);
  ASSERT(pl_store_gc_stats(rt.store).allocated_bytes > frozen_bytes);

  /* Collect with zero roots: dynamic garbage must be reclaimed, while frozen
   * objects remain permanently live and interned. */
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, frozen_bytes);
  ASSERT_EQ(pl_store_gc_stats(rt.store).live_bytes, 0);
  ASSERT_EQ(pl_store_intern_get(rt.store, h), frozen);
  test_rt_free(&rt);
}

TEST(gc2, size_classes_fast_div_and_pause1_bitmap) {
  test_rt rt = test_rt_new();
  pl_val chain = 0;
  /* Exercise every slab size class (16..4096) and large extent (>4096). */
  static const uint32_t arities[] = {1,  2,  4,  6,   10,  14,  22,  30,
                                     46, 62, 94, 126, 190, 254, 510, 600};
  pl_val tmp[600];
  for (size_t k = 0; k < sizeof(arities) / sizeof(arities[0]); k++) {
    uint32_t n = arities[k];
    for (uint32_t i = 0; i < n; i++)
      tmp[i] = i;
    tmp[0] = chain;
    chain = app_n(rt.store, 0, n, tmp);
  }
  /* Wrap in a deep actor-local heap chain to stress mark_pause1 dense bitmap.
   */
  pl_vpush(rt.t, chain);
  for (unsigned i = 0; i < 512; i++) {
    pl_gc_reserve(rt.t, PL_APP_CELLS(1));
    pl_val arg = rt.t->vstack[0];
    rt.t->vstack[0] = pl_mk_app_from(rt.t, 0, 1, &arg);
  }
  size_t live_before = pl_store_gc_stats(rt.store).allocated_bytes;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).live_bytes, live_before);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, live_before);
  /* Unroot and confirm full reclamation. */
  rt.t->vsp = 0;
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  test_rt_free(&rt);
}

TEST(gc2, generational_old_heap_remset_satb_and_gc2) {
  test_rt rt = test_rt_new();
  /* Retain a store object inside an actor-heap chain > 3 MiB so the actor
   * upgrades lazily into generational nursery + non-moving buddy/slab old_heap.
   * Use wide nodes so GC_STRESS stays fast instead of O(N^2) on 150k reserves.
   */
  pl_val st_leaf = app(rt.store, 999);
  pl_vpush(rt.t, st_leaf);
  enum { WIDE = 2048 };
  pl_val* args = calloc(WIDE, sizeof(pl_val));
  ax_assume(args != NULL, "oom");
  for (unsigned i = 0; i < 220; i++) {
    pl_gc_reserve(rt.t, PL_APP_CELLS(WIDE));
    args[0] = rt.t->vstack[0];
    rt.t->vstack[0] = pl_mk_app_from(rt.t, 0, WIDE, args);
  }
  free(args);
  pl_gc_collect_now(rt.t);
  ASSERT(rt.heap->old != NULL);
  ASSERT(pl_heap_is_old(rt.heap, pl_ptr(rt.t->vstack[0])));

  /* Create an old-gen thunk, promote it, then update it to point to a fresh
   * nursery object (exercises remembered set + write barrier). */
  pl_gc_reserve(rt.t, PL_THUNK_CELLS);
  pl_val th = pl_mk_thunk(rt.t, 0, 77);
  pl_vpush(rt.t, th);
  pl_gc_collect_now(rt.t);
  th = rt.t->vstack[1];
  ASSERT(pl_heap_is_old(rt.heap, pl_ptr(th)));

  pl_gc_reserve(rt.t, PL_APP_CELLS(1));
  th = rt.t->vstack[1];
  pl_val young_arg = 4242;
  pl_val young = pl_mk_app_from(rt.t, 0, 1, &young_arg);
  pl_thunk_update(rt.t, th, young);
  /* Minor GC must promote `young` via remset and update old-gen `th`! */
  pl_gc_collect_now(rt.t);
  th = rt.t->vstack[1];
  ASSERT_EQ(pl_hdr_kind(pl_ptr(th)[0]), PL_K_IND);
  pl_val resolved = (pl_val)pl_ptr(th)[1];
  ASSERT(pl_heap_is_old(rt.heap, pl_ptr(resolved)));
  ASSERT_EQ(pl_app_args(pl_ptr(resolved))[0], 4242u);

  /* Non-forced GC2 poll must retain st_leaf via old_heap->has_store_ref. */
  size_t st_bytes = pl_store_gc_stats(rt.store).allocated_bytes;
  pl_store_gc_request(rt.store);
  ASSERT(pl_store_gc_poll(rt.store));
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, st_bytes);

  /* Drop chain root, run full old-gen trim + forced GC2: both old-gen and
   * store object must be reclaimed cleanly. */
  rt.t->vsp = 0;
  pl_gc_trim(rt.t);
  ASSERT_EQ(pl_gc_live_cells(rt.heap), 0u);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0u);
  test_rt_free(&rt);
}

TEST(gc2, old_remset_nursery_to_store_nonforced_gc2) {
  test_rt rt = test_rt_new();
  /* Activate generational old_heap with a live >2 MiB chain. */
  pl_vpush(rt.t, 1u);
  enum { WIDE = 2048 };
  pl_val* args = calloc(WIDE, sizeof(pl_val));
  ax_assume(args != NULL, "oom");
  for (unsigned i = 0; i < 220; i++) {
    pl_gc_reserve(rt.t, PL_APP_CELLS(WIDE));
    args[0] = rt.t->vstack[0];
    rt.t->vstack[0] = pl_mk_app_from(rt.t, 0, WIDE, args);
  }
  free(args);
  pl_gc_collect_now(rt.t);
  ASSERT(rt.heap->old != NULL);

  /* Promote a thunk into old_heap (with zero store refs on its span). */
  pl_gc_reserve(rt.t, PL_THUNK_CELLS);
  pl_val th = pl_mk_thunk(rt.t, 0, 55);
  pl_vpush(rt.t, th);
  pl_gc_collect_now(rt.t);
  th = rt.t->vstack[1];
  ASSERT(pl_heap_is_old(rt.heap, pl_ptr(th)));

  /* Allocate a store object reachable ONLY via old-gen th -> nursery Y -> S. */
  pl_val st_only = app(rt.store, 8888);
  size_t st_bytes = pl_store_gc_stats(rt.store).allocated_bytes;
  ASSERT(st_bytes > 0);
  pl_gc_reserve(rt.t, PL_APP_CELLS(1));
  th = rt.t->vstack[1];
  pl_val nursery_y = pl_mk_app_from(rt.t, 0, 1, &st_only);
  pl_thunk_update(rt.t, th, nursery_y);

  /* Non-forced GC2 poll BEFORE any minor GC must trace h->remset -> nursery_y
   * -> st_only and retain st_only! */
  pl_store_gc_request(rt.store);
  ASSERT(pl_store_gc_poll(rt.store));
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, st_bytes);
  pl_val resolved = (pl_val)pl_ptr(rt.t->vstack[1])[1];
  pl_val leaf = pl_app_args(pl_ptr(resolved))[0];
  ASSERT_EQ(pl_app_args(pl_ptr(leaf))[0], 8888u);

  rt.t->vsp = 0;
  pl_gc_trim(rt.t);
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0u);
  test_rt_free(&rt);
}

TEST(gc2, frozen_proxy_resolved_post_freeze) {
  test_rt rt = test_rt_new();
  /* Create an unresolved store proxy and freeze it into an immortal span. */
  pl_val proxy = pl_store_mk_proxy(rt.store, app(rt.store, 42));
  ASSERT(proxy != 0);
  pl_store_gc_freeze_loaded(rt.store);
  size_t frozen_bytes = pl_store_gc_stats(rt.store).allocated_bytes;

  /* Allocate a post-freeze canonical PIN and resolve the frozen proxy to it. */
  uint8_t h[32];
  memset(h, 0x99, sizeof(h));
  pl_val body = app(rt.store, 31415);
  pl_val canon = pl_store_mk_pin(rt.store, h, body, 0, NULL);
  pl_pin_set_target(pl_ptr(proxy), canon);
  size_t after_bytes = pl_store_gc_stats(rt.store).allocated_bytes;
  ASSERT(after_bytes > frozen_bytes);

  /* Collect with zero external roots: the frozen proxy must keep `canon` and
   * its body alive! */
  collect_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, after_bytes);
  ASSERT_EQ(pl_pin_proxy_target(pl_ptr(proxy)), canon);
  ASSERT_EQ(pl_app_args(pl_ptr(pl_pin_body(pl_ptr(canon))))[0], 31415u);
  test_rt_free(&rt);
}
#endif
