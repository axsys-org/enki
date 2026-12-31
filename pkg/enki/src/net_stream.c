#include "net_internal.h"

#include <stdlib.h>
#include <string.h>
#ifndef ENKI_WASM
#include <pthread.h>
#endif

#include "axsys/assume.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "plan/build.h"
#include "plan/nat.h"

/* ── Resource type tags ────────────────────────────────────────────────── */

static const char er_read_stream_kind;
static const char er_write_stream_kind;

/* ── Bounded circular byte ring ────────────────────────────────────────── */

typedef struct er_byte_ring {
  uint8_t* buf;
  size_t cap;
  size_t head;
  size_t len;
} er_byte_ring;

static void er_ring_init(er_byte_ring* r, size_t cap) {
  r->buf = NULL;
  r->cap = cap > 0 ? cap : ER_NET_DEFAULT_MAX_READ;
  r->head = 0;
  r->len = 0;
}

static void er_ring_ensure(er_byte_ring* r) {
  if (r->buf == NULL) {
    r->buf = malloc(r->cap);
    ax_assume(r->buf != NULL, "oom");
  }
}

static size_t er_ring_avail(const er_byte_ring* r) {
  return r->cap - r->len;
}

static void er_ring_push_raw(er_byte_ring* r, const uint8_t* src, size_t n) {
  if (n == 0)
    return;
  er_ring_ensure(r);
  ax_assume(n <= r->cap - r->len, "er_ring_push_raw: overflow");
  size_t tail = (r->head + r->len) % r->cap;
  size_t first = r->cap - tail;
  if (first > n)
    first = n;
  memcpy(r->buf + tail, src, first);
  if (n > first)
    memcpy(r->buf, src + first, n - first);
  r->len += n;
}

static void er_ring_peek_raw(const er_byte_ring* r, uint8_t* dst, size_t n) {
  if (n == 0)
    return;
  ax_assume(n <= r->len, "er_ring_peek_raw: underflow");
  size_t first = r->cap - r->head;
  if (first > n)
    first = n;
  memcpy(dst, r->buf + r->head, first);
  if (n > first)
    memcpy(dst + first, r->buf, n - first);
}

static void er_ring_consume_raw(er_byte_ring* r, size_t n) {
  if (n == 0)
    return;
  ax_assume(n <= r->len, "er_ring_consume_raw: underflow");
  r->head = (r->head + n) % r->cap;
  r->len -= n;
  if (r->len == 0)
    r->head = 0;
}

static size_t er_ring_discard_all(er_byte_ring* r) {
  size_t dropped = r->len;
  r->head = 0;
  r->len = 0;
  return dropped;
}

static void er_ring_free(er_byte_ring* r) {
  free(r->buf);
  r->buf = NULL;
  r->head = 0;
  r->len = 0;
}

/* ── Stream state machines (§4 & §9) ───────────────────────────────────── */

typedef enum {
  ER_RS_OPEN = 0,
  ER_RS_EOF,
  ER_RS_STOPPED,
  ER_RS_RESET,
  ER_RS_ERROR,
} er_read_state;

typedef enum {
  ER_WS_OPEN = 0,
  ER_WS_FINISHING,
  ER_WS_FINISHED,
  ER_WS_ABORTED,
  ER_WS_RESET,
  ER_WS_ERROR,
} er_write_state;

typedef struct er_stream_wait_ctx {
  er_stream_core* core;
  er_async_wait* wait;
  uint32_t max_bytes; /* read waiter */
  uint8_t* pw_buf;    /* write waiter: pending bytes */
  size_t pw_len;      /* write waiter: length of pw_buf (quota-reserved) */
} er_stream_wait_ctx;

struct er_stream_core {
#ifndef ENKI_WASM
  pthread_mutex_t mu;
#endif
  er_net_device* dev; /* retained */
  uint32_t refs;      /* atomic */

  er_byte_ring rx;
  er_byte_ring tx;

  er_read_state read_state;
  er_write_state write_state;

  bool rx_peer_eof;
  er_net_error_kind rx_pending_err;
  bool rx_has_peer_code;
  uint64_t rx_peer_code;

  er_net_error_kind tx_err;
  bool tx_has_peer_code;
  uint64_t tx_peer_code;

  bool has_fixed_rx;
  uint64_t rx_remaining;
  bool has_fixed_tx;
  uint64_t tx_remaining;

  bool allow_reset_code;
  bool coupled_abort;
  bool defer_finish;

  uint32_t rx_step_limit; /* 0 = unlimited */
  uint32_t tx_step_limit; /* 0 = unlimited */

  bool rx_aborted;
  bool tx_aborted;

  er_stream_wait_ctx* read_waiter;
  er_stream_wait_ctx* write_waiter;
  er_stream_wait_ctx* finish_waiter;

  const er_stream_backend_ops* ops;
  void* backend_ctx;
};

static void er_stream_lock(er_stream_core* core) {
#ifndef ENKI_WASM
  pthread_mutex_lock(&core->mu);
#else
  AX_UNUSED(core);
#endif
}

static void er_stream_unlock(er_stream_core* core) {
#ifndef ENKI_WASM
  pthread_mutex_unlock(&core->mu);
#else
  AX_UNUSED(core);
#endif
}

static void er_stream_lock_pair(er_stream_core* a, er_stream_core* b) {
  if (a == b) {
    er_stream_lock(a);
  } else if ((uintptr_t)a < (uintptr_t)b) {
    er_stream_lock(a);
    er_stream_lock(b);
  } else {
    er_stream_lock(b);
    er_stream_lock(a);
  }
}

static void er_stream_unlock_pair(er_stream_core* a, er_stream_core* b) {
  if (a == b) {
    er_stream_unlock(a);
  } else if ((uintptr_t)a < (uintptr_t)b) {
    er_stream_unlock(b);
    er_stream_unlock(a);
  } else {
    er_stream_unlock(a);
    er_stream_unlock(b);
  }
}

/* ── Async payload builders ────────────────────────────────────────────── */

typedef struct er_read_data_payload {
  size_t len;
  uint8_t data[];
} er_read_data_payload;

static er_read_data_payload* er_read_data_payload_new(size_t len) {
  er_read_data_payload* p = malloc(sizeof(*p) + len);
  ax_assume(p != NULL, "oom");
  p->len = len;
  return p;
}

static pl_val er_mk_read_data(pl_thread* t, const uint8_t* data, size_t len) {
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"data", 4));
  pl_vpush(t, er_net_mk_bar(t, data, len));
  pl_gc_reserve(t, PL_APP_CELLS(2) + PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val tagged = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  pl_val ok = pl_mk_app_from(t, 0, 1, &tagged);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return ok;
}

static pl_val er_mk_read_eof(pl_thread* t) {
  pl_val eof = pl_nat_from_bytes(t, (const uint8_t*)"eof", 3);
  return er_net_mk_ok(t, eof);
}

static pl_val er_stream_build_read_data(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  const er_read_data_payload* p = ctx;
  return er_mk_read_data(t, p->data, p->len);
}

static pl_val er_stream_build_read_eof(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(ctx);
  *is_exn = false;
  return er_mk_read_eof(t);
}

static pl_val er_stream_build_write_u32(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  uint32_t n = (uint32_t)(uintptr_t)ctx;
  pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val nv = pl_mk_nat_u64(t, n);
  pl_val ok = pl_mk_app_from(t, 0, 1, &nv);
  PL_GC_ALLOW(t);
  return ok;
}

