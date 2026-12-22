#include "plan/bat.h"
#include "enki/actor.h"

#include <setjmp.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef ENKI_WASM
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include "axsys/fd.h"
#endif

#include "actor_internal.h"
#include "axsys/assume.h"
#include "axsys/clock.h"
#include "axsys/ds.h"
#include "axsys/sha256.h"
#include "plan/build.h"
#include "plan/debug.h"
#include "plan/eval.h"
#include "axsys/allocator.h"
#include "plan/nat.h"
#include "plan/rplan.h"
#include "plan/store.h"

/* Defined with the event-log helpers below; ReadFolder service appears in
 * the scheduler section above that implementation. */
static void er_vals_hash(const pl_val* args, uint32_t argc, uint8_t out[32]);
static uint8_t* er_folder_result_encode(pl_val row, uint64_t* out_n);
static pl_val er_folder_result_build(pl_thread* t, const uint8_t* data,
                                     uint64_t data_n);
#ifndef ENKI_WASM
static void er_actor_rplan_effect(pl_thread* t);

/* The currently executing pool worker, if this OS thread is one.  The
 * adopted root runs on the caller thread and deliberately has no worker. */
static _Thread_local er_mt_worker* er_current_worker;
/* Scheduler whose mutex this OS thread currently owns, or NULL. */
static _Thread_local er_scheduler* er_held_sys;

static void er_mu_lock(er_scheduler* sys) {
  ax_assume(er_held_sys != sys, "recursive scheduler mutex lock");
  pthread_mutex_lock(&sys->mu);
  er_held_sys = sys;
}

static void er_mu_unlock(er_scheduler* sys) {
  ax_assume(er_held_sys == sys, "unlocking unowned scheduler mutex");
  er_held_sys = NULL;
  pthread_mutex_unlock(&sys->mu);
}

static bool er_mu_enter(er_scheduler* sys) {
  if (er_held_sys == sys)
    return false;
  er_mu_lock(sys);
  return true;
}

static void er_mu_leave(er_scheduler* sys, bool acquired) {
  if (acquired)
    er_mu_unlock(sys);
}
#else
static bool er_mu_enter(er_scheduler* sys) {
  AX_UNUSED(sys);
  return false;
}

static void er_mu_leave(er_scheduler* sys, bool acquired) {
  AX_UNUSED(sys);
  AX_UNUSED(acquired);
}
#endif

/*
 * Deterministic single-OS-thread executor.  Everything
 * is FIFO and fuel-driven: scheduling decisions are a pure function of
 * the initial actor set, injections, and the quantum.  Service
 * order on a coordination effect is fixed: a woken receiver is enqueued
 * before the serviced sender resumes.
 *
 * Semantics follow the reaver reference (the semantic oracle):
 *   - Payloads (message bodies, spawn fns) are forced and snapshotted at
 *     initiation, in the sender/parent; reaver shares its heap and
 *     forces lazily at the receiver — an accepted divergence.
 *   - Send/SendCaps to an invalid handle, or a PLAN exception while
 *     normalizing a payload, crashes the *sender* (reaver: host `error`).
 *   - CloseHandle of an unknown handle is a silent no-op (IntMap.delete).
 *   - Recv responds [msg, capsRow]; the empty row is nat 0 (valRow []).
 *   - Cap rows accept live wormholes (or legacy self 0); invalid caps
 *     are an error. Handles can travel as data but cannot be saved.
 */

#define ER_DEFAULT_QUANTUM 65536
#ifdef ENKI_WASM
#define ER_DEFAULT_HEAP_CELLS 8192 /* 64 KiB per semispace (32-bit VA) */
#else
#define ER_DEFAULT_HEAP_CELLS 65536 /* 512 KiB per semispace (demand-paged) */
#endif

/* Struct definitions live in actor_internal.h, shared with http.c. */

#ifdef ENKI_WASM
void er_http_service(er_scheduler* sys, er_actor* a, uint32_t argc,
                     pl_val* args) {
  AX_UNUSED(sys);
  AX_UNUSED(argc);
  AX_UNUSED(args);
  er_crash_msg(a, "Fetch is unavailable in the WASM host");
}

void er_http_pump(er_scheduler* sys) {
  AX_UNUSED(sys);
}

bool er_http_idle(er_scheduler* sys) {
  AX_UNUSED(sys);
  return false;
}

bool er_http_outstanding(const er_scheduler* sys) {
  AX_UNUSED(sys);
  return false;
}

void er_http_wakeup(er_scheduler* sys) {
  AX_UNUSED(sys);
}

bool er_http_mt_pump(er_scheduler* sys) {
  AX_UNUSED(sys);
  return false;
}

void er_http_teardown(er_scheduler* sys) {
  AX_UNUSED(sys);
}
#endif

/* Host mailbox readiness and asynchronous waits. */
static void er_msg_drop_caps(er_scheduler* sys, er_msg* m);

#ifndef ENKI_WASM
/* One byte represents the nonempty state of this FIFO. Only the empty
 * transition removes it. No application callbacks under the queue lock. */
static void er_signal_mail(er_actor* a) {
  if (a->ready[1] < 0)
    return;
  ssize_t n;
  do {
    n = write(a->ready[1], "!", 1);
  } while (n < 0 && errno == EINTR);
  ax_assume(n == 1, "mailbox readiness write");
}

int er_mailbox_watch(er_actor* a) {
  if (!a || !a->adopted)
    return -1;
  pthread_mutex_lock(&a->sys->mu);
  if (a->ready[0] < 0) {
    int p[2];
    if (pipe(p) == 0) {
      if (fcntl(p[0], F_SETFD, FD_CLOEXEC) < 0 ||
          fcntl(p[1], F_SETFD, FD_CLOEXEC) < 0 ||
          fcntl(p[0], F_SETFL, O_NONBLOCK) < 0 ||
          fcntl(p[1], F_SETFL, O_NONBLOCK) < 0) {
        close(p[0]);
        close(p[1]);
      } else {
        a->ready[0] = p[0];
        a->ready[1] = p[1];
        if (a->mbox_head)
          er_signal_mail(a);
      }
    }
  }
  int fd = a->ready[0];
  pthread_mutex_unlock(&a->sys->mu);
  return fd;
}

bool er_mailbox_take(er_actor* a, pl_val* out) {
  if (!a || !a->adopted || !out)
    return false;
  er_scheduler* sys = a->sys;
  pl_store_mutator_enter(sys->store);
  pthread_mutex_lock(&sys->mu);
  bool ok = false;
  while (a->ready[0] >= 0 && a->mbox_head) {
    er_msg* m = a->mbox_head;
    /* Host endpoints receive data, never authority. Keep the prior loan
     * alive while skipping a rejected envelope. */
    ok = !m->ncaps && pl_store_is_data(m->payload);
    if (ok)
      *out = a->result = m->payload;
    a->mbox_head = m->next;
    if (!a->mbox_head) {
      a->mbox_tail = NULL;
      char token;
      ssize_t n;
      do {
        n = read(a->ready[0], &token, 1);
      } while (n < 0 && errno == EINTR);
      ax_assume(n == 1, "mailbox readiness read");
    }
    if (ok) {
      free(m);
      break;
    }
    pthread_mutex_unlock(&sys->mu);
    er_msg_drop_caps(sys, m);
    free(m);
    pthread_mutex_lock(&sys->mu);
  }
  pthread_mutex_unlock(&sys->mu);
  pl_store_mutator_leave(sys->store);
  return ok;
}

void er_mailbox_release(er_actor* a) {
  if (!a || !a->adopted)
    return;
  pthread_mutex_lock(&a->sys->mu);
  a->result = 0;
  pthread_mutex_unlock(&a->sys->mu);
}

void er_mailbox_unwatch(er_actor* a) {
  if (!a || !a->adopted)
    return;
  pthread_mutex_lock(&a->sys->mu);
  a->result = 0;
  if (a->ready[0] >= 0) {
    close(a->ready[0]);
    close(a->ready[1]);
    a->ready[0] = a->ready[1] = -1;
  }
  pthread_mutex_unlock(&a->sys->mu);
}
#endif

/* Native reclamation can finish on the sweeper even with a serial
 * executor. Never enter the store or wait for a GC loan with pool_mu. */
#ifndef ENKI_WASM
#define ER_POOL_LOCK(sys)   pthread_mutex_lock(&(sys)->pool_mu)
#define ER_POOL_UNLOCK(sys) pthread_mutex_unlock(&(sys)->pool_mu)
#else
#define ER_POOL_LOCK(sys)   ((void)0)
#define ER_POOL_UNLOCK(sys) ((void)0)
#endif

static void er_service_unlock(er_scheduler* sys, bool locked);
static void er_service_relock(er_scheduler* sys, bool locked);

/* Mailboxes outlive actor slices and are strong GC2 roots. The collector
 * calls this only after all store mutator scopes have drained. */
static void er_gc2_roots(pl_root_visit visit, void* ctx, void* source) {
  er_scheduler* sys = source;
#ifndef ENKI_WASM
  er_mu_lock(sys);
#endif
  ER_POOL_LOCK(sys);
  for (ptrdiff_t i = 0; i < ax_arrlen(sys->actors); i++) {
    er_actor* a = sys->actors[i];
    if (i + 16 < ax_arrlen(sys->actors))
      __builtin_prefetch(&sys->actors[i + 16]->mbox_head);
    for (er_msg* m = a->mbox_head; m; m = m->next)
      pl_visit_owned(visit, ctx, a, &m->payload);
    if (a->reaped || a->adopted)
      pl_visit_owned(visit, ctx, a, &a->result);
  }
  ER_POOL_UNLOCK(sys);
#ifndef ENKI_WASM
  er_mu_unlock(sys);
#endif
}

er_scheduler* er_scheduler_new(pl_store* store, er_config cfg) {
  ax_assume(store != NULL, "er_scheduler_new: store required");
  er_scheduler* sys = calloc(1, sizeof(*sys));
  ax_assume(sys != NULL, "oom");
#ifndef ENKI_WASM
  ax_assume(pthread_mutex_init(&sys->mu, NULL) == 0, "pthread_mutex_init");
  ax_assume(pthread_cond_init(&sys->cv, NULL) == 0, "pthread_cond_init");
  ax_assume(pthread_mutex_init(&sys->pool_mu, NULL) == 0, "pool mutex");
  ax_assume(pthread_cond_init(&sys->pool_cv, NULL) == 0, "pool condition");
#endif
  static uint64_t next_scope;
  sys->scope = __atomic_add_fetch(&next_scope, 1, __ATOMIC_RELAXED);
  ax_assume(sys->scope != 0, "capability scope exhausted");
  sys->earliest_ns = UINT64_MAX;
  sys->store = store;
  sys->cfg = cfg;
  if (sys->cfg.quantum == 0) {
    const char* q_c = getenv("ENKI_QUANTUM");
    sys->cfg.quantum =
        q_c != NULL && q_c[0] != '\0' ? strtoull(q_c, NULL, 10) : 0;
    if (sys->cfg.quantum == 0)
      sys->cfg.quantum = ER_DEFAULT_QUANTUM;
  }
  if (sys->cfg.root_quantum == 0) {
    const char* q_c = getenv("ENKI_ROOT_QUANTUM");
    sys->cfg.root_quantum =
        q_c != NULL && q_c[0] != '\0' ? strtoull(q_c, NULL, 10) : 0;
    if (sys->cfg.root_quantum == 0)
      sys->cfg.root_quantum = sys->cfg.quantum;
  }
  if (sys->cfg.heap_cells == 0) {
    const char* h_c = getenv("ENKI_ACTOR_HEAP_CELLS");
    sys->cfg.heap_cells =
        h_c != NULL && h_c[0] != '\0' ? strtoull(h_c, NULL, 10) : 0;
    if (sys->cfg.heap_cells == 0)
      sys->cfg.heap_cells = ER_DEFAULT_HEAP_CELLS;
  }
  if (sys->cfg.heap_cells < PL_HEAP_MIN_CELLS)
    sys->cfg.heap_cells = PL_HEAP_MIN_CELLS;
#if defined(__linux__) && !defined(ENKI_WASM)
  /* Bound idle address space to 32 MiB per scheduler. */
  if (sys->cfg.heap_cells <= ER_DEFAULT_HEAP_CELLS) {
    long page = sysconf(_SC_PAGESIZE);
    size_t bytes = sizeof(pl_cell) * sys->cfg.heap_cells;
    if (page > 0 && bytes % (size_t)page == 0)
      sys->spare_slots = (32u << 20) / (2 * bytes);
  }
#endif
  ax_assume(sys->cfg.quantum >= 2, "er_scheduler_new: quantum must be >= 2");
  ax_assume(sys->cfg.root_quantum >= 2,
            "er_scheduler_new: root quantum must be >= 2");
  pl_store_gc_add_roots(store, er_gc2_roots, sys);
  return sys;
}

static void er_actor_roots(pl_root_visit visit, void* gc_ctx, void* ctx) {
  er_actor* a = ctx;
  visit(&a->self_handle, gc_ctx);
}

/* A zero result needs no stored value. Keep addressable host actors,
 * observable results and active scope owners. Slot reuse happens only
 * during registration, serialized with capability resolution. */
static void er_recycle_actor(er_scheduler* sys, er_actor* a) {
  if (a->observed || a->result)
    return;
  if (a->owned) {
    a->owned->owner_finished = true;
    return;
  }
  sys->actors[a->index] = sys->actors[ax_arrlen(sys->actors) - 1];
  sys->actors[a->index]->index = a->index;
  (void)ax_arrpop(sys->actors);
  a->qnext = sys->vacant;
  sys->vacant = a;
}

static er_actor* er_record(er_scheduler* sys, uint64_t id, bool reuse) {
  er_actor* a = reuse && !sys->tracing ? sys->vacant : NULL;
  if (a) {
    sys->vacant = a->qnext;
    *a = (er_actor){0};
  } else {
    a = calloc(1, sizeof(*a));
    ax_assume(a != NULL, "oom");
  }
  a->sys = sys;
  a->id = id;
#ifndef ENKI_WASM
  a->ready[0] = a->ready[1] = -1;
#endif
  a->index = ax_arrlenu(sys->actors);
  ax_arrpush(sys->actors, a);
  return a;
}

static er_actor* er_register(er_scheduler* sys, pl_heap* heap, pl_thread* t,
                             bool adopted, er_actor* parent) {
  ER_POOL_LOCK(sys);
  ax_assume(sys->next_id != UINT64_MAX, "actor ids exhausted");
  er_actor* a = er_record(sys, sys->next_id++, true);
  a->observed = parent == NULL;
  a->parent = parent ? parent->id + 1 : 0;
  ER_POOL_UNLOCK(sys);
  a->heap = heap;
  a->t = t;
  a->t->rplan_no_resources = sys->mode != ER_MODE_LIVE;
  a->t->host = a; /* effect attribution for the pl_io_hook */
#ifndef ENKI_WASM
  a->t->rplan_effect_f = er_actor_rplan_effect;
#endif
  a->adopted = adopted;
  pl_gc_add_root_source(heap, er_actor_roots, a);
  a->self_handle = er_actor_handle(a, a);
  if (!adopted)
    heap->gc2_owned_roots = 2;
  return a;
}

static size_t er_reserve_spares(er_scheduler* sys, size_t n) {
  ER_POOL_LOCK(sys);
  if (n > sys->spare_slots)
    n = sys->spare_slots;
  sys->spare_slots -= n;
  ER_POOL_UNLOCK(sys);
  return n;
}

static void er_return_spares(er_scheduler* sys, pl_heap** heaps, size_t kept,
                             size_t reserved) {
  ER_POOL_LOCK(sys);
  sys->spare_slots += reserved - kept;
  for (size_t i = 0; i < kept; i++)
    ax_arrpush(sys->spare_heaps, heaps[i]);
  ER_POOL_UNLOCK(sys);
}

static er_actor* er_spawn(er_scheduler* sys, er_actor* parent) {
  pl_heap* heap = NULL;
  ER_POOL_LOCK(sys);
  if (ax_arrlen(sys->spare_heaps)) {
    heap = ax_arrpop(sys->spare_heaps);
    sys->spare_slots++;
  }
  ER_POOL_UNLOCK(sys);
  if (heap)
    pl_heap_attach(heap, sys->store);
  else
    heap = pl_heap_new(sys->cfg.heap_cells, sys->store);
  pl_thread* t = pl_thread_new(heap);
  t->rplan_f = true; /* actors exist to perform effects */
  t->rplan_file_root_c = sys->cfg.file_root_c;
  t->rplan_file_mounts = sys->cfg.file_mounts;
  pl_thread_set_host_scope(t, (void*)sys->cfg.file_root_c);
  return er_register(sys, heap, t, false, parent);
}

er_actor* er_scheduler_actor(er_scheduler* sys) {
  return er_spawn(sys, NULL);
}

er_actor* er_scheduler_adopt(er_scheduler* sys, pl_thread* t) {
  ax_assume(pl_heap_store(t->heap) == sys->store,
            "er_scheduler_adopt: thread heap is not on the system store");
  return er_register(sys, t->heap, t, true, NULL);
}

