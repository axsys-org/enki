#ifndef ER_ACTOR_INTERNAL_H
#define ER_ACTOR_INTERNAL_H

/* Private actor-runtime declarations shared between actor.c and
 * http.c.  Everything here is internal to pkg/enki/src; embedders see
 * only enki/actor.h. */

#ifndef ENKI_WASM
#include <pthread.h>
#endif
#include <stdbool.h>
#include <stdint.h>

#include "enki/actor.h"
#include "plan/eval.h"
#include "plan/heap.h"
#include "plan/value.h"

/* A slot stays allocated until teardown. Its creation id changes on reuse. */
typedef struct er_ref {
  er_actor* slot;
  uint64_t id;
} er_ref;

typedef enum {
  ER_CAP_ACTOR = 0,
  ER_CAP_RESOURCE_OWNED = 1,
  ER_CAP_RESOURCE_SHARED = 2,
} er_cap_kind;

typedef struct er_cap_item {
  er_cap_kind kind;
  union {
    er_ref actor;
    er_resource* res;
  };
} er_cap_item;

typedef struct er_msg {
  pl_val payload; /* nat63 or store-resident; strong GC2 root */
  struct er_msg* next;
  uint32_t ncaps;
  er_cap_item caps[]; /* actor refs or resource ownership/shares */
} er_msg;

typedef enum {
  ER_WAIT_NONE = 0,
  ER_WAIT_RECV,
  ER_WAIT_HTTP,
  ER_WAIT_ASYNC,
} er_wait_kind;

typedef enum {
  ER_RES_OWNED = 0,
  ER_RES_SHARED = 1,
} er_resource_ownership;

struct er_resource {
  uint64_t scope;
  const void* kind;
  void* state;
  er_resource_close_fn close_fn;
  er_resource_drop_fn drop_fn;
  er_resource_ownership ownership;
  uint32_t refs;
  bool closed;
  bool admin_revoked;
  /* Protected by sys->mu while attached to an actor scope or sys->shared_res */
  er_actor* owner;
  struct er_resource* scope_prev;
  struct er_resource* scope_next;
  bool in_scope;
};

struct er_async_wait {
  er_scheduler* sys;
  er_actor* actor;
  er_async_cancel_fn cancel;
  void* cancel_ctx;
  er_async_build_fn cancel_build;
  er_async_drop_fn cancel_drop;
  void* cancel_result_ctx;
  er_async_build_fn build;
  er_async_drop_fn drop_result;
  void* result_ctx;
  bool mail_interrupt;
#ifndef ENKI_WASM
  size_t fd_key; /* borrowed descriptor token + 1, held to last wait ref */
  int fd;
#endif
  bool has_deadline;
  uint64_t deadline_ns;
  er_async_build_fn timeout_build;
  er_async_drop_fn timeout_drop;
  void* timeout_ctx;
  er_resource* bound_res;
  er_async_build_fn revoke_build;
  er_async_drop_fn revoke_drop;
  void* revoke_ctx;
  uint32_t refs;
  bool completed;
  bool canceled;
  bool active;
  struct er_async_wait* next_active;
  struct er_async_wait* prev_active;
  struct er_async_wait* next_done;
};

typedef struct er_http_xfer er_http_xfer; /* http.c */
typedef struct er_mt_worker er_mt_worker;
typedef struct er_net_device er_net_device; /* net_abi.c */

/* Only empty Recv waiters can transfer to the sweeper. Active members
 * validate their numeric ticket against the stable source actor. */
typedef struct er_scope {
#ifndef ENKI_WASM
  pl_retirement batch;
#else
  struct er_scope* next;
#endif
  er_actor* members;
  uint64_t ticket;
  size_t enrolled;
  bool owner_finished; /* release this slot when its last member leaves */
} er_scope;