static void er_wait_ctx_free_pw_locked(er_stream_core* core,
                                       er_stream_wait_ctx* wctx) {
  if (wctx->pw_buf != NULL) {
    free(wctx->pw_buf);
    wctx->pw_buf = NULL;
  }
  if (wctx->pw_len > 0) {
    er_net_quota_release(core->dev, wctx->pw_len);
    wctx->pw_len = 0;
  }
}

static void er_wait_ctx_destroy(er_stream_wait_ctx* wctx) {
  if (wctx == NULL)
    return;
  er_stream_core* core = wctx->core;
  er_async_wait* wait = wctx->wait;
  free(wctx->pw_buf);
  free(wctx);
  if (wait != NULL)
    er_async_wait_release(wait);
  if (core != NULL)
    er_stream_core_release(core);
}

/* ── Wait cancellation callbacks (always run OUTSIDE sys->mu) ──────────── */

static void er_stream_cancel_read(void* ctx) {
  er_stream_wait_ctx* wctx = ctx;
  er_stream_core* core = wctx->core;
  er_stream_lock(core);
  if (core->read_waiter == wctx)
    core->read_waiter = NULL;
  er_stream_unlock(core);
  er_wait_ctx_destroy(wctx);
}

static void er_stream_cancel_write(void* ctx) {
  er_stream_wait_ctx* wctx = ctx;
  er_stream_core* core = wctx->core;
  er_stream_lock(core);
  if (core->write_waiter == wctx)
    core->write_waiter = NULL;
  er_wait_ctx_free_pw_locked(core, wctx);
  er_stream_unlock(core);
  er_wait_ctx_destroy(wctx);
}

static void er_stream_cancel_finish(void* ctx) {
  er_stream_wait_ctx* wctx = ctx;
  er_stream_core* core = wctx->core;
  er_stream_lock(core);
  if (core->finish_waiter == wctx) {
    core->finish_waiter = NULL;
    if (core->write_state == ER_WS_FINISHING)
      core->write_state = ER_WS_OPEN;
  }
  er_stream_unlock(core);
  er_wait_ctx_destroy(wctx);
}

/* ── Core wake helpers (called with core->mu held) ─────────────────────── */

/* Try to complete a parked read waiter atomically (A17): only consume RX bytes
 * or transition terminal state if er_async_complete wins the race. */
static er_stream_wait_ctx* er_stream_try_wake_read_locked(er_stream_core* core,
                                                          bool* consumed_out) {
  *consumed_out = false;
  er_stream_wait_ctx* wctx = core->read_waiter;
  if (wctx == NULL)
    return NULL;

  if (core->read_state == ER_RS_STOPPED) {
    core->read_waiter = NULL;
    if (er_async_complete(wctx->wait, er_net_async_build_closed, NULL, NULL))
      return wctx;
    return NULL;
  }

  if (core->rx.len > 0) {
    size_t n = core->rx.len;
    if (n > wctx->max_bytes)
      n = wctx->max_bytes;
    if (core->rx_step_limit > 0 && n > core->rx_step_limit)
      n = core->rx_step_limit;
    er_read_data_payload* p = er_read_data_payload_new(n);
    er_ring_peek_raw(&core->rx, p->data, n);
    bool won = er_async_complete(wctx->wait, er_stream_build_read_data,
                                 er_net_async_drop_free, p);
    core->read_waiter = NULL;
    if (won) {
      er_ring_consume_raw(&core->rx, n);
      er_net_quota_release(core->dev, n);
      if (core->has_fixed_rx) {
        if (n >= core->rx_remaining)
          core->rx_remaining = 0;
        else
          core->rx_remaining -= n;
      }
      *consumed_out = true;
      return wctx;
    }
    free(p);
    return NULL;
  }

  /* RX ring is empty: check pending error, then peer EOF. */
  if (core->rx_pending_err != ER_NET_ERR_NONE) {
    er_net_err_payload* p = er_net_err_payload_new(
        core->rx_pending_err, NULL, core->rx_has_peer_code, core->rx_peer_code);
    bool won = er_async_complete(wctx->wait, er_net_async_build_err_payload,
                                 er_net_async_drop_free, p);
    core->read_waiter = NULL;
    if (won) {
      core->read_state = core->rx_pending_err == ER_NET_ERR_PEER_RESET
                             ? ER_RS_RESET
                             : ER_RS_ERROR;
      return wctx;
    }
    free(p);
    return NULL;
  }

  if (core->rx_peer_eof) {
    if (core->has_fixed_rx && core->rx_remaining > 0) {
      er_net_err_payload* p = er_net_err_payload_new(
          ER_NET_ERR_TRUNCATED, "unexpected EOF before content length", false,
          0);
      bool won = er_async_complete(wctx->wait, er_net_async_build_err_payload,
                                   er_net_async_drop_free, p);
      core->read_waiter = NULL;
      if (won) {
        core->read_state = ER_RS_ERROR;
        core->rx_pending_err = ER_NET_ERR_TRUNCATED;
        return wctx;
      }
      free(p);
      return NULL;
    }
    bool won =
        er_async_complete(wctx->wait, er_stream_build_read_eof, NULL, NULL);
    core->read_waiter = NULL;
    if (won) {
      core->read_state = ER_RS_EOF;
      return wctx;
    }
    return NULL;
  }

  return NULL;
}

/* Try to complete a parked write waiter atomically (A17): only push into TX
 * ring if er_async_complete wins the race. */
static er_stream_wait_ctx* er_stream_try_wake_write_locked(er_stream_core* core,
                                                           bool* wrote_out) {
  *wrote_out = false;
  er_stream_wait_ctx* wctx = core->write_waiter;
  if (wctx == NULL)
    return NULL;

  if (core->write_state == ER_WS_ABORTED ||
      core->write_state == ER_WS_FINISHED) {
    core->write_waiter = NULL;
    er_wait_ctx_free_pw_locked(core, wctx);
    if (er_async_complete(wctx->wait, er_net_async_build_closed, NULL, NULL))
      return wctx;
    return NULL;
  }

  if (core->write_state == ER_WS_RESET || core->write_state == ER_WS_ERROR) {
    er_net_err_payload* p = er_net_err_payload_new(
        core->tx_err, NULL, core->tx_has_peer_code, core->tx_peer_code);
    core->write_waiter = NULL;
    er_wait_ctx_free_pw_locked(core, wctx);
    if (er_async_complete(wctx->wait, er_net_async_build_err_payload,
                          er_net_async_drop_free, p))
      return wctx;
    free(p);
    return NULL;
  }

  size_t avail = er_ring_avail(&core->tx);
  if (avail == 0)
    return NULL;
  size_t n = wctx->pw_len;
  if (n > avail)
    n = avail;
  if (core->tx_step_limit > 0 && n > core->tx_step_limit)
    n = core->tx_step_limit;
  if (n == 0)
    return NULL;

  bool won = er_async_complete(wctx->wait, er_stream_build_write_u32, NULL,
                               (void*)(uintptr_t)(uint32_t)n);
  core->write_waiter = NULL;
  if (won) {
    /* pw_len bytes were already reserved in dev->buffered_bytes when parked;
     * move `n` of them into tx ring and release the unused remainder. */
    er_ring_push_raw(&core->tx, wctx->pw_buf, n);
    size_t unused = wctx->pw_len - n;
    free(wctx->pw_buf);
    wctx->pw_buf = NULL;
    wctx->pw_len = 0;
    if (unused > 0)
      er_net_quota_release(core->dev, unused);
    if (core->has_fixed_tx) {
      ax_assume(core->tx_remaining >= n, "fixed tx underflow");
      core->tx_remaining -= n;
    }
    *wrote_out = true;
    return wctx;
  }
  /* Cancelled before commitment: release all pending bytes immediately. */
  er_wait_ctx_free_pw_locked(core, wctx);
  return NULL;
}