static void er_dispose_scope(er_scope* scope);

void er_scheduler_wait_cleanup(er_scheduler* sys) {
#ifndef ENKI_WASM
  ER_POOL_LOCK(sys);
  if (sys->pending) {
    pl_store_mutator_blocking(sys->store);
    while (sys->pending)
      pthread_cond_wait(&sys->pool_cv, &sys->pool_mu);
  }
  ER_POOL_UNLOCK(sys);
#else
  while (sys->retired) {
    er_scope* scope = sys->retired;
    sys->retired = scope->next;
    er_dispose_scope(scope);
  }
#endif
}

static void er_msg_free_list(er_scheduler* sys, er_msg* head);
static void er_resource_teardown_scheduler(er_scheduler* sys);
static void er_async_teardown(er_scheduler* sys);

void er_scheduler_free(er_scheduler* sys) {
  if (sys == NULL)
    return;
  ax_assume(sys->mt == NULL,
            "er_scheduler_free: free the MT executor before the scheduler");
  er_scheduler_wait_cleanup(sys);
  pl_store_mutator_enter(sys->store);
  pl_store_gc_del_roots(sys->store, er_gc2_roots, sys);
  er_async_teardown(sys);
  er_http_teardown(sys); /* before the actors: transfers reference them */
  er_resource_teardown_scheduler(sys);
  for (ptrdiff_t i = 0; i < ax_arrlen(sys->actors); i++) {
    er_actor* a = sys->actors[i];
#ifndef ENKI_WASM
    if (a->ready[0] >= 0)
      er_mailbox_unwatch(a);
#endif
    er_msg_free_list(sys, a->mbox_head);
    a->mbox_head = a->mbox_tail = NULL;
    if (!a->reaped) { /* a reaped actor already gave these back */
      pl_gc_del_root_source(a->heap, er_actor_roots, a);
      a->t->host = NULL; /* the backpointer dies with the actor */
      a->t->rplan_no_resources = false;
      a->t->rplan_effect_f = NULL;
      if (!a->adopted) { /* adopted threads/heaps stay with the embedder */
        pl_thread_free(a->t);
        pl_heap_free(a->heap);
      }
    }
    free(a->owned);
    free(a);
  }
  ax_arrfree(sys->actors);
  while (sys->vacant) {
    er_actor* a = sys->vacant;
    sys->vacant = a->qnext;
    free(a);
  }
  er_net_teardown(sys);
  while (ax_arrlen(sys->spare_heaps))
    pl_heap_free(ax_arrpop(sys->spare_heaps));
  ax_arrfree(sys->spare_heaps);
#ifndef ENKI_WASM
  ax_arrfree(sys->fds);
  ax_arrfree(sys->readers);
  pthread_cond_destroy(&sys->pool_cv);
  pthread_mutex_destroy(&sys->pool_mu);
  pthread_cond_destroy(&sys->cv);
  pthread_mutex_destroy(&sys->mu);
#endif
  pl_store_mutator_leave(sys->store);
  free(sys);
}

/* ── Small accessors ───────────────────────────────────────────────────── */

static bool er_cancelled(const er_actor* a) {
  return a->cancelled || (a->source && (!a->source->owned ||
                                        a->source->owned->ticket != a->joined));
}

static bool er_retired(const er_actor* a) {
  return a->wait_kind == ER_WAIT_RECV && er_cancelled(a);
}

pl_thread* er_actor_thread(er_actor* a) {
  return er_retired(a) ? NULL : a->t;
}

er_actor_status er_actor_state(const er_actor* a) {
  return er_retired(a) ? ER_ACTOR_HALTED : a->status;
}

uint64_t er_actor_id(const er_actor* a) {
  return a->id;
}

er_actor* er_scheduler_actor_by_id(er_scheduler* sys, uint64_t id) {
  ER_POOL_LOCK(sys);
  er_actor* a = NULL;
  if (id < sys->next_id) {
    /* Lookup is a cold host operation. The only missing ids are finished
     * zero-result children. Materialize their public state on demand. */
    for (size_t i = 0; i < ax_arrlenu(sys->actors); i++)
      if (sys->actors[i]->id == id) {
        a = sys->actors[i];
        break;
      }
    if (!a) {
      a = er_record(sys, id, false);
      a->status = ER_ACTOR_HALTED;
      a->reaped = true;
    }
    a->observed = true;
  }
  ER_POOL_UNLOCK(sys);
  return a;
}

pl_val er_actor_result(er_actor* a) {
  if (er_retired(a))
    return 0;
  ax_assume(a->status == ER_ACTOR_HALTED, "er_actor_result: not halted");
  return a->reaped ? a->result : pl_thread_result(a->t);
}

/* ── Run queue / handle table ──────────────────────────────────────────── */

static bool er_trace(void) {
  static int on = -1;
  if (on < 0)
    on = getenv("ENKI_TRACE") != NULL;
  return on;
}

static void er_lend_heap(er_actor* a) {
  if (a->heap->gc2_owned_roots == a->heap->nroots)
    pl_gc_freeze(a->heap);
}

void er_enqueue(er_actor* a) {
  er_lend_heap(a);
  if (er_trace())
    fprintf(stderr, "[trace] enqueue actor=%llu\n", (unsigned long long)a->id);
#ifndef ENKI_WASM
  /* The MT root never enters the shared run queue: only its controller runs
   * it (er_mt_executor_drive polls root->status), and queueing it made every
   * root slice walk the queue to take it back out. */
  er_mt_executor* ex = a->sys->mt;
  if (ex != NULL && ex->root == a) {
    pthread_cond_signal(&ex->controller_cv);
    return;
  }
#endif
  a->qnext = NULL;
  if (a->sys->qtail != NULL)
    a->sys->qtail->qnext = a;
  else
    a->sys->qhead = a;
  a->sys->qtail = a;
#ifndef ENKI_WASM
  pthread_cond_signal(&a->sys->cv);
#endif
}

static er_actor* er_dequeue(er_scheduler* sys) {
  er_actor* a = sys->qhead;
  if (a != NULL) {
    sys->qhead = a->qnext;
    if (sys->qhead == NULL)
      sys->qtail = NULL;
    a->qnext = NULL;
  }
  return a;
}

static bool er_remove_from_queue(er_scheduler* sys, er_actor* target) {
  er_actor* prev = NULL;
  for (er_actor* a = sys->qhead; a != NULL; a = a->qnext) {
    if (a != target) {
      prev = a;
      continue;
    }
    if (prev != NULL)
      prev->qnext = a->qnext;
    else
      sys->qhead = a->qnext;
    if (sys->qtail == a)
      sys->qtail = prev;
    a->qnext = NULL;
    return true;
  }
  return false;
}

static er_actor* er_dequeue_spawned(er_scheduler* sys) {
  for (er_actor* a = sys->qhead; a != NULL; a = a->qnext) {
    if (!a->adopted) {
      (void)er_remove_from_queue(sys, a);
      if (er_trace())
        fprintf(stderr, "[trace] dequeue-spawned actor=%llu\n",
                (unsigned long long)a->id);
      return a;
    }
  }
  return NULL;
}

/* Host-only identity and bytes: never scanned or persisted as PLAN data. */
static const char er_handle_type;
typedef struct er_capability {
  uint64_t scope;
  er_ref target; /* NULL slot after CloseHandle */
} er_capability;

pl_val er_actor_handle(er_actor* owner, er_actor* target) {
  ax_assume(owner->sys == target->sys, "capability crosses scheduler scopes");
  er_capability cap = {.scope = owner->sys->scope,
                       .target = {target, target->id}};
  pl_thread* t = owner->t;
  return pl_mk_handle(t, &er_handle_type, &cap, sizeof(cap));
}

static er_capability* er_handle_cap(er_actor* a, pl_val h) {
  if (h == 0) /* compatibility for the old self literal, no lookup table */
    h = a->self_handle;
  h = pl_resolve(h);
  er_capability* cap = pl_handle_data(h, &er_handle_type);
  if (cap == NULL || pl_handle_size(h) != sizeof(*cap) ||
      cap->scope != a->sys->scope)
    return NULL;
  return cap;
}

/* Resolve under scheduler ownership. A closed wrapper is invalid, while
 * a valid wrapper for a finished actor still names a silent mailbox. */
static er_actor* er_resolve(er_ref ref) {
  return ref.slot && ref.slot->id == ref.id ? ref.slot : NULL;
}

static er_actor* er_handle_get(er_actor* a, pl_val h) {
  er_capability* cap = er_handle_cap(a, h);
  return cap ? er_resolve(cap->target) : NULL;
}

/* ── Actor-owned resource scopes & shared capabilities ─────────────────── */

static const char er_resource_type;

typedef struct er_resource_box {
  uint64_t scope;
  er_resource* res;
  bool revoked;
} er_resource_box;

static void er_resource_close_once(er_resource* res) {
  if (!__atomic_exchange_n(&res->closed, true, __ATOMIC_ACQ_REL)) {
    if (res->close_fn != NULL)
      res->close_fn(res->state);
  }
}

void er_resource_retain(er_resource* res) {
  __atomic_add_fetch(&res->refs, 1u, __ATOMIC_RELAXED);
}

void er_resource_release(er_resource* res) {
  if (res == NULL)
    return;
  if (__atomic_sub_fetch(&res->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    er_resource_close_once(res);
    if (res->drop_fn != NULL)
      res->drop_fn(res->state);
    free(res);
  }
}

bool er_resource_is_alive(const er_resource* res) {
  if (res == NULL)
    return false;
  return !__atomic_load_n(&res->admin_revoked, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n(&res->closed, __ATOMIC_ACQUIRE);
}

static void er_resource_gc_drop(void* ctx) {
  er_resource_release((er_resource*)ctx);
}

static void er_resource_link_locked(er_resource** head, er_resource* res) {
  ax_assume(!res->in_scope, "er_resource already attached to a scope");
  res->scope_prev = NULL;
  res->scope_next = *head;
  if (*head != NULL)
    (*head)->scope_prev = res;
  *head = res;
  res->in_scope = true;
}

static void er_resource_unlink_locked(er_resource** head, er_resource* res) {
  if (!res->in_scope)
    return;
  if (res->scope_prev != NULL)
    res->scope_prev->scope_next = res->scope_next;
  else
    *head = res->scope_next;
  if (res->scope_next != NULL)
    res->scope_next->scope_prev = res->scope_prev;
  res->scope_prev = res->scope_next = NULL;
  res->in_scope = false;
}

static pl_val er_resource_wrap(pl_thread* t, uint64_t scope, er_resource* res) {
  er_resource_box box = {.scope = scope, .res = res, .revoked = false};
  return pl_mk_resource(t, &er_resource_type, &box, sizeof(box),
                        er_resource_gc_drop, res);
}

static er_resource_box* er_resource_box_get(const er_scheduler* sys, pl_val h) {
  h = pl_resolve(h);
  er_resource_box* box = pl_handle_data(h, &er_resource_type);
  if (box == NULL || pl_handle_size(h) != sizeof(*box) ||
      box->scope != sys->scope)
    return NULL;
  return box;
}

pl_val er_resource_new_owned(er_actor* owner, const void* kind, void* state,
                             er_resource_close_fn close_fn,
                             er_resource_drop_fn drop_fn) {
  ax_assume(owner != NULL && owner->sys != NULL && owner->t != NULL,
            "er_resource_new_owned: live owner actor required");
  er_scheduler* sys = owner->sys;
  er_resource* res = calloc(1, sizeof(*res));
  ax_assume(res != NULL, "oom");
  res->scope = sys->scope;
  res->kind = kind;
  res->state = state;
  res->close_fn = close_fn;
  res->drop_fn = drop_fn;
  res->ownership = ER_RES_OWNED;
  __atomic_store_n(&res->refs, 2u, __ATOMIC_RELAXED); /* scope + handle */
  pl_val h = er_resource_wrap(owner->t, sys->scope, res);
  bool acq = er_mu_enter(sys);
  res->owner = owner;
  er_resource_link_locked(&owner->scope_head, res);
  er_mu_leave(sys, acq);
  return h;
}

pl_val er_resource_new_shared(er_scheduler* sys, pl_thread* t, const void* kind,
                              void* state, er_resource_close_fn close_fn,
                              er_resource_drop_fn drop_fn) {
  ax_assume(sys != NULL && t != NULL,
            "er_resource_new_shared: scheduler and thread required");
  er_resource* res = calloc(1, sizeof(*res));
  ax_assume(res != NULL, "oom");
  res->scope = sys->scope;
  res->kind = kind;
  res->state = state;
  res->close_fn = close_fn;
  res->drop_fn = drop_fn;
  res->ownership = ER_RES_SHARED;
  __atomic_store_n(&res->refs, 2u, __ATOMIC_RELAXED); /* scheduler + handle */
  pl_val h = er_resource_wrap(t, sys->scope, res);
  bool acq = er_mu_enter(sys);
  er_resource_link_locked(&sys->shared_res_head, res);
  er_mu_leave(sys, acq);
  return h;
}

er_resource_status er_resource_lookup_retain(const er_actor* a, pl_val handle,
                                             const void* kind,
                                             er_resource** out_res) {
  if (out_res != NULL)
    *out_res = NULL;
  if (a == NULL || a->sys == NULL)
    return ER_RES_ERR_NOT_HANDLE;
  pl_val h = pl_resolve(handle);
  er_resource_box* box = pl_handle_data(h, &er_resource_type);
  if (box == NULL || pl_handle_size(h) != sizeof(*box))
    return ER_RES_ERR_NOT_HANDLE;
  er_resource* res = box->res;
  if (res->kind != kind)
    return ER_RES_ERR_NOT_HANDLE;
  if (box->scope != a->sys->scope)
    return ER_RES_ERR_STALE;
  if (__atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&res->admin_revoked, __ATOMIC_ACQUIRE))
    return ER_RES_ERR_REVOKED;
  if (__atomic_load_n(&res->closed, __ATOMIC_ACQUIRE))
    return ER_RES_ERR_CLOSED;
  if (out_res != NULL) {
    er_resource_retain(res);
    *out_res = res;
  }
  return ER_RES_OK;
}

er_resource_status er_resource_lookup(const er_actor* a, pl_val handle,
                                      const void* kind, void** out_state) {
  if (out_state != NULL)
    *out_state = NULL;
  if (a == NULL || a->sys == NULL)
    return ER_RES_ERR_NOT_HANDLE;
  pl_val h = pl_resolve(handle);
  er_resource_box* box = pl_handle_data(h, &er_resource_type);
  if (box == NULL || pl_handle_size(h) != sizeof(*box))
    return ER_RES_ERR_NOT_HANDLE;
  er_resource* res = box->res;
  if (res->kind != kind)
    return ER_RES_ERR_NOT_HANDLE;
  if (box->scope != a->sys->scope)
    return ER_RES_ERR_STALE;
  if (__atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&res->admin_revoked, __ATOMIC_ACQUIRE))
    return ER_RES_ERR_REVOKED;
  if (__atomic_load_n(&res->closed, __ATOMIC_ACQUIRE))
    return ER_RES_ERR_CLOSED;
  if (out_state != NULL)
    *out_state = res->state;
  return ER_RES_OK;
}

void* er_resource_get(const er_actor* a, pl_val handle, const void* kind) {
  void* state = NULL;
  return er_resource_lookup(a, handle, kind, &state) == ER_RES_OK ? state
                                                                  : NULL;
}

bool er_resource_is_closed(const er_actor* a, pl_val handle, const void* kind) {
  if (a == NULL || a->sys == NULL)
    return false;
  er_resource_box* box = er_resource_box_get(a->sys, handle);
  if (box == NULL || box->res->kind != kind)
    return false;
  return __atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&box->res->closed, __ATOMIC_ACQUIRE);
}

static void er_async_revoke_resource_locked(er_scheduler* sys, er_resource* res,
                                            er_async_cancel_fn** cancels,
                                            void*** cancel_ctxs);

static void er_run_cancel_list(er_async_cancel_fn* cancels, void** ctxs) {
  for (ptrdiff_t i = 0; i < ax_arrlen(cancels); i++)
    if (cancels[i] != NULL)
      cancels[i](ctxs[i]);
  ax_arrfree(cancels);
  ax_arrfree(ctxs);
}

/* One close edge, including owner retirement and a failed SendCaps. A
 * wait cannot bind after the edge, and callbacks run outside the lock. */
static void er_resource_retire(er_scheduler* sys, er_resource* res,
                               bool locked) {
  er_async_cancel_fn* cancels = NULL;
  void** cancel_ctxs = NULL;
  bool acq = locked ? false : er_mu_enter(sys);
  bool first = !__atomic_exchange_n(&res->closed, true, __ATOMIC_ACQ_REL);
  if (first)
    er_async_revoke_resource_locked(sys, res, &cancels, &cancel_ctxs);
  if (locked)
    er_service_unlock(sys, true);
  else
    er_mu_leave(sys, acq);
  if (first && res->close_fn)
    res->close_fn(res->state);
  er_run_cancel_list(cancels, cancel_ctxs);
  if (locked)
    er_service_relock(sys, true);
}

