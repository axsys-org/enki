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
#endif

#include "actor_internal.h"
#include "axsys/assume.h"
#include "axsys/ds.h"
#include "axsys/sha256.h"
#include "plan/build.h"
#include "plan/debug.h"
#include "plan/eval.h"
#include "axsys/allocator.h"
#include "axsys/diag.h"
#include "plan/nat.h"
#include "plan/rplan.h"
#include "plan/nogfx.h"

static inline void er_gc2_poll(pl_store* s) {
  if (pl_nogfx_in_frame())
    return;
  (void)pl_store_gc_poll(s);
}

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
 *     are an error. Actor handles have no normal form and cannot be saved.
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

bool er_http_mt_pump(er_scheduler* sys) {
  AX_UNUSED(sys);
  return false;
}

void er_http_teardown(er_scheduler* sys) {
  AX_UNUSED(sys);
}
#endif

/* ── Construction ──────────────────────────────────────────────────────── */

/* Mailboxes outlive actor slices and are strong GC2 roots. The collector
 * calls this only after all store mutator scopes have drained. */
static void er_gc2_roots(pl_root_visit visit, void* ctx, void* source) {
  er_scheduler* sys = source;
#ifndef ENKI_WASM
  pthread_mutex_lock(&sys->mu);
#endif
  for (er_actor* a = sys->all_head; a; a = a->all_next) {
    for (er_msg* m = a->mbox_head; m; m = m->next)
      visit(&m->payload, ctx);
    if (a->reaped)
      visit(&a->result, ctx);
  }
#ifndef ENKI_WASM
  pthread_mutex_unlock(&sys->mu);
#endif
}