static er_stream_wait_ctx*
er_stream_try_wake_finish_locked(er_stream_core* core, bool force_complete,
                                 bool* finished_out) {
  *finished_out = false;
  er_stream_wait_ctx* wctx = core->finish_waiter;
  if (wctx == NULL)
    return NULL;

  if (core->write_state == ER_WS_ABORTED) {
    core->finish_waiter = NULL;
    if (er_async_complete(wctx->wait, er_net_async_build_closed, NULL, NULL))
      return wctx;
    return NULL;
  }
  if (core->write_state == ER_WS_RESET || core->write_state == ER_WS_ERROR) {
    er_net_err_payload* p = er_net_err_payload_new(
        core->tx_err, NULL, core->tx_has_peer_code, core->tx_peer_code);
    core->finish_waiter = NULL;
    if (er_async_complete(wctx->wait, er_net_async_build_err_payload,
                          er_net_async_drop_free, p))
      return wctx;
    free(p);
    return NULL;
  }
  if (core->write_state != ER_WS_FINISHING)
    return NULL;
  if (!force_complete && (core->defer_finish || core->tx.len > 0))
    return NULL;

  bool won =
      er_async_complete(wctx->wait, er_net_async_build_unit_ok, NULL, NULL);
  core->finish_waiter = NULL;
  if (won) {
    core->write_state = ER_WS_FINISHED;
    *finished_out = true;
    return wctx;
  }
  core->write_state = ER_WS_OPEN;
  return NULL;
}

/* ── Core lifecycle & handle minting ───────────────────────────────────── */

er_stream_core* er_stream_core_new(er_scheduler* sys,
                                   const er_stream_spec* spec) {
  ax_assume(sys != NULL, "er_stream_core_new: scheduler required");
  er_stream_core* core = calloc(1, sizeof(*core));
  ax_assume(core != NULL, "oom");
#ifndef ENKI_WASM
  ax_assume(pthread_mutex_init(&core->mu, NULL) == 0, "pthread_mutex_init");
#endif
  core->dev = er_net_device_get(sys);
  er_net_device_retain(core->dev);
  __atomic_store_n(&core->refs, 1u, __ATOMIC_RELAXED);

  uint32_t rx_cap =
      spec != NULL && spec->rx_cap > 0 ? spec->rx_cap : core->dev->cfg.max_read;
  uint32_t tx_cap = spec != NULL && spec->tx_cap > 0 ? spec->tx_cap
                                                     : core->dev->cfg.max_write;
  er_ring_init(&core->rx, rx_cap);
  er_ring_init(&core->tx, tx_cap);

  if (spec != NULL) {
    core->has_fixed_rx = spec->has_fixed_rx;
    core->rx_remaining = spec->fixed_rx_len;
    core->has_fixed_tx = spec->has_fixed_tx;
    core->tx_remaining = spec->fixed_tx_len;
    core->allow_reset_code = spec->allow_reset_code;
    core->coupled_abort = spec->coupled_abort;
    core->defer_finish = spec->defer_finish;
    core->ops = spec->ops;
    core->backend_ctx = spec->backend_ctx;
  }
  return core;
}

void er_stream_core_retain(er_stream_core* core) {
  ax_assume(core != NULL, "er_stream_core_retain: NULL");
  __atomic_add_fetch(&core->refs, 1u, __ATOMIC_RELAXED);
}