static void er_resource_close_detached_list(er_scheduler* sys,
                                            er_resource* head) {
  while (head != NULL) {
    er_resource* next = head->scope_next;
    head->scope_prev = head->scope_next = NULL;
    er_resource_retire(sys, head, false);
    er_resource_release(head);
    head = next;
  }
}

static bool er_resource_close_box_impl(er_scheduler* sys, er_resource_box* box,
                                       bool admin_revoke, bool locked) {
  if (!admin_revoke &&
      __atomic_exchange_n(&box->revoked, true, __ATOMIC_ACQ_REL))
    return true;
  er_resource* res = box->res;
  if (admin_revoke)
    __atomic_store_n(&res->admin_revoked, true, __ATOMIC_RELEASE);
  if (!admin_revoke && res->ownership == ER_RES_SHARED)
    return true; /* CloseHandle on a shared wrapper revokes only this wrapper */

  bool detached = false;
  bool acq = locked ? false : er_mu_enter(sys);
  if (res->in_scope) {
    if (res->ownership == ER_RES_OWNED && res->owner != NULL) {
      er_resource_unlink_locked(&res->owner->scope_head, res);
      res->owner = NULL;
      detached = true;
    } else if (res->ownership == ER_RES_SHARED) {
      er_resource_unlink_locked(&sys->shared_res_head, res);
      detached = true;
    }
  }
  er_mu_leave(sys, acq);
  er_resource_retire(sys, res, locked);
  if (detached)
    er_resource_release(res);
  return true;
}

bool er_resource_close_handle(er_actor* a, pl_val handle) {
  if (a == NULL || a->sys == NULL)
    return false;
  er_resource_box* box = er_resource_box_get(a->sys, handle);
  if (box == NULL)
    return false;
#ifndef ENKI_WASM
  bool locked = er_held_sys == a->sys;
#else
  bool locked = false;
#endif
  return er_resource_close_box_impl(a->sys, box, false, locked);
}

bool er_resource_revoke(er_scheduler* sys, pl_val handle) {
  if (sys == NULL)
    return false;
  er_resource_box* box = er_resource_box_get(sys, handle);
  if (box == NULL)
    return false;
#ifndef ENKI_WASM
  bool locked = er_held_sys == sys;
#else
  bool locked = false;
#endif
  return er_resource_close_box_impl(sys, box, true, locked);
}

static er_resource* er_actor_detach_scope_locked(er_actor* a) {
  er_resource* head = a->scope_head;
  a->scope_head = NULL;
  for (er_resource* r = head; r != NULL; r = r->scope_next) {
    r->owner = NULL;
    r->in_scope = false;
  }
  return head;
}

static void er_resource_teardown_scheduler(er_scheduler* sys) {
  er_resource* shared = sys->shared_res_head;
  sys->shared_res_head = NULL;
  for (er_resource* r = shared; r != NULL; r = r->scope_next)
    r->in_scope = false;
  er_resource_close_detached_list(sys, shared);
  for (size_t i = 0; i < ax_arrlenu(sys->actors); i++) {
    er_resource* owned = er_actor_detach_scope_locked(sys->actors[i]);
    er_resource_close_detached_list(sys, owned);
  }
}

static void er_msg_drop_caps(er_scheduler* sys, er_msg* m) {
  for (uint32_t i = 0; i < m->ncaps; i++) {
    if (m->caps[i].kind == ER_CAP_RESOURCE_OWNED) {
      er_resource_retire(sys, m->caps[i].res, false);
      er_resource_release(m->caps[i].res);
    } else if (m->caps[i].kind == ER_CAP_RESOURCE_SHARED) {
      er_resource_release(m->caps[i].res);
    }
  }
}

static void er_msg_free_list(er_scheduler* sys, er_msg* head) {
  while (head != NULL) {
    er_msg* next = head->next;
    er_msg_drop_caps(sys, head);
    free(head);
    head = next;
  }
}

/* ── Generalized non-binding async waits & completion queue ────────────── */

static void er_async_unlink_active_locked(er_scheduler* sys, er_async_wait* w) {
  if (!w->active)
    return;
  if (w->prev_active != NULL)
    w->prev_active->next_active = w->next_active;
  else
    sys->async_active_head = w->next_active;
  if (w->next_active != NULL)
    w->next_active->prev_active = w->prev_active;
  w->prev_active = w->next_active = NULL;
  w->active = false;
#ifndef ENKI_WASM
  if (w->fd_key)
    sys->fd_count--;
#endif
}

static void er_async_push_done_locked(er_scheduler* sys, er_async_wait* w) {
  w->next_done = NULL;
  if (sys->async_done_tail != NULL)
    sys->async_done_tail->next_done = w;
  else
    sys->async_done_head = w;
  sys->async_done_tail = w;
}

static void er_async_wake_scheduler_locked(er_scheduler* sys) {
#ifndef ENKI_WASM
  pthread_cond_broadcast(&sys->cv);
  if (sys->mt != NULL)
    pthread_cond_signal(&sys->mt->controller_cv);
#endif
  er_http_wakeup(sys);
}

void er_async_wait_retain(er_async_wait* wait) {
  ax_assume(wait != NULL, "er_async_wait_retain: NULL wait");
  __atomic_add_fetch(&wait->refs, 1u, __ATOMIC_RELAXED);
}

void er_async_wait_release(er_async_wait* wait) {
  if (wait == NULL)
    return;
  if (__atomic_sub_fetch(&wait->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    if (wait->drop_result != NULL)
      wait->drop_result(wait->result_ctx);
    if (wait->cancel_drop != NULL)
      wait->cancel_drop(wait->cancel_result_ctx);
    if (wait->timeout_drop != NULL)
      wait->timeout_drop(wait->timeout_ctx);
    if (wait->revoke_drop != NULL)
      wait->revoke_drop(wait->revoke_ctx);
    if (wait->bound_res != NULL)
      er_resource_release(wait->bound_res);
#ifndef ENKI_WASM
    if (wait->fd_key)
      (void)ax_fd_release(wait->fd_key - 1);
#endif
    free(wait);
  }
}

static er_async_wait* er_async_park_internal(er_scheduler* sys, er_actor* a,
                                             const er_async_park_opts* opts,
                                             uint32_t initial_refs) {
  ax_assume(sys != NULL && a != NULL && a->sys == sys,
            "er_async_park: invalid scheduler or actor");
  er_async_wait* w = calloc(1, sizeof(*w));
  ax_assume(w != NULL, "oom");
  w->sys = sys;
  w->actor = a;
  if (opts != NULL) {
    w->cancel = opts->cancel;
    w->cancel_ctx = opts->cancel_ctx;
    w->cancel_build = opts->on_cancel;
    w->cancel_drop = opts->drop_cancel;
    w->cancel_result_ctx = opts->cancel_result_ctx;
    w->has_deadline = opts->has_deadline;
    w->deadline_ns = opts->deadline_ns;
    w->timeout_build = opts->on_timeout;
    w->timeout_drop = opts->drop_timeout;
    w->timeout_ctx = opts->timeout_ctx;
  }
  __atomic_store_n(&w->refs, initial_refs, __ATOMIC_RELAXED);

  bool acq = er_mu_enter(sys);
  ax_assume(a->wait_kind == ER_WAIT_NONE && a->async_wait == NULL,
            "er_async_park: actor already parked");
  a->status = ER_ACTOR_BLOCKED;
  a->wait_kind = ER_WAIT_ASYNC;
  a->async_wait = w;
  w->active = true;
  w->next_active = sys->async_active_head;
  if (sys->async_active_head != NULL)
    sys->async_active_head->prev_active = w;
  sys->async_active_head = w;
  sys->async_inflight_n++;
  if (w->has_deadline && w->deadline_ns < sys->earliest_ns) {
    sys->earliest_ns = w->deadline_ns;
    er_async_wake_scheduler_locked(sys);
  }
  er_mu_leave(sys, acq);
  return w;
}

er_async_wait* er_async_park(er_scheduler* sys, er_actor* a,
                             er_async_cancel_fn cancel, void* cancel_ctx) {
  er_async_park_opts opts = {.cancel = cancel, .cancel_ctx = cancel_ctx};
  return er_async_park_internal(sys, a, &opts, 1u);
}

er_async_wait* er_async_park_opts_start(er_scheduler* sys, er_actor* a,
                                        const er_async_park_opts* opts) {
  return er_async_park_internal(sys, a, opts, 2u);
}

static bool er_async_cancel_live_impl(er_scheduler* sys, er_actor* target,
                                      bool locked) {
  if (sys == NULL || target == NULL || target->sys != sys)
    return false;
  er_async_cancel_fn cancel = NULL;
  void* cancel_ctx = NULL;
  bool won = false;
  bool acq = locked ? false : er_mu_enter(sys);
  if (target->status == ER_ACTOR_BLOCKED &&
      target->wait_kind == ER_WAIT_ASYNC && target->async_wait != NULL) {
    er_async_wait* w = target->async_wait;
    if (!w->completed && !w->canceled) {
      w->completed = true;
      w->canceled = true;
      w->build = w->cancel_build;
      w->drop_result = w->cancel_drop;
      w->result_ctx = w->cancel_result_ctx;
      w->cancel_build = NULL;
      w->cancel_drop = NULL;
      w->cancel_result_ctx = NULL;
      cancel = w->cancel;
      cancel_ctx = w->cancel_ctx;
      w->cancel = NULL;
      er_async_unlink_active_locked(sys, w);
      er_async_push_done_locked(sys, w);
      er_async_wake_scheduler_locked(sys);
      won = true;
    }
  }
  if (locked) {
    if (cancel != NULL) {
      er_service_unlock(sys, true);
      cancel(cancel_ctx);
      er_service_relock(sys, true);
    }
  } else {
    er_mu_leave(sys, acq);
    if (cancel != NULL)
      cancel(cancel_ctx);
  }
  return won;
}

bool er_async_cancel_actor(er_scheduler* sys, er_actor* target) {
  if (sys == NULL || target == NULL)
    return false;
#ifndef ENKI_WASM
  bool locked = er_held_sys == sys;
#else
  bool locked = false;
#endif
  return er_async_cancel_live_impl(sys, target, locked);
}

void er_async_set_deadline(er_async_wait* wait, uint64_t deadline_ns,
                           er_async_build_fn on_timeout,
                           er_async_drop_fn drop_timeout, void* timeout_ctx) {
  ax_assume(wait != NULL && wait->sys != NULL, "er_async_set_deadline: NULL");
  er_scheduler* sys = wait->sys;
  bool acq = er_mu_enter(sys);
  if (!wait->completed && !wait->canceled) {
    wait->has_deadline = true;
    wait->deadline_ns = deadline_ns;
    if (deadline_ns < sys->earliest_ns)
      sys->earliest_ns = deadline_ns;
    wait->timeout_build = on_timeout;
    wait->timeout_drop = drop_timeout;
    wait->timeout_ctx = timeout_ctx;
    er_async_wake_scheduler_locked(sys);
  } else if (drop_timeout != NULL) {
    drop_timeout(timeout_ctx);
  }
  er_mu_leave(sys, acq);
}

bool er_async_bind_resource(er_async_wait* wait, const er_actor* a,
                            pl_val resource_handle, er_async_build_fn on_revoke,
                            er_async_drop_fn drop_revoke, void* revoke_ctx) {
  ax_assume(wait != NULL && a != NULL && wait->sys == a->sys,
            "er_async_bind_resource: invalid wait or actor");
  er_scheduler* sys = wait->sys;
  er_resource_box* box = er_resource_box_get(sys, resource_handle);
  if (box == NULL || __atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&box->res->closed, __ATOMIC_ACQUIRE))
    return false;
  bool acq = er_mu_enter(sys);
  bool ok = !wait->completed && !wait->canceled && !wait->bound_res &&
            !__atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE) &&
            er_resource_is_alive(box->res);
  if (ok) {
    er_resource_retain(box->res);
    wait->bound_res = box->res;
    wait->revoke_build = on_revoke;
    wait->revoke_drop = drop_revoke;
    wait->revoke_ctx = revoke_ctx;
  }
  er_mu_leave(sys, acq);
  return ok;
}

bool er_async_complete(er_async_wait* wait, er_async_build_fn build,
                       er_async_drop_fn drop_result, void* result_ctx) {
  ax_assume(wait != NULL && wait->sys != NULL, "er_async_complete: NULL wait");
  er_scheduler* sys = wait->sys;
  bool acq = er_mu_enter(sys);
  if (wait->completed || wait->canceled) {
    er_mu_leave(sys, acq);
    return false;
  }
  wait->completed = true;
  wait->build = build;
  wait->drop_result = drop_result;
  wait->result_ctx = result_ctx;
  er_async_unlink_active_locked(sys, wait);
  er_async_push_done_locked(sys, wait);
  er_async_wake_scheduler_locked(sys);
  er_mu_leave(sys, acq);
  return true;
}

size_t er_async_inflight_count(const er_scheduler* sys) {
  return sys->async_inflight_n;
}

static bool er_async_outstanding_locked(const er_scheduler* sys) {
  return sys->async_inflight_n > 0 || sys->async_done_head != NULL;
}

bool er_async_next_timeout_ms_locked(const er_scheduler* sys,
                                     uint64_t* out_ms) {
  if (sys->earliest_ns == UINT64_MAX)
    return false;
  uint64_t now = ax_monotonic_ns();
  uint64_t ns = sys->earliest_ns <= now ? 0 : sys->earliest_ns - now;
  *out_ms = ns / 1000000 + (ns % 1000000 != 0);
  return true;
}

bool er_async_has_ready_locked(const er_scheduler* sys) {
  return sys->async_done_head != NULL ||
         (sys->earliest_ns != UINT64_MAX &&
          sys->earliest_ns <= ax_monotonic_ns());
}

#ifndef ENKI_WASM
/* Keep submillisecond precision for absolute animation deadlines. */
static void er_async_sleep_locked(er_scheduler* sys) {
  uint64_t ns = sys->earliest_ns;
  if (ns == UINT64_MAX) {
    pthread_cond_wait(&sys->cv, &sys->mu);
    return;
  }
#ifdef __APPLE__
  uint64_t now = ax_monotonic_ns();
  ns = ns <= now ? 0 : ns - now;
#endif
  struct timespec deadline = {(time_t)(ns / 1000000000),
                              (long)(ns % 1000000000)};
#ifdef __APPLE__
  (void)pthread_cond_timedwait_relative_np(&sys->cv, &sys->mu, &deadline);
#elif defined(__linux__)
  (void)pthread_cond_clockwait(&sys->cv, &sys->mu, CLOCK_MONOTONIC, &deadline);
#else
  uint64_t ms;
  if (er_async_next_timeout_ms_locked(sys, &ms))
    (void)ax_cond_timedwait_ms(&sys->cv, &sys->mu, ms);
#endif
}

static pl_val er_wait_result(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(t);
  *is_exn = false;
  return (uintptr_t)ctx;
}

static pl_val er_tick(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(t);
  AX_UNUSED(ctx);
  *is_exn = false;
  return ax_monotonic_ns();
}

/* Poll only borrowed descriptor interests. A retained token keeps the fd
 * valid across cancellation. Timer and delivery races all settle through
 * the shared async completion queue. */
static bool er_wait_pump(er_scheduler* sys, bool locked, bool idle) {
  if (!sys->fd_count || sys->polling)
    return false;
  uint64_t now = ax_monotonic_ns();
  if (!idle && sys->polled_ms == now / 1000000)
    return false;
  sys->polled_ms = now / 1000000;
  sys->polling = true;
  ax_arrsetlen(sys->fds, sys->fd_count);
  ax_arrsetlen(sys->readers, sys->fd_count);
  size_t count = 0;
  for (er_async_wait* w = sys->async_active_head; w; w = w->next_active) {
    if (!w->fd_key)
      continue;
    er_async_wait_retain(w);
    sys->readers[count] = w;
    sys->fds[count++] = (struct pollfd){.fd = w->fd, .events = POLLIN};
  }
  uint64_t timeout =
      idle && sys->earliest_ns > now ? sys->earliest_ns - now : 0;
  if (timeout > 4000000)
    timeout = 4000000;
  if (timeout) {
    if (locked)
      er_mu_unlock(sys);
    pl_store_mutator_park(sys->store);
  }
#ifdef __linux__
  struct timespec delay = {.tv_nsec = (long)timeout};
  int rc = ppoll(sys->fds, count, &delay, NULL);
#else
  int rc = poll(sys->fds, count, (int)((timeout + 999999) / 1000000));
#endif
  if (timeout) {
    pl_store_mutator_unpark(sys->store);
    if (locked)
      er_mu_lock(sys);
  }
  for (size_t i = 0; i < count; i++) {
    er_async_wait* w = sys->readers[i];
    if (rc > 0 && sys->fds[i].revents) {
      uintptr_t result = sys->fds[i].revents & POLLNVAL ? 3 : 1;
      (void)er_async_complete(w, er_wait_result, NULL, (void*)result);
    }
    er_async_wait_release(w);
  }
  sys->polling = false;
  return true;
}
#else
#define er_wait_pump(sys, locked, idle) false
#endif

