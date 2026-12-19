#ifndef ER_ACTOR_H
#define ER_ACTOR_H

/*
 * Actor runtime: one er_actor = one pl_thread with a
 * private heap; an actor's whole life is one deep normalization of
 * (fn 0).  The single-OS-thread deterministic executor drives actors in
 * FIFO run-queue order with a fixed fuel quantum and services the
 * coordination effects (op 82 Spawn/Send/SendCaps/Recv/CloseHandle and the
 * current provisional op 83 primops, Fetch/ReadFolder) that pl_thread_run
 * parks as PL_RUN_BLOCKED requests.  Op 83 is a staging area: its PLAN-level
 * primop semantics are not yet settled.
 *
 * HTTP (op 83 Fetch, src/http.c): a libcurl-backed req/res effect.
 * ReadFolder is an op-83 req/res effect that returns filesystem entries;
 * it observes the same file-root jail as ReadFile.
 * The caller parks while the transfer runs on a scheduler-owned multi
 * handle; other actors keep executing, and the run loops block in
 * curl_multi_poll only when the run queue is empty.  The Result value
 * is (0 [status urlBar headersRow bodyBar]) or (1 errCode); see
 * src/http.c for the request/config ABI and the error taxonomy.
 * Caveat: transfers accept all curl content encodings, so the body
 * arrives decoded while Content-Length/Content-Encoding response
 * headers still describe the wire form.
 *
 * Messaging: payloads cross actors only as store-resident
 * values — the sender snapshots at send, the mailbox holds store addresses,
 * the receiver's heap points into the shared immutable store.  PLAN
 * code addresses actors and host resources through opaque handles
 * (PL_TAG_HANDLE).  Spawn and Self return actor handles; Recv mints
 * independent wrappers for transferred caps.  SendCaps transfers ownership
 * of actor-owned resource handles from the sender's scope to the receiver's
 * scope (revoking the sender's wrapper) and clones shared authority handles.
 * Literal 0 remains a legacy alias for the self capability.  Handles are
 * normal values but fail closed on serialization, hashing, and persistence. */

#include "plan/eval.h"
#include "plan/heap.h"
#include "plan/store.h"
#include "plan/value.h"

typedef struct er_actor er_actor;
typedef struct er_scheduler er_scheduler;
typedef struct er_mt_executor er_mt_executor;

typedef enum {
  ER_ACTOR_RUNNABLE = 0, /* in the run queue (or not yet started) */
  ER_ACTOR_BLOCKED,      /* parked on Recv against an empty mailbox */
  ER_ACTOR_HALTED,       /* normalized, or retired on an empty Recv */
  ER_ACTOR_CRASHED, /* uncaught exception or invalid effect; never resumed */
} er_actor_status;

typedef struct er_config {
  /* Worker/deterministic fuel per slice (>= 2); zero uses the default. */
  uint64_t quantum;
  size_t heap_cells;       /* per-actor semispace cells; 0 = default (8192) */
  const char* file_root_c; /* spawned actors' ReadFile/ReadFolder jail */
  /* HTTP driver (op 83 Fetch) */
  long http_max_total_connections;  /* CURLM connection cap; 0 = curl default */
  uint64_t http_connect_default_ms; /* connectMs None default; 0 = 10000 */
  /* MT adopted-root fuel per slice (>= 2).  Zero reads ENKI_ROOT_QUANTUM,
   * then conservatively inherits quantum when the variable is unset. */
  uint64_t root_quantum;
  pl_file_mounts file_mounts; /* shared with spawned actors */
} er_config;

er_scheduler* er_scheduler_new(pl_store* store, er_config cfg);
void er_scheduler_free(er_scheduler* sys);
/* Optional reclamation fence for a stopped executor. Normal run/drive
 * returns at logical completion. Scheduler teardown fences automatically. */
void er_scheduler_wait_cleanup(er_scheduler* sys);