static bool er_stream_core_try_retain(er_stream_core* core) {
  uint32_t cur = __atomic_load_n(&core->refs, __ATOMIC_RELAXED);
  for (;;) {
    if (cur == 0)
      return false;
    if (__atomic_compare_exchange_n(&core->refs, &cur, cur + 1u, true,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return true;
  }
}

void er_stream_core_release(er_stream_core* core) {
  if (core == NULL)
    return;
  if (__atomic_sub_fetch(&core->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    size_t rx_drop = er_ring_discard_all(&core->rx);
    size_t tx_drop = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, rx_drop + tx_drop);
    er_ring_free(&core->rx);
    er_ring_free(&core->tx);
    if (core->ops != NULL && core->ops->drop != NULL)
      core->ops->drop(core->backend_ctx);
    er_net_device_release(core->dev);
#ifndef ENKI_WASM
    pthread_mutex_destroy(&core->mu);
#endif
    free(core);
  }
}

static void er_stream_stop_internal(er_stream_core* core, bool is_abort,
                                    bool has_code, uint32_t code) {
  er_stream_wait_ctx* wake_read = NULL;
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  bool notify_stop = false;
  bool notify_abort = false;

  er_stream_lock(core);
  if (core->read_state == ER_RS_OPEN) {
    size_t dropped = er_ring_discard_all(&core->rx);
    er_net_quota_release(core->dev, dropped);
    core->read_state = ER_RS_STOPPED;
    if (is_abort)
      core->rx_aborted = true;
    bool dummy = false;
    wake_read = er_stream_try_wake_read_locked(core, &dummy);
    notify_stop = !is_abort;
    notify_abort = is_abort;
  } else if (is_abort && !core->rx_aborted) {
    core->rx_aborted = true;
    notify_abort = true;
  }
  if (is_abort && core->coupled_abort &&
      (core->write_state == ER_WS_OPEN ||
       core->write_state == ER_WS_FINISHING)) {
    size_t dropped = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, dropped);
    core->write_state = ER_WS_ABORTED;
    core->tx_aborted = true;
    bool dummy = false;
    wake_write = er_stream_try_wake_write_locked(core, &dummy);
    wake_finish = er_stream_try_wake_finish_locked(core, false, &dummy);
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  er_wait_ctx_destroy(wake_read);
  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
  if (notify_stop && ops != NULL && ops->on_stop != NULL)
    ops->on_stop(bctx, core);
  if (notify_abort && ops != NULL && ops->on_abort != NULL)
    ops->on_abort(bctx, core, false, has_code, code);
}

static void er_stream_abort_write_internal(er_stream_core* core, bool has_code,
                                           uint32_t code) {
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  er_stream_wait_ctx* wake_read = NULL;
  bool notify_abort = false;

  er_stream_lock(core);
  if (core->write_state == ER_WS_OPEN || core->write_state == ER_WS_FINISHING) {
    size_t dropped = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, dropped);
    core->write_state = ER_WS_ABORTED;
    core->tx_aborted = true;
    bool dummy = false;
    wake_write = er_stream_try_wake_write_locked(core, &dummy);
    wake_finish = er_stream_try_wake_finish_locked(core, false, &dummy);
    notify_abort = true;
  }
  if (core->coupled_abort && core->read_state == ER_RS_OPEN) {
    size_t dropped = er_ring_discard_all(&core->rx);
    er_net_quota_release(core->dev, dropped);
    core->read_state = ER_RS_STOPPED;
    core->rx_aborted = true;
    bool dummy = false;
    wake_read = er_stream_try_wake_read_locked(core, &dummy);
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
  er_wait_ctx_destroy(wake_read);
  if (notify_abort && ops != NULL && ops->on_abort != NULL)
    ops->on_abort(bctx, core, true, has_code, code);
}

static void er_read_res_close(void* state) {
  er_stream_stop_internal((er_stream_core*)state, false, false, 0);
}

static void er_write_res_close(void* state) {
  er_stream_abort_write_internal((er_stream_core*)state, false, 0);
}

static void er_stream_res_drop(void* state) {
  er_stream_core_release((er_stream_core*)state);
}

pl_val er_stream_mint_read(er_actor* owner, er_stream_core* core) {
  er_stream_core_retain(core);
  return er_resource_new_owned(owner, &er_read_stream_kind, core,
                               er_read_res_close, er_stream_res_drop);
}

pl_val er_stream_mint_write(er_actor* owner, er_stream_core* core) {
  er_stream_core_retain(core);
  return er_resource_new_owned(owner, &er_write_stream_kind, core,
                               er_write_res_close, er_stream_res_drop);
}

er_stream_duplex er_stream_mint_duplex(er_actor* owner, er_stream_core* core) {
  pl_thread* t = er_actor_thread(owner);
  size_t base = t->vsp;
  pl_val rx = er_stream_mint_read(owner, core);
  pl_vpush(t, rx);
  pl_val tx = er_stream_mint_write(owner, core);
  rx = t->vstack[base];
  t->vsp = base;
  return (er_stream_duplex){.rx = rx, .tx = tx};
}

/* ── NetStream* service handlers (§4) ──────────────────────────────────── */

static bool er_svc_stream_read(er_scheduler* sys, er_actor* a,
                               const pl_val* args, bool* parked_out,
                               pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_read_stream_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  uint32_t max_bytes = 0;
  if (!er_net_parse_pos32(args[1], &max_bytes)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "max-bytes must be positive u32", false, 0);
    return true;
  }

  bool has_deadline = false;
  uint64_t deadline_ns = 0;
  if (!er_net_parse_wait_opts(args[2], &has_deadline, &deadline_ns)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  er_stream_core* core = state;
  if (max_bytes > core->dev->cfg.max_read) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "max-bytes exceeds device max-read", false, 0);
    return true;
  }

  uint8_t stack_buf[512];
  uint8_t* read_buf = NULL;
  size_t read_len = 0;
  bool got_data = false;
  bool got_eof = false;
  er_net_error_kind err_kind = ER_NET_ERR_NONE;
  const char* err_detail = NULL;
  bool err_has_code = false;
  uint64_t err_code = 0;

  er_stream_lock(core);
  if (core->read_waiter != NULL) {
    err_kind = ER_NET_ERR_BUSY;
    err_detail = "read already pending";
  } else if (core->read_state == ER_RS_STOPPED) {
    err_kind = ER_NET_ERR_CLOSED;
    err_detail = "stream stopped";
  } else if (core->read_state == ER_RS_EOF) {
    got_eof = true;
  } else if (core->read_state == ER_RS_RESET ||
             core->read_state == ER_RS_ERROR) {
    err_kind = core->rx_pending_err != ER_NET_ERR_NONE ? core->rx_pending_err
                                                       : ER_NET_ERR_CLOSED;
    err_has_code = core->rx_has_peer_code;
    err_code = core->rx_peer_code;
  } else if (core->rx.len > 0) {
    size_t n = core->rx.len;
    if (n > max_bytes)
      n = max_bytes;
    if (core->rx_step_limit > 0 && n > core->rx_step_limit)
      n = core->rx_step_limit;
    read_buf = n <= sizeof(stack_buf) ? stack_buf : malloc(n);
    ax_assume(read_buf != NULL, "oom");
    er_ring_peek_raw(&core->rx, read_buf, n);
    er_ring_consume_raw(&core->rx, n);
    er_net_quota_release(core->dev, n);
    if (core->has_fixed_rx) {
      if (n >= core->rx_remaining)
        core->rx_remaining = 0;
      else
        core->rx_remaining -= n;
    }
    read_len = n;
    got_data = true;
  } else if (core->rx_pending_err != ER_NET_ERR_NONE) {
    core->read_state = core->rx_pending_err == ER_NET_ERR_PEER_RESET
                           ? ER_RS_RESET
                           : ER_RS_ERROR;
    err_kind = core->rx_pending_err;
    err_has_code = core->rx_has_peer_code;
    err_code = core->rx_peer_code;
  } else if (core->rx_peer_eof) {
    if (core->has_fixed_rx && core->rx_remaining > 0) {
      core->read_state = ER_RS_ERROR;
      core->rx_pending_err = ER_NET_ERR_TRUNCATED;
      err_kind = ER_NET_ERR_TRUNCATED;
      err_detail = "unexpected EOF before content length";
    } else {
      core->read_state = ER_RS_EOF;
      got_eof = true;
    }
  } else if (has_deadline && ax_monotonic_ns() >= deadline_ns) {
    err_kind = ER_NET_ERR_DEADLINE;
    err_detail = "wait deadline exceeded";
  } else {
    er_stream_wait_ctx* wctx = calloc(1, sizeof(*wctx));
    ax_assume(wctx != NULL, "oom");
    er_stream_core_retain(core);
    wctx->core = core;
    wctx->max_bytes = max_bytes;
    er_async_park_opts opts = {
        .cancel = er_stream_cancel_read,
        .cancel_ctx = wctx,
        .on_cancel = er_net_async_build_cancelled,
        .has_deadline = has_deadline,
        .deadline_ns = deadline_ns,
        .on_timeout = er_net_async_build_deadline,
    };
    wctx->wait = er_async_park_opts_start(sys, a, &opts);
    core->read_waiter = wctx;
    *parked_out = true;
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  if (*parked_out)
    return true;
  if (got_data) {
    if (ops != NULL && ops->on_rx_consumed != NULL)
      ops->on_rx_consumed(bctx, core);
    *result_out = er_mk_read_data(t, read_buf, read_len);
    if (read_buf != stack_buf)
      free(read_buf);
    return true;
  }
  if (got_eof) {
    *result_out = er_mk_read_eof(t);
    return true;
  }
  *result_out = er_net_mk_err(t, err_kind, err_detail, err_has_code, err_code);
  return true;
}

static bool er_svc_stream_write(er_scheduler* sys, er_actor* a,
                                const pl_val* args, bool* parked_out,
                                pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_write_stream_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  size_t input_len = 0;
  if (!er_net_bar_len(args[1], &input_len)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "write data must be a byte bar", false, 0);
    return true;
  }

  bool has_deadline = false;
  uint64_t deadline_ns = 0;
  if (!er_net_parse_wait_opts(args[2], &has_deadline, &deadline_ns)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  er_stream_core* core = state;
  size_t capped_len = input_len;
  if (capped_len > core->dev->cfg.max_write)
    capped_len = core->dev->cfg.max_write;

  /* Copy up to `capped_len` bytes before acquiring core->mu so we never touch
   * PLAN heap data under the stream lock. */
  uint8_t stack_buf[512];
  uint8_t* copy_buf = NULL;
  if (capped_len > 0) {
    copy_buf = capped_len <= sizeof(stack_buf) ? stack_buf : malloc(capped_len);
    ax_assume(copy_buf != NULL, "oom");
    er_net_bar_copy(args[1], 0, copy_buf, capped_len);
  }

  uint32_t accepted = 0;
  bool got_ok = false;
  bool notify_tx = false;
  er_net_error_kind err_kind = ER_NET_ERR_NONE;
  const char* err_detail = NULL;
  bool err_has_code = false;
  uint64_t err_code = 0;

  er_stream_lock(core);
  if (core->write_waiter != NULL || core->write_state == ER_WS_FINISHING) {
    err_kind = ER_NET_ERR_BUSY;
    err_detail = "write or finish already pending";
  } else if (core->write_state == ER_WS_FINISHED ||
             core->write_state == ER_WS_ABORTED) {
    err_kind = ER_NET_ERR_CLOSED;
    err_detail = "stream write end closed";
  } else if (core->write_state == ER_WS_RESET ||
             core->write_state == ER_WS_ERROR) {
    err_kind =
        core->tx_err != ER_NET_ERR_NONE ? core->tx_err : ER_NET_ERR_CLOSED;
    err_has_code = core->tx_has_peer_code;
    err_code = core->tx_peer_code;
  } else if (core->has_fixed_tx && input_len > core->tx_remaining) {
    /* Spec §4 / A09: reject oversized fixed-length write before consuming. */
    err_kind = ER_NET_ERR_INVALID_ARGUMENT;
    err_detail = "write exceeds fixed content length";
  } else if (input_len == 0) {
    /* Spec §4: empty input returns 0 immediately without suspending. */
    accepted = 0;
    got_ok = true;
  } else {
    size_t avail = er_ring_avail(&core->tx);
    if (avail > 0) {
      size_t want = capped_len < avail ? capped_len : avail;
      if (core->tx_step_limit > 0 && want > core->tx_step_limit)
        want = core->tx_step_limit;
      size_t taken = er_net_quota_reserve_up_to(core->dev, want);
      if (taken == 0) {
        err_kind = ER_NET_ERR_RESOURCE;
        err_detail = "global network buffer ceiling reached";
      } else {
        er_ring_push_raw(&core->tx, copy_buf, taken);
        if (core->has_fixed_tx)
          core->tx_remaining -= taken;
        accepted = (uint32_t)taken;
        got_ok = true;
        notify_tx = true;
      }
    } else if (has_deadline && ax_monotonic_ns() >= deadline_ns) {
      err_kind = ER_NET_ERR_DEADLINE;
      err_detail = "wait deadline exceeded";
    } else {
      size_t pw_len = er_net_quota_reserve_up_to(core->dev, capped_len);
      if (pw_len == 0) {
        err_kind = ER_NET_ERR_RESOURCE;
        err_detail = "global network buffer ceiling reached";
      } else {
        er_stream_wait_ctx* wctx = calloc(1, sizeof(*wctx));
        ax_assume(wctx != NULL, "oom");
        wctx->pw_buf = malloc(pw_len);
        ax_assume(wctx->pw_buf != NULL, "oom");
        memcpy(wctx->pw_buf, copy_buf, pw_len);
        wctx->pw_len = pw_len;
        er_stream_core_retain(core);
        wctx->core = core;
        er_async_park_opts opts = {
            .cancel = er_stream_cancel_write,
            .cancel_ctx = wctx,
            .on_cancel = er_net_async_build_cancelled,
            .has_deadline = has_deadline,
            .deadline_ns = deadline_ns,
            .on_timeout = er_net_async_build_deadline,
        };
        wctx->wait = er_async_park_opts_start(sys, a, &opts);
        core->write_waiter = wctx;
        *parked_out = true;
      }
    }
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  if (copy_buf != NULL && copy_buf != stack_buf)
    free(copy_buf);

  if (*parked_out)
    return true;
  if (notify_tx && ops != NULL && ops->on_tx_data != NULL)
    ops->on_tx_data(bctx, core);
  if (got_ok) {
    pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
    PL_GC_FORBID(t);
    pl_val nv = pl_mk_nat_u64(t, accepted);
    *result_out = pl_mk_app_from(t, 0, 1, &nv);
    PL_GC_ALLOW(t);
    return true;
  }
  *result_out = er_net_mk_err(t, err_kind, err_detail, err_has_code, err_code);
  return true;
}

static bool er_svc_stream_finish(er_scheduler* sys, er_actor* a,
                                 const pl_val* args, bool* parked_out,
                                 pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_write_stream_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  bool has_deadline = false;
  uint64_t deadline_ns = 0;
  if (!er_net_parse_wait_opts(args[1], &has_deadline, &deadline_ns)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  er_stream_core* core = state;
  bool got_ok = false;
  bool notify_finish = false;
  bool notify_abort = false;
  er_net_error_kind err_kind = ER_NET_ERR_NONE;
  const char* err_detail = NULL;
  bool err_has_code = false;
  uint64_t err_code = 0;

  er_stream_lock(core);
  if (core->write_state == ER_WS_FINISHED) {
    got_ok = true; /* Spec §4: idempotent after successful finish */
  } else if (core->write_state == ER_WS_ABORTED) {
    err_kind = ER_NET_ERR_CLOSED;
    err_detail = "stream aborted";
  } else if (core->write_state == ER_WS_RESET ||
             core->write_state == ER_WS_ERROR) {
    err_kind =
        core->tx_err != ER_NET_ERR_NONE ? core->tx_err : ER_NET_ERR_CLOSED;
    err_has_code = core->tx_has_peer_code;
    err_code = core->tx_peer_code;
  } else if (core->write_waiter != NULL || core->finish_waiter != NULL ||
             core->write_state == ER_WS_FINISHING) {
    err_kind = ER_NET_ERR_BUSY;
    err_detail = "conflicting pending write or finish";
  } else if (core->has_fixed_tx && core->tx_remaining > 0) {
    /* Spec §4 / A09: short fixed-length body aborts and returns %truncated. */
    size_t dropped = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, dropped);
    core->write_state = ER_WS_ERROR;
    core->tx_err = ER_NET_ERR_TRUNCATED;
    core->tx_aborted = true;
    err_kind = ER_NET_ERR_TRUNCATED;
    err_detail = "stream finished short of fixed content length";
    notify_abort = true;
  } else if (!core->defer_finish && core->tx.len == 0) {
    core->write_state = ER_WS_FINISHED;
    got_ok = true;
    notify_finish = true;
  } else if (has_deadline && ax_monotonic_ns() >= deadline_ns) {
    err_kind = ER_NET_ERR_DEADLINE;
    err_detail = "wait deadline exceeded";
  } else {
    er_stream_wait_ctx* wctx = calloc(1, sizeof(*wctx));
    ax_assume(wctx != NULL, "oom");
    er_stream_core_retain(core);
    wctx->core = core;
    core->write_state = ER_WS_FINISHING;
    er_async_park_opts opts = {
        .cancel = er_stream_cancel_finish,
        .cancel_ctx = wctx,
        .on_cancel = er_net_async_build_cancelled,
        .has_deadline = has_deadline,
        .deadline_ns = deadline_ns,
        .on_timeout = er_net_async_build_deadline,
    };
    wctx->wait = er_async_park_opts_start(sys, a, &opts);
    core->finish_waiter = wctx;
    *parked_out = true;
    notify_finish = true;
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  if (notify_abort && ops != NULL && ops->on_abort != NULL)
    ops->on_abort(bctx, core, true, false, 0);
  if (notify_finish && ops != NULL && ops->on_finish != NULL)
    ops->on_finish(bctx, core);

  if (*parked_out)
    return true;
  if (got_ok) {
    *result_out = er_net_mk_ok(t, 0);
    return true;
  }
  *result_out = er_net_mk_err(t, err_kind, err_detail, err_has_code, err_code);
  return true;
}

static bool er_svc_stream_stop(er_actor* a, const pl_val* args,
                               pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_read_stream_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  er_stream_stop_internal((er_stream_core*)state, false, false, 0);
  *result_out = er_net_mk_ok(t, 0);
  return true;
}

static bool er_svc_stream_abort(er_actor* a, const pl_val* args,
                                pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  /* stream-end = %read(read-stream) | %write(write-stream) */
  pl_val end_v = pl_resolve(args[0]);
  pl_cell* ep = pl_as(PL_TAG_APP, end_v);
  if (ep == NULL || pl_app_head(ep) != 0 || pl_app_n(ep) != 2) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "stream-end must be (0 \"read\" rx) or "
                                "(0 \"write\" tx)",
                                false, 0);
    return true;
  }
  pl_val tag = pl_app_args(ep)[0];
  pl_val handle = pl_app_args(ep)[1];
  bool is_read = er_net_nat_eq_cstr(tag, "read");
  bool is_write = er_net_nat_eq_cstr(tag, "write");
  if (!is_read && !is_write) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "unknown stream-end tag", false, 0);
    return true;
  }

  bool has_code = false;
  uint32_t code = 0;
  if (!er_net_parse_u32_opt(args[1], &has_code, &code)) {
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                      "abort code must be none or some(u32)", false, 0);
    return true;
  }

  void* state = NULL;
  const void* kind = is_read ? &er_read_stream_kind : &er_write_stream_kind;
  er_resource_status st = er_resource_lookup(a, handle, kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  er_stream_core* core = state;
  if (has_code && !core->allow_reset_code) {
    *result_out = er_net_mk_err(
        t, ER_NET_ERR_INVALID_ARGUMENT,
        "reset code is valid only on WebTransport streams", false, 0);
    return true;
  }

  if (is_read)
    er_stream_stop_internal(core, true, has_code, code);
  else
    er_stream_abort_write_internal(core, has_code, code);

  *result_out = er_net_mk_ok(t, 0);
  return true;
}