static void er_async_revoke_resource_locked(er_scheduler* sys, er_resource* res,
                                            er_async_cancel_fn** cancels,
                                            void*** cancel_ctxs) {
  for (er_async_wait* w = sys->async_active_head; w != NULL;) {
    er_async_wait* next = w->next_active;
    if (w->bound_res == res && !w->completed && !w->canceled) {
      w->completed = true;
      w->build = w->revoke_build;
      w->drop_result = w->revoke_drop;
      w->result_ctx = w->revoke_ctx;
      w->revoke_build = NULL;
      w->revoke_drop = NULL;
      w->revoke_ctx = NULL;
      if (w->cancel != NULL) {
        ax_arrpush(*cancels, w->cancel);
        ax_arrpush(*cancel_ctxs, w->cancel_ctx);
        w->cancel = NULL;
      }
      er_async_unlink_active_locked(sys, w);
      er_async_push_done_locked(sys, w);
      er_async_wake_scheduler_locked(sys);
    }
    w = next;
  }
}

static void er_async_expire_timers_locked(er_scheduler* sys,
                                          er_async_cancel_fn** cancels,
                                          void*** cancel_ctxs) {
  if (sys->earliest_ns == UINT64_MAX)
    return;
  uint64_t now = ax_monotonic_ns();
  if (now < sys->earliest_ns)
    return;
  sys->earliest_ns = UINT64_MAX;
  for (er_async_wait* w = sys->async_active_head; w != NULL;) {
    er_async_wait* next = w->next_active;
    if (w->has_deadline && w->deadline_ns <= now && !w->completed &&
        !w->canceled) {
      w->completed = true;
      w->build = w->timeout_build;
      w->drop_result = w->timeout_drop;
      w->result_ctx = w->timeout_ctx;
      w->timeout_build = NULL;
      w->timeout_drop = NULL;
      w->timeout_ctx = NULL;
      if (w->cancel != NULL) {
        ax_arrpush(*cancels, w->cancel);
        ax_arrpush(*cancel_ctxs, w->cancel_ctx);
        w->cancel = NULL;
      }
      er_async_unlink_active_locked(sys, w);
      er_async_push_done_locked(sys, w);
    } else if (w->has_deadline && w->deadline_ns < sys->earliest_ns) {
      sys->earliest_ns = w->deadline_ns;
    }
    w = next;
  }
}

static void er_async_cancel_actor_impl(er_scheduler* sys, er_actor* a,
                                       bool locked) {
  er_async_cancel_fn cancel = NULL;
  void* cancel_ctx = NULL;
  er_async_wait* release_w = NULL;
  bool acq = locked ? false : er_mu_enter(sys);
  if (a->wait_kind == ER_WAIT_ASYNC && a->async_wait != NULL) {
    er_async_wait* w = a->async_wait;
    a->async_wait = NULL;
    a->wait_kind = ER_WAIT_NONE;
    ax_assume(sys->async_inflight_n > 0, "async_inflight_n underflow");
    sys->async_inflight_n--;
    w->actor = NULL;
    if (!w->completed && !w->canceled) {
      w->canceled = true;
      cancel = w->cancel;
      cancel_ctx = w->cancel_ctx;
      w->cancel = NULL;
      er_async_unlink_active_locked(sys, w);
      release_w = w;
    }
  }
  if (locked) {
    if (cancel != NULL || release_w != NULL) {
      er_service_unlock(sys, true);
      if (cancel != NULL)
        cancel(cancel_ctx);
      if (release_w != NULL)
        er_async_wait_release(release_w);
      er_service_relock(sys, true);
    }
  } else {
    er_mu_leave(sys, acq);
    if (cancel != NULL)
      cancel(cancel_ctx);
    if (release_w != NULL)
      er_async_wait_release(release_w);
  }
}

static bool er_async_pump(er_scheduler* sys, bool locked) {
  bool resumed_any = false;
  bool acq = locked ? false : er_mu_enter(sys);
  for (;;) {
    er_async_cancel_fn* cancels = NULL;
    void** cancel_ctxs = NULL;
    er_async_expire_timers_locked(sys, &cancels, &cancel_ctxs);
    if (ax_arrlen(cancels) > 0) {
      if (locked)
        er_service_unlock(sys, true);
      else
        er_mu_leave(sys, acq);
      er_run_cancel_list(cancels, cancel_ctxs);
      if (locked)
        er_service_relock(sys, true);
      else
        acq = er_mu_enter(sys);
    }
    er_async_wait* w = sys->async_done_head;
    if (w == NULL)
      break;
    sys->async_done_head = w->next_done;
    if (sys->async_done_head == NULL)
      sys->async_done_tail = NULL;
    w->next_done = NULL;

    er_actor* a = w->actor;
    er_async_build_fn build = w->build;
    er_async_drop_fn drop = w->drop_result;
    void* ctx = w->result_ctx;
    w->actor = NULL;
    w->build = NULL;
    w->drop_result = NULL;
    w->result_ctx = NULL;

    bool live = a != NULL && a->status == ER_ACTOR_BLOCKED &&
                a->wait_kind == ER_WAIT_ASYNC && a->async_wait == w;
    if (live) {
      a->async_wait = NULL;
      a->wait_kind = ER_WAIT_NONE;
      ax_assume(sys->async_inflight_n > 0, "async_inflight_n underflow");
      sys->async_inflight_n--;
    }

    if (locked)
      er_service_unlock(sys, true);
    else
      er_mu_leave(sys, acq);

    pl_val resp = 0;
    bool is_exn = false;
    if (live && build != NULL)
      resp = build(a->t, ctx, &is_exn);
    if (drop != NULL)
      drop(ctx);
    er_async_wait_release(w);

    if (locked)
      er_service_relock(sys, true);
    else
      acq = er_mu_enter(sys);

    if (live) {
      if (is_exn)
        pl_thread_deposit_exception(a->t, resp);
      else
        pl_thread_deposit(a->t, resp);
      a->status = ER_ACTOR_RUNNABLE;
      er_enqueue(a);
      resumed_any = true;
    }
  }
  if (!locked)
    er_mu_leave(sys, acq);
  return resumed_any;
}

static bool er_async_idle(er_scheduler* sys) {
#ifdef ENKI_WASM
  for (;;) {
    if (er_async_pump(sys, false))
      return true;
    if (!er_async_outstanding_locked(sys))
      return false;
    uint64_t wait_ms = 0;
    if (!er_async_next_timeout_ms_locked(sys, &wait_ms))
      return false;
    if (wait_ms > 50)
      wait_ms = 50;
    struct timespec ts = {
        .tv_sec = (time_t)(wait_ms / 1000u),
        .tv_nsec = (long)((wait_ms % 1000u) * UINT64_C(1000000)),
    };
    (void)nanosleep(&ts, NULL);
  }
#else
  er_mu_lock(sys);
  while (er_async_outstanding_locked(sys)) {
    if (er_async_has_ready_locked(sys)) {
      er_mu_unlock(sys);
      if (er_async_pump(sys, false))
        return true;
      er_mu_lock(sys);
      continue;
    }
    pl_store_mutator_blocking(sys->store);
    pl_store_mutator_park(sys->store);
    er_async_sleep_locked(sys);
    er_mu_unlock(sys);
    pl_store_mutator_unpark(sys->store);
    er_mu_lock(sys);
  }
  er_mu_unlock(sys);
  return false;
#endif
}

static void er_async_teardown(er_scheduler* sys) {
  er_async_cancel_fn* cancels = NULL;
  void** cancel_ctxs = NULL;
  er_async_wait* to_release = NULL;
  bool acq = er_mu_enter(sys);
  while (sys->async_active_head != NULL) {
    er_async_wait* w = sys->async_active_head;
    er_async_unlink_active_locked(sys, w);
    w->canceled = true;
    if (w->actor != NULL && w->actor->async_wait == w) {
      w->actor->async_wait = NULL;
      w->actor->wait_kind = ER_WAIT_NONE;
    }
    w->actor = NULL;
    if (w->cancel != NULL) {
      ax_arrpush(cancels, w->cancel);
      ax_arrpush(cancel_ctxs, w->cancel_ctx);
      w->cancel = NULL;
    }
    w->next_done = to_release;
    to_release = w;
  }
  while (sys->async_done_head != NULL) {
    er_async_wait* w = sys->async_done_head;
    sys->async_done_head = w->next_done;
    if (w->actor != NULL && w->actor->async_wait == w) {
      w->actor->async_wait = NULL;
      w->actor->wait_kind = ER_WAIT_NONE;
    }
    w->actor = NULL;
    w->next_done = to_release;
    to_release = w;
  }
  sys->async_done_tail = NULL;
  sys->async_inflight_n = 0;
  er_mu_leave(sys, acq);
  er_run_cancel_list(cancels, cancel_ctxs);
  while (to_release != NULL) {
    er_async_wait* next = to_release->next_done;
    to_release->next_done = NULL;
    er_async_wait_release(to_release);
    to_release = next;
  }
}

static pl_val er_timer_build_zero(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(t);
  AX_UNUSED(ctx);
  *is_exn = false;
  return 0;
}

/* ── Effect-name decoding ──────────────────────────────────────────────── */

static bool er_name_is(pl_val name, const char* s) {
  if (!pl_is_nat(name))
    return false;
  size_t n = strlen(s);
  if (pl_nat_byte_len(name) != n)
    return false;
  for (size_t i = 0; i < n; i++)
    if (pl_nat_byte_at(name, i) != (uint8_t)s[i])
      return false;
  return true;
}

/* The evaluator parks coordination requests with the op-table INDEX at
 * the head of the spine (rp_request rebuilds from the dispatch stack),
 * while hand-built requests (and the unit tests) use the op-name atom.
 * Accept both: translate an index head to its table name.
 *
 * THIS IS A DUMB HACK: TODO: FIX
 * */
static bool er_op_is(pl_val name, const char* s) {
  extern const size_t pl_nops;
  if (pl_is_nat63(name) && (size_t)name < pl_nops)
    return strcmp(pl_io_name((uint32_t)name), s) == 0;
  return er_name_is(name, s);
}

/* ── Messaging ─────────────────────────────────────────────────────────── */

void er_actor_start(er_actor* a, pl_val fn) {
  if (er_trace())
    fprintf(stderr, "[trace] start actor=%llu\n", (unsigned long long)a->id);
  ax_assume(!a->started && a->status == ER_ACTOR_RUNNABLE,
            "er_actor_start: actor already started");
  a->started = true;
  pl_thread_start_call_nf(a->t, fn, 0);
  er_enqueue(a);
}

/*
 * Snapshot a payload out of the sender's moving heap.  Payloads arrive deeply
 * normalized — the coordination ops carry deep masks, so forcing (and any
 * effects or exceptions inside it) happened at initiation as the sender's own
 * execution.  The explicit snapshot is therefore a pure store copy: it never
 * hashes, persists, or publishes a root.  In particular, an unresolved heap
 * PIN becomes a closed store proxy rather than leaking an edge into this
 * actor's heap.  The bool return is retained for the service-call contract;
 * normalization failures have already been delivered before this point.
 */
static bool er_pin_payload(er_actor* a, pl_val v, pl_val* out) {
  pl_thread* t = a->t;
  size_t base = t->vsp;
  pl_vpush(t, v);
  *out = pl_store_snapshot_normal(t, t->vstack[base]);
  t->vsp = base;
  return true;
}

static void er_recv_ready(er_actor* a);

static void er_link_parked(er_actor* a) {
  er_scope* scope = a->source->owned;
  a->scope_link = &scope->members;
  a->scope_next = scope->members;
  if (scope->members)
    scope->members->scope_link = &a->scope_next;
  scope->members = a;
}

static void er_unlink_parked(er_actor* a) {
  if (!a->scope_link)
    return;
  *a->scope_link = a->scope_next;
  if (a->scope_next)
    a->scope_next->scope_link = a->scope_link;
  a->scope_link = NULL;
  a->scope_next = NULL;
}

/* Append to the mailbox; wake the receiver if it is parked on Recv. */
static void er_deliver(er_actor* to, pl_val payload, uint32_t ncaps,
                       const er_cap_item* caps, bool locked,
                       uint64_t target_id) {
  er_msg* m = malloc(sizeof(er_msg) + (size_t)ncaps * sizeof(er_cap_item));
  ax_assume(m != NULL, "oom");
  m->payload = payload;
  m->next = NULL;
  m->ncaps = ncaps;
  for (uint32_t i = 0; i < ncaps; i++)
    m->caps[i] = caps[i];
  if (to->id != target_id || er_cancelled(to) || to->reaped ||
      to->status == ER_ACTOR_HALTED || to->status == ER_ACTOR_CRASHED) {
    /* Nobody will ever read it: close owned transferred resources outside mu.
     */
    if (ncaps > 0) {
      er_service_unlock(to->sys, locked);
      er_msg_drop_caps(to->sys, m);
      er_service_relock(to->sys, locked);
    }
    free(m);
    return;
  }
#ifndef ENKI_WASM
  bool empty = to->mbox_head == NULL;
#endif
  if (to->mbox_tail != NULL)
    to->mbox_tail->next = m;
  else
    to->mbox_head = m;
  to->mbox_tail = m;
#ifndef ENKI_WASM
  if (empty)
    er_signal_mail(to);
  if (to->async_wait && to->async_wait->mail_interrupt)
    (void)er_async_cancel_live_impl(to->sys, to, locked);
#endif
  /* Only Recv consumes the message. */
  if (to->status == ER_ACTOR_BLOCKED && to->wait_kind == ER_WAIT_RECV)
    er_recv_ready(to);
}

/*
 * Deliver the mailbox head to a Recv: response is valRow [msg, capsRow]
 * built in the receiver's heap, caps re-minted as fresh receiver-local
 * handles (and owned resources attached to the receiver's scope).
 * The receiver becomes runnable.
 */
static void er_recv_ready(er_actor* a) {
  er_msg* m = a->mbox_head;
  ax_assume(m != NULL, "er_recv_ready: empty mailbox");
  er_unlink_parked(a);
  pl_gc_thaw(a->heap);
  a->mbox_head = m->next;
  if (a->mbox_head == NULL)
    a->mbox_tail = NULL;

  pl_thread* t = a->t;
  size_t base = t->vsp;
  pl_val capsrow = 0; /* valRow [] is the nat 0 */
  if (m->ncaps > 0) {
    pl_gc_reserve(t, PL_APP_CELLS(m->ncaps));
    PL_GC_FORBID(t);
    pl_cell* p = pl_bump(t, PL_APP_CELLS(m->ncaps));
    p[0] = pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(m->ncaps));
    p[1] = 0;
    for (uint32_t i = 0; i < m->ncaps; i++) {
      if (m->caps[i].kind == ER_CAP_ACTOR) {
        er_capability cap = {.scope = a->sys->scope,
                             .target = m->caps[i].actor};
        p[2 + i] = pl_mk_handle(t, &er_handle_type, &cap, sizeof(cap));
      } else if (m->caps[i].kind == ER_CAP_RESOURCE_OWNED) {
        er_resource* res = m->caps[i].res;
        /* Transfer ownership ref from er_msg to receiver's scope, and add 1
         * ref for the newly minted receiver handle wrapper. */
        er_resource_retain(res);
        res->owner = a;
        er_resource_link_locked(&a->scope_head, res);
        p[2 + i] = er_resource_wrap(t, a->sys->scope, res);
      } else {
        er_resource* res = m->caps[i].res;
        /* Shared authority: transfer er_msg's ref directly to the new wrapper.
         */
        p[2 + i] = er_resource_wrap(t, a->sys->scope, res);
      }
    }
    PL_GC_ALLOW(t);
    capsrow = pl_make(PL_TAG_APP, p);
  }
  pl_vpush(t, capsrow);
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val fields[2] = {m->payload, t->vstack[base]};
  pl_val resp = pl_mk_app_from(t, 0, 2, fields);
  PL_GC_ALLOW(t);
  t->vsp = base;
  free(m);

  pl_thread_deposit(t, resp);
  a->wait_kind = ER_WAIT_NONE;
  a->status = ER_ACTOR_RUNNABLE;
  er_enqueue(a);
}

/* ── Coordination-effect service ───────────────────────────────────────── */

static void er_leave_scope(er_actor* a) {
  if (!a->source)
    return;
  a->cancelled = er_cancelled(a);
  if (!a->cancelled) {
    er_unlink_parked(a);
    er_actor* owner = a->source;
    if (--owner->owned->enrolled == 0) {
      ER_POOL_LOCK(a->sys);
      bool finished = owner->owned->owner_finished;
      free(owner->owned);
      owner->owned = NULL;
      if (finished)
        er_recycle_actor(a->sys, owner);
      ER_POOL_UNLOCK(a->sys);
    }
  }
  a->source = NULL;
}

static void er_crash(er_actor* a) {
  er_leave_scope(a);
  a->status = ER_ACTOR_CRASHED; /* never resumed */
}