/*
 * Create an actor (unstarted, not in the run queue).  Its thread is
 * exposed so the embedder can build the boot function in the actor's
 * own heap; arm and enqueue with er_actor_start.
 */
er_actor* er_scheduler_actor(er_scheduler* sys);
pl_thread* er_actor_thread(er_actor* a);
/* Mint a wormhole capability in owner's gc2 store. Does not collect; root
 * the result before the next gc2 safe boundary. Shared-store host operations
 * require a mutator scope (see plan/store.h). Both actors must belong to the
 * same scheduler.
 * Host pointers remain stable until scheduler teardown. Capabilities
 * include the creation id and cannot address a reused slot.
 * Each minted handle closes independently; aliases of one handle close
 * together. */
pl_val er_actor_handle(er_actor* owner, er_actor* target);
void er_actor_start(er_actor* a, pl_val fn);

/*
 * Adopt an existing thread (and its heap) as an actor — the reference
 * withNewRts: the embedder's own thread becomes an actor.  Ownership
 * stays with the embedder (er_scheduler_free will not free it), and the
 * scheduler never marks it HALTED: the embedder arms a computation on
 * it (pl_thread_start* family) and runs it with er_scheduler_drive, any
 * number of times.
 */
er_actor* er_scheduler_adopt(er_scheduler* sys, pl_thread* t);

typedef enum {
  ER_DRIVE_DONE,     /* the driven computation completed (pl_thread_result) */
  ER_DRIVE_EXN,      /* it raised; t->exn / t->exn_msg carry the payload */
  ER_DRIVE_DEADLOCK, /* it parked on Recv and nothing can ever wake it */
} er_drive_status;

/* Run the system until the adopted actor's armed computation leaves the
 * runnable set; spawned actors are scheduled and serviced along the way and
 * survive (parked or runnable) across drives.  After ER_DRIVE_EXN or
 * ER_DRIVE_DEADLOCK the current continuation and its run-local profiling zones
 * are discarded; re-arm the adopted thread before driving it again. */
er_drive_status er_scheduler_drive(er_scheduler* sys, er_actor* root);

typedef enum {
  ER_RUN_IDLE,      /* no live actors: every actor halted or crashed */
  ER_RUN_QUIESCENT, /* live actors remain, all receive-blocked */
} er_run_reason;

/* Drive to quiescence. Retired receivers no longer count as blocked. */
er_run_reason er_scheduler_run(er_scheduler* sys);

typedef struct er_mt_config {
  uint32_t workers; /* shared-pool width; 0 = default (hardware or 2) */
} er_mt_config;

/*
 * Optional multithreaded executor.  This runner shares the scheduler/actor
 * objects created by the API above but may run different scheduler-owned
 * actors on different OS threads.  er_mt_executor_drive keeps the adopted
 * root actor on the caller thread while a persistent worker pool runs spawned
 * actors in parallel.  Mailbox operations (including Spawn and Recv) and
 * profiling alone stay on the shared pool.  A potentially blocking host
 * effect temporarily adds a replacement worker.  At the first safe point
 * after the call, the actor can run on any shared worker again.  The
 * returning worker stays available as a spare.  The configured width limits
 * general workers, not the number of concurrent blocking calls.
 *
 * One executor may be attached to a scheduler at a time.  Its threads persist
 * across run/drive calls and are joined by er_mt_executor_free; free the
 * executor before the scheduler.  While it is attached, use its run/drive
 * functions exclusively.  er_mt_executor_drive has the same adopted-root
 * completion and abandonment contract as er_scheduler_drive.  The deterministic
 * er_scheduler_run / er_scheduler_drive paths remain the replay-capable
 * reference executor after the MT executor is freed; record/replay mode is
 * intentionally rejected here because concurrent direct-effect ordering is
 * nondeterministic.
 */
er_mt_executor* er_mt_executor_new(er_scheduler* sys, er_mt_config cfg);
void er_mt_executor_free(er_mt_executor* ex);
er_run_reason er_mt_executor_run(er_mt_executor* ex);
er_drive_status er_mt_executor_drive(er_mt_executor* ex, er_actor* root);