bool er_net_stream_service(er_scheduler* sys, er_actor* a, pl_val name,
                           uint32_t argc, const pl_val* args, bool* parked_out,
                           pl_val* result_out) {
  if (er_net_nat_eq_cstr(name, "NetStreamRead")) {
    ax_assume(argc == 3, "NetStreamRead arity");
    return er_svc_stream_read(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetStreamWrite")) {
    ax_assume(argc == 3, "NetStreamWrite arity");
    return er_svc_stream_write(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetStreamFinish")) {
    ax_assume(argc == 2, "NetStreamFinish arity");
    return er_svc_stream_finish(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetStreamStop")) {
    ax_assume(argc == 1, "NetStreamStop arity");
    return er_svc_stream_stop(a, args, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetStreamAbort")) {
    ax_assume(argc == 2, "NetStreamAbort arity");
    return er_svc_stream_abort(a, args, result_out);
  }
  return false;
}

/* ── Deterministic fake stream backend ─────────────────────────────────── */

struct er_net_fake_stream {
  er_stream_core* core;
};

er_net_fake_stream* er_net_fake_duplex_new(er_actor* owner,
                                           const er_stream_spec* spec,
                                           er_stream_duplex* out_handles) {
  ax_assume(owner != NULL && owner->sys != NULL && out_handles != NULL,
            "er_net_fake_duplex_new: invalid args");
  er_stream_core* core = er_stream_core_new(owner->sys, spec);
  *out_handles = er_stream_mint_duplex(owner, core);
  er_net_fake_stream* fake = calloc(1, sizeof(*fake));
  ax_assume(fake != NULL, "oom");
  fake->core = core; /* transfers initial ref to fake controller */
  return fake;
}

void er_net_fake_free(er_net_fake_stream* fake) {
  if (fake == NULL)
    return;
  er_stream_core_release(fake->core);
  free(fake);
}

void er_net_fake_set_rx_step(er_net_fake_stream* fake, uint32_t max_bytes) {
  er_stream_lock(fake->core);
  fake->core->rx_step_limit = max_bytes;
  er_stream_unlock(fake->core);
}

void er_net_fake_set_tx_step(er_net_fake_stream* fake, uint32_t max_bytes) {
  er_stream_lock(fake->core);
  fake->core->tx_step_limit = max_bytes;
  er_stream_unlock(fake->core);
}

void er_net_fake_set_defer_finish(er_net_fake_stream* fake, bool defer) {
  er_stream_lock(fake->core);
  fake->core->defer_finish = defer;
  er_stream_unlock(fake->core);
}

/* ── Backend transport hooks (shared with fake backend & net_http.c) ───── */

size_t er_stream_backend_push_rx(er_stream_core* core, const uint8_t* data,
                                 size_t len) {
  size_t pushed = 0;
  er_stream_wait_ctx* wake_read = NULL;
  bool consumed = false;

  er_stream_lock(core);
  if (core->read_state == ER_RS_OPEN && !core->rx_peer_eof &&
      core->rx_pending_err == ER_NET_ERR_NONE && len > 0) {
    size_t avail = er_ring_avail(&core->rx);
    size_t want = len < avail ? len : avail;
    pushed = er_net_quota_reserve_up_to(core->dev, want);
    if (pushed > 0) {
      er_ring_push_raw(&core->rx, data, pushed);
      wake_read = er_stream_try_wake_read_locked(core, &consumed);
    }
  }
  const er_stream_backend_ops* ops = core->ops;
  void* bctx = core->backend_ctx;
  er_stream_unlock(core);

  er_wait_ctx_destroy(wake_read);
  if (consumed && ops != NULL && ops->on_rx_consumed != NULL)
    ops->on_rx_consumed(bctx, core);
  return pushed;
}

void er_stream_backend_eof_rx(er_stream_core* core) {
  er_stream_wait_ctx* wake_read = NULL;
  bool consumed = false;

  er_stream_lock(core);
  core->rx_peer_eof = true;
  wake_read = er_stream_try_wake_read_locked(core, &consumed);
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_read);
}

void er_stream_backend_reset_rx(er_stream_core* core, er_net_error_kind err,
                                bool has_peer_code, uint64_t peer_code) {
  er_stream_wait_ctx* wake_read = NULL;
  bool consumed = false;

  er_stream_lock(core);
  if (core->rx_pending_err == ER_NET_ERR_NONE) {
    core->rx_pending_err = err != ER_NET_ERR_NONE ? err : ER_NET_ERR_PEER_RESET;
    core->rx_has_peer_code = has_peer_code;
    core->rx_peer_code = peer_code;
  }
  wake_read = er_stream_try_wake_read_locked(core, &consumed);
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_read);
}

size_t er_stream_backend_drain_tx(er_stream_core* core, uint8_t* out,
                                  size_t max_len) {
  size_t drained = 0;
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  bool wrote = false;
  bool finished = false;

  er_stream_lock(core);
  if (core->tx.len > 0 && max_len > 0) {
    drained = core->tx.len < max_len ? core->tx.len : max_len;
    if (out != NULL)
      er_ring_peek_raw(&core->tx, out, drained);
    er_ring_consume_raw(&core->tx, drained);
    er_net_quota_release(core->dev, drained);
    wake_write = er_stream_try_wake_write_locked(core, &wrote);
    wake_finish = er_stream_try_wake_finish_locked(core, false, &finished);
  }
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
  return drained;
}

void er_stream_backend_reset_tx(er_stream_core* core, er_net_error_kind err,
                                bool has_peer_code, uint64_t peer_code) {
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  bool dummy = false;

  er_stream_lock(core);
  if (core->write_state == ER_WS_OPEN || core->write_state == ER_WS_FINISHING) {
    size_t dropped = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, dropped);
    core->tx_err = err != ER_NET_ERR_NONE ? err : ER_NET_ERR_PEER_RESET;
    core->tx_has_peer_code = has_peer_code;
    core->tx_peer_code = peer_code;
    core->write_state =
        core->tx_err == ER_NET_ERR_PEER_RESET ? ER_WS_RESET : ER_WS_ERROR;
    wake_write = er_stream_try_wake_write_locked(core, &dummy);
    wake_finish = er_stream_try_wake_finish_locked(core, false, &dummy);
  }
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
}

bool er_stream_backend_complete_finish(er_stream_core* core) {
  er_stream_wait_ctx* wake_finish = NULL;
  bool finished = false;

  er_stream_lock(core);
  wake_finish = er_stream_try_wake_finish_locked(core, true, &finished);
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_finish);
  return finished;
}