/* Service-detected crash (no PLAN raise happened): leave a message in
 * the thread's exn slot so embedders report something useful. */
void er_crash_msg(er_actor* a, const char* msg) {
  a->t->exn = 0;
  a->t->exn_msg = msg;
  er_crash(a);
}

static void er_actor_cleanup_on_crash(er_scheduler* sys, er_actor* a,
                                      bool locked) {
  if (a->adopted)
    return;
  er_async_cancel_actor_impl(sys, a, locked);
  er_resource* owned = er_actor_detach_scope_locked(a);
  er_msg* mail = a->mbox_head;
  a->mbox_head = a->mbox_tail = NULL;
  if (owned != NULL || mail != NULL) {
    er_service_unlock(sys, locked);
    er_resource_close_detached_list(sys, owned);
    er_msg_free_list(sys, mail);
    er_service_relock(sys, locked);
  }
}

/* Two-pass capability validation + transfer (must run under sys->mu in MT).
 * Pass 1 validates every element (including duplicate owned resources) before
 * pass 2 mutates any scope or revokes any wrapper. */
static int64_t er_load_caps_locked(er_actor* a, size_t capslot,
                                   er_cap_item** out) {
  *out = NULL;
  pl_cell* row = pl_as(PL_TAG_APP, a->t->vstack[capslot]);
  if (row == NULL)
    return 0;
  uint32_t n = pl_app_n(row);
  er_cap_item* caps = malloc((size_t)n * sizeof(er_cap_item));
  er_resource_box** boxes = calloc((size_t)n, sizeof(*boxes));
  ax_assume(caps != NULL && boxes != NULL, "oom");
  pl_val* elems = pl_app_args(row);

  for (uint32_t i = 0; i < n; i++) {
    er_capability* cap = er_handle_cap(a, elems[i]);
    if (cap && cap->target.slot) {
      caps[i] = (er_cap_item){.kind = ER_CAP_ACTOR, .actor = cap->target};
      continue;
    }
    er_resource_box* box = er_resource_box_get(a->sys, elems[i]);
    if (box == NULL || __atomic_load_n(&box->revoked, __ATOMIC_ACQUIRE)) {
      free(boxes);
      free(caps);
      return -1;
    }
    er_resource* res = box->res;
    if (__atomic_load_n(&res->closed, __ATOMIC_ACQUIRE)) {
      free(boxes);
      free(caps);
      return -1;
    }
    if (res->ownership == ER_RES_OWNED) {
      if (res->owner != a || !res->in_scope) {
        free(boxes);
        free(caps);
        return -1;
      }
      /* Reject duplicate owned resource in the same SendCaps row. */
      for (uint32_t j = 0; j < i; j++) {
        if (caps[j].kind == ER_CAP_RESOURCE_OWNED && caps[j].res == res) {
          free(boxes);
          free(caps);
          return -1;
        }
      }
      caps[i] = (er_cap_item){.kind = ER_CAP_RESOURCE_OWNED, .res = res};
      boxes[i] = box;
    } else {
      caps[i] = (er_cap_item){.kind = ER_CAP_RESOURCE_SHARED, .res = res};
    }
  }

  /* Pass 2: commit ownership transfers and shared-handle retains. */
  for (uint32_t i = 0; i < n; i++) {
    if (caps[i].kind == ER_CAP_RESOURCE_OWNED) {
      er_resource* res = caps[i].res;
      er_resource_unlink_locked(&a->scope_head, res);
      res->owner = NULL; /* scope ref moves to er_msg */
      __atomic_store_n(&boxes[i]->revoked, true, __ATOMIC_RELEASE);
    } else if (caps[i].kind == ER_CAP_RESOURCE_SHARED) {
      er_resource_retain(caps[i].res);
    }
  }
  free(boxes);
  *out = caps;
  return n;
}

/* An MT service begins under the scheduler mutex so it can mutate actor and
 * queue state.  Drop the mutex around private store work and blocking host
 * calls so other workers can keep scheduling unrelated actors. Only an
 * actual host wait should defer GC. In-memory snapshots can drain while
 * the collector waits for the enclosing mutator scope to finish. */
static void er_service_unlock(er_scheduler* sys, bool locked) {
#ifdef ENKI_WASM
  AX_UNUSED(sys);
  AX_UNUSED(locked);
#else
  if (!locked)
    return;
  if (er_current_worker != NULL) {
    ax_assume(er_current_worker->holds_mu,
              "service worker does not hold scheduler mutex");
    er_current_worker->holds_mu = false;
  }
  er_mu_unlock(sys);
#endif
}

static void er_service_relock(er_scheduler* sys, bool locked) {
#ifdef ENKI_WASM
  AX_UNUSED(sys);
  AX_UNUSED(locked);
#else
  if (!locked)
    return;
  er_mu_lock(sys);
  if (er_current_worker != NULL) {
    ax_assume(!er_current_worker->holds_mu,
              "service worker already holds scheduler mutex");
    er_current_worker->holds_mu = true;
  }
#endif
}

static void er_reap(er_scheduler* sys, er_actor* a, bool locked, bool stopped);

/* One scope being drained, one ready. Apply pressure before opening a
 * new scope and check again at the cut for concurrent producers. No
 * scheduler or GC lock is held while the sweep thread catches up. */
static void er_retirement_room(er_scheduler* sys, bool locked) {
#ifndef ENKI_WASM
  enum { limit = 2 };
  ER_POOL_LOCK(sys);
  while (sys->pending >= limit) {
    ER_POOL_UNLOCK(sys);
    er_service_unlock(sys, locked);
    pl_store_mutator_park(sys->store);
    ER_POOL_LOCK(sys);
    while (sys->pending >= limit)
      pthread_cond_wait(&sys->pool_cv, &sys->pool_mu);
    ER_POOL_UNLOCK(sys);
    pl_store_mutator_unpark(sys->store);
    er_service_relock(sys, locked);
    ER_POOL_LOCK(sys);
  }
  ER_POOL_UNLOCK(sys);
#else
  AX_UNUSED(sys);
  AX_UNUSED(locked);
#endif
}

static pl_val er_join_scope(er_actor* parent, er_actor* owner,
                            er_actor* child) {
  if (!owner || !child || child->parent != parent->id + 1 || child == owner ||
      child->source || child->cancelled || child->reaped ||
      child->status == ER_ACTOR_CRASHED || er_cancelled(owner) ||
      owner->reaped || owner->status == ER_ACTOR_CRASHED)
    return 0;
  if (!owner->owned) {
    owner->owned = calloc(1, sizeof(er_scope));
    ax_assume(owner->owned != NULL, "oom");
  }
  er_scope* scope = owner->owned;
  if (!scope->enrolled) {
    ax_assume(owner->sys->next_ticket < PL_NAT63_MAX,
              "scope tickets exhausted");
    scope->ticket = ++owner->sys->next_ticket;
  }
  scope->enrolled++;
  child->source = owner;
  child->joined = scope->ticket;
  if (child->wait_kind == ER_WAIT_RECV)
    er_link_parked(child);
  return scope->ticket;
}

#ifndef ENKI_WASM
static void er_dispose_batch(pl_retirement* batch) {
  er_dispose_scope((er_scope*)batch);
}
#endif

/* After the cut nobody can deliver to, unlink, or execute a parked member.
 * The sweeper takes the entire list. Live members own their current slice. */
static pl_val er_cancel_scope(er_actor* owner) {
  er_scope* scope = owner->owned;
  if (!scope || !scope->enrolled)
    return 0;
  er_scheduler* sys = owner->sys;
  pl_val ticket = scope->ticket;
  owner->owned = NULL;
  if (!scope->members) {
    free(scope);
    return ticket;
  }
#ifndef ENKI_WASM
  ER_POOL_LOCK(sys);
  sys->pending++;
  ER_POOL_UNLOCK(sys);
  scope->batch.dispose = er_dispose_batch;
  pl_store_retire(sys->store, &scope->batch);
#else
  scope->next = sys->retired;
  sys->retired = scope;
#endif
  return ticket;
}

/* Service the request parked by PL_RUN_BLOCKED.  The request spine and
 * its args live in the actor's heap: every arg used across a reserve or
 * an evaluation is copied to the actor's vstack (rooted) first. */