er_scheduler* er_scheduler_new(pl_store* store, er_config cfg) {
  ax_assume(store != NULL, "er_scheduler_new: store required");
  er_scheduler* sys = calloc(1, sizeof(*sys));
  ax_assume(sys != NULL, "oom");
#ifndef ENKI_WASM
  ax_assume(pthread_mutex_init(&sys->mu, NULL) == 0, "pthread_mutex_init");
  ax_assume(pthread_cond_init(&sys->cv, NULL) == 0, "pthread_cond_init");
#endif
  static uint64_t next_scope;
  sys->scope = __atomic_add_fetch(&next_scope, 1, __ATOMIC_RELAXED);
  ax_assume(sys->scope != 0, "capability scope exhausted");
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

static er_actor* er_register(er_scheduler* sys, pl_heap* heap, pl_thread* t,
                             bool adopted) {
  er_actor* a = calloc(1, sizeof(*a));
  ax_assume(a != NULL, "oom");
  a->sys = sys;
  a->id = sys->next_id++;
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
  if (sys->all_tail != NULL)
    sys->all_tail->all_next = a;
  else
    sys->all_head = a;
  sys->all_tail = a;
  return a;
}

er_actor* er_scheduler_actor(er_scheduler* sys) {
  pl_heap* heap = pl_heap_new(sys->cfg.heap_cells, sys->store);
  pl_thread* t = pl_thread_new(heap);
  t->rplan_f = true; /* actors exist to perform effects */
  t->rplan_file_root_c = sys->cfg.file_root_c;
  t->rplan_file_mounts = sys->cfg.file_mounts;
  pl_thread_set_host_scope(t, (void*)sys->cfg.file_root_c);
  return er_register(sys, heap, t, false);
}

er_actor* er_scheduler_adopt(er_scheduler* sys, pl_thread* t) {
  ax_assume(pl_heap_store(t->heap) == sys->store,
            "er_scheduler_adopt: thread heap is not on the system store");
  return er_register(sys, t->heap, t, true);
}

void er_scheduler_free(er_scheduler* sys) {
  if (sys == NULL)
    return;
  ax_assume(sys->mt == NULL,
            "er_scheduler_free: free the MT executor before the scheduler");
  pl_store_mutator_enter(sys->store);
  pl_store_gc_del_roots(sys->store, er_gc2_roots, sys);
  er_http_teardown(sys); /* before the actors: transfers reference them */
  for (er_actor* a = sys->all_head; a != NULL;) {
    er_actor* next = a->all_next;
    for (er_msg* m = a->mbox_head; m != NULL;) {
      er_msg* mn = m->next;
      free(m);
      m = mn;
    }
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
    free(a);
    a = next;
  }
#ifndef ENKI_WASM
  pthread_cond_destroy(&sys->cv);
  pthread_mutex_destroy(&sys->mu);
#endif
  pl_store_mutator_leave(sys->store);
  free(sys);
}

/* ── Small accessors ───────────────────────────────────────────────────── */

pl_thread* er_actor_thread(er_actor* a) {
  return a->t;
}

er_actor_status er_actor_state(const er_actor* a) {
  return a->status;
}

uint64_t er_actor_id(const er_actor* a) {
  return a->id;
}

er_actor* er_scheduler_actor_by_id(er_scheduler* sys, uint64_t id) {
  for (er_actor* a = sys->all_head; a != NULL; a = a->all_next)
    if (a->id == id)
      return a;
  return NULL;
}

pl_val er_actor_result(er_actor* a) {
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

void er_enqueue(er_actor* a) {
#ifndef ENKI_WASM
  if (a->owner != NULL) {
    if (er_trace())
      fprintf(stderr, "[trace] wake-bound actor=%llu\n",
              (unsigned long long)a->id);
    ax_assume(a->qnext == NULL, "er_enqueue: bound actor is globally queued");
    if (!a->owner->ready) {
      a->owner->ready = true;
      a->owner->ex->ready_bound++;
    }
    pthread_cond_signal(&a->owner->cv);
    return;
  }
#endif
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
  er_actor* target; /* NULL after CloseHandle */
} er_capability;

pl_val er_actor_handle(er_actor* owner, er_actor* target) {
  ax_assume(owner->sys == target->sys, "capability crosses scheduler scopes");
  er_capability cap = {.scope = owner->sys->scope, .target = target};
  pl_thread* t = owner->t;
  return pl_mk_wormhole(t, &er_handle_type, &cap, sizeof(cap));
}

static er_capability* er_handle_cap(er_actor* a, pl_val h) {
  if (h == 0) /* compatibility for the old self literal, no lookup table */
    h = a->self_handle;
  h = pl_resolve(h);
  er_capability* cap = pl_wormhole_data(h, &er_handle_type);
  if (cap == NULL || pl_wormhole_size(h) != sizeof(*cap) ||
      cap->scope != a->sys->scope)
    return NULL;
  return cap;
}

static er_actor* er_handle_get(er_actor* a, pl_val h) {
  er_capability* cap = er_handle_cap(a, h);
  return cap == NULL ? NULL : cap->target;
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

/* Append to the mailbox; wake the receiver if it is parked on Recv. */
static void er_deliver(er_actor* to, pl_val payload, uint32_t ncaps,
                       er_actor* const* caps) {
  er_msg* m = malloc(sizeof(er_msg) + (size_t)ncaps * sizeof(er_actor*));
  ax_assume(m != NULL, "oom");
  m->payload = payload;
  m->next = NULL;
  m->ncaps = ncaps;
  for (uint32_t i = 0; i < ncaps; i++)
    m->caps[i] = caps[i];
  if (to->reaped) { /* nobody will ever read it: do not let it accumulate */
    free(m);
    return;
  }
  if (to->mbox_tail != NULL)
    to->mbox_tail->next = m;
  else
    to->mbox_head = m;
  to->mbox_tail = m;
  /* an http-parked actor is not waiting on Recv; its mail just queues */
  if (to->status == ER_ACTOR_BLOCKED && to->http == NULL && !to->gfx_pending)
    er_recv_ready(to);
}

/*
 * Deliver the mailbox head to a Recv: response is valRow [msg, capsRow]
 * built in the receiver's heap, caps re-minted as fresh receiver-local
 * wormholes. The receiver becomes runnable.
 */
static void er_recv_ready(er_actor* a) {
  er_msg* m = a->mbox_head;
  ax_assume(m != NULL, "er_recv_ready: empty mailbox");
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
      er_capability cap = {.scope = a->sys->scope, .target = m->caps[i]};
      p[2 + i] = pl_mk_wormhole(t, &er_handle_type, &cap, sizeof(cap));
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
  a->status = ER_ACTOR_RUNNABLE;
  er_enqueue(a);
}

/* ── Coordination-effect service ───────────────────────────────────────── */

static void er_crash(er_actor* a) {
  a->status = ER_ACTOR_CRASHED; /* never resumed */
}

/* Service-detected crash (no PLAN raise happened): leave a message in
 * the thread's exn slot so embedders report something useful. */
void er_crash_msg(er_actor* a, const char* msg) {
  a->t->exn = 0;
  a->t->exn_msg = msg;
  er_crash(a);
}

/* The machine has already evaluated the row spine and each capability at
 * depth zero, allowing suspension. Unwrap only; no nested forcing here. */
static int64_t er_load_caps(er_actor* a, size_t capslot, er_actor*** out) {
  *out = NULL;
  pl_cell* row = pl_as(PL_TAG_APP, a->t->vstack[capslot]);
  if (row == NULL)
    return 0;
  uint32_t n = pl_app_n(row);
  er_actor** caps = malloc((size_t)n * sizeof(er_actor*));
  ax_assume(caps != NULL, "oom");
  for (uint32_t i = 0; i < n; i++) {
    er_actor* target = er_handle_get(a, pl_app_args(row)[i]);
    if (target == NULL) {
      free(caps);
      return -1;
    }
    caps[i] = target;
  }
  *out = caps;
  return n;
}

/* An MT service begins under the scheduler mutex so it can mutate actor and
 * queue state.  Actor-private evaluation/store work may block, though, and
 * the actor already owns this worker; drop the global mutex around that work
 * so the replacement pool can keep scheduling unrelated actors. */
static void er_service_unlock(er_scheduler* sys, bool locked) {
  pl_store_mutator_blocking(sys->store);
#ifdef ENKI_WASM
  AX_UNUSED(locked);
#else
  if (!locked)
    return;
  if (er_current_worker != NULL) {
    ax_assume(er_current_worker->holds_mu,
              "service worker does not hold scheduler mutex");
    er_current_worker->holds_mu = false;
  }
  pthread_mutex_unlock(&sys->mu);
#endif
}

static void er_service_relock(er_scheduler* sys, bool locked) {
#ifdef ENKI_WASM
  AX_UNUSED(sys);
  AX_UNUSED(locked);
#else
  if (!locked)
    return;
  pthread_mutex_lock(&sys->mu);
  if (er_current_worker != NULL) {
    ax_assume(!er_current_worker->holds_mu,
              "service worker already holds scheduler mutex");
    er_current_worker->holds_mu = true;
  }
#endif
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

  char gfx_name[80];
  if (argc == 2 && pl_nogfx_name(name, gfx_name)) {
    a->gfx_pending = true;
    sys->gfx_pending_n++;
    a->status = ER_ACTOR_BLOCKED;
#ifndef ENKI_WASM
    if (sys->mt != NULL) {
      sys->mt->gfx_wake_gen++;
      pthread_cond_signal(&sys->mt->controller_cv);
    }
#endif
    return;
  }

  if (er_op_is(name, "Self")) {
    pl_thread_deposit(t, a->self_handle);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  bool is_try_recv = er_op_is(name, "TryRecv");
  if (er_op_is(name, "Recv") || is_try_recv) {
    ax_assume(argc == 1, "Recv arity");
    if (a->mbox_head == NULL) {
      if (is_try_recv) {
        pl_thread_deposit(t, 0);
        a->status = ER_ACTOR_RUNNABLE;
        er_enqueue(a);
      } else {
        a->status = ER_ACTOR_BLOCKED; /* park; a deliver will wake us */
      }
    } else {
      er_recv_ready(a);
    }
    return;
  }

  if (er_op_is(name, "Send")) {
    ax_assume(argc == 2, "Send arity");
    er_actor* to = er_handle_get(a, args[0]);
    if (to == NULL) {
      er_crash_msg(a, "invalid actor handle");
      return;
    }
    pl_val payload;
    pl_val payload_arg = args[1];
    er_service_unlock(sys, locked);
    bool ok = er_pin_payload(a, payload_arg, &payload);
    er_service_relock(sys, locked);
    if (!ok) {
      er_crash(a);
      return;
    }
    er_deliver(to, payload, 0, NULL); /* receiver wakes (and queues) first */
    pl_thread_deposit(t, 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "SendCaps")) {
    ax_assume(argc == 3, "SendCaps arity");
    er_actor* to = er_handle_get(a, args[0]);
    if (to == NULL) {
      er_crash_msg(a, "invalid actor handle");
      return;
    }
    /* root msg and caps before any forcing/reserve moves the request */
    size_t base = t->vsp;
    pl_vpush(t, args[1]);
    pl_vpush(t, args[2]);
    er_actor** caps;
    er_service_unlock(sys, locked);
    int64_t ncaps = er_load_caps(a, base + 1, &caps);
    pl_val payload;
    bool ok = ncaps >= 0 && er_pin_payload(a, t->vstack[base], &payload);
    er_service_relock(sys, locked);
    t->vsp = base;
    if (ncaps < 0) {
      er_crash(a);
      return;
    }
    if (!ok) {
      free(caps);
      er_crash(a);
      return;
    }
    er_deliver(to, payload, (uint32_t)ncaps, caps);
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
    er_actor* child = er_scheduler_actor(sys);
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

  if (er_op_is(name, "Sleep")) {
    ax_assume(argc == 1, "Sleep arity");
    /* Provisional staging op: a synchronous blocking sleep on the scheduler
     * thread.  The result is the constant 0 (no external data), so it needs
     * no event-log entry and replay simply skips the wait.  A non-blocking
     * timer that parks only this actor is the natural settled version. */
    if (sys->mode != ER_MODE_REPLAY) {
      uint64_t secs = pl_nat_u64_clamp(args[0]);
      struct timespec ts = {.tv_sec = (time_t)secs, .tv_nsec = 0}, rem;
      er_service_unlock(sys, locked);
      pl_store_mutator_park(sys->store);
      while (nanosleep(&ts, &rem) == -1 && errno == EINTR)
        ts = rem;
      pl_store_mutator_unpark(sys->store);
      er_service_relock(sys, locked);
    }
    pl_thread_deposit(t, 0);
    a->status = ER_ACTOR_RUNNABLE;
    er_enqueue(a);
    return;
  }

  if (er_op_is(name, "CloseHandle")) {
    ax_assume(argc == 1, "CloseHandle arity");
    pl_val h = args[0];
    /* unknown handles are a silent no-op; even handle 0 may be closed
     * (Recv reads the inbox directly, without a capability lookup). */
    er_capability* cap = er_handle_cap(a, h);
    if (cap != NULL)
      cap->target = NULL;
    pl_thread_deposit(t, 0);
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

/* UI-owner service. A blocked actor cannot execute or consume mailbox data
 * until its reply is deposited. The request in blocked_on is a registered
 * thread root, including its wormholes, throughout a pending timeline wait. */
static void er_gfx_pump(er_scheduler* sys, bool locked) {
#ifdef ENKI_WASM
  AX_UNUSED(locked);
#else
  if (locked)
    pthread_mutex_unlock(&sys->mu);
#endif
  pl_nogfx_poll();
#ifndef ENKI_WASM
  if (locked)
    pthread_mutex_lock(&sys->mu);
#endif
  for (er_actor* a = sys->all_head; a != NULL; a = a->all_next) {
    if (!a->gfx_pending)
      continue;
#ifndef ENKI_WASM
    if (locked)
      pthread_mutex_unlock(&sys->mu);
#endif
    pl_store_mutator_enter(sys->store);
    pl_store_mutator_blocking(sys->store);
    pl_thread* t = a->t;
    pl_cell* req = pl_as(PL_TAG_APP, pl_thread_request(t));
    char name[80];
    ax_assume(req != NULL && pl_nogfx_name(pl_app_head(req), name),
              "invalid graphics request");
    pl_val reply = 0;
    bool ready = pl_nogfx_service(t, name, pl_app_args(req)[0],
                                  pl_app_args(req)[1], &reply);
#ifndef ENKI_WASM
    if (locked)
      pthread_mutex_lock(&sys->mu);
#endif
    if (ready) {
      a->gfx_pending = false;
      sys->gfx_pending_n--;
      pl_thread_deposit(t, reply);
      a->status = ER_ACTOR_RUNNABLE;
      er_enqueue(a);
    }
#ifndef ENKI_WASM
    if (locked)
      pthread_mutex_unlock(&sys->mu);
#endif
    pl_store_mutator_leave(sys->store);
#ifndef ENKI_WASM
    if (locked)
      pthread_mutex_lock(&sys->mu);
#endif
  }
}
static void er_gfx_wait(er_scheduler* sys) {
  pl_store_mutator_park(sys->store);
  struct timespec delay = {.tv_sec = 0, .tv_nsec = 1000000};
  nanosleep(&delay, NULL);
  pl_store_mutator_unpark(sys->store);
}
#ifdef ENKI_WASM
void er_gfx_wake(void) {}
#else
static pthread_mutex_t er_gfx_wake_mu = PTHREAD_MUTEX_INITIALIZER;
static er_mt_executor* er_gfx_wake_ex = NULL;

void er_gfx_wake(void) {
  pthread_mutex_lock(&er_gfx_wake_mu);
  er_mt_executor* ex = er_gfx_wake_ex;
  uint64_t gen = 0;
  if (ex != NULL) {
    pthread_mutex_lock(&ex->sys->mu);
    ex->gfx_wake_gen++;
    gen = ex->gfx_wake_gen;
    pthread_cond_signal(&ex->controller_cv);
    pthread_mutex_unlock(&ex->sys->mu);
  }
  pthread_mutex_unlock(&er_gfx_wake_mu);
  if (gen && ax_diag_enabled())
    ax_diag_emit(AX_DCAT_INPUT, AX_DK_OS_WAKE, AX_DPH_INSTANT, gen, 0, 0, 0);
}

static void er_gfx_wake_register(er_mt_executor* ex) {
  pthread_mutex_lock(&er_gfx_wake_mu);
  er_gfx_wake_ex = ex;
  pthread_mutex_unlock(&er_gfx_wake_mu);
  pl_nogfx_set_wake_callback(er_gfx_wake);
}

static void er_gfx_wake_unregister(er_mt_executor* ex) {
  pthread_mutex_lock(&er_gfx_wake_mu);
  if (er_gfx_wake_ex == ex) {
    er_gfx_wake_ex = NULL;
    pl_nogfx_set_wake_callback(NULL);
  }
  pthread_mutex_unlock(&er_gfx_wake_mu);
}

static void er_controller_wait(er_mt_executor* ex) {
  bool diag = ax_diag_enabled();
  uint64_t t0 = diag ? ax_diag_now_ns() : 0;
  uint64_t wg0 = ex->gfx_wake_gen;
  size_t pend = ex->sys->gfx_pending_n;
  if (!pend) {
    pthread_cond_wait(&ex->controller_cv, &ex->sys->mu);
    if (diag) {
      uint64_t t1 = ax_diag_now_ns();
      ax_diag_emit_at(t1, AX_DCAT_SCHED, AX_DK_CTRL_WAIT, AX_DPH_COMPLETE,
                      t1 - t0, 0, ex->gfx_wake_gen != wg0 ? 1u : 0u, 0);
    }
    return;
  }
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_nsec += 4000000;
  if (until.tv_nsec >= 1000000000) {
    until.tv_sec++;
    until.tv_nsec -= 1000000000;
  }
  pthread_cond_timedwait(&ex->controller_cv, &ex->sys->mu, &until);
  if (diag) {
    uint64_t t1 = ax_diag_now_ns();
    ax_diag_emit_at(t1, AX_DCAT_SCHED, AX_DK_CTRL_WAIT, AX_DPH_COMPLETE,
                    t1 - t0, (uint64_t)pend,
                    ex->gfx_wake_gen != wg0 ? 1u : 0u, 0);
  }
}
#endif

/* ── The executor loop ─────────────────────────────────────────────────── */

/*
 * A halted spawned actor is never resumed and nothing reads its thread or
 * heap again: free them, its unread mailbox and its self handle's root,
 * keeping only the result (snapshotted into the store and rooted by
 * er_gc2_roots) and the actor record that capabilities and ids still name.
 * Without this every actor ever spawned kept its thread stacks and trimmed
 * semispaces until er_scheduler_free, so a program spawning one per request
 * grew without bound.  Capabilities held by other actors keep naming the
 * record; a send to it is dropped in er_deliver.
 *
 * Runs inside the store mutator scope of the slice that finished, so nothing
 * is collected before the result is rooted.  The collector takes the store's
 * locks and then the scheduler mutex (er_gc2_roots), so nothing here touches
 * the store while it holds that mutex: the snapshot is taken and the thread
 * and heap are freed with it released, as every service does
 * (er_service_unlock), and only the actor record changes under it.  The actor
 * is marked halted together with its result, so nobody sees one without the
 * other.
 */
static void er_reap(er_scheduler* sys, er_actor* a, bool locked) {
  if (a->adopted || a->reaped) {
    a->status = ER_ACTOR_HALTED;
    return;
  }
  pl_val result = 0;
  er_service_unlock(sys, locked);
  (void)er_pin_payload(a, pl_thread_result(a->t), &result);
  er_service_relock(sys, locked);

  er_msg* mail = a->mbox_head;
  pl_thread* t = a->t;
  pl_heap* heap = a->heap;
  a->status = ER_ACTOR_HALTED;
  a->result = result;
  a->mbox_head = a->mbox_tail = NULL;
  a->self_handle = 0;
  a->t = NULL;
  a->heap = NULL;
  a->reaped = true;

  er_service_unlock(sys, locked);
  while (mail != NULL) {
    er_msg* next = mail->next;
    free(mail);
    mail = next;
  }
  pl_gc_del_root_source(heap, er_actor_roots, a);
  t->host = NULL;
  t->rplan_no_resources = false;
  t->rplan_effect_f = NULL;
  pl_thread_free(t);
  pl_heap_free(heap);
  er_service_relock(sys, locked);
}

/* One scheduling step of a spawned (scheduler-owned) actor. */
static void er_step(er_scheduler* sys, er_actor* a, pl_run_status s,
                    bool locked) {
  switch (s) {
  case PL_RUN_YIELDED:
    er_enqueue(a); /* round-robin fairness */
    break;
  case PL_RUN_DONE:
    er_reap(sys, a, locked); /* the result stays readable (er_actor_result) */
    break;
  case PL_RUN_EXN:
    er_crash(a);
    er_service_unlock(sys, locked);
    pl_gc_trim(a->t);
    er_service_relock(sys, locked);
    break;
  case PL_RUN_BLOCKED:
    er_service(sys, a, locked);
    break;
  }
}

static er_run_reason er_deterministic_run(er_scheduler* sys) {
  pl_store_mutator_enter(sys->store);
  for (;;) {
    pl_store_mutator_leave(sys->store);
    er_gc2_poll(sys->store);
    er_gfx_pump(sys, false);
    pl_store_mutator_enter(sys->store);
    er_http_pump(sys);
    er_actor* a = er_dequeue(sys);
    if (a == NULL) {
      if (sys->gfx_pending_n) {
        er_gfx_wait(sys);
        continue;
      }
      if (er_http_idle(sys))
        continue; /* an http completion made someone runnable */
      for (er_actor* it = sys->all_head; it != NULL; it = it->all_next)
        if (it->status == ER_ACTOR_BLOCKED) {
          pl_store_mutator_leave(sys->store);
          return ER_RUN_QUIESCENT;
        }
      pl_store_mutator_leave(sys->store);
      return ER_RUN_IDLE;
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
  for (er_actor* it = sys->all_head; it != NULL; it = it->all_next)
    if (!it->adopted && it->started && it->status == ER_ACTOR_BLOCKED)
      return ER_RUN_QUIESCENT;
  return ER_RUN_IDLE;
}

static bool er_mt_has_runnable_spawned_locked(er_mt_executor* ex) {
  return ex->sys->qhead != NULL || ex->ready_bound != 0;
}

static void er_mt_wake_all_locked(er_mt_executor* ex) {
  pthread_cond_broadcast(&ex->sys->cv);
  pthread_cond_broadcast(&ex->controller_cv);
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
    pthread_cond_signal(&w->cv);
}

/* A worker state transition may unblock the drive caller, but runnable work
 * already signals its exact destination in er_enqueue (the shared cv for a
 * general actor, the private cv for a bound actor).  Broadcasting the shared
 * cv here woke every general worker after every slice with no additional work.
 */
static void er_mt_notify_controller_locked(er_mt_executor* ex) {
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

/* Restore the configured shared-pool width after a GENERAL worker becomes
 * dedicated.  Reuse a parked spare before growing to a new peak. */
static void er_mt_promote_general_locked(er_mt_executor* ex) {
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next) {
    if (w->role != ER_MT_SPARE)
      continue;
    w->role = ER_MT_GENERAL;
    ex->general_workers++;
    pthread_cond_signal(&w->cv);
    return;
  }
  er_mt_spawn_general_locked(ex);
}

static void er_mt_bind_locked(er_mt_worker* w, er_actor* a) {
  er_mt_executor* ex = w->ex;
  ax_assume(a->sys == ex->sys, "effect actor belongs to another scheduler");
  if (a->owner != NULL) {
    ax_assume(a->owner == w && w->actor == a && w->role == ER_MT_BOUND,
              "effect actor has two executor owners");
    return;
  }
  ax_assume(!a->adopted, "the adopted root owns the caller thread");
  ax_assume(w->role == ER_MT_GENERAL && w->actor == NULL,
            "only a general worker can bind an actor");
  ax_assume(!w->ready, "general worker has a private runnable actor");
  ax_assume(ex->general_workers > 0, "general worker count underflow");
  ex->general_workers--;
  w->role = ER_MT_BOUND;
  w->actor = a;
  a->owner = w;
  er_mt_promote_general_locked(ex);
  ax_assume(ex->general_workers == ex->workers,
            "effect binding failed to replenish the shared pool");
}

/* The plan evaluator calls this immediately before every host-effect body.
 * A spawned actor permanently claims its current worker before a direct
 * handler can enter a blocking syscall.  The root already owns its caller. */
static void er_actor_rplan_effect(pl_thread* t) {
  pl_store_mutator_blocking(pl_heap_store(t->heap));
  er_actor* a = t->host;
  if (a == NULL)
    return;
  a->effectful = true;
  er_mt_worker* w = er_current_worker;
  if (w == NULL || a->adopted || a->owner == w)
    return;
  er_scheduler* sys = a->sys;
  if (w->holds_mu) {
    er_mt_bind_locked(w, a);
    return;
  }
  pthread_mutex_lock(&sys->mu);
  er_mt_bind_locked(w, a);
  pthread_mutex_unlock(&sys->mu);
}

static void er_mt_release_bound_locked(er_mt_worker* w) {
  er_actor* a = w->actor;
  ax_assume(w->role == ER_MT_BOUND && a != NULL && a->owner == w,
            "releasing an unbound worker");
  ax_assume(!w->ready, "releasing a runnable bound actor");
  ax_assume(a->status == ER_ACTOR_HALTED || a->status == ER_ACTOR_CRASHED,
            "effectful actor released before termination");
  a->owner = NULL;
  w->actor = NULL;
  w->role = ER_MT_SPARE;
}

static void er_mt_maybe_complete_locked(er_mt_executor* ex) {
  if (!ex->running || ex->root != NULL ||
      (!ex->entered && ex->persistent_workers) || ex->busy_workers != 0 ||
      er_mt_has_runnable_spawned_locked(ex) || er_http_outstanding(ex->sys) ||
      ex->sys->gfx_pending_n)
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
  pthread_mutex_lock(&sys->mu);
  w->holds_mu = true;
  for (;;) {
    if (ex->shutdown)
      break;
    if (!ex->running) {
      if (w->role == ER_MT_GENERAL)
        pthread_cond_wait(&sys->cv, &sys->mu);
      else
        pthread_cond_wait(&w->cv, &sys->mu);
      continue;
    }

    er_actor* a = NULL;
    if (w->role == ER_MT_BOUND) {
      a = w->actor;
      if (a->status == ER_ACTOR_HALTED || a->status == ER_ACTOR_CRASHED) {
        er_mt_release_bound_locked(w);
        continue;
      }
      if (a->status != ER_ACTOR_RUNNABLE) {
        er_mt_maybe_complete_locked(ex);
        if (ex->running)
          pthread_cond_wait(&w->cv, &sys->mu);
        continue;
      }
      ax_assume(w->ready && ex->ready_bound > 0,
                "bound runnable actor is not on its private queue");
      w->ready = false;
      ex->ready_bound--;
    } else if (w->role == ER_MT_SPARE) {
      pthread_cond_wait(&w->cv, &sys->mu);
      continue;
    } else {
      a = (ex->root == NULL && !ex->persistent_workers)
              ? er_dequeue(sys)
              : er_dequeue_spawned(sys);
      if (a == NULL) {
        ex->busy_workers++;
        w->holds_mu = false;
        pthread_mutex_unlock(&sys->mu);
        pl_store_mutator_enter(sys->store);
        pthread_mutex_lock(&sys->mu);
        bool pumped = er_http_mt_pump(sys);
        pthread_mutex_unlock(&sys->mu);
        pl_store_mutator_leave(sys->store);
        er_gc2_poll(sys->store);
        pthread_mutex_lock(&sys->mu);
        w->holds_mu = true;
        ex->busy_workers--;
        /* We dropped mu even when no pump ran. The controller may have
         * observed busy_workers, or work may have arrived in that interval. */
        er_mt_notify_controller_locked(ex);
        if (pumped) {
          er_mt_maybe_complete_locked(ex);
          er_mt_notify_controller_locked(ex);
          continue;
        }
        er_mt_maybe_complete_locked(ex);
        if (ex->running && sys->qhead == NULL)
          pthread_cond_wait(&sys->cv, &sys->mu);
        continue;
      }
      ax_assume(!a->adopted, "er_mt_executor_run: adopted actors run under "
                             "er_mt_executor_drive");
      ax_assume(a->owner == NULL, "bound actor entered the global run queue");
      if (a->effectful)
        er_mt_bind_locked(w, a);
    }

    ex->busy_workers++;
    w->holds_mu = false;
    pthread_mutex_unlock(&sys->mu);
    pl_store_mutator_enter(sys->store);
    pl_run_status s = pl_thread_run(a->t, sys->cfg.quantum);
    pthread_mutex_lock(&sys->mu);
    w->holds_mu = true;
    er_step(sys, a, s, true);
    w->holds_mu = false;
    pthread_mutex_unlock(&sys->mu);
    pl_store_mutator_leave(sys->store);
    er_gc2_poll(sys->store);
    pthread_mutex_lock(&sys->mu);
    w->holds_mu = true;
    ex->busy_workers--;
    if (w->role == ER_MT_BOUND && w->actor == a &&
        (a->status == ER_ACTOR_HALTED || a->status == ER_ACTOR_CRASHED))
      er_mt_release_bound_locked(w);
    er_mt_maybe_complete_locked(ex);
    er_mt_notify_controller_locked(ex);
  }
  w->holds_mu = false;
  pthread_mutex_unlock(&sys->mu);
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
  ex->persistent_workers = cfg.persistent_workers;
  ax_assume(ex->workers > 0, "er_mt_executor_new: workers required");
  ax_assume(pthread_cond_init(&ex->controller_cv, NULL) == 0,
            "pthread_cond_init");

  pthread_mutex_lock(&sys->mu);
  ax_assume(sys->mt == NULL,
            "er_mt_executor_new: scheduler already has an MT executor");
  sys->mt = ex;
  for (uint32_t i = 0; i < ex->workers; i++)
    er_mt_spawn_general_locked(ex);
  pthread_mutex_unlock(&sys->mu);
  return ex;
}

void er_mt_executor_free(er_mt_executor* ex) {
  if (ex == NULL)
    return;
  er_scheduler* sys = ex->sys;
  pthread_mutex_lock(&sys->mu);
  ax_assume(!ex->entered, "er_mt_executor_free: executor is running");
  if (ex->persistent_workers) {
    ex->running = false;
    er_mt_wake_all_locked(ex);
    while (ex->busy_workers != 0 || sys->http_pumping)
      pthread_cond_wait(&ex->controller_cv, &sys->mu);
  } else {
    ax_assume(!ex->running && ex->busy_workers == 0,
              "er_mt_executor_free: executor is running");
  }
  ex->shutdown = true;
  er_mt_wake_all_locked(ex);
  pthread_mutex_unlock(&sys->mu);

  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next)
    ax_assume(pthread_join(w->thread, NULL) == 0, "pthread_join");

  pthread_mutex_lock(&sys->mu);
  for (er_mt_worker* w = ex->worker_head; w != NULL; w = w->next) {
    if (w->actor == NULL)
      continue;
    er_actor* a = w->actor;
    ax_assume(a->owner == w, "executor teardown lost actor ownership");
    a->owner = NULL;
    w->actor = NULL;
    if (w->ready) {
      ax_assume(ex->ready_bound > 0, "bound-ready count underflow");
      ex->ready_bound--;
      w->ready = false;
    }
    if (a->status == ER_ACTOR_RUNNABLE)
      er_enqueue(a);
  }
  ax_assume(sys->mt == ex, "executor detached from scheduler");
  sys->mt = NULL;
  pthread_mutex_unlock(&sys->mu);

  for (er_mt_worker* w = ex->worker_head; w != NULL;) {
    er_mt_worker* next = w->next;
    pthread_cond_destroy(&w->cv);
    free(w);
    w = next;
  }
  pthread_cond_destroy(&ex->controller_cv);
  free(ex);
  pl_nogfx_poll();
}

er_run_reason er_mt_executor_run(er_mt_executor* ex) {
  ax_assume(ex != NULL, "er_mt_executor_run: executor required");
  er_scheduler* sys = ex->sys;
  ax_assume(sys->mode == ER_MODE_LIVE,
            "er_mt_executor_run: record/replay requires the deterministic "
            "executor");
  er_gfx_wake_register(ex);
  pthread_mutex_lock(&sys->mu);
  ax_assume(!ex->persistent_workers,
            "er_mt_executor_run: incompatible with persistent_workers");
  ax_assume(!ex->entered && !ex->running,
            "er_mt_executor_run: executor already running");
  ex->entered = true;
  ex->root = NULL;
  ex->reason = ER_RUN_IDLE;
  ex->running = true;
  er_mt_wake_all_locked(ex);
  er_mt_maybe_complete_locked(ex);
  while (ex->running) {
    uint64_t wake_gen = ex->gfx_wake_gen;
    er_gfx_pump(sys, true);
    er_mt_maybe_complete_locked(ex);
    if (ex->running) {
      if (ex->gfx_wake_gen != wake_gen)
        continue;
      er_controller_wait(ex);
    }
  }
  er_run_reason out = ex->reason;
  ex->entered = false;
  pthread_mutex_unlock(&sys->mu);
  er_gfx_wake_unregister(ex);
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
static void er_root_unwind(er_actor* root) {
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
    er_gc2_poll(sys->store);
    er_gfx_pump(sys, false);
    pl_store_mutator_enter(sys->store);
    er_http_pump(sys);
    er_actor* a = er_dequeue(sys);
    if (a == NULL) {
      if (sys->gfx_pending_n) {
        er_gfx_wait(sys);
        continue;
      }
      if (er_http_idle(sys))
        continue; /* an http completion made someone runnable */
      /* root is parked on Recv and nothing runnable can ever wake it */
      er_root_unwind(root);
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
        er_root_unwind(root); /* the embedder owns its fate */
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
  er_gfx_wake_register(ex);
  pthread_mutex_lock(&sys->mu);
  ax_assume(!ex->entered && (ex->persistent_workers || !ex->running),
            "er_mt_executor_drive: executor already running");
  ex->entered = true;
  ex->root = root;
  (void)er_remove_from_queue(sys, root);
  root->status = ER_ACTOR_RUNNABLE;
  if (!ex->running) {
    ex->running = true;
    er_mt_wake_all_locked(ex);
  }
  uint32_t gfx_pump_skip = 0;
  for (;;) {
    uint64_t wake_gen = ex->gfx_wake_gen;
    if (sys->gfx_pending_n > 0 || root->status != ER_ACTOR_RUNNABLE ||
        ++gfx_pump_skip >= 256) {
      gfx_pump_skip = 0;
      er_gfx_pump(sys, true);
    }
    if (root->status == ER_ACTOR_RUNNABLE) {
      pthread_mutex_unlock(&sys->mu);
      er_gc2_poll(sys->store);
      bool d_mw = ax_diag_enabled();
      uint64_t mw0 = d_mw ? ax_diag_now_ns() : 0;
      pl_store_mutator_enter(sys->store);
      if (d_mw) {
        uint64_t mw1 = ax_diag_now_ns();
        if (mw1 - mw0 >= 50000u)
          ax_diag_emit_at(mw1, AX_DCAT_SCHED, AX_DK_MUTATOR_WAIT,
                          AX_DPH_COMPLETE, mw1 - mw0, 0, 0, 0);
      }
      gc2_active = true;
      pl_run_status s = pl_thread_run(root->t, sys->cfg.root_quantum);
      pthread_mutex_lock(&sys->mu);
      switch (s) {
      case PL_RUN_YIELDED:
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
          er_root_unwind(root);
          out = ER_DRIVE_EXN;
          goto done;
        }
        break;
      }
      pthread_mutex_unlock(&sys->mu);
      pl_store_mutator_leave(sys->store);
      gc2_active = false;
      pthread_mutex_lock(&sys->mu);
      continue;
    }

    if (root->status == ER_ACTOR_BLOCKED && ex->busy_workers == 0 &&
        !er_mt_has_runnable_spawned_locked(ex) && !er_http_outstanding(sys) &&
        !sys->gfx_pending_n) {
      pthread_mutex_unlock(&sys->mu);
      pl_store_mutator_enter(sys->store);
      gc2_active = true;
      pthread_mutex_lock(&sys->mu);
      /* Injection or worker progress may have changed the predicate while
       * we entered the mutator scope, including across a GC handshake. */
      if (root->status == ER_ACTOR_BLOCKED && ex->busy_workers == 0 &&
          !er_mt_has_runnable_spawned_locked(ex) && !er_http_outstanding(sys) &&
          !sys->gfx_pending_n) {
        er_root_unwind(root);
        out = ER_DRIVE_DEADLOCK;
        goto done;
      }
      pthread_mutex_unlock(&sys->mu);
      pl_store_mutator_leave(sys->store);
      gc2_active = false;
      pthread_mutex_lock(&sys->mu);
      continue;
    }

    if (ex->gfx_wake_gen != wake_gen)
      continue;
    er_controller_wait(ex);
  }

done:
  if (gc2_active) {
    pthread_mutex_unlock(&sys->mu);
    pl_store_mutator_leave(sys->store);
    pthread_mutex_lock(&sys->mu);
  }
  if (!ex->persistent_workers) {
    ex->running = false;
    er_mt_wake_all_locked(ex);
    while (ex->busy_workers != 0 || sys->http_pumping)
      pthread_cond_wait(&ex->controller_cv, &sys->mu);
  }
  ex->root = NULL;
  ex->entered = false;
  pthread_mutex_unlock(&sys->mu);
  er_gfx_wake_unregister(ex);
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
  for (er_actor* a = sys->all_head; a; a = a->all_next)
    if (a->t != NULL) /* a reaped actor has no thread */
      a->t->rplan_no_resources = true;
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
  for (er_actor* a = sys->all_head; a; a = a->all_next)
    if (a->t != NULL) /* a reaped actor has no thread */
      a->t->rplan_no_resources = true;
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
  pthread_mutex_lock(&sys->mu);
#endif
  if (to->status == ER_ACTOR_HALTED || to->status == ER_ACTOR_CRASHED) {
#ifndef ENKI_WASM
    pthread_mutex_unlock(&sys->mu);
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
  er_deliver(to, payload, 0, NULL);
#ifndef ENKI_WASM
  pthread_mutex_unlock(&sys->mu);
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