size_t er_stream_backend_rx_avail(er_stream_core* core) {
  er_stream_lock(core);
  size_t avail = er_ring_avail(&core->rx);
  er_stream_unlock(core);
  return avail;
}

size_t er_stream_backend_tx_len(er_stream_core* core) {
  er_stream_lock(core);
  size_t len = core->tx.len;
  er_stream_unlock(core);
  return len;
}

bool er_stream_backend_tx_is_finishing(er_stream_core* core) {
  er_stream_lock(core);
  bool f = core->write_state == ER_WS_FINISHING;
  er_stream_unlock(core);
  return f;
}

bool er_stream_backend_tx_is_finished(er_stream_core* core) {
  er_stream_lock(core);
  bool f = core->write_state == ER_WS_FINISHED;
  er_stream_unlock(core);
  return f;
}

bool er_stream_backend_tx_is_aborted(er_stream_core* core) {
  er_stream_lock(core);
  bool ab = core->write_state == ER_WS_ABORTED ||
            core->write_state == ER_WS_RESET ||
            core->write_state == ER_WS_ERROR;
  er_stream_unlock(core);
  return ab;
}

void er_stream_backend_abort_all(er_stream_core* core, er_net_error_kind err) {
  er_stream_wait_ctx* wake_read = NULL;
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  bool dummy = false;
  er_net_error_kind eff = err != ER_NET_ERR_NONE ? err : ER_NET_ERR_CLOSED;

  er_stream_lock(core);
  if (core->read_state == ER_RS_OPEN) {
    size_t dropped = er_ring_discard_all(&core->rx);
    er_net_quota_release(core->dev, dropped);
    core->rx_pending_err = eff;
    core->read_state = ER_RS_ERROR;
    wake_read = er_stream_try_wake_read_locked(core, &dummy);
  }
  if (core->write_state == ER_WS_OPEN || core->write_state == ER_WS_FINISHING) {
    size_t dropped = er_ring_discard_all(&core->tx);
    er_net_quota_release(core->dev, dropped);
    core->tx_err = eff;
    core->write_state = ER_WS_ERROR;
    wake_write = er_stream_try_wake_write_locked(core, &dummy);
    wake_finish = er_stream_try_wake_finish_locked(core, false, &dummy);
  }
  er_stream_unlock(core);
  er_wait_ctx_destroy(wake_read);
  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
}