static void er_service(er_scheduler* sys, er_actor* a, bool locked) {
  pl_thread* t = a->t;
  pl_val req = pl_thread_request(t);
  pl_cell* p = pl_as(PL_TAG_APP, req);
  ax_assume(p != NULL, "er_service: malformed request");
  pl_val name = pl_app_head(p);
  uint32_t argc = pl_app_n(p);
  pl_val* args = pl_app_args(p);

  if (er_op_is(name, "ActorTrace")) {
    ax_assume(argc == 2, "ActorTrace arity");
    er_actor* left = er_handle_get(a, args[0]);
    er_actor* right = er_handle_get(a, args[1]);
    if (sys->mode != ER_MODE_LIVE || !left || !right) {
      er_crash_msg(a, "ActorTrace requires two live capabilities");
      return;
    }
    /* The tracer compares slot addresses across the unlocked handshake. */
    sys->tracing++;
    er_service_unlock(sys, locked);
    pl_store_mutator_park(sys->store);
    pl_retention report;
    bool ok = pl_store_retention(sys->store, left, right, &report);
    pl_store_mutator_unpark(sys->store);
    er_service_relock(sys, locked);
    sys->tracing--;
    if (!ok) {
      pl_thread_deposit(t, 0);
    } else {
      pl_val fields[32 + 128];
      for (unsigned i = 0; i < 32; i++)
        fields[i] = report.bytes[i];
      for (unsigned i = 0; i < 128; i++)
        fields[32 + i] = report.sources[i];
      enum { count = sizeof(fields) / sizeof(fields[0]) };
      pl_gc_reserve(t, PL_APP_CELLS(count));
      PL_GC_FORBID(t);
      pl_val result = pl_mk_app_from(t, 0, count, fields);
      PL_GC_ALLOW(t);
      pl_thread_deposit(t, result);
    }
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }
  if (er_op_is(name, "ActorTrim")) {
    ax_assume(argc == 1, "ActorTrim arity");
    if (sys->mode != ER_MODE_LIVE) {
      er_crash_msg(a, "ActorTrim requires live mode");
      return;
    }
    size_t before = (a->heap->free - a->heap->from) * sizeof(pl_cell);
    if (pl_is_nat63(args[0]) && before > args[0]) {
      er_service_unlock(sys, locked);
      pl_gc_trim(t);
      er_service_relock(sys, locked);
    }
    size_t after = (a->heap->free - a->heap->from) * sizeof(pl_cell);
    pl_thread_deposit(t, before > after ? before - after : 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }
  if (er_op_is(name, "ActorStats")) {
    /* Observations are local to this live process. Replay has no workers
     * or matching collection schedule, so refuse a nondeterministic read. */
    if (sys->mode != ER_MODE_LIVE) {
      er_crash_msg(a, "ActorStats requires live mode");
      return;
    }
    size_t threads = 0;
    if (sys->mt)
      for (er_mt_worker* w = sys->mt->worker_head; w; w = w->next)
        threads++;
    pl_gc2_stats gc = pl_store_gc_stats(sys->store);
    size_t n = 0;
    for (er_msg* m = a->mbox_head; m; m = m->next)
      n++;
    pl_val fields[] = {a->id,
                       a->slices,
                       n,
                       (size_t)(a->heap->free - a->heap->from) *
                           sizeof(pl_cell),
                       gc.collections,
                       gc.live_bytes,
                       sys->mt ? sys->mt->workers : 0,
                       threads,
                       gc.allocated_total,
                       gc.reclaimed_bytes,
                       gc.pause_ns,
                       gc.max_pause_ns,
                       gc.trace_ns,
                       gc.cycle_ns,
                       gc.pending_spans,
                       gc.verified,
                       gc.excess_bytes,
                       gc.remembered_hits,
                       gc.reserve_hits,
                       gc.young_collections,
                       gc.allocated_bytes,
                       gc.external_bytes,
                       gc.span_bytes,
                       gc.capacity_bytes,
                       gc.sweeping,
                       a->heap->gc1_cycles};
    enum { count = sizeof(fields) / sizeof(fields[0]) };
    pl_gc_reserve(t, PL_APP_CELLS(count));
    PL_GC_FORBID(t);
    pl_val stats = pl_mk_app_from(t, 0, count, fields);
    PL_GC_ALLOW(t);
    pl_thread_deposit(t, stats);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }
  bool until = er_op_is(name, "Until");
  if (until || er_op_is(name, "Await")) {
#ifndef ENKI_WASM
    /* Until takes an absolute monotonic deadline. Mail interrupts either
     * wait without being consumed. Only live execution observes the clock. */
    uint64_t key = until ? 0 : pl_nat_u64_clamp(args[0]);
    int fd = -1;
    if (sys->mode == ER_MODE_LIVE && !a->mbox_head &&
        (!key ||
         (key <= AX_FD_MAX && ax_fd_acquire((size_t)key - 1, &fd) == 0))) {
      uint64_t now = ax_monotonic_ns();
      uint64_t deadline = pl_nat_u64_clamp(args[until ? 0 : 1]);
      if (!until) {
        if (key && !deadline) {
          /* A zero-time poll must observe an already readable descriptor. */
          struct pollfd pfd = {.fd = fd, .events = POLLIN};
          int rc = poll(&pfd, 1, 0);
          (void)ax_fd_release((size_t)key - 1);
          pl_thread_deposit(t, rc < 0 || (pfd.revents & POLLNVAL) ? 3 : rc > 0);
          a->status = ER_ACTOR_RUNNABLE;
          er_enqueue(a);
          return;
        }
        if (deadline > UINT32_MAX)
          deadline = UINT32_MAX;
        deadline = now + deadline * 1000000;
      } else if (deadline <= now) {
        pl_thread_deposit(t, now);
        a->status = ER_ACTOR_RUNNABLE;
        er_enqueue(a);
        return;
      }
      er_async_park_opts opts = {
          .has_deadline = true,
          .deadline_ns = deadline,
          .on_timeout = until ? er_tick : er_timer_build_zero,
          .on_cancel = er_wait_result,
          .cancel_result_ctx = (void*)(uintptr_t)(until ? 0 : 2)};
      er_async_wait* w = er_async_park_internal(sys, a, &opts, 1);
      w->mail_interrupt = true;
      er_lend_heap(a);
      if (key) {
        w->fd_key = key;
        w->fd = fd;
        sys->fd_count++;
        pthread_cond_signal(&sys->cv);
      }
      return;
    }
#endif
    pl_thread_deposit(t, until ? 0 : (a->mbox_head ? 2 : 3));
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }
  if (er_op_is(name, "Self")) {
    pl_thread_deposit(t, a->self_handle);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "Recv")) {
    ax_assume(argc == 1, "Recv arity");
    if (a->mbox_head == NULL) {
      a->wait_kind = ER_WAIT_RECV;
      if (a->source)
        er_link_parked(a);
      a->status = ER_ACTOR_BLOCKED;
      er_lend_heap(a);
    } else {
      er_recv_ready(a);
    }
    return;
  }

  if (er_op_is(name, "Send")) {
    ax_assume(argc == 2, "Send arity");
    er_capability* cap = er_handle_cap(a, args[0]);
    if (!cap || !cap->target.slot) {
      er_crash_msg(a, "invalid actor handle");
      er_actor_cleanup_on_crash(sys, a, locked);
      return;
    }
    er_ref dest = cap->target;
    pl_val payload;
    pl_val payload_arg = args[1];
    er_service_unlock(sys, locked);
    bool ok = er_pin_payload(a, payload_arg, &payload);
    er_service_relock(sys, locked);
    if (!ok) {
      er_crash(a);
      er_actor_cleanup_on_crash(sys, a, locked);
      return;
    }
    er_actor* to = er_resolve(dest);
    if (to)
      er_deliver(to, payload, 0, NULL, locked,
                 dest.id); /* receiver wakes first */
    pl_thread_deposit(t, 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "SendCaps")) {
    ax_assume(argc == 3, "SendCaps arity");
    er_capability* cap = er_handle_cap(a, args[0]);
    if (!cap || !cap->target.slot) {
      er_crash_msg(a, "invalid actor handle");
      er_actor_cleanup_on_crash(sys, a, locked);
      return;
    }
    er_ref dest = cap->target;
    /* root msg and caps before any forcing/reserve moves the request */
    size_t base = t->vsp;
    pl_vpush(t, args[1]);
    pl_vpush(t, args[2]);
    pl_val payload;
    er_service_unlock(sys, locked);
    bool ok = er_pin_payload(a, t->vstack[base], &payload);
    er_service_relock(sys, locked);
    if (!ok) {
      t->vsp = base;
      er_crash(a);
      er_actor_cleanup_on_crash(sys, a, locked);
      return;
    }
    er_cap_item* caps = NULL;
    int64_t ncaps = er_load_caps_locked(a, base + 1, &caps);
    t->vsp = base;
    if (ncaps < 0) {
      er_crash_msg(a, "invalid capability handle");
      er_actor_cleanup_on_crash(sys, a, locked);
      return;
    }
    er_deliver(dest.slot, payload, (uint32_t)ncaps, caps, locked, dest.id);
    free(caps);
    pl_thread_deposit(t, 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "Spawn")) {
    ax_assume(argc == 1, "Spawn arity");
    pl_val fn;
    pl_val fn_arg = args[0];
    er_service_unlock(sys, locked);
    bool ok = er_pin_payload(a, fn_arg, &fn);
    er_service_relock(sys, locked);
    if (!ok) {
      er_crash(a);
      return;
    }
    er_actor* child = er_spawn(sys, a);
    er_actor_start(child, fn); /* child queued before the parent resumes */
    pl_val h = er_actor_handle(a, child);
    pl_thread_deposit(t, h);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "Fetch")) {
    er_http_service(sys, a, argc, args);
    return;
  }

  if (er_op_is(name, "ReadBat")) {
    ax_assume(argc == 1, "ReadBat arity");
    uint8_t hash[32] = {0};
    if (sys->mode != ER_MODE_LIVE)
      er_vals_hash(args, argc, hash);
    pl_val result;
    if (sys->mode == ER_MODE_REPLAY) {
      const er_event* e = er_replay_next(sys);
      ax_assume(e->kind == ER_EV_BAT && e->actor == a->id &&
                    memcmp(e->args_hash, hash, 32) == 0 && e->data_n >= 1,
                "er_log: replay divergence at ReadBat");
      ax_assume(e->data[0] <= 1 && (e->data[0] || e->data_n == 1),
                "er_log: malformed ReadBat result");
      result = e->data[0]
                   ? pl_bat_from_bytes(t, e->data + 1, (size_t)e->data_n - 1)
                   : 0;
    } else {
      size_t base = t->vsp;
      pl_vpush(t, args[0]);
      pl_store_mutator_blocking(sys->store);
      er_service_unlock(sys, locked);
      result = pl_rplan_read_bat(t, t->vstack[base]);
      er_service_relock(sys, locked);
      t->vsp = base;
      if (sys->mode == ER_MODE_RECORD) {
        er_event e = {.kind = ER_EV_BAT, .actor = a->id};
        memcpy(e.args_hash, hash, 32);
        pl_bat_cursor c = {0};
        ax_assume(result == 0 || pl_bat_open(&c, result), "ReadBat result");
        ax_assume(c.length < SIZE_MAX, "ReadBat log size");
        e.data_n = c.length + 1;
        e.data = malloc((size_t)e.data_n);
        ax_assume(e.data != NULL, "oom");
        e.data[0] = result != 0;
        pl_bat_read(&c, e.data + 1, (size_t)c.length);
        pl_bat_close(&c);
        ax_arrpush(sys->rec->ev, e);
      }
    }
    pl_thread_deposit(t, result);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "ReadFolder")) {
    ax_assume(argc == 1, "ReadFolder arity");
    uint8_t hash[32] = {0};
    if (sys->mode != ER_MODE_LIVE) /* only the event log reads the hash */
      er_vals_hash(args, argc, hash);
    pl_val result;
    bool ok;
    if (sys->mode == ER_MODE_REPLAY) {
      const er_event* e = er_replay_next(sys);
      ax_assume(e->kind == ER_EV_FOLDER && e->actor == a->id &&
                    memcmp(e->args_hash, hash, 32) == 0,
                "er_log: replay divergence at a ReadFolder");
      ok = e->data_n != 0;
      if (ok)
        result = er_folder_result_build(t, e->data, e->data_n);
    } else {
      /* Root the path while the directory result is assembled: its request
       * spine may move during collection. */
      size_t base = t->vsp;
      pl_vpush(t, args[0]);
      pl_store_mutator_blocking(sys->store);
      er_service_unlock(sys, locked);
      ok = pl_rplan_read_folder(t, t->vstack[base], &result);
      er_service_relock(sys, locked);
      t->vsp = base;
      if (sys->mode == ER_MODE_RECORD) {
        er_event e = {.kind = ER_EV_FOLDER, .actor = a->id};
        memcpy(e.args_hash, hash, 32);
        if (ok)
          e.data = er_folder_result_encode(result, &e.data_n);
        ax_arrpush(sys->rec->ev, e);
      }
    }
    if (ok)
      pl_thread_deposit(t, result);
    else
      pl_thread_deposit_exception(t, pl_thread_request(t));
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "Sleep") || er_op_is(name, "SleepMs")) {
    ax_assume(argc == 1, "Sleep arity");
    bool is_ms = er_op_is(name, "SleepMs");
    if (sys->mode != ER_MODE_REPLAY) {
      uint64_t amount = pl_nat_u64_clamp(args[0]);
      if (amount > 0) {
        uint64_t ns;
        if (is_ms) {
          ns = amount > UINT64_MAX / UINT64_C(1000000)
                   ? UINT64_MAX
                   : amount * UINT64_C(1000000);
        } else {
          ns = amount > UINT64_MAX / UINT64_C(1000000000)
                   ? UINT64_MAX
                   : amount * UINT64_C(1000000000);
        }
        uint64_t now = ax_monotonic_ns();
        uint64_t deadline = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
        er_async_wait* w = er_async_park(sys, a, NULL, NULL);
        er_async_set_deadline(w, deadline, er_timer_build_zero, NULL, NULL);
        return;
      }
    }
    pl_thread_deposit(t, 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "CancelWait")) {
    ax_assume(argc == 1, "CancelWait arity");
    er_actor* target = er_handle_get(a, args[0]);
    bool cancelled = target != NULL && target != a
                         ? er_async_cancel_live_impl(sys, target, locked)
                         : false;
    pl_thread_deposit(t, cancelled ? 1 : 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_net_is_op(name)) {
    bool parked = false;
    pl_val net_res = 0;
    er_service_unlock(sys, locked);
    bool handled = er_net_service(sys, a, name, argc, args, &parked, &net_res);
    if (!parked)
      pl_vpush(t, net_res);
    er_service_relock(sys, locked);
    ax_assume(handled, "er_net_is_op matched unhandled op");
    if (!parked) {
      net_res = pl_vpop(t);
      pl_thread_deposit(t, net_res);
      a->status = ER_ACTOR_RUNNABLE;
      er_enqueue(a);
    }
    return;
  }

  if (er_op_is(name, "CloseHandle") || er_op_is(name, "StopParked") ||
      er_op_is(name, "JoinScope") || er_op_is(name, "CancelScope") ||
      er_op_is(name, "RevokeFetch")) {
    ax_assume(argc == (er_op_is(name, "JoinScope") ? 2u : 1u),
              "capability op arity");
    pl_val reply = 0;
#ifndef ENKI_WASM
    if (er_op_is(name, "RevokeFetch")) {
      er_actor* child = er_handle_get(a, args[0]);
      if (sys->mode == ER_MODE_LIVE && child && child->parent == a->id + 1) {
        er_http_revoke(child);
        reply = 1;
      }
    } else
#endif
        if (er_op_is(name, "JoinScope")) {
      er_actor* source = er_handle_get(a, args[0]);
      if (source && !source->owned) {
        er_retirement_room(sys, locked);
        source = er_handle_get(a, args[0]);
      }
      er_actor* child = er_handle_get(a, args[1]);
      reply = er_join_scope(a, source, child);
    } else if (er_op_is(name, "CancelScope")) {
      if (er_handle_get(a, args[0]) == a) {
        if (a->owned && a->owned->members)
          er_retirement_room(sys, locked);
        reply = er_cancel_scope(a);
      }
    } else if (er_op_is(name, "StopParked")) {
      er_capability* cap = er_handle_cap(a, args[0]);
      /* Race delivery under the scheduler lock. Only Spawn grants the
       * parent this right. Leave the handle usable if delivery won. */
      er_actor* child = cap ? er_resolve(cap->target) : NULL;
      if (child && child->parent == a->id + 1 &&
          child->wait_kind == ER_WAIT_RECV && !er_cancelled(child)) {
        cap->target.slot = NULL;
        child->wait_kind = ER_WAIT_NONE;
        er_reap(sys, child, locked, true);
        reply = 1;
      }
    } else if (er_op_is(name, "CloseHandle")) {
      er_capability* cap = er_handle_cap(a, args[0]);
      if (cap) /* Ordinary close is local, including handle 0. */
        cap->target.slot = NULL;
      else
        (void)er_resource_close_handle(a, args[0]);
    }
    pl_thread_deposit(t, reply);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  {
    size_t dbg_n;
    char* dbg_s = pl_show(ax_allocator_system(), req, &dbg_n);
    fprintf(stderr, "er_service: unmatched request: %.*s\n", (int)dbg_n, dbg_s);
  }
  ax_abort("er_service: unknown coordination op");
}

/* ── The executor loop ─────────────────────────────────────────────────── */

/*
 * A halted spawned actor is never resumed and nothing reads its thread or
 * heap again. Drop the thread, mailbox, self handle and all heap roots.
 * Only empty, detached mappings are reusable. A nonzero result is
 * snapshotted into the store and rooted by er_gc2_roots. A private
 * zero-result slot becomes reusable after teardown. Old capabilities
 * retain the creation id even when the slot serves a new actor.
 *
 * Runs inside the store mutator scope of the slice that finished, so nothing
 * is collected before the result is rooted.  The collector takes the store's
 * locks and then the scheduler mutex (er_gc2_roots), so nothing here touches
 * the store while it holds that mutex: the snapshot is taken and the thread
 * and heap are released outside it, as in other services. The actor
 * is marked halted together with its result, so nobody sees one without the
 * other.
 */
static pl_thread* er_detach(er_actor* a, pl_val result) {
  pl_thread* t = a->t;
  er_leave_scope(a);
  a->status = ER_ACTOR_HALTED;
  a->result = a->cancelled ? 0 : result;
  a->mbox_head = a->mbox_tail = NULL;
  a->t = NULL;
  a->heap = NULL;
  a->reaped = true;
  return t;
}

static void er_drop_thread(pl_thread* t) {
  er_actor* a = t->host;
  /* Removing the root source finishes any outstanding GC loan first. */
  pl_gc_del_root_source(t->heap, er_actor_roots, a);
  a->self_handle = 0;
  t->host = NULL;
  t->rplan_no_resources = false;
  t->rplan_effect_f = NULL;
  pl_thread_free(t);
}

static void er_reap(er_scheduler* sys, er_actor* a, bool locked, bool stopped) {
  if (a->adopted || a->reaped) {
    a->status = ER_ACTOR_HALTED;
    return;
  }
  pl_val result = 0;
  if (!stopped) {
    er_service_unlock(sys, locked);
    (void)er_pin_payload(a, pl_thread_result(a->t), &result);
    er_service_relock(sys, locked);
  }

  /* A join or cancellation can race the unlocked result snapshot. */
  er_msg* mail = a->mbox_head;
  er_resource* owned = er_actor_detach_scope_locked(a);
  pl_heap* heap = a->heap;
  pl_thread* t = er_detach(a, result);
  er_service_unlock(sys, locked);
  er_resource_close_detached_list(sys, owned);
  er_msg_free_list(sys, mail);
  bool recycle =
      heap->cells == sys->cfg.heap_cells && er_reserve_spares(sys, 1);
  er_drop_thread(t);
  if (recycle)
    heap = pl_heap_recycle(heap);
  else
    pl_heap_free(heap);
  if (recycle)
    er_return_spares(sys, &heap, heap != NULL, 1);
  er_service_relock(sys, locked);
  ER_POOL_LOCK(sys);
  er_recycle_actor(sys, a);
  ER_POOL_UNLOCK(sys);
}

/* Only the sweeper touches a closed receiver's detached thread and
 * list links. Its source and ticket reject late delivery until reuse,
 * then the capability's creation id rejects it before dereference. */
static void er_dispose_scope(er_scope* scope) {
  enum { batch_size = 512 };
  er_scheduler* sys = scope->members->sys;
  pl_heap* heaps[batch_size];
  er_actor* actors[batch_size];
  er_resource* owned[batch_size];
  size_t count = 0, n = 0;
  pl_store_mutator_enter(sys->store);
  bool acquired = er_mu_enter(sys);
  while (scope->members && count < batch_size) {
    er_actor* a = actors[count] = scope->members;
    owned[count++] = er_actor_detach_scope_locked(a);
    scope->members = a->scope_next;
  }
  er_mu_leave(sys, acquired);
  for (size_t i = 0; i < count; i++) {
    er_actor* a = actors[i];
    pl_heap* h = a->heap;
    er_resource_close_detached_list(sys, owned[i]);
    er_drop_thread(a->t);
    a->scope_link = NULL;
    a->scope_next = NULL;
    a->heap = NULL;
    a->t = NULL;
    a->reaped = true;
    if (h->cells == sys->cfg.heap_cells)
      heaps[n++] = h;
    else
      pl_heap_free(h);
  }
  ER_POOL_LOCK(sys);
  for (size_t i = 0; i < count; i++)
    er_recycle_actor(sys, actors[i]);
  ER_POOL_UNLOCK(sys);
  size_t reserved = er_reserve_spares(sys, n);
  while (n > reserved)
    pl_heap_free(heaps[--n]);
  size_t kept = pl_heap_recycle_batch(heaps, reserved);
  pl_store_mutator_leave(sys->store);
  er_return_spares(sys, heaps, kept, reserved);
  if (scope->members) {
#ifndef ENKI_WASM
    pl_store_retire(sys->store, &scope->batch);
#else
    scope->next = sys->retired;
    sys->retired = scope;
#endif
    return;
  }
  free(scope);
#ifndef ENKI_WASM
  ER_POOL_LOCK(sys);
  sys->pending--;
  pthread_cond_broadcast(&sys->pool_cv);
  ER_POOL_UNLOCK(sys);
#endif
}

/* One scheduling step of a spawned (scheduler-owned) actor. */
static void er_step(er_scheduler* sys, er_actor* a, pl_run_status s,
                    bool locked) {
  a->slices++;
  if (er_cancelled(a)) {
    er_reap(sys, a, locked, true);
    return;
  }
  switch (s) {
  case PL_RUN_YIELDED:
    er_enqueue(a); /* round-robin fairness */
    break;
  case PL_RUN_DONE:
    er_reap(sys, a, locked, false);
    break;
  case PL_RUN_EXN:
    er_crash(a);
    er_actor_cleanup_on_crash(sys, a, locked);
    pl_gc_trim(a->t);
    break;
  case PL_RUN_BLOCKED:
    er_service(sys, a, locked);
    break;
  }
}

#ifndef ENKI_WASM
static bool er_more_events(er_scheduler* sys) {
  return er_http_outstanding(sys) || er_async_outstanding_locked(sys);
}
#endif

static bool er_service_idle(er_scheduler* sys) {
#ifdef ENKI_WASM
  er_scheduler_wait_cleanup(sys);
#endif
  if (er_wait_pump(sys, false, true))
    return true;
  if (er_http_outstanding(sys))
    return er_http_idle(sys) || er_async_pump(sys, false) || er_async_idle(sys);
  return er_async_idle(sys);
}

static er_run_reason er_quiescence(er_scheduler* sys, bool spawned_only) {
  er_run_reason reason = ER_RUN_IDLE;
  ER_POOL_LOCK(sys);
  for (ptrdiff_t i = 0; i < ax_arrlen(sys->actors); i++) {
    er_actor* it = sys->actors[i];
    if ((!spawned_only || (!it->adopted && it->started)) &&
        er_actor_state(it) == ER_ACTOR_BLOCKED) {
      reason = ER_RUN_QUIESCENT;
      break;
    }
  }
  ER_POOL_UNLOCK(sys);
  return reason;
}

static er_run_reason er_deterministic_run(er_scheduler* sys) {
  pl_store_mutator_enter(sys->store);
  for (;;) {
    pl_store_mutator_leave(sys->store);
    (void)pl_store_gc_poll(sys->store);
    pl_store_mutator_enter(sys->store);
    er_http_pump(sys);
    (void)er_async_pump(sys, false);
    (void)er_wait_pump(sys, false, false);
    er_actor* a = er_dequeue(sys);
    if (a == NULL) {
      if (er_service_idle(sys))
        continue; /* maintenance or an external completion */
      er_run_reason reason = er_quiescence(sys, false);
      pl_store_mutator_leave(sys->store);
      return reason;
    }
    ax_assume(!a->adopted,
              "er_scheduler_run: adopted actors run under er_scheduler_drive");
    er_step(sys, a, pl_thread_run(a->t, sys->cfg.quantum), false);
  }
}

er_run_reason er_scheduler_run(er_scheduler* sys) {
  ax_assume(sys != NULL, "er_scheduler_run: scheduler required");
  ax_assume(sys->mt == NULL,
            "er_scheduler_run: MT executor is attached; use it or free it");
  return er_deterministic_run(sys);
}

#ifndef ENKI_WASM
static er_run_reason er_run_reason_locked(er_scheduler* sys) {
  return er_quiescence(sys, true);
}

static void er_mt_wake_all_locked(er_mt_executor* ex) {
  pthread_cond_broadcast(&ex->sys->cv);
  pthread_cond_broadcast(&ex->controller_cv);
  if (ex->shutdown)
    for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
      pthread_cond_signal(&w->cv);
}

/* run waits for completion, which broadcasts separately. A driven
 * root is signalled directly by er_enqueue. Only the last busy worker
 * can make the controller's quiescence or shutdown predicate true. */
static void er_mt_notify_controller_locked(er_mt_executor* ex) {
  if (ex->root && ex->busy_workers == 0)
    pthread_cond_signal(&ex->controller_cv);
}

static void* er_mt_worker_main(void* arg);

static void er_mt_spawn_general_locked(er_mt_executor* ex) {
  er_mt_worker* w = calloc(1, sizeof(*w));
  ax_assume(w != NULL, "oom");
  w->ex = ex;
  w->role = ER_MT_GENERAL;
  ax_assume(pthread_cond_init(&w->cv, NULL) == 0, "pthread_cond_init");
  w->next = ex->worker_head;
  ex->worker_head = w;
  ex->general_workers++;
  ax_assume(pthread_create(&w->thread, NULL, er_mt_worker_main, w) == 0,
            "pthread_create");
}

/* Reuse a parked spare before growing to a new peak of concurrent calls. */
static er_mt_worker* er_mt_promote_general_locked(er_mt_executor* ex) {
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next) {
    if (w->role != ER_MT_SPARE)
      continue;
    w->role = ER_MT_GENERAL;
    ex->general_workers++;
    pthread_cond_signal(&w->cv);
    return w;
  }
  er_mt_spawn_general_locked(ex);
  return ex->worker_head;
}