/*
 * Host injection: append a message to an actor's mailbox (waking it if
 * receive-blocked).  In live mode the payload must already be shareable — a
 * nat63 or any value owned by the scheduler's store (e.g. loaded or explicitly
 * snapshotted) — since it enters the actor's heap without copying.  Recorded
 * and replayed injections have a narrower portable encoding: the payload must
 * be a nat63 or a persistently hashed canonical store PIN.  Unhashed PINs and
 * non-PIN store snapshots cannot be recorded or replayed.  Host threads may
 * inject concurrently with an active MT run/drive call. The payload must
 * remain rooted while entering the store's mutator scope; use a registered
 * host root or an outer pl_store_mutator_enter/leave scope covering its
 * creation and this injection. A raw C local is not a GC2 lifetime handle.
 * With the deterministic executor, inject only between run/drive calls.
 */
void er_scheduler_inject(er_scheduler* sys, er_actor* to, pl_val payload);

#ifndef ENKI_WASM
/* Host-driven live session. Run spawned actors across idle periods until
 * free, sleeping on the shared queue between injections. Do not mix with
 * run/drive. Free joins active slices, it does not drain outstanding jobs.
 * Stop producers and finish any required replies before freeing. */
void er_mt_executor_listen(er_mt_executor* ex);
/* Resident only. Host bounds admission. Free joins accepted calls. */
void er_mt_executor_blocking(er_mt_executor*, void (*call)(void*), void*);

/* One passive adopted endpoint per consumer. Never drive it, run its thread,
 * or consume the fd yourself. Watch returns a borrowed pollable fd (-1 on
 * failure). A nonempty mailbox stays readable. Drain with take. Each take
 * keeps its payload rooted until release, the next successful take or
 * unwatch. The host receives immutable data only, no transferred handles.
 * One consumer serializes these calls and stops before scheduler teardown.
 * Unwatch detaches the fd but leaves unread messages queued. */
int er_mailbox_watch(er_actor* endpoint);
bool er_mailbox_take(er_actor* endpoint, pl_val* out);
void er_mailbox_release(er_actor* endpoint);
void er_mailbox_unwatch(er_actor* endpoint);
#endif

/* Live HTTP transfers (op 83 Fetch) registered on this scheduler. */
size_t er_http_inflight_count(const er_scheduler* sys);

/* ── Actor-owned resource scopes & shared capabilities ─────────────────── */

typedef struct er_resource er_resource;
typedef void (*er_resource_close_fn)(void* state);
typedef void (*er_resource_drop_fn)(void* state);

/* Mint an actor-owned resource handle (PL_TAG_HANDLE) attached to `owner`'s
 * scope.  Closed deterministically on CloseHandle, actor halt/crash, or
 * scheduler teardown unless transferred to another actor via SendCaps.
 * `close_fn` runs at most once; `drop_fn` frees `state` after all handle
 * wrappers and scope references are released (may run from GC2 finalization
 * on any thread and must not touch PLAN or the scheduler). */
pl_val er_resource_new_owned(er_actor* owner, const void* kind, void* state,
                             er_resource_close_fn close_fn,
                             er_resource_drop_fn drop_fn);

/* Mint a scheduler-scoped shared capability handle (e.g. network authority).
 * Not closed when a single actor exits; SendCaps clones a fresh independent
 * wrapper for the receiver without revoking the sender.  Closed on explicit
 * er_resource_revoke or er_scheduler_free. */
pl_val er_resource_new_shared(er_scheduler* sys, pl_thread* t, const void* kind,
                              void* state, er_resource_close_fn close_fn,
                              er_resource_drop_fn drop_fn);

typedef enum {
  ER_RES_OK = 0,
  ER_RES_ERR_NOT_HANDLE, /* not a resource handle or wrong kind */
  ER_RES_ERR_STALE,      /* handle from another scheduler lifetime */
  ER_RES_ERR_REVOKED,    /* transferred/closed wrapper or admin-revoked */
  ER_RES_ERR_CLOSED,     /* underlying resource closed */
} er_resource_status;