size_t er_net_fake_feed_rx(er_net_fake_stream* fake, const uint8_t* data,
                           size_t len) {
  return er_stream_backend_push_rx(fake->core, data, len);
}

void er_net_fake_eof_rx(er_net_fake_stream* fake) {
  er_stream_backend_eof_rx(fake->core);
}

void er_net_fake_reset_rx(er_net_fake_stream* fake, er_net_error_kind err,
                          bool has_peer_code, uint64_t peer_code) {
  er_stream_backend_reset_rx(fake->core, err, has_peer_code, peer_code);
}

size_t er_net_fake_drain_tx(er_net_fake_stream* fake, uint8_t* out,
                            size_t max_len) {
  return er_stream_backend_drain_tx(fake->core, out, max_len);
}

void er_net_fake_reset_tx(er_net_fake_stream* fake, er_net_error_kind err,
                          bool has_peer_code, uint64_t peer_code) {
  er_stream_backend_reset_tx(fake->core, err, has_peer_code, peer_code);
}

bool er_net_fake_complete_finish(er_net_fake_stream* fake) {
  return er_stream_backend_complete_finish(fake->core);
}

size_t er_net_fake_rx_buffered(er_net_fake_stream* fake) {
  er_stream_lock(fake->core);
  size_t n = fake->core->rx.len;
  er_stream_unlock(fake->core);
  return n;
}

size_t er_net_fake_tx_buffered(er_net_fake_stream* fake) {
  er_stream_lock(fake->core);
  size_t n = fake->core->tx.len;
  er_stream_unlock(fake->core);
  return n;
}

bool er_net_fake_is_stopped(er_net_fake_stream* fake) {
  er_stream_lock(fake->core);
  bool s = fake->core->read_state == ER_RS_STOPPED;
  er_stream_unlock(fake->core);
  return s;
}

bool er_net_fake_is_finished(er_net_fake_stream* fake) {
  er_stream_lock(fake->core);
  bool f = fake->core->write_state == ER_WS_FINISHED;
  er_stream_unlock(fake->core);
  return f;
}

bool er_net_fake_is_aborted(er_net_fake_stream* fake) {
  er_stream_lock(fake->core);
  bool ab = fake->core->rx_aborted || fake->core->tx_aborted;
  er_stream_unlock(fake->core);
  return ab;
}

/* ── In-memory full-duplex pipe backend (actor-to-actor streaming) ─────── */

/* Move buffered bytes from src->tx into dst->rx using address-ordered locking
 * (never deadlocks, preserves exact global buffer quota). */
static void er_pipe_pump(er_stream_core* src, er_stream_core* dst) {
  for (;;) {
    er_stream_wait_ctx* wake_read = NULL;
    er_stream_wait_ctx* wake_write = NULL;
    er_stream_wait_ctx* wake_finish = NULL;
    bool moved = false;
    bool dummy = false;
    bool notify_eof = false;

    er_stream_lock_pair(src, dst);
    if (dst->read_state == ER_RS_OPEN && !dst->rx_peer_eof &&
        dst->rx_pending_err == ER_NET_ERR_NONE && src->tx.len > 0) {
      size_t avail = er_ring_avail(&dst->rx);
      size_t n = src->tx.len < avail ? src->tx.len : avail;
      if (n > 0) {
        uint8_t stack_buf[512];
        uint8_t* tmp = n <= sizeof(stack_buf) ? stack_buf : malloc(n);
        ax_assume(tmp != NULL, "oom");
        er_ring_peek_raw(&src->tx, tmp, n);
        er_ring_consume_raw(&src->tx, n);
        /* Bytes move 1:1 from src->tx to dst->rx: net quota delta is 0. */
        er_ring_push_raw(&dst->rx, tmp, n);
        if (tmp != stack_buf)
          free(tmp);
        moved = true;
        wake_read = er_stream_try_wake_read_locked(dst, &dummy);
        wake_write = er_stream_try_wake_write_locked(src, &dummy);
        wake_finish = er_stream_try_wake_finish_locked(src, false, &notify_eof);
        if (notify_eof)
          dst->rx_peer_eof = true;
        if (notify_eof && wake_read == NULL)
          wake_read = er_stream_try_wake_read_locked(dst, &dummy);
      }
    }
    er_stream_unlock_pair(src, dst);

    er_wait_ctx_destroy(wake_read);
    er_wait_ctx_destroy(wake_write);
    er_wait_ctx_destroy(wake_finish);
    if (!moved)
      break;
  }
}