/* Compensate for a potentially blocking host call, including an op whose
 * body parks a request for er_service. Direct calls yield at the evaluator's
 * next safe point. Nested C entries finish on the same stack first. */
static void er_actor_rplan_effect(pl_thread* t) {
  pl_store_mutator_blocking(pl_heap_store(t->heap));
  er_mt_worker* w = er_current_worker;
  er_actor* a = t->host;
  if (w == NULL || a == NULL || a->adopted || a->sys != w->ex->sys)
    return;

  t->fuel = 1;
  if (w->role == ER_MT_BLOCKING)
    return;
  er_mt_executor* ex = w->ex;
  if (!w->holds_mu)
    er_mu_lock(ex->sys);
  if (ex->shutdown) {
    if (!w->holds_mu)
      er_mu_unlock(ex->sys);
    return;
  }
  ax_assume(w->role == ER_MT_GENERAL && ex->general_workers > 0,
            "host call outside the shared pool");
  w->role = ER_MT_BLOCKING;
  ex->general_workers--;
  er_mt_promote_general_locked(ex);
  ax_assume(ex->general_workers == ex->workers,
            "host call failed to replenish the shared pool");
  if (!w->holds_mu)
    er_mu_unlock(ex->sys);
}

void er_mt_executor_blocking(er_mt_executor* ex, void (*call)(void*),
                             void* ctx) {
  er_mu_lock(ex->sys);
  ax_assume(ex->resident && !ex->shutdown && call, "no resident executor");
  er_mt_worker* w = er_mt_promote_general_locked(ex);
  ex->general_workers--;
  w->role = ER_MT_BLOCKING;
  w->call = call;
  w->context = ctx;
  er_mu_unlock(ex->sys);
}

static void er_mt_maybe_complete_locked(er_mt_executor* ex) {
  if (ex->resident || !ex->running || ex->root != NULL ||
      ex->busy_workers != 0 || ex->sys->qhead != NULL ||
      er_more_events(ex->sys))
    return;
  ex->reason = er_run_reason_locked(ex->sys);
  ex->running = false;
  er_mt_wake_all_locked(ex);
}

static void* er_mt_worker_main(void* arg) {
  er_mt_worker* w = arg;
  er_mt_executor* ex = w->ex;
  er_scheduler* sys = ex->sys;
  er_current_worker = w;
  er_mu_lock(sys);
  w->holds_mu = true;
  for (;;) {
    if (w->call) {
      w->holds_mu = false;
      er_mu_unlock(sys);
      w->call(w->context);
      er_mu_lock(sys);
      w->holds_mu = true;
      w->call = NULL;
      w->context = NULL;
      w->role = ER_MT_SPARE;
    }
    if (ex->shutdown)
      break;
    if (w->role == ER_MT_SPARE) {
      pthread_cond_wait(&w->cv, &sys->mu);
      continue;
    }
    if (!ex->running) {
      pthread_cond_wait(&sys->cv, &sys->mu);
      continue;
    }

    er_actor* a = ex->root == NULL ? er_dequeue(sys) : er_dequeue_spawned(sys);
    if (a == NULL) {
      ex->busy_workers++;
      w->holds_mu = false;
      er_mu_unlock(sys);
      pl_store_mutator_enter(sys->store);
      er_mu_lock(sys);
      w->holds_mu = true;
      bool pumped = er_async_pump(sys, true);
      w->holds_mu = false;
      if (!pumped)
        pumped = er_wait_pump(sys, true, true);
      if (!sys->qhead && !er_async_has_ready_locked(sys) &&
          er_http_mt_pump(sys))
        pumped = true;
      er_mu_unlock(sys);
      pl_store_mutator_leave(sys->store);
      (void)pl_store_gc_poll(sys->store);
      er_mu_lock(sys);
      w->holds_mu = true;
      ex->busy_workers--;
      er_mt_maybe_complete_locked(ex);
      er_mt_notify_controller_locked(ex);
      if (pumped)
        continue;
      if (ex->running && !ex->shutdown && sys->qhead == NULL &&
          (!sys->fd_count || sys->polling) &&
          (!er_http_outstanding(sys) || sys->http_pumping) &&
          !er_async_has_ready_locked(sys)) {
        er_async_sleep_locked(sys);
      }
      continue;
    }
    ex->busy_workers++;
    bool queued = sys->qhead != NULL;
    w->holds_mu = false;
    er_mu_unlock(sys);
    do {
      ax_assume(!a->adopted, "er_mt_executor_run: adopted actors run under "
                             "er_mt_executor_drive");
      pl_store_mutator_enter(sys->store);
      pl_run_status s = pl_thread_run(a->t, sys->cfg.quantum);
      if (queued && s == PL_RUN_YIELDED)
        pl_gc_remember_yield(a->heap);
      er_mu_lock(sys);
      w->holds_mu = true;
      er_step(sys, a, s, true);
      if (sys->async_inflight_n && er_async_has_ready_locked(sys))
        (void)er_async_pump(sys, true);
      (void)er_wait_pump(sys, true, false);
      /* Claim the next FIFO entry while we still have the lock. Keep the
       * per-slice safepoint and hand control back when drive stops. */
      if (w->role == ER_MT_BLOCKING)
        w->role = ER_MT_SPARE;
      a = ex->running && !ex->shutdown && w->role == ER_MT_GENERAL
              ? (ex->root ? er_dequeue_spawned(sys) : er_dequeue(sys))
              : NULL;
      queued = sys->qhead != NULL;
      w->holds_mu = false;
      er_mu_unlock(sys);
      pl_store_mutator_leave(sys->store);
      (void)pl_store_gc_poll(sys->store);
    } while (a);
    er_mu_lock(sys);
    w->holds_mu = true;
    ex->busy_workers--;
    er_mt_maybe_complete_locked(ex);
    er_mt_notify_controller_locked(ex);
  }
  w->holds_mu = false;
  er_mu_unlock(sys);
  er_current_worker = NULL;
  return NULL;
}

static uint32_t er_default_worker_count(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  if (n < 2)
    return 2;
  if (n > UINT32_MAX)
    return UINT32_MAX;
  return (uint32_t)n;
}

er_mt_executor* er_mt_executor_new(er_scheduler* sys, er_mt_config cfg) {
  ax_assume(sys != NULL, "er_mt_executor_new: scheduler required");
  er_mt_executor* ex = calloc(1, sizeof(*ex));
  ax_assume(ex != NULL, "oom");
  ex->sys = sys;
  ex->workers = cfg.workers == 0 ? er_default_worker_count() : cfg.workers;
  ax_assume(ex->workers > 0, "er_mt_executor_new: workers required");
  ax_assume(pthread_cond_init(&ex->controller_cv, NULL) == 0,
            "pthread_cond_init");

  er_mu_lock(sys);
  ax_assume(sys->mt == NULL,
            "er_mt_executor_new: scheduler already has an MT executor");
  sys->mt = ex;
  for (uint32_t i = 0; i < ex->workers; i++)
    er_mt_spawn_general_locked(ex);
  er_mu_unlock(sys);
  return ex;
}

void er_mt_executor_free(er_mt_executor* ex) {
  if (ex == NULL)
    return;
  er_scheduler* sys = ex->sys;
  er_mu_lock(sys);
  ax_assume(ex->resident ||
                (!ex->entered && !ex->running && ex->busy_workers == 0),
            "er_mt_executor_free: executor is running");
  ex->shutdown = true;
  er_mt_wake_all_locked(ex);
  er_mu_unlock(sys);

  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
    ax_assume(pthread_join(w->thread, NULL) == 0, "pthread_join");

  er_mu_lock(sys);
  ax_assume(sys->mt == ex, "executor detached from scheduler");
  sys->mt = NULL;
  er_mu_unlock(sys);

  for (er_mt_worker* w = ex->worker_head; w != NULL;) {
    er_mt_worker* next = w->next;
    pthread_cond_destroy(&w->cv);
    free(w);
    w = next;
  }
  pthread_cond_destroy(&ex->controller_cv);
  free(ex);
}

static void er_mt_begin(er_mt_executor* ex, bool resident) {
  ax_assume(ex != NULL, "er_mt_begin: executor required");
  er_scheduler* sys = ex->sys;
  ax_assume(sys->mode == ER_MODE_LIVE,
            "er_mt_executor_run: record/replay requires the deterministic "
            "executor");
  er_mu_lock(sys);
  ax_assume(!ex->entered && !ex->running,
            "er_mt_executor_run: executor already running");
  ex->entered = true;
  ex->resident = resident;
  ex->root = NULL;
  ex->reason = ER_RUN_IDLE;
  ex->running = true;
  er_mt_wake_all_locked(ex);
}

void er_mt_executor_listen(er_mt_executor* ex) {
  er_mt_begin(ex, true);
  er_mu_unlock(ex->sys);
}

er_run_reason er_mt_executor_run(er_mt_executor* ex) {
  er_mt_begin(ex, false);
  er_scheduler* sys = ex->sys;
  er_mt_maybe_complete_locked(ex);
  while (ex->running)
    pthread_cond_wait(&ex->controller_cv, &sys->mu);
  er_run_reason out = ex->reason;
  ex->entered = false;
  er_mu_unlock(sys);
  return out;
}
#else
er_mt_executor* er_mt_executor_new(er_scheduler* sys, er_mt_config cfg) {
  AX_UNUSED(cfg);
  ax_assume(sys != NULL, "er_mt_executor_new: scheduler required");
  ax_assume(sys->mt == NULL,
            "er_mt_executor_new: scheduler already has an MT executor");
  er_mt_executor* ex = calloc(1, sizeof(*ex));
  ax_assume(ex != NULL, "oom");
  ex->sys = sys;
  sys->mt = ex;
  return ex;
}

void er_mt_executor_free(er_mt_executor* ex) {
  if (ex == NULL)
    return;
  ax_assume(ex->sys->mt == ex, "er_mt_executor_free: detached executor");
  ex->sys->mt = NULL;
  free(ex);
}

er_run_reason er_mt_executor_run(er_mt_executor* ex) {
  ax_assume(ex != NULL, "er_mt_executor_run: executor required");
  ax_assume(ex->sys->mode == ER_MODE_LIVE,
            "er_mt_executor_run: record/replay requires the deterministic "
            "scheduler");
  return er_deterministic_run(ex->sys);
}
#endif

/* Abandon the root's parked continuation: unwind to the watermarks the
 * arming recorded, so the embedder can re-arm the thread cleanly. */
static void er_root_unwind(er_actor* root, bool locked) {
  er_async_cancel_actor_impl(root->sys, root, locked);
  root->wait_kind = ER_WAIT_NONE;
  pl_thread_abandon(root->t);
  root->status = ER_ACTOR_RUNNABLE;
}

static er_drive_status er_deterministic_drive(er_scheduler* sys,
                                              er_actor* root) {
  root->status = ER_ACTOR_RUNNABLE;
  er_enqueue(root);
  pl_store_mutator_enter(sys->store);
  for (;;) {
    pl_store_mutator_leave(sys->store);
    (void)pl_store_gc_poll(sys->store);
    pl_store_mutator_enter(sys->store);
    er_http_pump(sys);
    (void)er_async_pump(sys, false);
    (void)er_wait_pump(sys, false, false);
    er_actor* a = er_dequeue(sys);
    if (a == NULL) {
      if (er_service_idle(sys))
        continue; /* an http completion made someone runnable */
      /* root is parked on Recv and nothing runnable can ever wake it */
      er_root_unwind(root, false);
      pl_store_mutator_leave(sys->store);
      return ER_DRIVE_DEADLOCK;
    }
    if (a != root) {
      er_step(sys, a, pl_thread_run(a->t, sys->cfg.quantum), false);
      continue;
    }
    switch (pl_thread_run(a->t, sys->cfg.quantum)) {
    case PL_RUN_YIELDED:
      er_enqueue(a);
      break;
    case PL_RUN_DONE:
      pl_store_mutator_leave(sys->store);
      return ER_DRIVE_DONE; /* leftover actors stay parked/queued */
    case PL_RUN_EXN:
      pl_store_mutator_leave(sys->store);
      return ER_DRIVE_EXN; /* pl_thread_run unwound to the watermarks */
    case PL_RUN_BLOCKED:
      er_service(sys, a, false);
      if (a->status == ER_ACTOR_CRASHED) {
        er_root_unwind(root, false); /* the embedder owns its fate */
        pl_store_mutator_leave(sys->store);
        return ER_DRIVE_EXN; /* exn slots set by the service */
      }
      break;
    }
  }
}

er_drive_status er_scheduler_drive(er_scheduler* sys, er_actor* root) {
  ax_assume(root->adopted, "er_scheduler_drive: actor is not adopted");
  ax_assume(sys->mt == NULL,
            "er_scheduler_drive: MT executor is attached; use it or free it");
  return er_deterministic_drive(sys, root);
}

#ifndef ENKI_WASM
er_drive_status er_mt_executor_drive(er_mt_executor* ex, er_actor* root) {
  ax_assume(ex != NULL, "er_mt_executor_drive: executor required");
  ax_assume(root->adopted, "er_mt_executor_drive: actor is not adopted");
  er_scheduler* sys = ex->sys;
  ax_assume(root->sys == sys, "er_mt_executor_drive: root is from another "
                              "scheduler");
  ax_assume(sys->mode == ER_MODE_LIVE,
            "er_mt_executor_drive: record/replay requires the deterministic "
            "executor");

  er_drive_status out = ER_DRIVE_DEADLOCK;
  bool gc2_active = false;
  er_mu_lock(sys);
  ax_assume(!ex->entered && !ex->running,
            "er_mt_executor_drive: executor already running");
  ex->entered = true;
  ex->root = root;
  ex->running = true;
  (void)er_remove_from_queue(sys, root);
  root->status = ER_ACTOR_RUNNABLE;
  er_mt_wake_all_locked(ex);
  for (;;) {
    if (root->status == ER_ACTOR_RUNNABLE) {
      er_mu_unlock(sys);
      (void)pl_store_gc_poll(sys->store);
      pl_store_mutator_enter(sys->store);
      gc2_active = true;
      pl_run_status s = pl_thread_run(root->t, sys->cfg.root_quantum);
      er_mu_lock(sys);
      switch (s) {
      case PL_RUN_YIELDED:
        er_lend_heap(root);
        root->status = ER_ACTOR_RUNNABLE;
        break;
      case PL_RUN_DONE:
        out = ER_DRIVE_DONE;
        goto done;
      case PL_RUN_EXN:
        out = ER_DRIVE_EXN;
        goto done;
      case PL_RUN_BLOCKED:
        er_service(sys, root, true);
        if (root->status == ER_ACTOR_CRASHED) {
          er_root_unwind(root, true);
          out = ER_DRIVE_EXN;
          goto done;
        }
        break;
      }
      er_mu_unlock(sys);
      pl_store_mutator_leave(sys->store);
      gc2_active = false;
      er_mu_lock(sys);
      continue;
    }

    if (root->status == ER_ACTOR_BLOCKED && ex->busy_workers == 0 &&
        sys->qhead == NULL && !er_more_events(sys)) {
      er_mu_unlock(sys);
      pl_store_mutator_enter(sys->store);
      gc2_active = true;
      er_mu_lock(sys);
      /* Injection or worker progress may have changed the predicate while
       * we entered the mutator scope, including across a GC handshake. */
      if (root->status == ER_ACTOR_BLOCKED && ex->busy_workers == 0 &&
          sys->qhead == NULL && !er_more_events(sys)) {
        er_root_unwind(root, true);
        out = ER_DRIVE_DEADLOCK;
        goto done;
      }
      er_mu_unlock(sys);
      pl_store_mutator_leave(sys->store);
      gc2_active = false;
      er_mu_lock(sys);
      continue;
    }

    pthread_cond_wait(&ex->controller_cv, &sys->mu);
  }

done:
  if (gc2_active) {
    er_mu_unlock(sys);
    pl_store_mutator_leave(sys->store);
    er_mu_lock(sys);
  }
  ex->running = false;
  er_mt_wake_all_locked(ex);
  while (ex->busy_workers != 0 || sys->http_pumping)
    pthread_cond_wait(&ex->controller_cv, &sys->mu);
  ex->root = NULL;
  ex->entered = false;
  er_mu_unlock(sys);
  return out;
}
#else
er_drive_status er_mt_executor_drive(er_mt_executor* ex, er_actor* root) {
  ax_assume(ex != NULL, "er_mt_executor_drive: executor required");
  ax_assume(root->adopted, "er_mt_executor_drive: actor is not adopted");
  ax_assume(root->sys == ex->sys,
            "er_mt_executor_drive: root is from another scheduler");
  ax_assume(ex->sys->mode == ER_MODE_LIVE,
            "er_mt_executor_drive: record/replay requires the deterministic "
            "scheduler");
  return er_deterministic_drive(ex->sys, root);
}
#endif