/* Unwrap a live, unrevoked, unclosed resource handle of `kind` belonging to
 * `a`'s scheduler scope; returns NULL if wrong kind, wrong scope, revoked,
 * or closed. */
void* er_resource_get(const er_actor* a, pl_val handle, const void* kind);

/* Typed lookup distinguishing stale cross-scheduler handles, revoked handles,
 * closed resources, and wrong-kind / non-handle values. */
er_resource_status er_resource_lookup(const er_actor* a, pl_val handle,
                                      const void* kind, void** out_state);

/* True when `handle` is a resource handle of `kind` in `a`'s scheduler scope
 * whose underlying resource is closed or whose wrapper was revoked. */
bool er_resource_is_closed(const er_actor* a, pl_val handle, const void* kind);

/* Close an owned resource (or revoke a shared wrapper) on behalf of `a`.
 * Returns true if `handle` matched a resource in `a`'s scheduler scope. */
bool er_resource_close_handle(er_actor* a, pl_val handle);

/* Administrative revocation: immediately closes the underlying resource across
 * all holders, detaches it from its owning/shared scope, and wakes any async
 * waits bound to it.  Returns true if `handle` matched a resource in `sys`. */
bool er_resource_revoke(er_scheduler* sys, pl_val handle);

/* ── Generalized non-binding async waits & completion queue ────────────── */

typedef struct er_async_wait er_async_wait;
typedef pl_val (*er_async_build_fn)(pl_thread* t, void* ctx, bool* is_exn);
typedef void (*er_async_drop_fn)(void* ctx);
typedef void (*er_async_cancel_fn)(void* ctx);

typedef struct er_async_park_opts {
  er_async_cancel_fn cancel;
  void* cancel_ctx;
  er_async_build_fn on_cancel;
  er_async_drop_fn drop_cancel;
  void* cancel_result_ctx;
  bool has_deadline;
  uint64_t deadline_ns;
  er_async_build_fn on_timeout;
  er_async_drop_fn drop_timeout;
  void* timeout_ctx;
} er_async_park_opts;

/* Park a PL_RUN_BLOCKED actor on an external async operation or timer.
 * Returns a wait token (scheduler holds 1 ref; call er_async_wait_retain
 * before handing it to an external thread).  Must be called from a scheduler
 * service handler. */
er_async_wait* er_async_park(er_scheduler* sys, er_actor* a,
                             er_async_cancel_fn cancel, void* cancel_ctx);

/* Atomically park `a` with deadline and live-cancellation callbacks configured
 * in one scheduler lock acquisition.  Returns a wait token with an extra caller
 * reference already retained (caller MUST call er_async_wait_release when done
 * with its reference). */
er_async_wait* er_async_park_opts_start(er_scheduler* sys, er_actor* a,
                                        const er_async_park_opts* opts);

/* Cancel a live actor's currently parked async wait, racing atomically against
 * er_async_complete.  If cancellation wins, invokes the wait's cancel callback
 * outside the scheduler mutex and resumes the actor with `on_cancel` (or 0 if
 * unset).  Returns true iff cancellation won before commitment. */
bool er_async_cancel_actor(er_scheduler* sys, er_actor* target);

/* Attach a monotonic-nanosecond deadline to an active async wait.  If the
 * deadline fires before er_async_complete, the wait completes with on_timeout
 * and invokes the wait's cancel callback outside the scheduler lock. */
void er_async_set_deadline(er_async_wait* wait, uint64_t deadline_ns,
                           er_async_build_fn on_timeout,
                           er_async_drop_fn drop_timeout, void* timeout_ctx);

/* Bind an active async wait to a resource/authority handle so administrative
 * revocation (er_resource_revoke) wakes the wait immediately with on_revoke.
 * Returns false if the handle is invalid, closed, or revoked. */