static void er_pipe_on_finish(er_stream_core* core, er_stream_core* peer) {
  er_pipe_pump(core, peer);
  er_stream_wait_ctx* wake_read = NULL;
  bool dummy = false;
  er_stream_lock_pair(core, peer);
  if (core->write_state == ER_WS_FINISHED) {
    peer->rx_peer_eof = true;
    wake_read = er_stream_try_wake_read_locked(peer, &dummy);
  }
  er_stream_unlock_pair(core, peer);
  er_wait_ctx_destroy(wake_read);
}

static void er_pipe_on_stop(er_stream_core* peer) {
  er_stream_wait_ctx* wake_write = NULL;
  er_stream_wait_ctx* wake_finish = NULL;
  bool dummy = false;
  er_stream_lock(peer);
  if (peer->write_state == ER_WS_OPEN || peer->write_state == ER_WS_FINISHING) {
    size_t dropped = er_ring_discard_all(&peer->tx);
    er_net_quota_release(peer->dev, dropped);
    peer->tx_err = ER_NET_ERR_PEER_RESET;
    peer->write_state = ER_WS_RESET;
    wake_write = er_stream_try_wake_write_locked(peer, &dummy);
    wake_finish = er_stream_try_wake_finish_locked(peer, false, &dummy);
  }
  er_stream_unlock(peer);
  er_wait_ctx_destroy(wake_write);
  er_wait_ctx_destroy(wake_finish);
}

static void er_pipe_on_abort(er_stream_core* peer, bool is_write, bool has_code,
                             uint32_t code) {
  if (is_write) {
    er_stream_wait_ctx* wake_read = NULL;
    bool dummy = false;
    er_stream_lock(peer);
    if (peer->rx_pending_err == ER_NET_ERR_NONE) {
      peer->rx_pending_err = ER_NET_ERR_PEER_RESET;
      peer->rx_has_peer_code = has_code;
      peer->rx_peer_code = code;
    }
    wake_read = er_stream_try_wake_read_locked(peer, &dummy);
    er_stream_unlock(peer);
    er_wait_ctx_destroy(wake_read);
  } else {
    er_pipe_on_stop(peer);
  }
}

/* Shared pair control block (avoids A <-> B reference cycle). */
typedef struct er_pipe_pair {
#ifndef ENKI_WASM
  pthread_mutex_t mu;
#endif
  er_stream_core* ends[2]; /* non-owning while live, cleared on core drop */
  uint32_t refs;
} er_pipe_pair;

typedef struct er_pipe_slot {
  er_pipe_pair* pair;
  unsigned idx; /* 0 or 1 */
} er_pipe_slot;

static er_stream_core* er_pipe_acquire_peer(er_pipe_slot* slot) {
  er_pipe_pair* pair = slot->pair;
#ifndef ENKI_WASM
  pthread_mutex_lock(&pair->mu);
#endif
  er_stream_core* peer = pair->ends[1u - slot->idx];
  if (peer != NULL && !er_stream_core_try_retain(peer))
    peer = NULL;
#ifndef ENKI_WASM
  pthread_mutex_unlock(&pair->mu);
#endif
  return peer;
}

static void er_pipe_slot_tx(void* ctx, er_stream_core* core) {
  er_stream_core* peer = er_pipe_acquire_peer(ctx);
  if (peer == NULL)
    return;
  er_pipe_pump(core, peer);
  er_stream_core_release(peer);
}

static void er_pipe_slot_rx(void* ctx, er_stream_core* core) {
  er_stream_core* peer = er_pipe_acquire_peer(ctx);
  if (peer == NULL)
    return;
  er_pipe_pump(peer, core);
  er_stream_core_release(peer);
}

static void er_pipe_slot_finish(void* ctx, er_stream_core* core) {
  er_stream_core* peer = er_pipe_acquire_peer(ctx);
  if (peer == NULL)
    return;
  er_pipe_on_finish(core, peer);
  er_stream_core_release(peer);
}

static void er_pipe_slot_stop(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_stream_core* peer = er_pipe_acquire_peer(ctx);
  if (peer == NULL)
    return;
  er_pipe_on_stop(peer);
  er_stream_core_release(peer);
}

static void er_pipe_slot_abort(void* ctx, er_stream_core* core, bool is_write,
                               bool has_code, uint32_t code) {
  AX_UNUSED(core);
  er_stream_core* peer = er_pipe_acquire_peer(ctx);
  if (peer == NULL)
    return;
  er_pipe_on_abort(peer, is_write, has_code, code);
  er_stream_core_release(peer);
}

static void er_pipe_slot_drop(void* ctx) {
  er_pipe_slot* slot = ctx;
  er_pipe_pair* pair = slot->pair;
#ifndef ENKI_WASM
  pthread_mutex_lock(&pair->mu);
#endif
  pair->ends[slot->idx] = NULL;
  bool last = __atomic_sub_fetch(&pair->refs, 1u, __ATOMIC_ACQ_REL) == 0;
#ifndef ENKI_WASM
  pthread_mutex_unlock(&pair->mu);
#endif
  if (last) {
#ifndef ENKI_WASM
    pthread_mutex_destroy(&pair->mu);
#endif
    free(pair);
  }
  free(slot);
}

static const er_stream_backend_ops er_pipe_ops = {
    .on_tx_data = er_pipe_slot_tx,
    .on_rx_consumed = er_pipe_slot_rx,
    .on_finish = er_pipe_slot_finish,
    .on_stop = er_pipe_slot_stop,
    .on_abort = er_pipe_slot_abort,
    .drop = er_pipe_slot_drop,
};

void er_net_pipe_new(er_actor* owner_a, er_actor* owner_b, uint32_t cap_bytes,
                     er_stream_duplex* out_a, er_stream_duplex* out_b) {
  ax_assume(owner_a != NULL && owner_b != NULL && owner_a->sys == owner_b->sys,
            "er_net_pipe_new: actors must share a scheduler");
  ax_assume(out_a != NULL && out_b != NULL, "er_net_pipe_new: NULL outputs");

  er_pipe_pair* pair = calloc(1, sizeof(*pair));
  er_pipe_slot* slot_a = calloc(1, sizeof(*slot_a));
  er_pipe_slot* slot_b = calloc(1, sizeof(*slot_b));
  ax_assume(pair != NULL && slot_a != NULL && slot_b != NULL, "oom");
#ifndef ENKI_WASM
  ax_assume(pthread_mutex_init(&pair->mu, NULL) == 0, "pthread_mutex_init");
#endif
  __atomic_store_n(&pair->refs, 2u, __ATOMIC_RELAXED);
  slot_a->pair = pair;
  slot_a->idx = 0;
  slot_b->pair = pair;
  slot_b->idx = 1;

  er_stream_spec spec_a = {
      .rx_cap = cap_bytes,
      .tx_cap = cap_bytes,
      .ops = &er_pipe_ops,
      .backend_ctx = slot_a,
  };
  er_stream_spec spec_b = {
      .rx_cap = cap_bytes,
      .tx_cap = cap_bytes,
      .ops = &er_pipe_ops,
      .backend_ctx = slot_b,
  };
  er_stream_core* core_a = er_stream_core_new(owner_a->sys, &spec_a);
  er_stream_core* core_b = er_stream_core_new(owner_b->sys, &spec_b);
  pair->ends[0] = core_a;
  pair->ends[1] = core_b;

  *out_a = er_stream_mint_duplex(owner_a, core_a);
  *out_b = er_stream_mint_duplex(owner_b, core_b);
  er_stream_core_release(core_a);
  er_stream_core_release(core_b);
}