/* ── Event log & replay ────────────────────────────────────────────────── */

er_log* er_log_new(void) {
  er_log* log = calloc(1, sizeof(*log));
  ax_assume(log != NULL, "oom");
  return log;
}

void er_log_free(er_log* log) {
  if (log == NULL)
    return;
  for (ptrdiff_t i = 0; i < ax_arrlen(log->ev); i++)
    free(log->ev[i].data);
  ax_arrfree(log->ev);
  free(log);
}

size_t er_log_events(const er_log* log) {
  return (size_t)ax_arrlen(log->ev);
}

/* Effect names are <= 8 bytes; pack them as a mote like ax_s*. */
uint64_t er_mote(const char* s) {
  uint64_t v = 0;
  for (int i = 0; s[i] != '\0'; i++) {
    ax_assume(i < 8, "er_log: effect name too long");
    v |= (uint64_t)(uint8_t)s[i] << (8 * i);
  }
  return v;
}

/* SHA-256 over the forced args of a direct effect, as length-prefixed
 * nat bytes (non-nat args — e.g. Now's ignored slot — are a marker). */
static void er_vals_hash(const pl_val* args, uint32_t argc, uint8_t out[32]) {
  uint8_t* buf = NULL;
  for (uint32_t i = 0; i < argc; i++) {
    pl_val v = args[i];
    if (pl_is_nat(v)) {
      ax_arrpush(buf, 'n');
      uint64_t n = pl_nat_byte_len(v);
      for (int b = 0; b < 8; b++)
        ax_arrpush(buf, (uint8_t)(n >> (8 * b)));
      for (uint64_t j = 0; j < n; j++)
        ax_arrpush(buf, pl_nat_byte_at(v, j));
    } else {
      ax_arrpush(buf, 'x');
    }
  }
  ax_sha256(buf, (size_t)ax_arrlen(buf), out);
  ax_arrfree(buf);
}

static void er_args_hash(pl_thread* t, uint32_t op, size_t ab,
                         uint8_t out[32]) {
  er_vals_hash(&t->vstack[ab], pl_io_argc(op), out);
}

static uint8_t* er_nat_bytes(pl_val v, uint64_t* out_n) {
  uint64_t n = pl_nat_byte_len(v);
  uint8_t* b = malloc(n ? (size_t)n : 1);
  ax_assume(b != NULL, "oom");
  for (uint64_t i = 0; i < n; i++)
    b[i] = pl_nat_byte_at(v, i);
  *out_n = n;
  return b;
}

/* ReadFolder log payload: entry count followed by
 *   is-folder:u8, name-length:u64-le, name-bytes
 * for every entry. A failed listing has no payload, even the count is absent.
 */
static uint8_t* er_folder_result_encode(pl_val row, uint64_t* out_n) {
  pl_cell* row_p = NULL;
  uint32_t count = 0;
  size_t size = 8;
  if (row != 0) {
    row_p = pl_as(PL_TAG_APP, row);
    ax_assume(row_p != NULL && pl_app_head(row_p) == 0,
              "er_log: malformed ReadFolder result");
    count = pl_app_n(row_p);
    for (uint32_t i = 0; i < count; i++) {
      pl_cell* entry = pl_as(PL_TAG_APP, pl_app_args(row_p)[i]);
      ax_assume(entry != NULL && pl_app_head(entry) == 0 &&
                    pl_app_n(entry) == 2 && pl_is_nat(pl_app_args(entry)[0]) &&
                    pl_app_args(entry)[0] <= 1 &&
                    pl_is_nat(pl_app_args(entry)[1]),
                "er_log: malformed ReadFolder entry");
      uint64_t name_n = pl_nat_byte_len(pl_app_args(entry)[1]);
      ax_assume(name_n <= SIZE_MAX - size - 9,
                "er_log: ReadFolder result too large");
      size += 9 + (size_t)name_n;
    }
  }

  uint8_t* data = malloc(size);
  ax_assume(data != NULL, "oom");
  size_t off = 0;
  for (int b = 0; b < 8; b++)
    data[off++] = (uint8_t)((uint64_t)count >> (8 * b));
  for (uint32_t i = 0; i < count; i++) {
    pl_cell* entry = pl_as(PL_TAG_APP, pl_app_args(row_p)[i]);
    pl_val name = pl_app_args(entry)[1];
    uint64_t name_n = pl_nat_byte_len(name);
    data[off++] = (uint8_t)pl_app_args(entry)[0];
    for (int b = 0; b < 8; b++)
      data[off++] = (uint8_t)(name_n >> (8 * b));
    for (uint64_t j = 0; j < name_n; j++)
      data[off++] = pl_nat_byte_at(name, j);
  }
  ax_assume(off == size, "er_log: ReadFolder encoder size mismatch");
  *out_n = (uint64_t)size;
  return data;
}

static uint64_t er_folder_u64_read(const uint8_t** p, const uint8_t* end) {
  ax_assume((size_t)(end - *p) >= 8, "er_log: malformed ReadFolder event");
  uint64_t out = 0;
  for (int b = 0; b < 8; b++)
    out |= (uint64_t)(*p)[b] << (8 * b);
  *p += 8;
  return out;
}

/* The decoder follows the same stack-rooting discipline as the filesystem
 * producer: every name and completed entry stays rooted across a collection.
 */
static pl_val er_folder_result_build(pl_thread* t, const uint8_t* data,
                                     uint64_t data_n) {
  ax_assume(data_n <= SIZE_MAX && data_n >= 8,
            "er_log: malformed ReadFolder event");
  const uint8_t* p = data;
  const uint8_t* end = data + (size_t)data_n;
  uint64_t count64 = er_folder_u64_read(&p, end);
  ax_assume(count64 <= UINT32_MAX - 2, "er_log: ReadFolder result too large");
  uint32_t count = (uint32_t)count64;
  if (count == 0) {
    ax_assume(p == end, "er_log: malformed empty ReadFolder event");
    return 0;
  }

  size_t base = t->vsp;
  for (uint32_t i = 0; i < count; i++) {
    ax_assume(p < end, "er_log: malformed ReadFolder entry");
    uint8_t is_folder = *p++;
    ax_assume(is_folder <= 1, "er_log: malformed ReadFolder flag");
    uint64_t name_n = er_folder_u64_read(&p, end);
    ax_assume(name_n <= (uint64_t)(end - p),
              "er_log: malformed ReadFolder name");
    pl_vpush(t, is_folder);
    pl_vpush(t, pl_nat_from_bytes(t, p, (size_t)name_n));
    p += (size_t)name_n;
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val entry = pl_mk_app_from(t, 0, 2, &t->vstack[t->vsp - 2]);
    PL_GC_ALLOW(t);
    t->vsp -= 2;
    pl_vpush(t, entry);
  }
  ax_assume(p == end, "er_log: trailing ReadFolder event bytes");
  pl_gc_reserve(t, PL_APP_CELLS(count));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, count, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

const er_event* er_replay_next(er_scheduler* sys) {
  ax_assume(sys->cursor < er_log_events(sys->play),
            "er_log: replay ran past the end of the recording");
  return &sys->play->ev[sys->cursor++];
}

/*
 * The pl_io_hook: every direct op-82 effect of every actor on
 * a recording or replaying system funnels through here.  Record mode
 * performs the effect and appends (actor, op, args-hash, result);
 * replay mode verifies the site against the next record and substitutes
 * the logged result without any syscall.
 */
static bool er_io_hook(pl_thread* t, uint32_t op, size_t ab, pl_val* out) {
  er_actor* a = t->host;
  if (a == NULL || a->sys->mode == ER_MODE_LIVE)
    return false;
  er_scheduler* sys = a->sys;
  uint8_t hash[32];
  er_args_hash(t, op, ab, hash);
  uint64_t name = er_mote(pl_io_name(op));

  if (sys->mode == ER_MODE_RECORD) {
    pl_val r = pl_io_run(t, op, ab);
    ax_assume(pl_is_nat(r), "er_log: direct-effect results are nats");
    er_event e = {.kind = ER_EV_IO, .actor = a->id, .op = name};
    memcpy(e.args_hash, hash, 32);
    e.data = er_nat_bytes(r, &e.data_n);
    ax_arrpush(sys->rec->ev, e);
    *out = r;
    return true;
  }

  const er_event* e = er_replay_next(sys);
  ax_assume(e->kind == ER_EV_IO && e->actor == a->id && e->op == name &&
                memcmp(e->args_hash, hash, 32) == 0,
            "er_log: replay divergence at a direct effect");
  *out = e->data_n == 0 ? 0 : pl_nat_from_bytes(t, e->data, (size_t)e->data_n);
  return true;
}

void er_scheduler_record(er_scheduler* sys, er_log* log) {
  ax_assume(sys->mode == ER_MODE_LIVE, "er_scheduler_record: mode already set");
  ax_assume(er_log_events(log) == 0, "er_scheduler_record: log not empty");
  log->quantum = sys->cfg.quantum;
  sys->mode = ER_MODE_RECORD;
  ER_POOL_LOCK(sys);
  for (ptrdiff_t i = 0; i < ax_arrlen(sys->actors); i++)
    if (er_actor_thread(sys->actors[i]) != NULL)
      sys->actors[i]->t->rplan_no_resources = true;
  ER_POOL_UNLOCK(sys);
  sys->rec = log;
  pl_set_io_hook(er_io_hook);
}

void er_scheduler_replay(er_scheduler* sys, const er_log* log) {
  ax_assume(sys->mode == ER_MODE_LIVE, "er_scheduler_replay: mode already set");
  ax_assume(log->quantum == sys->cfg.quantum,
            "er_scheduler_replay: quantum differs from the recording");
  ax_assume(sys->curlm == NULL && sys->http_inflight_n == 0,
            "er_scheduler_replay: live http transfers exist");
  sys->mode = ER_MODE_REPLAY;
  ER_POOL_LOCK(sys);
  for (ptrdiff_t i = 0; i < ax_arrlen(sys->actors); i++)
    if (er_actor_thread(sys->actors[i]) != NULL)
      sys->actors[i]->t->rplan_no_resources = true;
  ER_POOL_UNLOCK(sys);
  sys->play = log;
  sys->cursor = 0;
  pl_set_io_hook(er_io_hook);
}

size_t er_scheduler_log_cursor(const er_scheduler* sys) {
  return sys->cursor;
}

/* Injection payload encoding: a nat63 by value, a pin by hash. */
static uint64_t er_inject_encode(pl_val payload, uint8_t buf[33]) {
  if (pl_is_nat63(payload)) {
    buf[0] = 0;
    for (int i = 0; i < 8; i++)
      buf[1 + i] = (uint8_t)(payload >> (8 * i));
    return 9;
  }
  ax_assume(pl_tag(payload) == PL_TAG_PIN,
            "er_log: logged injection payloads must be nat63s or pins");
  const uint8_t* hash = pl_pin_hash(payload);
  ax_assume(hash != NULL, "er_log: recorded PIN injection requires Save first");
  buf[0] = 1;
  memcpy(buf + 1, hash, 32);
  return 33;
}

void er_scheduler_inject(er_scheduler* sys, er_actor* to, pl_val payload) {
  pl_store_mutator_enter(sys->store);
  ax_assume(to != NULL && to->sys == sys,
            "er_scheduler_inject: actor belongs to another scheduler");
  ax_assume(pl_is_nat63(payload) || pl_store_owns(sys->store, payload),
            "er_scheduler_inject: payload must be a nat63 or store-resident");
#ifndef ENKI_WASM
  er_mu_lock(sys);
#endif
  if (to->status == ER_ACTOR_HALTED || to->status == ER_ACTOR_CRASHED ||
      er_retired(to)) {
#ifndef ENKI_WASM
    er_mu_unlock(sys);
#endif
    pl_store_mutator_leave(sys->store);
    return; /* a Chan nobody reads (reaver: send succeeds silently) */
  }
  if (sys->mode == ER_MODE_RECORD) {
    uint8_t buf[33];
    er_event e = {.kind = ER_EV_INJECT, .actor = to->id};
    e.data_n = er_inject_encode(payload, buf);
    e.data = malloc((size_t)e.data_n);
    ax_assume(e.data != NULL, "oom");
    memcpy(e.data, buf, (size_t)e.data_n);
    ax_arrpush(sys->rec->ev, e);
  } else if (sys->mode == ER_MODE_REPLAY) {
    uint8_t buf[33];
    uint64_t n = er_inject_encode(payload, buf);
    const er_event* e = er_replay_next(sys);
    ax_assume(e->kind == ER_EV_INJECT && e->actor == to->id && e->data_n == n &&
                  memcmp(e->data, buf, (size_t)n) == 0,
              "er_log: replay divergence at a host injection");
  }
  er_deliver(to, payload, 0, NULL, true, to->id);
#ifndef ENKI_WASM
  er_mu_unlock(sys);
#endif
  pl_store_mutator_leave(sys->store);
}

/* ── Log file round trip ───────────────────────────────────────────────── */

static const uint8_t ER_LOG_MAGIC[8] = {'e', 'n', 'k', 'i',
                                        'l', 'o', 'g', '\1'};

static bool er_wr_u64(FILE* f, uint64_t v) {
  uint8_t b[8];
  for (int i = 0; i < 8; i++)
    b[i] = (uint8_t)(v >> (8 * i));
  return fwrite(b, 1, 8, f) == 8;
}

static bool er_rd_u64(FILE* f, uint64_t* v) {
  uint8_t b[8];
  if (fread(b, 1, 8, f) != 8)
    return false;
  *v = 0;
  for (int i = 0; i < 8; i++)
    *v |= (uint64_t)b[i] << (8 * i);
  return true;
}

bool er_log_write_file(const er_log* log, const char* path) {
  FILE* f = fopen(path, "wb");
  if (f == NULL)
    return false;
  bool ok = fwrite(ER_LOG_MAGIC, 1, 8, f) == 8 && er_wr_u64(f, log->quantum) &&
            er_wr_u64(f, er_log_events(log));
  for (ptrdiff_t i = 0; ok && i < ax_arrlen(log->ev); i++) {
    const er_event* e = &log->ev[i];
    ok = fputc(e->kind, f) != EOF && er_wr_u64(f, e->actor) &&
         er_wr_u64(f, e->op) && fwrite(e->args_hash, 1, 32, f) == 32 &&
         er_wr_u64(f, e->data_n) &&
         (e->data_n == 0 ||
          fwrite(e->data, 1, (size_t)e->data_n, f) == (size_t)e->data_n);
  }
  return fclose(f) == 0 && ok;
}

er_log* er_log_read_file(const char* path) {
  FILE* f = fopen(path, "rb");
  if (f == NULL)
    return NULL;
  er_log* log = er_log_new();
  uint8_t magic[8];
  uint64_t count = 0;
  bool ok = fread(magic, 1, 8, f) == 8 && memcmp(magic, ER_LOG_MAGIC, 8) == 0 &&
            er_rd_u64(f, &log->quantum) && er_rd_u64(f, &count);
  for (uint64_t i = 0; ok && i < count; i++) {
    er_event e = {0};
    int kind = fgetc(f);
    ok = kind != EOF && er_rd_u64(f, &e.actor) && er_rd_u64(f, &e.op) &&
         fread(e.args_hash, 1, 32, f) == 32 && er_rd_u64(f, &e.data_n);
    if (ok && e.data_n > 0) {
      e.data = malloc((size_t)e.data_n);
      ax_assume(e.data != NULL, "oom");
      ok = fread(e.data, 1, (size_t)e.data_n, f) == (size_t)e.data_n;
    }
    if (!ok) {
      free(e.data);
      break;
    }
    e.kind = (uint8_t)kind;
    ax_arrpush(log->ev, e);
  }
  fclose(f);
  if (!ok) {
    er_log_free(log);
    return NULL;
  }
  return log;
}