struct er_actor {
  er_scheduler* sys;
  uint64_t parent; /* spawning actor id + 1, zero for host actors */
  size_t index;    /* position in the dense root set */
  /* A source owns one open cancellation scope. Only a child's parent
   * can enroll it. Membership is independent of delegated handles. */
  er_scope* owned;
  er_actor* source;
  uint64_t joined;
  er_actor** scope_link;
  er_actor* scope_next;
  uint64_t id; /* creation order; deterministic tie-break key */
  pl_heap* heap;
  pl_thread* t;
  er_actor_status status;
  er_wait_kind wait_kind;
  uint64_t slices;
#ifndef ENKI_WASM
  int ready[2]; /* pipe for a passive host endpoint, both -1 if unwatched */
  bool fetch_closed;
#endif
  bool observed; /* a raw pointer escaped to the host */
  bool started;
  bool cancelled;    /* retire at a scheduler boundary, never interrupt I/O */
  bool adopted;      /* embedder-owned thread/heap; never HALTED, never freed */
  er_msg* mbox_head; /* arrival-order FIFO (matches reaver's Chan) */
  er_msg* mbox_tail;
  pl_val self_handle;        /* rooted handle; 0 remains a legacy self alias */
  er_http_xfer* http;        /* non-NULL iff wait_kind == ER_WAIT_HTTP */
  er_async_wait* async_wait; /* non-NULL iff wait_kind == ER_WAIT_ASYNC */
  er_resource* scope_head;   /* actor-owned resources, closed on exit */
  bool reaped;               /* halted: thread, heap, mailbox and self freed */
  pl_val result; /* a reaped actor's result, store-resident (a GC2 root) */
  er_actor* qnext;
};

/* ── Event log ─────────────────────────────────────────────────────────── */

typedef enum {
  ER_EV_IO = 1,
  ER_EV_INJECT = 2,
  ER_EV_HTTP = 3,
  ER_EV_FOLDER = 4,
  ER_EV_BAT = 5,
} er_ev_kind;

typedef struct er_event {
  uint8_t kind;
  uint64_t actor;        /* er_actor id */
  uint64_t op;           /* IO/HTTP: effect-name mote; INJECT: 0 */
  uint8_t args_hash[32]; /* IO/HTTP: SHA-256 of the request */
  uint8_t* data;         /* IO: result nat bytes; INJECT: payload encoding;
                            HTTP: flat result encoding; FOLDER: entries;
                            BAT: success byte followed by raw file bytes */
  uint64_t data_n;
} er_event;

struct er_log {
  uint64_t quantum; /* header: replay must use the same quantum */
  er_event* ev;     /* stb_ds array */
};

typedef enum { ER_MODE_LIVE = 0, ER_MODE_RECORD, ER_MODE_REPLAY } er_mode;

struct er_scheduler {
  pl_store* store;
  er_config cfg;
#ifndef ENKI_WASM
  size_t fd_count;
  struct pollfd* fds;
  er_async_wait** readers;
  bool polling;
  uint64_t polled_ms;
  pthread_mutex_t mu;
  pthread_cond_t cv;
#endif
  er_actor* qhead; /* run queue */
  er_actor* qtail;
  er_actor** actors;     /* dense live and observable records, under pool_mu */
  er_actor* vacant;      /* reusable private Spawn records, linked by qnext */
  uint64_t next_id;      /* creation order, independent of record reuse */
  size_t tracing;        /* ActorTrace loans stable addresses across unlock */
  pl_heap** spare_heaps; /* detached, empty, scheduler-sized */
  size_t spare_slots;    /* capacity left, accounting for returns in progress */
#ifndef ENKI_WASM
  pthread_mutex_t pool_mu; /* spare heaps and outstanding retirements */
  pthread_cond_t pool_cv;
  size_t pending;
#else
  er_scope* retired; /* cooperative fallback */
#endif
  uint64_t next_ticket; /* zero means no cancellation receipt */
  uint64_t scope;       /* process-unique capability lifetime, not persisted */
  er_mode mode;
  er_log* rec;        /* RECORD sink */
  const er_log* play; /* REPLAY source */
  size_t cursor;      /* next replay event */

  /* HTTP driver state (http.c).  curlm is a CURLM*, created lazily on
   * the first live/record Fetch and never in replay mode. */
  void* curlm;
  er_http_xfer* http_inflight; /* intrusive; teardown walk */
  size_t http_inflight_n;
  er_http_xfer* http_done_head; /* completion FIFO, DONE-read order */
  er_http_xfer* http_done_tail;
  size_t http_parked_n; /* actors awaiting a fetch (incl. replay) */
  bool http_pumping;    /* MT executors: single CURLM owner */

  /* Generalized async waits, timers, and scheduler-scoped shared resources. */
  er_async_wait* async_active_head;
  er_async_wait* async_done_head;
  er_async_wait* async_done_tail;
  size_t async_inflight_n;
  uint64_t earliest_ns; /* lower bound, refreshed on expiry */
  er_resource* shared_res_head;
  er_net_device* net;