bool er_async_bind_resource(er_async_wait* wait, const er_actor* a,
                            pl_val resource_handle, er_async_build_fn on_revoke,
                            er_async_drop_fn drop_revoke, void* revoke_ctx);

void er_async_wait_retain(er_async_wait* wait);
void er_async_wait_release(er_async_wait* wait);

/* Thread-safe completion entry point (callable from any OS thread without a
 * store mutator scope or PLAN heap access).  Returns true if this call won
 * the race and took ownership of result_ctx; returns false if the wait already
 * completed, timed out, or was canceled (caller remains responsible for
 * result_ctx). */
bool er_async_complete(er_async_wait* wait, er_async_build_fn build,
                       er_async_drop_fn drop_result, void* result_ctx);

/* Active/pending async waits registered on this scheduler. */
size_t er_async_inflight_count(const er_scheduler* sys);

er_actor_status er_actor_state(const er_actor* a);
uint64_t er_actor_id(const er_actor* a);
/* Cold host lookup by monotonic creation id. NULL if unknown. A returned
 * record remains stable until scheduler teardown. Looking up a recycled
 * child materializes its halted zero result and retains that record. */
er_actor* er_scheduler_actor_by_id(er_scheduler* sys, uint64_t id);
/* Normal-form result of a HALTED actor, zero for a cancelled actor.
 * A closed scope makes parked receivers appear halted before reclamation. */
pl_val er_actor_result(er_actor* a);

/*
 * ── Event log & replay ─────────────────────────────────────────────────────
 *
 * The log records exactly the external inputs: every direct (unix)
 * effect's result as (actor, op name, args hash, result-nat bytes), every
 * ReadFolder result, every host injection, and every HTTP fetch result, in
 * occurrence order.  Internal events — actor messages, yields, scheduling —
 * are reproducible and never logged.
 *
 * HTTP fetches are the one source of completion-order nondeterminism,
 * so recording constrains when they resume: a completion deposits only
 * when the run queue is empty, exactly one per empty-queue point, with
 * its event appended immediately before the deposit (validation
 * failures deposit at their service point instead).  Replay reaches
 * the same empty-queue points in the same order and consumes one event
 * per point — no curl handle is ever created and the network is never
 * touched; validation is not re-run.
 *
 * Recording: attach with er_scheduler_record before running; direct
 * effects execute live and their results are appended.
 *
 * Replay: attach with er_scheduler_replay (same QUANTUM, same program,
 * same store contents, same embedder script); direct effects
 * perform no syscalls — the logged result is substituted after the
 * (actor, op, args-hash) of the site is verified against the log, and
 * er_scheduler_inject verifies injections likewise.  Injection events encode
 * a nat63 by value or a persistently hashed canonical store PIN by hash;
 * arbitrary store snapshots accepted in live mode are not record/replay
 * payloads.  Any mismatch is a divergence and aborts.  Replay reproduces
 * state, not side effects: Output/Print/Warn write nothing.
 *
 * Limitation: a direct effect that raises a host error (bad handle,
 * failed socket) crashes its actor before a record is appended, so a
 * recorded run replays only up to such a crash.
 */

typedef struct er_log er_log;

er_log* er_log_new(void);
void er_log_free(er_log* log);
size_t er_log_events(const er_log* log);

/* Binary round trip (format: header { magic, version, quantum } then
 * length-prefixed records).  NULL / false on IO or format errors. */
bool er_log_write_file(const er_log* log, const char* path);
er_log* er_log_read_file(const char* path);

/* Record into `log` (its quantum header is taken from this system). */
void er_scheduler_record(er_scheduler* sys, er_log* log);
/* Substitute results from `log`; asserts the quantum matches. */
void er_scheduler_replay(er_scheduler* sys, const er_log* log);
/* Replay cursor (events consumed so far); equals er_log_events when a
 * replayed run consumed the whole recording. */
size_t er_scheduler_log_cursor(const er_scheduler* sys);

#endif