  er_mt_executor* mt; /* at most one persistent MT executor */
};

typedef enum {
  ER_MT_GENERAL = 0, /* draws actors from the shared run queue */
  ER_MT_BLOCKING,    /* replaced for the current host call */
  ER_MT_SPARE,       /* retained for the next general-worker replacement */
} er_mt_worker_role;

struct er_mt_worker {
  void (*call)(void*);
  void* context;
  er_mt_executor* ex;
#ifndef ENKI_WASM
  pthread_t thread;
  pthread_cond_t cv;
#endif
  er_mt_worker_role role;
  bool holds_mu; /* this worker currently owns ex->sys->mu */
  er_mt_worker* next;
};

struct er_mt_executor {
  er_scheduler* sys;
  er_actor* root;
  uint32_t workers; /* target number of GENERAL workers */
#ifndef ENKI_WASM
  pthread_cond_t controller_cv; /* run/drive caller; never a pool worker */
#endif
  er_mt_worker* worker_head;
  size_t general_workers;
  size_t busy_workers; /* outside sys->mu in an actor slice or CURLM pump */
  bool entered;        /* a run/drive API call is in progress */
  bool running;        /* workers may execute this generation */
  bool resident;       /* stay available for future host injections */
  bool shutdown;
  er_run_reason reason;
};

/* ── actor.c internals shared with http.c ──────────────────────────────── */

void er_enqueue(er_actor* a);
void er_crash_msg(er_actor* a, const char* msg);
const er_event* er_replay_next(er_scheduler* sys);
uint64_t er_mote(const char* s);
bool er_async_has_ready_locked(const er_scheduler* sys);
bool er_async_next_timeout_ms_locked(const er_scheduler* sys, uint64_t* out_ms);
void er_resource_retain(er_resource* res);
void er_resource_release(er_resource* res);
er_resource_status er_resource_lookup_retain(const er_actor* a, pl_val handle,
                                             const void* kind,
                                             er_resource** out_res);
bool er_resource_is_alive(const er_resource* res);

/* ── The HTTP driver (http.c) ──────────────────────────────────────────── */

/* The Fetch branch of er_service: parse/validate the parked request,
 * then dispatch a transfer (live/record) or park a replay stub.  On
 * validation failure deposits (1 BadUrl) — logged in record mode,
 * consumed from the log in replay mode. */
void er_http_service(er_scheduler* sys, er_actor* a, uint32_t argc,
                     pl_val* args);

/* Nonblocking progress: curl_multi_perform + harvest completions.
 * LIVE deposits eagerly; RECORD only accumulates the done FIFO. */
void er_http_revoke(er_actor* a);
void er_http_pump(er_scheduler* sys);

/* Empty-run-queue hook.  LIVE: wait in curl_multi_poll and deposit
 * everything completed.  RECORD: wait if needed, then deposit exactly
 * ONE completion and append its event.  REPLAY: consume exactly one
 * logged event and deposit it.  Returns true if any actor was made
 * runnable (the caller loops), false if no http work is outstanding. */
bool er_http_idle(er_scheduler* sys);

/* Any transfers inflight, completions undeposited, or actors parked? */
bool er_http_outstanding(const er_scheduler* sys);

/* Wake a thread blocked in curl_multi_poll (thread-safe). */
void er_http_wakeup(er_scheduler* sys);

/* MT executors: single-owner bounded pump with sys->mu dropped around
 * the curl wait.  True = this call pumped (re-check the queue and call
 * again); false = someone else owns it or there is no http work. */
bool er_http_mt_pump(er_scheduler* sys);

/* Abort every transfer and destroy the multi handle (scheduler free).
 * Nothing is deposited and nothing is logged. */
void er_http_teardown(er_scheduler* sys);

/* ── Shrine network I/O device (net_abi.c / net_stream.c) ──────────────── */

/* Returns true if `name` is a Shrine network op handled by net_abi.c.
 * When `*parked_out` is false, `*result_out` holds the immediate PLAN result
 * value built in `a->t`'s heap.  Called WITHOUT sys->mu held. */
bool er_net_is_op(pl_val name);
bool er_net_service(er_scheduler* sys, er_actor* a, pl_val name, uint32_t argc,
                    const pl_val* args, bool* parked_out, pl_val* result_out);
void er_net_teardown(er_scheduler* sys);

#endif
