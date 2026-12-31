#include "net_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "axsys/assume.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "plan/build.h"
#include "plan/nat.h"

bool er_net_http_is_op(pl_val name) {
  return er_net_nat_eq_cstr(name, "NetHttpListen") ||
         er_net_nat_eq_cstr(name, "NetHttpAccept") ||
         er_net_nat_eq_cstr(name, "NetHttpReply") ||
         er_net_nat_eq_cstr(name, "NetHttpAbort") ||
         er_net_nat_eq_cstr(name, "NetHttpClose") ||
         er_net_nat_eq_cstr(name, "NetHttpOpen") ||
         er_net_nat_eq_cstr(name, "NetHttpAwait");
}

#ifdef ENKI_WASM

bool er_net_http_service(er_scheduler* sys, er_actor* a, pl_val name,
                         uint32_t argc, const pl_val* args, bool* parked_out,
                         pl_val* result_out) {
  AX_UNUSED(sys);
  AX_UNUSED(name);
  AX_UNUSED(argc);
  AX_UNUSED(args);
  *parked_out = false;
  *result_out = er_net_mk_err(a->t, ER_NET_ERR_UNSUPPORTED,
                              "HTTP server is not available in WASM", false, 0);
  return true;
}

void er_net_http_teardown(er_net_device* dev) {
  AX_UNUSED(dev);
}

#else /* !ENKI_WASM */

#include <arpa/inet.h>
#include <errno.h>
#include <libwebsockets.h>
#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* ── Resource type tags ────────────────────────────────────────────────── */

static const char er_http_listener_kind;
static const char er_http_exchange_kind;

#define ER_HTTP_RX_CHUNK_BYTES ((size_t)4096)
#define ER_HTTP_TX_CHUNK_BYTES ((size_t)16384)
#define ER_HTTP_MAX_METHOD_LEN ((size_t)31)
#define ER_HTTP_MAX_HOST_LEN   ((size_t)255)

/* ── Forward types ─────────────────────────────────────────────────────── */

typedef struct er_http_listener er_http_listener;
typedef struct er_http_exchange er_http_exchange;
typedef struct er_accept_wait_ctx er_accept_wait_ctx;
typedef struct er_close_wait_ctx er_close_wait_ctx;

typedef struct er_http_hdr_kv {
  char* name; /* lowercase ASCII token */
  size_t name_len;
  uint8_t* val;
  size_t val_len;
} er_http_hdr_kv;

typedef struct er_http_authority {
  bool is_ip;
  char host_lower[ER_HTTP_MAX_HOST_LEN + 1];
  er_ip_addr ip;
  bool has_port;
  uint16_t port;
} er_http_authority;

typedef struct er_listener_limits {
  uint32_t connections;
  uint32_t concurrent_exchanges;
  uint32_t pending_accepts;
  uint32_t pending_accept_waiters;
  uint32_t header_bytes;
  uint32_t header_fields;
  uint32_t request_target_bytes;
  bool has_request_body_bytes;
  uint64_t request_body_bytes;
  bool has_response_body_bytes;
  uint64_t response_body_bytes;
  uint32_t stream_rx_bytes;
  uint32_t stream_tx_bytes;
  uint64_t handshake_timeout_ns;
  uint64_t headers_timeout_ns;
  uint64_t idle_timeout_ns;
  uint64_t accept_timeout_ns;
  uint64_t shutdown_timeout_ns;
} er_listener_limits;

typedef enum {
  ER_SB_NONE = 0,
  ER_SB_FIXED,
  ER_SB_STREAMED,
} er_send_body_mode;

typedef enum {
  ER_LS_STARTING = 0,
  ER_LS_OPEN,
  ER_LS_DRAINING,
  ER_LS_CLOSED,
} er_listener_state;

typedef enum {
  ER_EX_QUEUED = 0,
  ER_EX_WAITING_RESPONSE,
  ER_EX_RESPONSE_COMMITTED,
  ER_EX_TERMINAL,
  ER_EX_ABORTED,
} er_exch_state;

typedef enum {
  ER_PEER_UNAVAILABLE = 0,
  ER_PEER_INET,
  ER_PEER_LOCAL,
} er_peer_addr_kind;

typedef struct er_peer_info {
  er_peer_addr_kind addr_kind;
  er_ip_addr ip;
  uint16_t port;
  bool has_tls;
  char sni[ER_HTTP_MAX_HOST_LEN + 1];
  bool has_sni;
  uint8_t alpn[64];
  size_t alpn_len;
  bool has_alpn;
  uint8_t cert_fp[32];
  bool has_cert_fp;
  bool cert_verified;
} er_peer_info;

typedef struct er_ws_offer {
  bool present;
  char** subprotocols;
  size_t subprotocol_count;
  uint8_t* origin_hdr;
  size_t origin_hdr_len;
  bool has_origin_hdr;
} er_ws_offer;

struct er_accept_wait_ctx {
  er_http_listener* listener;
  er_actor* actor;
  er_async_wait* wait;
  struct er_accept_wait_ctx* next;
  struct er_accept_wait_ctx* prev;
  bool queued;
};

struct er_close_wait_ctx {
  er_http_listener* listener;
  er_async_wait* wait;
  bool is_drain;
  uint64_t deadline_ns;
};

struct er_http_listener {
  er_scheduler* sys;
  er_net_device* dev;
  er_lws_hub* hub;
  uint32_t refs; /* atomic */
  pthread_mutex_t mu;
  er_listener_state state;

  bool is_unix;
  er_ip_addr bind_ip;
  uint16_t bind_port;
  char* unix_path;
  uint16_t unix_perms;
  bool owns_unix_file;

  bool has_tls;
  uint8_t* cert_pem;
  size_t cert_pem_len;
  uint8_t* key_pem;
  size_t key_pem_len;
  bool require_client_cert;
  uint8_t* ca_pem;
  size_t ca_pem_len;

  er_http_authority* authorities;
  size_t authority_count;
  bool allow_websocket;
  er_listener_limits limits;

  /* Live admission & drain queues (protected by listener->mu). */
  uint32_t active_conns;
  uint32_t active_exchanges;
  uint32_t pending_accept_count;
  uint32_t pending_waiter_count;
  er_http_exchange* admitted_head;
  er_http_exchange* admitted_tail;
  er_accept_wait_ctx* wait_head;
  er_accept_wait_ctx* wait_tail;
  er_http_exchange* active_head;
  er_close_wait_ctx* close_waiter;

  /* Pending startup completion wait (cleared once CMD_LISTEN completes). */
  er_actor* listen_actor;
  er_async_wait* listen_wait;

  /* LWS owner-thread-only fields. */
  struct lws_vhost* vh;
  struct lws_protocols protocols[2];
  char vhost_name[64];
  char bind_iface[256];
  struct er_http_listener* hub_next;
};

struct er_http_exchange {
  er_http_listener* listener; /* retained */
  uint32_t refs;              /* atomic */
  pthread_mutex_t mu;
  er_exch_state state;

  /* Immutable request metadata (populated on LWS thread before admission). */
  char method[ER_HTTP_MAX_METHOD_LEN + 1];
  bool is_https;
  er_http_authority req_authority;
  bool target_is_asterisk;
  uint8_t* path_query;
  size_t path_query_len;
  er_http_hdr_kv* req_hdrs;
  size_t req_hdr_count;
  bool has_req_body;
  bool req_is_chunked;
  bool has_req_content_len;
  uint64_t req_content_len;
  uint64_t req_body_received;
  bool req_body_eof;
  uint8_t req_chk_state;
  uint64_t req_chk_rem;
  char req_chk_line[128];
  size_t req_chk_line_len;
  size_t req_chk_trailer_bytes;
  bool req_chk_trailer_empty;
  bool req_chk_trailer_cr;
  bool client_wants_close;
  er_peer_info peer;
  er_ws_offer ws_offer;
  uint64_t admitted_ns;

  /* Body streams (owned by accepting / replying actor). */
  er_stream_core* req_rx;
  er_stream_core* resp_tx;

  /* Committed response head (immutable after WAITING_RESPONSE -> COMMITTED). */
  uint16_t resp_status;
  er_http_hdr_kv* resp_hdrs;
  size_t resp_hdr_count;
  er_send_body_mode resp_body_mode;
  uint64_t resp_fixed_len;
  bool resp_no_wire_body;

  /* LWS owner-thread-only state (atomics shared with stream callbacks). */
  struct lws* wsi;
  bool resp_headers_sent;
  bool rx_paused;
  bool rx_paused_atomic;
  bool rx_stopped_atomic;
  uint8_t* rx_overflow;
  size_t rx_overflow_len;
  size_t rx_overflow_off;
  uint8_t* tx_wire_buf;
  size_t tx_wire_len;
  size_t tx_wire_off;
  uint64_t tx_body_sent;
  bool tx_final_sent;
  bool abort_requested;

  /* Intrusive links (protected by listener->mu). */
  struct er_http_exchange* qnext;
  bool in_admitted_q;
  struct er_http_exchange* active_prev;
  struct er_http_exchange* active_next;
  bool in_active_list;
};

typedef struct er_wsi_pss {
  er_http_exchange* exch; /* retained while bound to wsi */
  bool conn_counted;
} er_wsi_pss;

/* ── Cross-thread command queue to LWS owner thread ────────────────────── */

typedef enum {
  ER_LWS_CMD_LISTEN = 1,
  ER_LWS_CMD_REPLY,
  ER_LWS_CMD_TX_WAKE,
  ER_LWS_CMD_RX_RESUME,
  ER_LWS_CMD_ABORT_EXCHANGE,
  ER_LWS_CMD_CLOSE_LISTENER,
} er_lws_cmd_kind;

typedef struct er_lws_cmd {
  er_lws_cmd_kind kind;
  er_http_listener* listener; /* retained if non-NULL */
  er_http_exchange* exch;     /* retained if non-NULL */
  bool immediate;
  struct er_lws_cmd* next;
} er_lws_cmd;

struct er_lws_hub {
  pthread_mutex_t mu;
  pthread_cond_t ready_cv;
  pthread_t thread;
  struct lws_context* ctx;
  bool ready;
  bool init_ok;
  bool shutdown;
  uint64_t next_vhost_id;

  er_lws_cmd* cmd_head;
  er_lws_cmd* cmd_tail;
  er_http_listener* listeners_head; /* LWS owner-thread list */
  lws_sorted_usec_list_t
      timer_sul; /* 20ms sweep timer (lws_service ignores timeout) */
};

/* ── Small secure-wipe & string helpers ────────────────────────────────── */

static void er_http_wipe_free(uint8_t* p, size_t n) {
  if (p == NULL)
    return;
  volatile uint8_t* vp = p;
  for (size_t i = 0; i < n; i++)
    vp[i] = 0;
  free(p);
}

static void er_http_hdrs_free(er_http_hdr_kv* hdrs, size_t n) {
  for (size_t i = 0; i < n; i++) {
    free(hdrs[i].name);
    free(hdrs[i].val);
  }
  free(hdrs);
}

static bool er_http_is_tchar(uint8_t c) {
  if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
      (c >= 'a' && c <= 'z'))
    return true;
  switch (c) {
  case '!':
  case '#':
  case '$':
  case '%':
  case '&':
  case '\'':
  case '*':
  case '+':
  case '-':
  case '.':
  case '^':
  case '_':
  case '`':
  case '|':
  case '~':
    return true;
  default:
    return false;
  }
}

static bool er_http_valid_lower_token(const uint8_t* s, size_t n) {
  if (n == 0)
    return false;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = s[i];
    if (c >= 'A' && c <= 'Z')
      return false;
    if (!er_http_is_tchar(c))
      return false;
  }
  return true;
}

static bool er_http_valid_header_val(const uint8_t* s, size_t n) {
  for (size_t i = 0; i < n; i++) {
    uint8_t c = s[i];
    if (c == 0x00 || c == 0x0a || c == 0x0d || c == 0x7f)
      return false;
    if (c < 0x20 && c != 0x09)
      return false;
  }
  return true;
}

static bool er_http_is_forbidden_app_header(const char* name, size_t n) {
  if (n == 0 || name[0] == ':')
    return true;
  static const char* const forbidden[] = {
      "host",       "content-length",   "transfer-encoding", "connection",
      "keep-alive", "proxy-connection", "upgrade",           "te",
      "trailer",
  };
  for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
    if (strlen(forbidden[i]) == n && memcmp(name, forbidden[i], n) == 0)
      return true;
  }
  return false;
}

static bool er_http_parse_u64_decimal(const char* s, size_t n, uint64_t* out) {
  while (n > 0 && (s[0] == ' ' || s[0] == '\t')) {
    s++;
    n--;
  }
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
    n--;
  if (n == 0)
    return false;
  uint64_t acc = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9')
      return false;
    uint64_t d = (uint64_t)(s[i] - '0');
    if (acc > (UINT64_MAX - d) / 10u)
      return false;
    acc = acc * 10u + d;
  }
  *out = acc;
  return true;
}

static bool er_http_ci_eq(const char* a, size_t alen, const char* b) {
  size_t blen = strlen(b);
  if (alen != blen)
    return false;
  for (size_t i = 0; i < alen; i++)
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
      return false;
  return true;
}

/* ── Refcounting for listener & exchange ───────────────────────────────── */

static void er_listener_retain(er_http_listener* l) {
  __atomic_add_fetch(&l->refs, 1u, __ATOMIC_RELAXED);
}

static void er_listener_release(er_http_listener* l) {
  if (l == NULL)
    return;
  if (__atomic_sub_fetch(&l->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    if (l->owns_unix_file && l->unix_path != NULL)
      (void)unlink(l->unix_path);
    free(l->unix_path);
    free(l->cert_pem);
    er_http_wipe_free(l->key_pem, l->key_pem_len);
    free(l->ca_pem);
    free(l->authorities);
    er_net_device_release(l->dev);
    pthread_mutex_destroy(&l->mu);
    free(l);
  }
}

static void er_exch_retain(er_http_exchange* ex) {
  __atomic_add_fetch(&ex->refs, 1u, __ATOMIC_RELAXED);
}

static void er_exch_release(er_http_exchange* ex) {
  if (ex == NULL)
    return;
  if (__atomic_sub_fetch(&ex->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    free(ex->path_query);
    er_http_hdrs_free(ex->req_hdrs, ex->req_hdr_count);
    er_http_hdrs_free(ex->resp_hdrs, ex->resp_hdr_count);
    for (size_t i = 0; i < ex->ws_offer.subprotocol_count; i++)
      free(ex->ws_offer.subprotocols[i]);
    free(ex->ws_offer.subprotocols);
    free(ex->ws_offer.origin_hdr);
    if (ex->req_rx != NULL)
      er_stream_core_release(ex->req_rx);
    if (ex->resp_tx != NULL)
      er_stream_core_release(ex->resp_tx);
    free(ex->rx_overflow);
    free(ex->tx_wire_buf);
    er_listener_release(ex->listener);
    pthread_mutex_destroy(&ex->mu);
    free(ex);
  }
}

static void er_hub_push_cmd(er_lws_hub* hub, er_lws_cmd_kind kind,
                            er_http_listener* l, er_http_exchange* ex,
                            bool immediate) {
  er_lws_cmd* cmd = calloc(1, sizeof(*cmd));
  ax_assume(cmd != NULL, "oom");
  cmd->kind = kind;
  cmd->immediate = immediate;
  if (l != NULL) {
    er_listener_retain(l);
    cmd->listener = l;
  }
  if (ex != NULL) {
    er_exch_retain(ex);
    cmd->exch = ex;
  }
  pthread_mutex_lock(&hub->mu);
  if (hub->shutdown) {
    pthread_mutex_unlock(&hub->mu);
    if (cmd->listener != NULL)
      er_listener_release(cmd->listener);
    if (cmd->exch != NULL)
      er_exch_release(cmd->exch);
    free(cmd);
    return;
  }
  if (hub->cmd_tail != NULL)
    hub->cmd_tail->next = cmd;
  else
    hub->cmd_head = cmd;
  hub->cmd_tail = cmd;
  if (hub->ctx != NULL)
    lws_cancel_service(hub->ctx);
  pthread_mutex_unlock(&hub->mu);
}

/* ── Listener & exchange resource callbacks ────────────────────────────── */

static void er_exch_abort_internal(er_http_exchange* ex,
                                   er_net_error_kind stream_err,
                                   bool notify_lws) {
  er_stream_core* rx = NULL;
  er_stream_core* tx = NULL;
  bool did_abort = false;

  pthread_mutex_lock(&ex->mu);
  if (ex->state != ER_EX_TERMINAL && ex->state != ER_EX_ABORTED) {
    ex->state = ER_EX_ABORTED;
    ex->abort_requested = true;
    did_abort = true;
  }
  if (ex->req_rx != NULL) {
    rx = ex->req_rx;
    er_stream_core_retain(rx);
  }
  if (ex->resp_tx != NULL) {
    tx = ex->resp_tx;
    er_stream_core_retain(tx);
  }
  pthread_mutex_unlock(&ex->mu);

  if (rx != NULL) {
    er_stream_backend_abort_all(rx, stream_err);
    er_stream_core_release(rx);
  }
  if (tx != NULL) {
    er_stream_backend_abort_all(tx, stream_err);
    er_stream_core_release(tx);
  }
  if (did_abort && notify_lws && ex->listener != NULL &&
      ex->listener->hub != NULL) {
    er_hub_push_cmd(ex->listener->hub, ER_LWS_CMD_ABORT_EXCHANGE, NULL, ex,
                    true);
  }
}

static void er_exch_res_close(void* state) {
  er_http_exchange* ex = state;
  /* Spec §9: disposing an exchange handle after response commitment does NOT
   * invalidate a separately retained valid response body write-stream; before
   * commitment (or if no write-stream), abort the exchange. */
  bool should_abort = false;
  pthread_mutex_lock(&ex->mu);
  if (ex->state == ER_EX_WAITING_RESPONSE || ex->state == ER_EX_QUEUED)
    should_abort = true;
  pthread_mutex_unlock(&ex->mu);
  if (should_abort)
    er_exch_abort_internal(ex, ER_NET_ERR_CLOSED, true);
}

static void er_exch_res_drop(void* state) {
  er_exch_release((er_http_exchange*)state);
}

static void er_listener_wake_all_accepts_locked(er_http_listener* l,
                                                er_accept_wait_ctx** out_list) {
  *out_list = l->wait_head;
  l->wait_head = l->wait_tail = NULL;
  l->pending_waiter_count = 0;
  for (er_accept_wait_ctx* w = *out_list; w != NULL; w = w->next) {
    w->queued = false;
    w->prev = NULL;
  }
}

static void er_listener_finish_accept_list_closed(er_accept_wait_ctx* head) {
  while (head != NULL) {
    er_accept_wait_ctx* next = head->next;
    head->next = NULL;
    if (er_async_complete(head->wait, er_net_async_build_closed, NULL, NULL)) {
      er_async_wait_release(head->wait);
      er_listener_release(head->listener);
      free(head);
    }
    head = next;
  }
}

static void er_listener_res_close(void* state) {
  er_http_listener* l = state;
  er_accept_wait_ctx* waiters = NULL;
  bool send_close = false;
  pthread_mutex_lock(&l->mu);
  if (l->state != ER_LS_CLOSED) {
    l->state = ER_LS_CLOSED;
    send_close = true;
  }
  er_listener_wake_all_accepts_locked(l, &waiters);
  pthread_mutex_unlock(&l->mu);
  er_listener_finish_accept_list_closed(waiters);
  if (send_close && l->hub != NULL)
    er_hub_push_cmd(l->hub, ER_LWS_CMD_CLOSE_LISTENER, l, NULL, true);
}

static void er_listener_res_drop(void* state) {
  er_listener_release((er_http_listener*)state);
}

/* ── Stream backend ops for HTTP request RX & response TX ──────────────── */

static void er_http_rx_consumed(void* ctx, er_stream_core* core) {
  er_http_exchange* ex = ctx;
  size_t avail = er_stream_backend_rx_avail(core);
  bool paused = __atomic_load_n(&ex->rx_paused_atomic, __ATOMIC_ACQUIRE);
  if ((paused && avail > 0) || avail >= ER_HTTP_RX_CHUNK_BYTES) {
    if (ex->listener != NULL && ex->listener->hub != NULL)
      er_hub_push_cmd(ex->listener->hub, ER_LWS_CMD_RX_RESUME, NULL, ex, false);
  }
}

static void er_http_rx_stop(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_http_exchange* ex = ctx;
  __atomic_store_n(&ex->rx_stopped_atomic, true, __ATOMIC_RELEASE);
  if (ex->listener != NULL && ex->listener->hub != NULL)
    er_hub_push_cmd(ex->listener->hub, ER_LWS_CMD_RX_RESUME, NULL, ex, false);
}

static void er_http_rx_abort(void* ctx, er_stream_core* core, bool is_write,
                             bool has_code, uint32_t code) {
  AX_UNUSED(core);
  AX_UNUSED(is_write);
  AX_UNUSED(has_code);
  AX_UNUSED(code);
  er_exch_abort_internal((er_http_exchange*)ctx, ER_NET_ERR_CLOSED, true);
}

static void er_http_stream_drop(void* ctx) {
  er_exch_release((er_http_exchange*)ctx);
}

static const er_stream_backend_ops er_http_rx_ops = {
    .on_rx_consumed = er_http_rx_consumed,
    .on_stop = er_http_rx_stop,
    .on_abort = er_http_rx_abort,
    .drop = er_http_stream_drop,
};

static void er_http_tx_wake(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_http_exchange* ex = ctx;
  if (ex->listener != NULL && ex->listener->hub != NULL)
    er_hub_push_cmd(ex->listener->hub, ER_LWS_CMD_TX_WAKE, NULL, ex, false);
}

static void er_http_tx_abort(void* ctx, er_stream_core* core, bool is_write,
                             bool has_code, uint32_t code) {
  AX_UNUSED(core);
  AX_UNUSED(is_write);
  AX_UNUSED(has_code);
  AX_UNUSED(code);
  er_exch_abort_internal((er_http_exchange*)ctx, ER_NET_ERR_CLOSED, true);
}

static const er_stream_backend_ops er_http_tx_ops = {
    .on_tx_data = er_http_tx_wake,
    .on_finish = er_http_tx_wake,
    .on_abort = er_http_tx_abort,
    .drop = er_http_stream_drop,
};

/* ── PLAN value builders for HTTP records (GC1-safe, run on scheduler) ─── */

static pl_val er_mk_opt_some(pl_thread* t, pl_val inner) {
  size_t base = t->vsp;
  pl_vpush(t, inner);
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val opt = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return opt;
}

static pl_val er_mk_ip_val(pl_thread* t, const er_ip_addr* ip) {
  size_t base = t->vsp;
  if (ip->family == ER_IP_V4) {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"v4", 2));
    pl_vpush(t, er_net_mk_bar(t, ip->bytes, 4));
  } else {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"v6", 2));
    pl_vpush(t, er_net_mk_bar(t, ip->bytes, 16));
  }
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return r;
}

static pl_val er_mk_authority_val(pl_thread* t, const er_http_authority* auth) {
  size_t base = t->vsp;
  if (auth->is_ip) {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"ip", 2));
    pl_vpush(t, er_mk_ip_val(t, &auth->ip));
  } else {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"dns", 3));
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)auth->host_lower,
                                  strlen(auth->host_lower)));
  }
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val host_v = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  pl_vpush(t, host_v);

  if (auth->has_port) {
    pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
    PL_GC_FORBID(t);
    pl_val pv = pl_mk_nat_u64(t, auth->port);
    pl_val popt = pl_mk_app_from(t, 0, 1, &pv);
    PL_GC_ALLOW(t);
    pl_vpush(t, popt);
  } else {
    pl_vpush(t, 0);
  }

  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

static pl_val er_mk_peer_info_val(pl_thread* t, const er_peer_info* p) {
  size_t base = t->vsp;
  /* version = "h1_1" */
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"h1_1", 4));

  /* peer-address */
  if (p->addr_kind == ER_PEER_INET) {
    size_t ab = t->vsp;
    pl_vpush(t, er_mk_ip_val(t, &p->ip));
    pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val elems[2] = {t->vstack[ab], pl_mk_nat_u64(t, p->port)};
    pl_val inner = pl_mk_app_from(t, 0, 2, elems);
    PL_GC_ALLOW(t);
    t->vsp = ab;
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"inet", 4));
    pl_vpush(t, inner);
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val addr = pl_mk_app_from(t, 0, 2, &t->vstack[ab]);
    PL_GC_ALLOW(t);
    t->vsp = ab;
    pl_vpush(t, addr);
  } else if (p->addr_kind == ER_PEER_LOCAL) {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"local", 5));
  } else {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"unavailable", 11));
  }

  /* tls: opt[tls-peer] */
  if (!p->has_tls) {
    pl_vpush(t, 0);
  } else {
    size_t tb = t->vsp;
    if (p->has_sni)
      pl_vpush(t, er_mk_opt_some(t, pl_nat_from_bytes(t, (const uint8_t*)p->sni,
                                                      strlen(p->sni))));
    else
      pl_vpush(t, 0);
    if (p->has_alpn)
      pl_vpush(t, er_mk_opt_some(t, er_net_mk_bar(t, p->alpn, p->alpn_len)));
    else
      pl_vpush(t, 0);
    if (p->has_cert_fp)
      pl_vpush(t, er_mk_opt_some(t, er_net_mk_bar(t, p->cert_fp, 32)));
    else
      pl_vpush(t, 0);
    pl_vpush(t, p->cert_verified ? 1 : 0);
    pl_gc_reserve(t, PL_APP_CELLS(4) + PL_APP_CELLS(1));
    PL_GC_FORBID(t);
    pl_val tp = pl_mk_app_from(t, 0, 4, &t->vstack[tb]);
    pl_val topt = pl_mk_app_from(t, 0, 1, &tp);
    PL_GC_ALLOW(t);
    t->vsp = tb;
    pl_vpush(t, topt);
  }

  pl_gc_reserve(t, PL_APP_CELLS(3));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 3, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

static pl_val er_mk_request_val(pl_thread* t, er_actor* owner,
                                er_http_exchange* ex) {
  size_t base = t->vsp;

  /* 0: exchange handle (actor-owned) */
  er_exch_retain(ex);
  pl_vpush(t, er_resource_new_owned(owner, &er_http_exchange_kind, ex,
                                    er_exch_res_close, er_exch_res_drop));

  /* 1: head = (0 method origin target headers) */
  {
    size_t hb = t->vsp;
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)ex->method,
                                  strlen(ex->method)));

    /* origin = (0 scheme authority) */
    {
      size_t ob = t->vsp;
      const char* sc = ex->is_https ? "https" : "http";
      pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)sc, strlen(sc)));
      pl_vpush(t, er_mk_authority_val(t, &ex->req_authority));
      pl_gc_reserve(t, PL_APP_CELLS(2));
      PL_GC_FORBID(t);
      pl_val orig = pl_mk_app_from(t, 0, 2, &t->vstack[ob]);
      PL_GC_ALLOW(t);
      t->vsp = ob;
      pl_vpush(t, orig);
    }

    /* target = (0 "origin" path-query-bar) | "asterisk" */
    if (ex->target_is_asterisk) {
      pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"asterisk", 8));
    } else {
      size_t tb = t->vsp;
      pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"origin", 6));
      pl_vpush(t, er_net_mk_bar(t, ex->path_query, ex->path_query_len));
      pl_gc_reserve(t, PL_APP_CELLS(2));
      PL_GC_FORBID(t);
      pl_val tgt = pl_mk_app_from(t, 0, 2, &t->vstack[tb]);
      PL_GC_ALLOW(t);
      t->vsp = tb;
      pl_vpush(t, tgt);
    }

    /* headers = 0 | (0 (0 name val-bar) ...) */
    if (ex->req_hdr_count == 0) {
      pl_vpush(t, 0);
    } else {
      size_t listb = t->vsp;
      for (size_t i = 0; i < ex->req_hdr_count; i++) {
        size_t kvb = t->vsp;
        pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)ex->req_hdrs[i].name,
                                      ex->req_hdrs[i].name_len));
        pl_vpush(
            t, er_net_mk_bar(t, ex->req_hdrs[i].val, ex->req_hdrs[i].val_len));
        pl_gc_reserve(t, PL_APP_CELLS(2));
        PL_GC_FORBID(t);
        pl_val kv = pl_mk_app_from(t, 0, 2, &t->vstack[kvb]);
        PL_GC_ALLOW(t);
        t->vsp = kvb;
        pl_vpush(t, kv);
      }
      pl_gc_reserve(t, PL_APP_CELLS((uint32_t)ex->req_hdr_count));
      PL_GC_FORBID(t);
      pl_val hrow =
          pl_mk_app_from(t, 0, (uint32_t)ex->req_hdr_count, &t->vstack[listb]);
      PL_GC_ALLOW(t);
      t->vsp = listb;
      pl_vpush(t, hrow);
    }

    pl_gc_reserve(t, PL_APP_CELLS(4));
    PL_GC_FORBID(t);
    pl_val head = pl_mk_app_from(t, 0, 4, &t->vstack[hb]);
    PL_GC_ALLOW(t);
    t->vsp = hb;
    pl_vpush(t, head);
  }

  /* 2: recv-body = (0 length-opt rx-opt) */
  {
    size_t bb = t->vsp;
    if (ex->has_req_content_len) {
      pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
      PL_GC_FORBID(t);
      pl_val lv = pl_mk_nat_u64(t, ex->req_content_len);
      pl_val lopt = pl_mk_app_from(t, 0, 1, &lv);
      PL_GC_ALLOW(t);
      pl_vpush(t, lopt);
    } else {
      pl_vpush(t, 0);
    }
    if (ex->has_req_body && ex->req_rx != NULL)
      pl_vpush(t, er_mk_opt_some(t, er_stream_mint_read(owner, ex->req_rx)));
    else
      pl_vpush(t, 0);
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val body = pl_mk_app_from(t, 0, 2, &t->vstack[bb]);
    PL_GC_ALLOW(t);
    t->vsp = bb;
    pl_vpush(t, body);
  }

  /* 3: peer-info */
  pl_vpush(t, er_mk_peer_info_val(t, &ex->peer));

  /* 4: upgrade-offer */
  if (!ex->ws_offer.present) {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"none", 4));
  } else {
    size_t ub = t->vsp;
    if (ex->ws_offer.subprotocol_count == 0) {
      pl_vpush(t, 0);
    } else {
      size_t sb = t->vsp;
      for (size_t i = 0; i < ex->ws_offer.subprotocol_count; i++) {
        const char* sp = ex->ws_offer.subprotocols[i];
        pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)sp, strlen(sp)));
      }
      pl_gc_reserve(t, PL_APP_CELLS((uint32_t)ex->ws_offer.subprotocol_count));
      PL_GC_FORBID(t);
      pl_val srow = pl_mk_app_from(
          t, 0, (uint32_t)ex->ws_offer.subprotocol_count, &t->vstack[sb]);
      PL_GC_ALLOW(t);
      t->vsp = sb;
      pl_vpush(t, srow);
    }
    if (ex->ws_offer.has_origin_hdr)
      pl_vpush(t,
               er_mk_opt_some(t, er_net_mk_bar(t, ex->ws_offer.origin_hdr,
                                               ex->ws_offer.origin_hdr_len)));
    else
      pl_vpush(t, 0);
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val rec = pl_mk_app_from(t, 0, 2, &t->vstack[ub]);
    PL_GC_ALLOW(t);
    t->vsp = ub;
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"websocket", 9));
    pl_vpush(t, rec);
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val off = pl_mk_app_from(t, 0, 2, &t->vstack[ub]);
    PL_GC_ALLOW(t);
    t->vsp = ub;
    pl_vpush(t, off);
  }

  pl_gc_reserve(t, PL_APP_CELLS(5) + PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val req = pl_mk_app_from(t, 0, 5, &t->vstack[base]);
  pl_val ok = pl_mk_app_from(t, 0, 1, &req);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return ok;
}

typedef struct er_listen_ok_ctx {
  er_actor* owner;
  er_http_listener* listener;
  bool built;
} er_listen_ok_ctx;

static pl_val er_build_listen_ok(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  er_listen_ok_ctx* c = ctx;
  c->built = true;
  er_listener_retain(c->listener);
  pl_val h =
      er_resource_new_owned(c->owner, &er_http_listener_kind, c->listener,
                            er_listener_res_close, er_listener_res_drop);
  return er_net_mk_ok(t, h);
}

static void er_drop_listen_ok(void* ctx) {
  er_listen_ok_ctx* c = ctx;
  /* If the calling actor died or was cancelled before receiving the listener
   * cap (A18), close the listener immediately so no orphan vhost/socket leaks.
   */
  er_http_listener* l = c->listener;
  if (!c->built)
    er_listener_res_close(l);
  er_listener_release(l);
  free(c);
}

typedef struct er_accept_ok_ctx {
  er_actor* owner;
  er_http_exchange* exch;
  bool built;
} er_accept_ok_ctx;

static pl_val er_build_accept_ok(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  er_accept_ok_ctx* c = ctx;
  c->built = true;
  return er_mk_request_val(t, c->owner, c->exch);
}

static void er_drop_accept_ok(void* ctx) {
  er_accept_ok_ctx* c = ctx;
  if (!c->built) {
    /* A18: actor died before receiving accepted exchange -> abort cleanly. */
    er_exch_abort_internal(c->exch, ER_NET_ERR_CLOSED, true);
  }
  er_exch_release(c->exch);
  free(c);
}

/* ── Inbound request header extraction & strict RFC 9110/9112 checks ───── */

typedef struct er_hdr_list_buf {
  er_http_hdr_kv* items;
  size_t count;
  size_t cap;
  size_t total_bytes;
  uint32_t max_fields;
  uint32_t max_bytes;
  bool too_large;
  bool bad_chars;
} er_hdr_list_buf;

static bool er_hdr_buf_push(er_hdr_list_buf* b, const char* name, size_t nlen,
                            const uint8_t* val, size_t vlen) {
  if (nlen == 0)
    return false;
  /* Strip trailing ':' from LWS token names. */
  if (name[nlen - 1] == ':')
    nlen--;
  if (nlen == 0)
    return false;
  /* Trim leading/trailing OWS from value. */
  while (vlen > 0 && (val[0] == ' ' || val[0] == '\t')) {
    val++;
    vlen--;
  }
  while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t'))
    vlen--;
  if (!er_http_valid_header_val(val, vlen)) {
    b->bad_chars = true;
    return false;
  }

  /* Lowercase name and check token validity. */
  char* lname = malloc(nlen + 1);
  ax_assume(lname != NULL, "oom");
  for (size_t i = 0; i < nlen; i++) {
    uint8_t c = (uint8_t)name[i];
    if (!er_http_is_tchar(c)) {
      free(lname);
      b->bad_chars = true;
      return false;
    }
    lname[i] = (char)tolower(c);
  }
  lname[nlen] = '\0';

  if (er_http_is_forbidden_app_header(lname, nlen)) {
    free(lname);
    return true; /* framing/hop-by-hop stripped after dedicated validation */
  }

  if (b->count >= b->max_fields ||
      b->total_bytes + nlen + vlen + 4 > b->max_bytes) {
    free(lname);
    b->too_large = true;
    return false;
  }
  b->total_bytes += nlen + vlen + 4;

  if (b->count == b->cap) {
    size_t ncap = b->cap == 0 ? 16 : b->cap * 2;
    er_http_hdr_kv* ni = realloc(b->items, ncap * sizeof(*ni));
    ax_assume(ni != NULL, "oom");
    b->items = ni;
    b->cap = ncap;
  }
  uint8_t* vc = malloc(vlen > 0 ? vlen : 1);
  ax_assume(vc != NULL, "oom");
  if (vlen > 0)
    memcpy(vc, val, vlen);
  b->items[b->count++] = (er_http_hdr_kv){
      .name = lname, .name_len = nlen, .val = vc, .val_len = vlen};
  return true;
}

typedef struct er_custom_hdr_cb_ctx {
  struct lws* wsi;
  er_hdr_list_buf* buf;
  char** seen_names;
  size_t seen_count;
} er_custom_hdr_cb_ctx;

static void er_custom_hdr_cb(const char* name, int nlen, void* opaque) {
  er_custom_hdr_cb_ctx* c = opaque;
  if (c->buf->too_large || c->buf->bad_chars || nlen <= 0)
    return;
  /* lws_hdr_custom_length / lws_hdr_custom_copy require the header name to end
   * with ':', whereas lws_hdr_custom_name_foreach may pass it without ':'.
   * Also, when multiple unrecognized headers appear adjacently in LWS 4.4.5,
   * `name` may contain earlier "hdr: val\r\n" lines before the final "hdr:". */
  bool has_colon = name[nlen - 1] == ':';
  size_t qlen = (size_t)nlen + (has_colon ? 0 : 1);
  char* qname = malloc(qlen + 1);
  ax_assume(qname != NULL, "oom");
  memcpy(qname, name, (size_t)nlen);
  if (!has_colon)
    qname[nlen] = ':';
  qname[qlen] = '\0';

  int vlen = lws_hdr_custom_length(c->wsi, qname, (int)qlen);
  if (vlen < 0) {
    free(qname);
    return;
  }
  if ((size_t)vlen > c->buf->max_bytes) {
    free(qname);
    c->buf->too_large = true;
    return;
  }
  char* tmp = malloc((size_t)vlen + 1);
  ax_assume(tmp != NULL, "oom");
  int got = lws_hdr_custom_copy(c->wsi, tmp, vlen + 1, qname, (int)qlen);

  /* Split any embedded "\r\n"-terminated lines inside `qname`. */
  const char* cur = qname;
  const char* qend = qname + qlen;
  while (cur < qend) {
    const char* crlf = NULL;
    for (const char* p = cur; p + 1 < qend; p++) {
      if (p[0] == '\r' && p[1] == '\n') {
        crlf = p;
        break;
      }
    }
    if (crlf == NULL)
      break;
    const char* colon = memchr(cur, ':', (size_t)(crlf - cur));
    if (colon == NULL) {
      c->buf->bad_chars = true;
      break;
    }
    size_t hn = (size_t)(colon - cur);
    const uint8_t* hv = (const uint8_t*)(colon + 1);
    size_t hvn = (size_t)(crlf - (colon + 1));
    if (!er_hdr_buf_push(c->buf, cur, hn, hv, hvn))
      break;
    cur = crlf + 2;
  }

  if (!c->buf->too_large && !c->buf->bad_chars && got >= 0 && cur < qend) {
    (void)er_hdr_buf_push(c->buf, cur, (size_t)(qend - cur),
                          (const uint8_t*)tmp, (size_t)got);
  }
  free(tmp);
  free(qname);
}

static bool er_parse_host_header(const char* s, size_t n, bool is_https,
                                 er_http_authority* out) {
  memset(out, 0, sizeof(*out));
  while (n > 0 && (s[0] == ' ' || s[0] == '\t')) {
    s++;
    n--;
  }
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
    n--;
  if (n == 0 || n > ER_HTTP_MAX_HOST_LEN + 8)
    return false;

  const char* host_s = s;
  size_t host_n = n;
  const char* port_s = NULL;
  size_t port_n = 0;

  if (s[0] == '[') {
    const char* close = memchr(s, ']', n);
    if (close == NULL)
      return false;
    host_s = s + 1;
    host_n = (size_t)(close - host_s);
    size_t rem = n - (size_t)(close - s) - 1;
    if (rem > 0) {
      if (close[1] != ':')
        return false;
      port_s = close + 2;
      port_n = rem - 1;
    }
    struct in6_addr in6;
    if (host_n == 0 || host_n >= INET6_ADDRSTRLEN)
      return false;
    char ipbuf[INET6_ADDRSTRLEN];
    memcpy(ipbuf, host_s, host_n);
    ipbuf[host_n] = '\0';
    if (inet_pton(AF_INET6, ipbuf, &in6) != 1)
      return false;
    out->is_ip = true;
    out->ip.family = ER_IP_V6;
    memcpy(out->ip.bytes, &in6, 16);
  } else {
    const char* colon = memchr(s, ':', n);
    if (colon != NULL) {
      /* Reject multiple colons outside brackets. */
      if (memchr(colon + 1, ':', n - (size_t)(colon - s) - 1) != NULL)
        return false;
      host_n = (size_t)(colon - s);
      port_s = colon + 1;
      port_n = n - host_n - 1;
    }
    if (host_n == 0 || host_n > ER_HTTP_MAX_HOST_LEN)
      return false;
    for (size_t i = 0; i < host_n; i++) {
      uint8_t c = (uint8_t)host_s[i];
      if (c <= 0x20 || c >= 0x7f || c == '/' || c == '@' || c == '\\')
        return false;
      out->host_lower[i] = (char)tolower(c);
    }
    out->host_lower[host_n] = '\0';
    struct in_addr in4;
    if (inet_pton(AF_INET, out->host_lower, &in4) == 1) {
      out->is_ip = true;
      out->ip.family = ER_IP_V4;
      memcpy(out->ip.bytes, &in4, 4);
    }
  }

  if (port_s != NULL) {
    uint64_t p = 0;
    if (!er_http_parse_u64_decimal(port_s, port_n, &p) || p == 0 || p > 65535)
      return false;
    out->has_port = true;
    out->port = (uint16_t)p;
  } else {
    out->has_port = false;
    out->port = is_https ? 443 : 80;
  }
  return true;
}

static bool er_authority_matches(const er_http_authority* allowed,
                                 const er_http_authority* actual,
                                 bool is_https) {
  uint16_t eff_allowed =
      allowed->has_port ? allowed->port : (is_https ? 443 : 80);
  uint16_t eff_actual = actual->has_port ? actual->port : (is_https ? 443 : 80);
  if (eff_allowed != eff_actual)
    return false;
  if (allowed->is_ip != actual->is_ip)
    return false;
  if (allowed->is_ip) {
    if (allowed->ip.family != actual->ip.family)
      return false;
    size_t len = allowed->ip.family == ER_IP_V4 ? 4 : 16;
    return memcmp(allowed->ip.bytes, actual->ip.bytes, len) == 0;
  }
  return strcmp(allowed->host_lower, actual->host_lower) == 0;
}

static bool er_extract_method_and_uri(struct lws* wsi, char* method_out,
                                      size_t method_cap,
                                      enum lws_token_indexes* uri_tok_out) {
  static const struct {
    enum lws_token_indexes tok;
    const char* name;
  } methods[] = {
      {WSI_TOKEN_GET_URI, "GET"},         {WSI_TOKEN_POST_URI, "POST"},
      {WSI_TOKEN_HEAD_URI, "HEAD"},       {WSI_TOKEN_PUT_URI, "PUT"},
      {WSI_TOKEN_DELETE_URI, "DELETE"},   {WSI_TOKEN_PATCH_URI, "PATCH"},
      {WSI_TOKEN_OPTIONS_URI, "OPTIONS"},
  };
  for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
    if (lws_hdr_total_length(wsi, methods[i].tok) > 0) {
      size_t n = strlen(methods[i].name);
      if (n >= method_cap)
        return false;
      memcpy(method_out, methods[i].name, n + 1);
      *uri_tok_out = methods[i].tok;
      return true;
    }
  }
  return false;
}

static void er_extract_peer_info(struct lws* wsi, er_http_listener* l,
                                 er_peer_info* out) {
  memset(out, 0, sizeof(*out));
  if (l->is_unix) {
    out->addr_kind = ER_PEER_LOCAL;
  } else {
    int fd = lws_get_socket_fd(wsi);
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    if (fd >= 0 && getpeername(fd, (struct sockaddr*)&ss, &slen) == 0) {
      if (ss.ss_family == AF_INET) {
        const struct sockaddr_in* s4 = (const struct sockaddr_in*)&ss;
        out->addr_kind = ER_PEER_INET;
        out->ip.family = ER_IP_V4;
        memcpy(out->ip.bytes, &s4->sin_addr, 4);
        out->port = ntohs(s4->sin_port);
      } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)&ss;
        out->addr_kind = ER_PEER_INET;
        out->ip.family = ER_IP_V6;
        memcpy(out->ip.bytes, &s6->sin6_addr, 16);
        out->port = ntohs(s6->sin6_port);
      } else {
        out->addr_kind = ER_PEER_UNAVAILABLE;
      }
    } else {
      out->addr_kind = ER_PEER_UNAVAILABLE;
    }
  }

  SSL* ssl = lws_get_ssl(wsi);
  if (ssl != NULL) {
    out->has_tls = true;
    const char* sni = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (sni != NULL && sni[0] != '\0') {
      size_t slen = strlen(sni);
      if (slen > ER_HTTP_MAX_HOST_LEN)
        slen = ER_HTTP_MAX_HOST_LEN;
      for (size_t i = 0; i < slen; i++)
        out->sni[i] = (char)tolower((unsigned char)sni[i]);
      out->sni[slen] = '\0';
      out->has_sni = true;
    }
    const unsigned char* alpn = NULL;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ssl, &alpn, &alpn_len);
    if (alpn != NULL && alpn_len > 0 && alpn_len <= sizeof(out->alpn)) {
      memcpy(out->alpn, alpn, alpn_len);
      out->alpn_len = alpn_len;
      out->has_alpn = true;
    }
    X509* cert = SSL_get1_peer_certificate(ssl);
    if (cert != NULL) {
      unsigned int dlen = 0;
      if (X509_digest(cert, EVP_sha256(), out->cert_fp, &dlen) == 1 &&
          dlen == 32) {
        out->has_cert_fp = true;
      }
      out->cert_verified = SSL_get_verify_result(ssl) == X509_V_OK;
      X509_free(cert);
    }
  }
}

/* ── Listener exchange tracking & drain completion ─────────────────────── */

static void er_listener_link_active_locked(er_http_listener* l,
                                           er_http_exchange* ex) {
  ax_assume(!ex->in_active_list, "exchange already in active list");
  ex->active_prev = NULL;
  ex->active_next = l->active_head;
  if (l->active_head != NULL)
    l->active_head->active_prev = ex;
  l->active_head = ex;
  ex->in_active_list = true;
  l->active_exchanges++;
}

static void er_listener_unlink_active_locked(er_http_listener* l,
                                             er_http_exchange* ex) {
  if (!ex->in_active_list)
    return;
  if (ex->active_prev != NULL)
    ex->active_prev->active_next = ex->active_next;
  else
    l->active_head = ex->active_next;
  if (ex->active_next != NULL)
    ex->active_next->active_prev = ex->active_prev;
  ex->active_prev = ex->active_next = NULL;
  ex->in_active_list = false;
  ax_assume(l->active_exchanges > 0, "active_exchanges underflow");
  l->active_exchanges--;
}

static void er_listener_remove_admitted_locked(er_http_listener* l,
                                               er_http_exchange* target) {
  if (!target->in_admitted_q)
    return;
  er_http_exchange* prev = NULL;
  for (er_http_exchange* cur = l->admitted_head; cur != NULL;
       cur = cur->qnext) {
    if (cur == target) {
      if (prev != NULL)
        prev->qnext = cur->qnext;
      else
        l->admitted_head = cur->qnext;
      if (l->admitted_tail == cur)
        l->admitted_tail = prev;
      cur->qnext = NULL;
      cur->in_admitted_q = false;
      ax_assume(l->pending_accept_count > 0, "pending_accept_count underflow");
      l->pending_accept_count--;
      return;
    }
    prev = cur;
  }
}

static bool er_listener_is_open(er_http_listener* l) {
  pthread_mutex_lock(&l->mu);
  bool open = (l->state == ER_LS_OPEN);
  pthread_mutex_unlock(&l->mu);
  return open;
}

static void er_hub_unlink_listener_lws(er_lws_hub* hub, er_http_listener* l) {
  if (hub == NULL || l == NULL)
    return;
  er_http_listener** pp = &hub->listeners_head;
  while (*pp != NULL) {
    if (*pp == l) {
      *pp = l->hub_next;
      l->hub_next = NULL;
      return;
    }
    pp = &(*pp)->hub_next;
  }
}

static void er_lws_destroy_listener_vhost(er_http_listener* l) {
  if (l == NULL || l->vh == NULL)
    return;
  er_hub_unlink_listener_lws(l->hub, l);
  struct lws_vhost* vh = l->vh;
  l->vh = NULL;
  lws_vhost_destroy(vh);
  if (l->owns_unix_file && l->unix_path != NULL) {
    (void)unlink(l->unix_path);
    l->owns_unix_file = false;
  }
  er_listener_release(l); /* vhost ref */
}

static void er_listener_check_drain_done_lws(er_http_listener* l) {
  er_close_wait_ctx* cw = NULL;
  bool should_destroy_vh = false;
  pthread_mutex_lock(&l->mu);
  if (l->state == ER_LS_DRAINING && l->active_exchanges == 0) {
    l->state = ER_LS_CLOSED;
    cw = l->close_waiter;
    l->close_waiter = NULL;
    should_destroy_vh = l->vh != NULL;
  }
  pthread_mutex_unlock(&l->mu);

  if (should_destroy_vh)
    er_lws_destroy_listener_vhost(l);
  if (cw != NULL) {
    if (er_async_complete(cw->wait, er_net_async_build_unit_ok, NULL, NULL)) {
      er_async_wait_release(cw->wait);
      er_listener_release(cw->listener);
      free(cw);
    }
  }
}

/* ── LWS HTTP protocol callback (runs ONLY on LWS owner thread) ────────── */

static int er_lws_send_headers(struct lws* wsi, er_http_exchange* ex) {
  size_t cap = LWS_PRE + ex->listener->limits.header_bytes + 1024;
  unsigned char* buf = malloc(cap);
  ax_assume(buf != NULL, "oom");
  unsigned char* start = buf + LWS_PRE;
  unsigned char* p = start;
  unsigned char* end = buf + cap - LWS_PRE;

  int rc = lws_add_http_header_status(
      wsi, (unsigned int)ex->resp_status | LWSAHH_FLAG_NO_SERVER_NAME, &p, end);
  if (rc != 0)
    goto fail;

  for (size_t i = 0; i < ex->resp_hdr_count; i++) {
    const er_http_hdr_kv* h = &ex->resp_hdrs[i];
    char* nc = malloc(h->name_len + 2);
    ax_assume(nc != NULL, "oom");
    memcpy(nc, h->name, h->name_len);
    nc[h->name_len] = ':';
    nc[h->name_len + 1] = '\0';
    rc = lws_add_http_header_by_name(wsi, (const unsigned char*)nc, h->val,
                                     (int)h->val_len, &p, end);
    free(nc);
    if (rc != 0)
      goto fail;
  }

  bool is_head = strcmp(ex->method, "HEAD") == 0;
  if (ex->resp_status == 204) {
    /* RFC 9110 §15.3.5: 204 MUST NOT send Content-Length or TE. */
  } else if (is_head || ex->resp_status == 304) {
    if (ex->resp_body_mode == ER_SB_FIXED) {
      rc = lws_add_http_header_content_length(
          wsi, (lws_filepos_t)ex->resp_fixed_len, &p, end);
      if (rc != 0)
        goto fail;
    }
  } else if (ex->resp_body_mode == ER_SB_NONE) {
    rc = lws_add_http_header_content_length(wsi, 0, &p, end);
    if (rc != 0)
      goto fail;
  } else if (ex->resp_body_mode == ER_SB_FIXED) {
    rc = lws_add_http_header_content_length(
        wsi, (lws_filepos_t)ex->resp_fixed_len, &p, end);
    if (rc != 0)
      goto fail;
  } else {
    rc = lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING,
                                      (const unsigned char*)"chunked", 7, &p,
                                      end);
    if (rc != 0)
      goto fail;
  }

  /* If client requested Connection: close, request body was not fully consumed,
   * or listener is draining, close connection cleanly after response. */
  bool force_close =
      ex->client_wants_close ||
      (ex->has_req_body &&
       (!ex->req_body_eof ||
        __atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))) ||
      !er_listener_is_open(ex->listener);
  if (force_close) {
    rc = lws_add_http_header_by_token(
        wsi, WSI_TOKEN_CONNECTION, (const unsigned char*)"close", 5, &p, end);
    if (rc != 0)
      goto fail;
  }

  rc = lws_finalize_write_http_header(wsi, start, &p, end);
  free(buf);
  if (rc != 0)
    return -1;
  ex->resp_headers_sent = true;
  return 0;

fail:
  free(buf);
  return -1;
}

static int er_lws_flush_tx_wire(struct lws* wsi, er_http_exchange* ex,
                                enum lws_write_protocol proto) {
  if (ex->tx_wire_off >= ex->tx_wire_len)
    return 0;
  size_t rem = ex->tx_wire_len - ex->tx_wire_off;
  int n =
      lws_write(wsi, ex->tx_wire_buf + LWS_PRE + ex->tx_wire_off, rem, proto);
  if (n < 0)
    return -1;
  ex->tx_wire_off += (size_t)n;
  if (ex->tx_wire_off >= ex->tx_wire_len) {
    free(ex->tx_wire_buf);
    ex->tx_wire_buf = NULL;
    ex->tx_wire_len = ex->tx_wire_off = 0;
  }
  return 0;
}

static void er_lws_pump_rx_overflow(struct lws* wsi, er_http_exchange* ex) {
  if (ex->req_rx == NULL)
    return;
  if (__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE)) {
    free(ex->rx_overflow);
    ex->rx_overflow = NULL;
    ex->rx_overflow_len = ex->rx_overflow_off = 0;
    if (ex->rx_paused) {
      ex->rx_paused = false;
      __atomic_store_n(&ex->rx_paused_atomic, false, __ATOMIC_RELEASE);
      lws_rx_flow_control(wsi, 1);
    }
    return;
  }
  if (ex->rx_overflow != NULL && ex->rx_overflow_off < ex->rx_overflow_len) {
    size_t rem = ex->rx_overflow_len - ex->rx_overflow_off;
    size_t pushed = er_stream_backend_push_rx(
        ex->req_rx, ex->rx_overflow + ex->rx_overflow_off, rem);
    ex->rx_overflow_off += pushed;
    if (ex->rx_overflow_off >= ex->rx_overflow_len) {
      free(ex->rx_overflow);
      ex->rx_overflow = NULL;
      ex->rx_overflow_len = ex->rx_overflow_off = 0;
    }
  }
  if (ex->rx_overflow == NULL && ex->rx_paused) {
    size_t avail = er_stream_backend_rx_avail(ex->req_rx);
    if (avail >= ER_HTTP_RX_CHUNK_BYTES) {
      ex->rx_paused = false;
      __atomic_store_n(&ex->rx_paused_atomic, false, __ATOMIC_RELEASE);
      lws_rx_flow_control(wsi, 1);
    }
  }
}

static int er_lws_reject(struct lws* wsi, unsigned int status,
                         const char* reason) {
  if (lws_return_http_status(wsi, status, reason) != 0)
    return -1;
  return -1; /* close after rejected/invalid request */
}

static bool er_http_append_target_bytes(uint8_t** buf, size_t* len, size_t* cap,
                                        size_t max_bytes, const char* src,
                                        size_t n, bool escape_amp) {
  static const char hex[] = "0123456789ABCDEF";
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)src[i];
    bool need_esc =
        (c <= 0x20 || c >= 0x7f || c == '#' || (escape_amp && c == '&'));
    size_t add = need_esc ? 3 : 1;
    if (*len + add > max_bytes)
      return false;
    if (*len + add > *cap) {
      size_t ncap = *cap == 0 ? 128 : *cap * 2;
      while (ncap < *len + add)
        ncap *= 2;
      uint8_t* nb = realloc(*buf, ncap);
      ax_assume(nb != NULL, "oom");
      *buf = nb;
      *cap = ncap;
    }
    if (need_esc) {
      (*buf)[(*len)++] = '%';
      (*buf)[(*len)++] = (uint8_t)hex[(c >> 4) & 0xfu];
      (*buf)[(*len)++] = (uint8_t)hex[c & 0xfu];
    } else {
      (*buf)[(*len)++] = c;
    }
  }
  return true;
}

static int er_lws_handle_http(struct lws* wsi, er_http_listener* l,
                              er_wsi_pss* pss, void* in, size_t len) {
  /* Reject if listener is draining or closed. */
  pthread_mutex_lock(&l->mu);
  bool accepting = (l->state == ER_LS_OPEN);
  bool at_exch_cap = l->active_exchanges >= l->limits.concurrent_exchanges;
  bool at_queue_cap = (l->wait_head == NULL &&
                       l->pending_accept_count >= l->limits.pending_accepts);
  pthread_mutex_unlock(&l->mu);
  if (!accepting || at_exch_cap || at_queue_cap)
    return er_lws_reject(wsi, HTTP_STATUS_SERVICE_UNAVAILABLE, "overloaded");

  /* Method & target validation. Read raw (undecoded) path from uri_tok so
   * percent-encoding is preserved verbatim (spec §5 / A04). */
  AX_UNUSED(in);
  AX_UNUSED(len);
  char method[ER_HTTP_MAX_METHOD_LEN + 1] = {0};
  enum lws_token_indexes uri_tok = WSI_TOKEN_GET_URI;
  if (!er_extract_method_and_uri(wsi, method, sizeof(method), &uri_tok))
    return er_lws_reject(wsi, HTTP_STATUS_METHOD_NOT_ALLOWED, "method");

  int raw_path_len = lws_hdr_total_length(wsi, uri_tok);
  if (raw_path_len <= 0)
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "bad target");
  if ((size_t)raw_path_len > l->limits.request_target_bytes)
    return er_lws_reject(wsi, HTTP_STATUS_REQ_URI_TOO_LONG, "uri too long");

  char* raw_path = malloc((size_t)raw_path_len + 1);
  ax_assume(raw_path != NULL, "oom");
  int copied_path = lws_hdr_copy(wsi, raw_path, raw_path_len + 1, uri_tok);
  if (copied_path <= 0) {
    free(raw_path);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "bad target");
  }
  const char* path_s = raw_path;
  size_t path_n = (size_t)copied_path;
  bool is_asterisk = (path_n == 1 && path_s[0] == '*');
  if (is_asterisk) {
    if (strcmp(method, "OPTIONS") != 0) {
      free(raw_path);
      return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "bad target");
    }
  } else {
    if (path_n == 0 || path_s[0] != '/') {
      free(raw_path);
      return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "bad target");
    }
  }

  /* Reconstruct path + query from uri_tok and WSI_TOKEN_HTTP_URI_ARGS
   * fragments. LWS urldecodes %XX in-place into these tokens, so re-escape
   * bytes that cannot appear raw in an RFC 3986 path/query fragment (including
   * '&' decoded from %26 inside a query fragment). */
  int uri_args_total = lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_URI_ARGS);
  uint8_t* pq = NULL;
  size_t pq_len = 0;
  size_t pq_cap = 0;
  if (!is_asterisk) {
    if (!er_http_append_target_bytes(&pq, &pq_len, &pq_cap,
                                     l->limits.request_target_bytes, path_s,
                                     path_n, false)) {
      free(pq);
      free(raw_path);
      return er_lws_reject(wsi, HTTP_STATUS_REQ_URI_TOO_LONG, "uri too long");
    }
    if (uri_args_total > 0) {
      if (!er_http_append_target_bytes(&pq, &pq_len, &pq_cap,
                                       l->limits.request_target_bytes, "?", 1,
                                       false)) {
        free(pq);
        free(raw_path);
        return er_lws_reject(wsi, HTTP_STATUS_REQ_URI_TOO_LONG, "uri too long");
      }
      size_t qcap = (size_t)uri_args_total + 64;
      char* fbuf = malloc(qcap);
      ax_assume(fbuf != NULL, "oom");
      bool first_q = true;
      for (int fi = 0;; fi++) {
        int fl = lws_hdr_copy_fragment(wsi, fbuf, (int)qcap,
                                       WSI_TOKEN_HTTP_URI_ARGS, fi);
        if (fl < 0)
          break;
        if (!first_q) {
          if (!er_http_append_target_bytes(&pq, &pq_len, &pq_cap,
                                           l->limits.request_target_bytes, "&",
                                           1, false)) {
            free(fbuf);
            free(pq);
            free(raw_path);
            return er_lws_reject(wsi, HTTP_STATUS_REQ_URI_TOO_LONG,
                                 "uri too long");
          }
        }
        first_q = false;
        if (!er_http_append_target_bytes(&pq, &pq_len, &pq_cap,
                                         l->limits.request_target_bytes, fbuf,
                                         (size_t)fl, true)) {
          free(fbuf);
          free(pq);
          free(raw_path);
          return er_lws_reject(wsi, HTTP_STATUS_REQ_URI_TOO_LONG,
                               "uri too long");
        }
      }
      free(fbuf);
    }
  }
  free(raw_path);

  /* Strict Host / authority validation (§3 & A05). */
  char host_buf[ER_HTTP_MAX_HOST_LEN + 16];
  int host_len = lws_hdr_copy_fragment(wsi, host_buf, (int)sizeof(host_buf),
                                       WSI_TOKEN_HOST, 0);
  if (host_len <= 0) {
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "missing host");
  }
  char host_dup[16];
  if (lws_hdr_copy_fragment(wsi, host_dup, (int)sizeof(host_dup),
                            WSI_TOKEN_HOST, 1) >= 0) {
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "duplicate host");
  }
  er_http_authority req_auth;
  if (!er_parse_host_header(host_buf, (size_t)host_len, l->has_tls,
                            &req_auth)) {
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "invalid host");
  }
  bool auth_ok = false;
  for (size_t i = 0; i < l->authority_count; i++) {
    if (er_authority_matches(&l->authorities[i], &req_auth, l->has_tls)) {
      auth_ok = true;
      break;
    }
  }
  if (!auth_ok) {
    free(pq);
    return er_lws_reject(wsi, 421, "misdirected authority");
  }

  /* Strict Content-Length & Transfer-Encoding validation (A05). */
  bool has_cl = false;
  uint64_t cl_val = 0;
  for (int fi = 0;; fi++) {
    char cl_buf[64];
    int cl_n = lws_hdr_copy_fragment(wsi, cl_buf, (int)sizeof(cl_buf),
                                     WSI_TOKEN_HTTP_CONTENT_LENGTH, fi);
    if (cl_n < 0)
      break;
    uint64_t parsed = 0;
    if (!er_http_parse_u64_decimal(cl_buf, (size_t)cl_n, &parsed)) {
      free(pq);
      return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "bad content-length");
    }
    if (has_cl && parsed != cl_val) {
      free(pq);
      return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST,
                           "conflicting content-length");
    }
    has_cl = true;
    cl_val = parsed;
  }

  bool has_te = false;
  for (int fi = 0;; fi++) {
    char te_buf[128];
    int te_n = lws_hdr_copy_fragment(wsi, te_buf, (int)sizeof(te_buf),
                                     WSI_TOKEN_HTTP_TRANSFER_ENCODING, fi);
    if (te_n < 0)
      break;
    if (!er_http_ci_eq(te_buf, (size_t)te_n, "chunked")) {
      free(pq);
      return er_lws_reject(wsi, HTTP_STATUS_NOT_IMPLEMENTED,
                           "unsupported transfer-encoding");
    }
    has_te = true;
  }
  if (has_cl && has_te) {
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "conflicting CL and TE");
  }
  if (has_cl && l->limits.has_request_body_bytes &&
      cl_val > l->limits.request_body_bytes) {
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_REQ_ENTITY_TOO_LARGE,
                         "body too large");
  }

  /* Expect header validation (§6). */
  char exp_buf[64];
  int exp_n =
      lws_hdr_copy(wsi, exp_buf, (int)sizeof(exp_buf), WSI_TOKEN_HTTP_EXPECT);
  if (exp_n > 0 && !er_http_ci_eq(exp_buf, (size_t)exp_n, "100-continue")) {
    free(pq);
    return er_lws_reject(wsi, 417, "expectation failed");
  }

  /* Collect semantic headers (known tokens + custom headers, preserving order
   * & duplicates per A04, enforcing header-bytes & header-fields per A06). */
  er_hdr_list_buf hbuf = {
      .max_fields = l->limits.header_fields,
      .max_bytes = l->limits.header_bytes,
  };
  for (int tok = 0; tok < (int)_WSI_TOKEN_CLIENT_SENT_PROTOCOLS; tok++) {
    if (tok == WSI_TOKEN_GET_URI || tok == WSI_TOKEN_POST_URI ||
        tok == WSI_TOKEN_HEAD_URI || tok == WSI_TOKEN_PUT_URI ||
        tok == WSI_TOKEN_DELETE_URI || tok == WSI_TOKEN_PATCH_URI ||
        tok == WSI_TOKEN_OPTIONS_URI || tok == WSI_TOKEN_HTTP ||
        tok == WSI_TOKEN_HTTP1_0 || tok == WSI_TOKEN_HTTP_URI_ARGS ||
        tok == WSI_TOKEN_CONNECT)
      continue;
    int tlen = lws_hdr_total_length(wsi, (enum lws_token_indexes)tok);
    if (tlen <= 0)
      continue;
    const unsigned char* tname =
        lws_token_to_string((enum lws_token_indexes)tok);
    if (tname == NULL)
      continue;
    size_t tnlen = strlen((const char*)tname);
    for (int fi = 0;; fi++) {
      size_t vcap = (size_t)tlen + 16;
      if (vcap > l->limits.header_bytes + 16)
        vcap = l->limits.header_bytes + 16;
      char* vbuf = malloc(vcap);
      ax_assume(vbuf != NULL, "oom");
      int fl = lws_hdr_copy_fragment(wsi, vbuf, (int)vcap,
                                     (enum lws_token_indexes)tok, fi);
      if (fl < 0) {
        free(vbuf);
        break;
      }
      bool ok = er_hdr_buf_push(&hbuf, (const char*)tname, tnlen,
                                (const uint8_t*)vbuf, (size_t)fl);
      free(vbuf);
      if (!ok)
        break;
    }
    if (hbuf.too_large || hbuf.bad_chars)
      break;
  }
  if (!hbuf.too_large && !hbuf.bad_chars) {
    er_custom_hdr_cb_ctx cctx = {.wsi = wsi, .buf = &hbuf};
    (void)lws_hdr_custom_name_foreach(wsi, er_custom_hdr_cb, &cctx);
  }
  if (hbuf.too_large) {
    er_http_hdrs_free(hbuf.items, hbuf.count);
    free(pq);
    return er_lws_reject(wsi, 431, "headers too large");
  }
  if (hbuf.bad_chars) {
    er_http_hdrs_free(hbuf.items, hbuf.count);
    free(pq);
    return er_lws_reject(wsi, HTTP_STATUS_BAD_REQUEST, "invalid header");
  }

  /* Construct exchange object. */
  er_http_exchange* ex = calloc(1, sizeof(*ex));
  ax_assume(ex != NULL, "oom");
  ax_assume(pthread_mutex_init(&ex->mu, NULL) == 0, "pthread_mutex_init");
  er_listener_retain(l);
  ex->listener = l;
  __atomic_store_n(&ex->refs, 1u, __ATOMIC_RELAXED); /* pss ref */
  ex->state = ER_EX_QUEUED;
  memcpy(ex->method, method, sizeof(method));
  ex->is_https = l->has_tls;
  ex->req_authority = req_auth;
  ex->target_is_asterisk = is_asterisk;
  ex->path_query = pq;
  ex->path_query_len = pq_len;
  ex->req_hdrs = hbuf.items;
  ex->req_hdr_count = hbuf.count;
  ex->has_req_content_len = has_cl;
  ex->req_content_len = cl_val;
  ex->req_is_chunked = has_te;
  ex->has_req_body = has_te || (has_cl && cl_val > 0);
  {
    char conn_buf[128];
    int cn = lws_hdr_copy(wsi, conn_buf, (int)sizeof(conn_buf),
                          WSI_TOKEN_CONNECTION);
    if (cn > 0) {
      for (int i = 0; i < cn; i++)
        conn_buf[i] = (char)tolower((unsigned char)conn_buf[i]);
      if (strstr(conn_buf, "close") != NULL)
        ex->client_wants_close = true;
    }
  }
  ex->admitted_ns = ax_monotonic_ns();
  ex->wsi = wsi;
  er_extract_peer_info(wsi, l, &ex->peer);

  if (ex->has_req_body) {
    er_exch_retain(ex); /* stream backend_ctx ref */
    uint32_t rx_cap = l->limits.stream_rx_bytes;
    if (rx_cap < ER_HTTP_RX_CHUNK_BYTES * 2)
      rx_cap = (uint32_t)(ER_HTTP_RX_CHUNK_BYTES * 2);
    er_stream_spec rspec = {
        .rx_cap = rx_cap,
        .tx_cap = 64,
        .has_fixed_rx = has_cl,
        .fixed_rx_len = cl_val,
        .coupled_abort = true,
        .ops = &er_http_rx_ops,
        .backend_ctx = ex,
    };
    ex->req_rx = er_stream_core_new(l->sys, &rspec);
  } else {
    ex->req_body_eof = true;
  }

  /* Deliver to oldest FIFO accept waiter, or enqueue in pending_accepts. */
  er_accept_wait_ctx* done_waiters = NULL;
  bool delivered = false;
  bool rejected = false;
  pthread_mutex_lock(&l->mu);
  if (l->state != ER_LS_OPEN ||
      l->active_exchanges >= l->limits.concurrent_exchanges) {
    rejected = true;
  } else {
    while (l->wait_head != NULL) {
      er_accept_wait_ctx* w = l->wait_head;
      l->wait_head = w->next;
      if (l->wait_head != NULL)
        l->wait_head->prev = NULL;
      else
        l->wait_tail = NULL;
      w->next = w->prev = NULL;
      w->queued = false;
      l->pending_waiter_count--;

      er_accept_ok_ctx* ok = calloc(1, sizeof(*ok));
      ax_assume(ok != NULL, "oom");
      ok->owner = w->actor;
      er_exch_retain(ex);
      ok->exch = ex;

      /* Transition exchange state and link active BEFORE waking the scheduler
       * thread so NetHttpReply cannot race ahead and observe ER_EX_QUEUED. */
      pthread_mutex_lock(&ex->mu);
      ex->state = ER_EX_WAITING_RESPONSE;
      pthread_mutex_unlock(&ex->mu);
      er_listener_link_active_locked(l, ex);

      w->next = done_waiters;
      done_waiters = w;

      if (er_async_complete(w->wait, er_build_accept_ok, er_drop_accept_ok,
                            ok)) {
        delivered = true;
        break;
      }
      /* Waiter already timed out / cancelled before commitment; restore state
       * and retry next waiter. */
      er_listener_unlink_active_locked(l, ex);
      pthread_mutex_lock(&ex->mu);
      ex->state = ER_EX_QUEUED;
      pthread_mutex_unlock(&ex->mu);
      er_exch_release(ex);
      free(ok);
    }
    if (!delivered) {
      if (l->pending_accept_count >= l->limits.pending_accepts) {
        rejected = true;
      } else {
        er_listener_link_active_locked(l, ex);
        ex->qnext = NULL;
        if (l->admitted_tail != NULL)
          l->admitted_tail->qnext = ex;
        else
          l->admitted_head = ex;
        l->admitted_tail = ex;
        ex->in_admitted_q = true;
        l->pending_accept_count++;
      }
    }
  }
  pthread_mutex_unlock(&l->mu);

  while (done_waiters != NULL) {
    er_accept_wait_ctx* next = done_waiters->next;
    er_async_wait_release(done_waiters->wait);
    er_listener_release(done_waiters->listener);
    free(done_waiters);
    done_waiters = next;
  }
  if (rejected) {
    ex->wsi = NULL;
    er_exch_release(ex);
    return er_lws_reject(wsi, HTTP_STATUS_SERVICE_UNAVAILABLE, "overloaded");
  }

  pss->exch = ex;
  return 0;
}

enum {
  ER_SRV_CHK_SIZE_LINE = 0,
  ER_SRV_CHK_DATA,
  ER_SRV_CHK_DATA_CR,
  ER_SRV_CHK_DATA_LF,
  ER_SRV_CHK_TRAILERS,
  ER_SRV_CHK_DONE,
};

static bool er_srv_parse_hex_u64(const char* s, size_t n, uint64_t* out) {
  if (n == 0)
    return false;
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)s[i];
    uint64_t d;
    if (c >= '0' && c <= '9')
      d = (uint64_t)(c - '0');
    else if (c >= 'a' && c <= 'f')
      d = (uint64_t)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      d = (uint64_t)(c - 'A' + 10);
    else
      return false;
    if (v > (UINT64_MAX - d) / 16)
      return false;
    v = v * 16 + d;
  }
  *out = v;
  return true;
}

static int er_lws_deliver_req_body(struct lws* wsi, er_http_listener* l,
                                   er_http_exchange* ex, const uint8_t* data,
                                   size_t len) {
  if (len == 0)
    return 0;
  if (l != NULL && l->limits.has_request_body_bytes &&
      ex->req_body_received + len > l->limits.request_body_bytes) {
    if (ex->req_rx != NULL)
      er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_TOO_LARGE, false, 0);
    return -1;
  }
  ex->req_body_received += len;

  if (ex->req_rx == NULL ||
      __atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))
    return 0;
  er_lws_pump_rx_overflow(wsi, ex);
  size_t pushed = 0;
  if (ex->rx_overflow == NULL && len > 0)
    pushed = er_stream_backend_push_rx(ex->req_rx, data, len);
  if (pushed < len) {
    size_t rem = len - pushed;
    size_t old_rem = ex->rx_overflow != NULL
                         ? (ex->rx_overflow_len - ex->rx_overflow_off)
                         : 0;
    uint8_t* nbuf = malloc(old_rem + rem);
    ax_assume(nbuf != NULL, "oom");
    if (old_rem > 0)
      memcpy(nbuf, ex->rx_overflow + ex->rx_overflow_off, old_rem);
    memcpy(nbuf + old_rem, data + pushed, rem);
    free(ex->rx_overflow);
    ex->rx_overflow = nbuf;
    ex->rx_overflow_len = old_rem + rem;
    ex->rx_overflow_off = 0;
  }
  if (ex->rx_overflow != NULL ||
      er_stream_backend_rx_avail(ex->req_rx) < ER_HTTP_RX_CHUNK_BYTES) {
    if (!ex->rx_paused) {
      ex->rx_paused = true;
      __atomic_store_n(&ex->rx_paused_atomic, true, __ATOMIC_RELEASE);
      lws_rx_flow_control(wsi, 0);
    }
  }
  return 0;
}

static int er_lws_feed_chunked_req(struct lws* wsi, er_http_listener* l,
                                   er_http_exchange* ex, const uint8_t* data,
                                   size_t len) {
  size_t pos = 0;
  while (pos < len && ex->req_chk_state != ER_SRV_CHK_DONE) {
    switch (ex->req_chk_state) {
    case ER_SRV_CHK_SIZE_LINE: {
      uint8_t c = data[pos++];
      if (c == '\n') {
        if (ex->req_chk_line_len == 0 ||
            ex->req_chk_line[ex->req_chk_line_len - 1] != '\r') {
          if (ex->req_rx != NULL)
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false,
                                       0);
          return -1;
        }
        size_t n = ex->req_chk_line_len - 1;
        const char* semi = memchr(ex->req_chk_line, ';', n);
        if (semi != NULL)
          n = (size_t)(semi - ex->req_chk_line);
        while (n > 0 && (ex->req_chk_line[n - 1] == ' ' ||
                         ex->req_chk_line[n - 1] == '\t'))
          n--;
        uint64_t csz = 0;
        if (!er_srv_parse_hex_u64(ex->req_chk_line, n, &csz)) {
          if (ex->req_rx != NULL)
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false,
                                       0);
          return -1;
        }
        ex->req_chk_line_len = 0;
        if (csz == 0) {
          ex->req_chk_state = ER_SRV_CHK_TRAILERS;
          ex->req_chk_trailer_bytes = 0;
          ex->req_chk_trailer_empty = true;
          ex->req_chk_trailer_cr = false;
        } else {
          ex->req_chk_rem = csz;
          ex->req_chk_state = ER_SRV_CHK_DATA;
        }
      } else {
        if (ex->req_chk_line_len + 1 >= sizeof(ex->req_chk_line)) {
          if (ex->req_rx != NULL)
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false,
                                       0);
          return -1;
        }
        ex->req_chk_line[ex->req_chk_line_len++] = (char)c;
      }
      break;
    }
    case ER_SRV_CHK_DATA: {
      size_t avail = len - pos;
      size_t take =
          (uint64_t)avail < ex->req_chk_rem ? avail : (size_t)ex->req_chk_rem;
      if (er_lws_deliver_req_body(wsi, l, ex, data + pos, take) < 0)
        return -1;
      ex->req_chk_rem -= take;
      pos += take;
      if (ex->req_chk_rem == 0)
        ex->req_chk_state = ER_SRV_CHK_DATA_CR;
      break;
    }
    case ER_SRV_CHK_DATA_CR:
      if (data[pos++] != '\r') {
        if (ex->req_rx != NULL)
          er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false, 0);
        return -1;
      }
      ex->req_chk_state = ER_SRV_CHK_DATA_LF;
      break;
    case ER_SRV_CHK_DATA_LF:
      if (data[pos++] != '\n') {
        if (ex->req_rx != NULL)
          er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false, 0);
        return -1;
      }
      ex->req_chk_state = ER_SRV_CHK_SIZE_LINE;
      break;
    case ER_SRV_CHK_TRAILERS: {
      uint8_t c = data[pos++];
      ex->req_chk_trailer_bytes++;
      if (l != NULL && ex->req_chk_trailer_bytes > l->limits.header_bytes) {
        if (ex->req_rx != NULL)
          er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_TOO_LARGE, false,
                                     0);
        return -1;
      }
      if (ex->req_chk_trailer_cr) {
        if (c != '\n') {
          if (ex->req_rx != NULL)
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false,
                                       0);
          return -1;
        }
        if (ex->req_chk_trailer_empty) {
          ex->req_chk_state = ER_SRV_CHK_DONE;
          er_lws_pump_rx_overflow(wsi, ex);
          ex->req_body_eof = true;
          if (ex->req_rx != NULL && ex->rx_overflow == NULL)
            er_stream_backend_eof_rx(ex->req_rx);
          return 0;
        }
        ex->req_chk_trailer_empty = true;
        ex->req_chk_trailer_cr = false;
      } else if (c == '\r') {
        ex->req_chk_trailer_cr = true;
      } else if (c == '\n' || c == 0) {
        if (ex->req_rx != NULL)
          er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PROTOCOL, false, 0);
        return -1;
      } else {
        ex->req_chk_trailer_empty = false;
      }
      break;
    }
    default:
      return 0;
    }
  }
  return 0;
}

static int er_lws_http_callback(struct lws* wsi,
                                enum lws_callback_reasons reason, void* user,
                                void* in, size_t len) {
  er_wsi_pss* pss = user;
  struct lws_vhost* vh = wsi != NULL ? lws_get_vhost(wsi) : NULL;
  er_http_listener* l = vh != NULL ? lws_vhost_user(vh) : NULL;

  switch (reason) {
  case LWS_CALLBACK_OPENSSL_LOAD_EXTRA_SERVER_VERIFY_CERTS: {
    /* Load every PEM CA certificate from cap[tls-trust-store] into the server
     * OpenSSL X509_STORE so mTLS works for both single- and multi-CA bundles.
     */
    struct lws_vhost* svh = (struct lws_vhost*)in;
    er_http_listener* sl = svh != NULL ? lws_vhost_user(svh) : l;
    SSL_CTX* sctx = (SSL_CTX*)user;
    if (sctx != NULL && sl != NULL && sl->require_client_cert &&
        sl->ca_pem != NULL && sl->ca_pem_len > 0) {
      X509_STORE* store = SSL_CTX_get_cert_store(sctx);
      BIO* bio = BIO_new_mem_buf(sl->ca_pem, (int)sl->ca_pem_len);
      if (store != NULL && bio != NULL) {
        for (;;) {
          X509* cert = PEM_read_bio_X509_AUX(bio, NULL, NULL, NULL);
          if (cert == NULL) {
            ERR_clear_error();
            break;
          }
          if (X509_STORE_add_cert(store, cert) != 1)
            ERR_clear_error();
          X509_free(cert);
        }
      }
      if (bio != NULL)
        BIO_free(bio);
    }
    return 0;
  }

  case LWS_CALLBACK_OPENSSL_PERFORM_CLIENT_CERT_VERIFICATION:
    /* len == preverify_ok from OpenSSL; return 0 to accept, 1 to reject. */
    return len == 0 ? 1 : 0;
  case LWS_CALLBACK_HTTP_BIND_PROTOCOL:
    if (pss != NULL) {
      pss->exch = NULL;
      pss->conn_counted = false;
      if (l != NULL) {
        pthread_mutex_lock(&l->mu);
        if (l->state != ER_LS_OPEN ||
            l->active_conns >= l->limits.connections) {
          pthread_mutex_unlock(&l->mu);
          return -1;
        }
        l->active_conns++;
        pss->conn_counted = true;
        pthread_mutex_unlock(&l->mu);
      }
    }
    return 0;

  case LWS_CALLBACK_HTTP:
    if (l == NULL || pss == NULL)
      return -1;
    if (pss->exch != NULL) {
      /* Clean up prior finished exchange on keep-alive connection. */
      er_http_exchange* old = pss->exch;
      pss->exch = NULL;
      old->wsi = NULL;
      pthread_mutex_lock(&l->mu);
      er_listener_unlink_active_locked(l, old);
      pthread_mutex_unlock(&l->mu);
      er_exch_release(old);
    }
    return er_lws_handle_http(wsi, l, pss, in, len);

  case LWS_CALLBACK_HTTP_BODY: {
    if (pss == NULL || pss->exch == NULL)
      return -1;
    er_http_exchange* ex = pss->exch;
    pthread_mutex_lock(&ex->mu);
    bool aborted = (ex->state == ER_EX_ABORTED || ex->abort_requested);
    pthread_mutex_unlock(&ex->mu);
    if (aborted)
      return -1;

    if (ex->req_is_chunked)
      return er_lws_feed_chunked_req(wsi, l, ex, (const uint8_t*)in, len);
    return er_lws_deliver_req_body(wsi, l, ex, (const uint8_t*)in, len);
  }

  case LWS_CALLBACK_HTTP_BODY_COMPLETION: {
    if (pss == NULL || pss->exch == NULL)
      return 0;
    er_http_exchange* ex = pss->exch;
    er_lws_pump_rx_overflow(wsi, ex);
    if (ex->req_is_chunked && ex->req_chk_state != ER_SRV_CHK_DONE) {
      ex->req_body_eof = true;
      if (ex->req_rx != NULL)
        er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_TRUNCATED, false, 0);
      return 0;
    }
    ex->req_body_eof = true;
    if (ex->req_rx != NULL && ex->rx_overflow == NULL)
      er_stream_backend_eof_rx(ex->req_rx);
    return 0;
  }

  case LWS_CALLBACK_HTTP_WRITEABLE: {
    if (pss == NULL || pss->exch == NULL)
      return 0;
    er_http_exchange* ex = pss->exch;

    pthread_mutex_lock(&ex->mu);
    er_exch_state st = ex->state;
    bool aborted = ex->abort_requested;
    pthread_mutex_unlock(&ex->mu);

    if (aborted || st == ER_EX_ABORTED)
      return -1;
    if (st != ER_EX_RESPONSE_COMMITTED)
      return 0;

    /* 1. Emit response status + headers once. */
    if (!ex->resp_headers_sent) {
      if (er_lws_send_headers(wsi, ex) != 0)
        return -1;
      if (ex->resp_no_wire_body) {
        bool keep_alive_ok =
            !ex->client_wants_close &&
            (!ex->has_req_body ||
             (ex->req_body_eof &&
              !__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))) &&
            er_listener_is_open(l);
        pthread_mutex_lock(&ex->mu);
        ex->state = ER_EX_TERMINAL;
        pthread_mutex_unlock(&ex->mu);
        pthread_mutex_lock(&l->mu);
        er_listener_unlink_active_locked(l, ex);
        pthread_mutex_unlock(&l->mu);
        er_listener_check_drain_done_lws(l);
        if (!keep_alive_ok)
          return -1;
        return lws_http_transaction_completed(wsi);
      }
      /* Schedule body write on next writable turn (one lws_write per callback).
       */
      lws_callback_on_writable(wsi);
      return 0;
    }

    /* 2. Flush any leftover partial wire chunk first. */
    if (ex->tx_wire_off < ex->tx_wire_len) {
      enum lws_write_protocol proto =
          ex->tx_final_sent ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP;
      if (er_lws_flush_tx_wire(wsi, ex, proto) != 0)
        return -1;
      if (ex->tx_wire_off < ex->tx_wire_len) {
        lws_callback_on_writable(wsi);
        return 0;
      }
      if (ex->tx_final_sent) {
        if (ex->resp_tx != NULL)
          (void)er_stream_backend_complete_finish(ex->resp_tx);
        bool keep_alive_ok =
            !ex->client_wants_close &&
            (!ex->has_req_body ||
             (ex->req_body_eof &&
              !__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))) &&
            er_listener_is_open(l);
        pthread_mutex_lock(&ex->mu);
        ex->state = ER_EX_TERMINAL;
        pthread_mutex_unlock(&ex->mu);
        pthread_mutex_lock(&l->mu);
        er_listener_unlink_active_locked(l, ex);
        pthread_mutex_unlock(&l->mu);
        er_listener_check_drain_done_lws(l);
        if (!keep_alive_ok)
          return -1;
        return lws_http_transaction_completed(wsi);
      }
      lws_callback_on_writable(wsi);
      return 0;
    }

    /* 3. Drain next body chunk from resp_tx. */
    if (ex->resp_tx == NULL)
      return -1;
    if (er_stream_backend_tx_is_aborted(ex->resp_tx))
      return -1;

    uint8_t chunk[ER_HTTP_TX_CHUNK_BYTES];
    size_t n = er_stream_backend_drain_tx(ex->resp_tx, chunk, sizeof(chunk));
    if (n > 0) {
      if (ex->resp_body_mode == ER_SB_FIXED) {
        ex->tx_wire_buf = malloc(LWS_PRE + n);
        ax_assume(ex->tx_wire_buf != NULL, "oom");
        memcpy(ex->tx_wire_buf + LWS_PRE, chunk, n);
        ex->tx_wire_len = n;
        ex->tx_wire_off = 0;
        ex->tx_body_sent += n;
        bool last = (ex->tx_body_sent >= ex->resp_fixed_len) &&
                    (er_stream_backend_tx_is_finishing(ex->resp_tx) ||
                     er_stream_backend_tx_is_finished(ex->resp_tx));
        ex->tx_final_sent = last;
        if (er_lws_flush_tx_wire(
                wsi, ex, last ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP) != 0)
          return -1;
      } else {
        /* Chunked transfer-encoding: "<hex>\r\n<payload>\r\n". */
        char hdr[32];
        int hlen = snprintf(hdr, sizeof(hdr), "%zx\r\n", n);
        ax_assume(hlen > 0, "snprintf");
        size_t wire_n = (size_t)hlen + n + 2;
        ex->tx_wire_buf = malloc(LWS_PRE + wire_n);
        ax_assume(ex->tx_wire_buf != NULL, "oom");
        memcpy(ex->tx_wire_buf + LWS_PRE, hdr, (size_t)hlen);
        memcpy(ex->tx_wire_buf + LWS_PRE + hlen, chunk, n);
        ex->tx_wire_buf[LWS_PRE + hlen + n] = '\r';
        ex->tx_wire_buf[LWS_PRE + hlen + n + 1] = '\n';
        ex->tx_wire_len = wire_n;
        ex->tx_wire_off = 0;
        ex->tx_body_sent += n;
        if (er_lws_flush_tx_wire(wsi, ex, LWS_WRITE_HTTP) != 0)
          return -1;
      }

      if (ex->tx_wire_off < ex->tx_wire_len) {
        lws_callback_on_writable(wsi);
        return 0;
      }
      if (ex->tx_final_sent) {
        (void)er_stream_backend_complete_finish(ex->resp_tx);
        bool keep_alive_ok =
            !ex->client_wants_close &&
            (!ex->has_req_body ||
             (ex->req_body_eof &&
              !__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))) &&
            er_listener_is_open(l);
        pthread_mutex_lock(&ex->mu);
        ex->state = ER_EX_TERMINAL;
        pthread_mutex_unlock(&ex->mu);
        pthread_mutex_lock(&l->mu);
        er_listener_unlink_active_locked(l, ex);
        pthread_mutex_unlock(&l->mu);
        er_listener_check_drain_done_lws(l);
        if (!keep_alive_ok)
          return -1;
        return lws_http_transaction_completed(wsi);
      }
      if (er_stream_backend_tx_len(ex->resp_tx) > 0 ||
          er_stream_backend_tx_is_finishing(ex->resp_tx) ||
          er_stream_backend_tx_is_finished(ex->resp_tx)) {
        lws_callback_on_writable(wsi);
      }
      return 0;
    }

    /* No bytes buffered in resp_tx; check if stream-finish is pending. */
    if (er_stream_backend_tx_is_finishing(ex->resp_tx) ||
        er_stream_backend_tx_is_finished(ex->resp_tx)) {
      if (ex->resp_body_mode == ER_SB_STREAMED) {
        static const unsigned char zero_chunk[5] = {'0', '\r', '\n', '\r',
                                                    '\n'};
        ex->tx_wire_buf = malloc(LWS_PRE + 5);
        ax_assume(ex->tx_wire_buf != NULL, "oom");
        memcpy(ex->tx_wire_buf + LWS_PRE, zero_chunk, 5);
        ex->tx_wire_len = 5;
        ex->tx_wire_off = 0;
        ex->tx_final_sent = true;
        if (er_lws_flush_tx_wire(wsi, ex, LWS_WRITE_HTTP_FINAL) != 0)
          return -1;
        if (ex->tx_wire_off < ex->tx_wire_len) {
          lws_callback_on_writable(wsi);
          return 0;
        }
      }
      (void)er_stream_backend_complete_finish(ex->resp_tx);
      bool keep_alive_ok =
          !ex->client_wants_close &&
          (!ex->has_req_body ||
           (ex->req_body_eof &&
            !__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))) &&
          er_listener_is_open(l);
      pthread_mutex_lock(&ex->mu);
      ex->state = ER_EX_TERMINAL;
      pthread_mutex_unlock(&ex->mu);
      pthread_mutex_lock(&l->mu);
      er_listener_unlink_active_locked(l, ex);
      pthread_mutex_unlock(&l->mu);
      er_listener_check_drain_done_lws(l);
      if (!keep_alive_ok)
        return -1;
      return lws_http_transaction_completed(wsi);
    }
    return 0;
  }

  case LWS_CALLBACK_CLOSED_HTTP:
  case LWS_CALLBACK_HTTP_DROP_PROTOCOL: {
    if (pss != NULL && pss->exch != NULL) {
      er_http_exchange* ex = pss->exch;
      pss->exch = NULL;
      ex->wsi = NULL;

      bool unfinished = false;
      pthread_mutex_lock(&ex->mu);
      if (ex->state != ER_EX_TERMINAL && ex->state != ER_EX_ABORTED) {
        ex->state = ER_EX_ABORTED;
        unfinished = true;
      }
      pthread_mutex_unlock(&ex->mu);

      if (l != NULL) {
        pthread_mutex_lock(&l->mu);
        er_listener_remove_admitted_locked(l, ex);
        er_listener_unlink_active_locked(l, ex);
        pthread_mutex_unlock(&l->mu);
      }

      if (unfinished) {
        if (ex->req_rx != NULL) {
          if (ex->has_req_content_len &&
              ex->req_body_received < ex->req_content_len)
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_TRUNCATED, false,
                                       0);
          else
            er_stream_backend_reset_rx(ex->req_rx, ER_NET_ERR_PEER_RESET, false,
                                       0);
        }
        if (ex->resp_tx != NULL)
          er_stream_backend_reset_tx(ex->resp_tx, ER_NET_ERR_PEER_RESET, false,
                                     0);
      }
      if (l != NULL)
        er_listener_check_drain_done_lws(l);
      er_exch_release(ex);
    }
    if (pss != NULL && pss->conn_counted && l != NULL) {
      pss->conn_counted = false;
      pthread_mutex_lock(&l->mu);
      if (l->active_conns > 0)
        l->active_conns--;
      pthread_mutex_unlock(&l->mu);
    }
    return 0;
  }

  default:
    return 0;
  }
}

/* ── LWS owner thread command execution & timer sweep ──────────────────── */

static bool er_hub_has_bind_collision_lws(er_lws_hub* hub,
                                          const er_http_listener* cand) {
  for (er_http_listener* it = hub->listeners_head; it != NULL;
       it = it->hub_next) {
    if (it->vh == NULL)
      continue;
    if (it->is_unix != cand->is_unix)
      continue;
    if (it->is_unix) {
      if (strcmp(it->unix_path, cand->unix_path) == 0)
        return true;
    } else if (it->bind_port == cand->bind_port &&
               it->bind_ip.family == cand->bind_ip.family) {
      size_t len = it->bind_ip.family == ER_IP_V4 ? 4 : 16;
      if (memcmp(it->bind_ip.bytes, cand->bind_ip.bytes, len) == 0)
        return true;
    }
  }
  return false;
}

static void er_lws_exec_listen(er_lws_hub* hub, er_http_listener* l) {
  er_net_error_kind err = ER_NET_ERR_NONE;
  const char* detail = NULL;

  if (er_hub_has_bind_collision_lws(hub, l)) {
    err = ER_NET_ERR_ADDRESS_IN_USE;
    detail = "bind address already in use";
    goto done;
  }

  if (l->is_unix) {
    /* A01: do not unlink an existing socket path; report %address-in-use. */
    struct stat st;
    if (lstat(l->unix_path, &st) == 0) {
      err = ER_NET_ERR_ADDRESS_IN_USE;
      detail = "unix socket path already exists";
      goto done;
    }
  }

  snprintf(l->vhost_name, sizeof(l->vhost_name), "shrine-vh-%llu",
           (unsigned long long)(++hub->next_vhost_id));
  l->protocols[0] = (struct lws_protocols){
      .name = "http",
      .callback = er_lws_http_callback,
      .per_session_data_size = sizeof(er_wsi_pss),
      .rx_buffer_size = ER_HTTP_RX_CHUNK_BYTES,
  };
  l->protocols[1] = (struct lws_protocols){0};

  struct lws_context_creation_info vinfo;
  memset(&vinfo, 0, sizeof(vinfo));
  vinfo.vhost_name = l->vhost_name;
  vinfo.protocols = l->protocols;
  vinfo.user = l;
  vinfo.alpn = "http/1.1";
  vinfo.timeout_secs =
      (unsigned int)(l->limits.idle_timeout_ns / UINT64_C(1000000000));
  if (vinfo.timeout_secs == 0)
    vinfo.timeout_secs = 60;
  vinfo.timeout_secs_ah_idle =
      (unsigned int)(l->limits.headers_timeout_ns / UINT64_C(1000000000));
  if (vinfo.timeout_secs_ah_idle == 0)
    vinfo.timeout_secs_ah_idle = 10;

  if (l->is_unix) {
    vinfo.port = 0;
    vinfo.iface = l->unix_path;
    vinfo.options |= LWS_SERVER_OPTION_UNIX_SOCK;
  } else {
    if (l->bind_ip.family == ER_IP_V4) {
      inet_ntop(AF_INET, l->bind_ip.bytes, l->bind_iface,
                sizeof(l->bind_iface));
      vinfo.options |= LWS_SERVER_OPTION_DISABLE_IPV6;
    } else {
      inet_ntop(AF_INET6, l->bind_ip.bytes, l->bind_iface,
                sizeof(l->bind_iface));
    }
    vinfo.iface = l->bind_iface;
    vinfo.port = l->bind_port;
    if (l->has_tls) {
      vinfo.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
      vinfo.server_ssl_cert_mem = l->cert_pem;
      vinfo.server_ssl_cert_mem_len = (unsigned int)l->cert_pem_len;
      vinfo.server_ssl_private_key_mem = l->key_pem;
      vinfo.server_ssl_private_key_mem_len = (unsigned int)l->key_pem_len;
      if (l->require_client_cert && l->ca_pem != NULL) {
        vinfo.options |= LWS_SERVER_OPTION_REQUIRE_VALID_OPENSSL_CLIENT_CERT;
        vinfo.server_ssl_ca_mem = l->ca_pem;
        vinfo.server_ssl_ca_mem_len = (unsigned int)l->ca_pem_len;
      }
    }
  }

  errno = 0;
  struct lws_vhost* vh = lws_create_vhost(hub->ctx, &vinfo);
  if (vh == NULL) {
    int saved = errno;
    if (saved == EADDRINUSE) {
      err = ER_NET_ERR_ADDRESS_IN_USE;
      detail = "address already in use";
    } else if (saved == EACCES || saved == EPERM) {
      err = ER_NET_ERR_PERMISSION_DENIED;
      detail = "bind permission denied";
    } else if (l->has_tls) {
      err = ER_NET_ERR_TLS;
      detail = "failed to initialize TLS listener";
    } else {
      err = ER_NET_ERR_ADDRESS_IN_USE;
      detail = "failed to bind listener";
    }
    goto done;
  }

  if (l->is_unix) {
    l->owns_unix_file = true;
    (void)chmod(l->unix_path, (mode_t)l->unix_perms);
  }

  l->vh = vh;
  er_listener_retain(l); /* vhost ref */
  l->hub_next = hub->listeners_head;
  hub->listeners_head = l;

done:
  pthread_mutex_lock(&l->mu);
  er_async_wait* w = l->listen_wait;
  er_actor* owner = l->listen_actor;
  l->listen_wait = NULL;
  l->listen_actor = NULL;
  if (err == ER_NET_ERR_NONE)
    l->state = ER_LS_OPEN;
  else
    l->state = ER_LS_CLOSED;
  pthread_mutex_unlock(&l->mu);

  if (w != NULL) {
    if (err == ER_NET_ERR_NONE) {
      er_listen_ok_ctx* ok = calloc(1, sizeof(*ok));
      ax_assume(ok != NULL, "oom");
      ok->owner = owner;
      er_listener_retain(l);
      ok->listener = l;
      if (!er_async_complete(w, er_build_listen_ok, er_drop_listen_ok, ok)) {
        /* Caller died/cancelled before receiving listener -> tear down vhost.
         */
        er_drop_listen_ok(ok);
      }
    } else {
      er_net_err_payload* ep = er_net_err_payload_new(err, detail, false, 0);
      if (!er_async_complete(w, er_net_async_build_err_payload,
                             er_net_async_drop_free, ep)) {
        free(ep);
      }
    }
    er_async_wait_release(w);
  }
}

static void er_lws_force_abort_listener_exchanges(er_http_listener* l,
                                                  bool only_queued) {
  /* Snapshot pointers under l->mu so we can call LWS / stream abort outside. */
  er_http_exchange** list = NULL;
  size_t count = 0;

  pthread_mutex_lock(&l->mu);
  if (only_queued) {
    while (l->admitted_head != NULL) {
      er_http_exchange* ex = l->admitted_head;
      l->admitted_head = ex->qnext;
      ex->qnext = NULL;
      ex->in_admitted_q = false;
      l->pending_accept_count--;
      list = realloc(list, (count + 1) * sizeof(*list));
      ax_assume(list != NULL, "oom");
      er_exch_retain(ex);
      list[count++] = ex;
    }
    l->admitted_tail = NULL;
  } else {
    for (er_http_exchange* ex = l->active_head; ex != NULL;
         ex = ex->active_next) {
      list = realloc(list, (count + 1) * sizeof(*list));
      ax_assume(list != NULL, "oom");
      er_exch_retain(ex);
      list[count++] = ex;
    }
  }
  pthread_mutex_unlock(&l->mu);

  for (size_t i = 0; i < count; i++) {
    er_http_exchange* ex = list[i];
    er_exch_abort_internal(ex, ER_NET_ERR_CLOSED, false);
    if (ex->wsi != NULL) {
      lws_set_timeout(ex->wsi, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC);
      lws_callback_on_writable(ex->wsi);
    }
    er_exch_release(ex);
  }
  free(list);
}

static void er_lws_exec_close_listener(er_http_listener* l, bool immediate) {
  if (immediate) {
    er_lws_force_abort_listener_exchanges(l, false);
    er_lws_destroy_listener_vhost(l);
    pthread_mutex_lock(&l->mu);
    l->state = ER_LS_CLOSED;
    er_close_wait_ctx* cw = l->close_waiter;
    l->close_waiter = NULL;
    pthread_mutex_unlock(&l->mu);
    if (cw != NULL) {
      if (er_async_complete(cw->wait, er_net_async_build_unit_ok, NULL, NULL)) {
        er_async_wait_release(cw->wait);
        er_listener_release(cw->listener);
        free(cw);
      }
    }
  } else {
    /* Drain mode: reject unaccepted queued exchanges, wait for active ones. */
    er_lws_force_abort_listener_exchanges(l, true);
    er_listener_check_drain_done_lws(l);
  }
}

static void er_lws_sweep_timers(er_lws_hub* hub) {
  uint64_t now = ax_monotonic_ns();
  for (er_http_listener* l = hub->listeners_head; l != NULL;) {
    er_http_listener* next = l->hub_next;
    /* 1. Expire unaccepted queued exchanges past accept-timeout. */
    er_http_exchange** expired = NULL;
    size_t exp_n = 0;
    bool drain_timed_out = false;
    er_close_wait_ctx* cw_timeout = NULL;

    pthread_mutex_lock(&l->mu);
    if (l->limits.accept_timeout_ns > 0) {
      while (l->admitted_head != NULL && now - l->admitted_head->admitted_ns >=
                                             l->limits.accept_timeout_ns) {
        er_http_exchange* ex = l->admitted_head;
        l->admitted_head = ex->qnext;
        if (l->admitted_head == NULL)
          l->admitted_tail = NULL;
        ex->qnext = NULL;
        ex->in_admitted_q = false;
        l->pending_accept_count--;
        expired = realloc(expired, (exp_n + 1) * sizeof(*expired));
        ax_assume(expired != NULL, "oom");
        er_exch_retain(ex);
        expired[exp_n++] = ex;
      }
    }
    if (l->state == ER_LS_DRAINING && l->close_waiter != NULL &&
        now >= l->close_waiter->deadline_ns) {
      drain_timed_out = true;
      l->state = ER_LS_CLOSED;
      cw_timeout = l->close_waiter;
      l->close_waiter = NULL;
    }
    pthread_mutex_unlock(&l->mu);

    for (size_t i = 0; i < exp_n; i++) {
      er_exch_abort_internal(expired[i], ER_NET_ERR_DEADLINE, false);
      if (expired[i]->wsi != NULL) {
        lws_set_timeout(expired[i]->wsi, PENDING_TIMEOUT_USER_OK,
                        LWS_TO_KILL_ASYNC);
      }
      er_exch_release(expired[i]);
    }
    free(expired);

    if (drain_timed_out) {
      er_lws_force_abort_listener_exchanges(l, false);
      er_lws_destroy_listener_vhost(l);
      if (cw_timeout != NULL) {
        if (er_async_complete(cw_timeout->wait, er_net_async_build_deadline,
                              NULL, NULL)) {
          er_async_wait_release(cw_timeout->wait);
          er_listener_release(cw_timeout->listener);
          free(cw_timeout);
        }
      }
    }
    l = next;
  }
}

static void er_lws_drain_cmds(er_lws_hub* hub) {
  for (;;) {
    pthread_mutex_lock(&hub->mu);
    er_lws_cmd* cmd = hub->cmd_head;
    if (cmd != NULL) {
      hub->cmd_head = cmd->next;
      if (hub->cmd_head == NULL)
        hub->cmd_tail = NULL;
    }
    pthread_mutex_unlock(&hub->mu);
    if (cmd == NULL)
      break;

    switch (cmd->kind) {
    case ER_LWS_CMD_LISTEN:
      er_lws_exec_listen(hub, cmd->listener);
      break;
    case ER_LWS_CMD_REPLY:
    case ER_LWS_CMD_TX_WAKE:
      if (cmd->exch != NULL && cmd->exch->wsi != NULL)
        lws_callback_on_writable(cmd->exch->wsi);
      break;
    case ER_LWS_CMD_RX_RESUME:
      if (cmd->exch != NULL && cmd->exch->wsi != NULL) {
        er_lws_pump_rx_overflow(cmd->exch->wsi, cmd->exch);
        if (cmd->exch->req_body_eof && cmd->exch->rx_overflow == NULL &&
            cmd->exch->req_rx != NULL) {
          er_stream_backend_eof_rx(cmd->exch->req_rx);
        }
      }
      break;
    case ER_LWS_CMD_ABORT_EXCHANGE:
      if (cmd->exch != NULL && cmd->exch->wsi != NULL) {
        lws_set_timeout(cmd->exch->wsi, PENDING_TIMEOUT_USER_OK,
                        LWS_TO_KILL_ASYNC);
        lws_callback_on_writable(cmd->exch->wsi);
      }
      break;
    case ER_LWS_CMD_CLOSE_LISTENER:
      if (cmd->listener != NULL)
        er_lws_exec_close_listener(cmd->listener, cmd->immediate);
      break;
    }

    if (cmd->listener != NULL)
      er_listener_release(cmd->listener);
    if (cmd->exch != NULL)
      er_exch_release(cmd->exch);
    free(cmd);
  }
}

static void er_lws_timer_sul_cb(lws_sorted_usec_list_t* sul) {
  er_lws_hub* hub = lws_container_of(sul, er_lws_hub, timer_sul);
  er_lws_drain_cmds(hub);
  er_lws_sweep_timers(hub);
  pthread_mutex_lock(&hub->mu);
  bool stop = hub->shutdown;
  struct lws_context* ctx = hub->ctx;
  pthread_mutex_unlock(&hub->mu);
  if (!stop && ctx != NULL) {
    lws_sul_schedule(ctx, 0, &hub->timer_sul, er_lws_timer_sul_cb,
                     20 * LWS_US_PER_MS);
  }
}

/* Libwebsockets 4.5.x refcounts LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT across
 * lws_create_context / lws_context_destroy and calls OPENSSL_cleanup() when
 * the count drops to 0.  In OpenSSL 3, OPENSSL_cleanup() is irreversible for
 * the rest of the process, breaking any subsequent lws_create_context() or
 * TLS use in the same process.  Hold a process-wide sentinel context (cleaned
 * up at process exit) so the refcount stays >= 1 while schedulers come and go,
 * and serialize context creation/destruction around LWS's non-atomic refcount.
 */
static pthread_mutex_t er_lws_ctx_mu = PTHREAD_MUTEX_INITIALIZER;
static struct lws_context* er_lws_ssl_sentinel;

static void er_lws_ssl_atexit(void) {
  pthread_mutex_lock(&er_lws_ctx_mu);
  struct lws_context* s = er_lws_ssl_sentinel;
  er_lws_ssl_sentinel = NULL;
  if (s != NULL)
    lws_context_destroy(s);
  pthread_mutex_unlock(&er_lws_ctx_mu);
}

static void er_lws_ssl_pin_locked(void) {
  if (er_lws_ssl_sentinel != NULL)
    return;
  struct lws_context_creation_info sinfo;
  memset(&sinfo, 0, sizeof(sinfo));
  sinfo.options =
      LWS_SERVER_OPTION_EXPLICIT_VHOSTS | LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
  er_lws_ssl_sentinel = lws_create_context(&sinfo);
  if (er_lws_ssl_sentinel != NULL)
    (void)atexit(er_lws_ssl_atexit);
}

static void* er_lws_owner_thread(void* arg) {
  er_lws_hub* hub = arg;

  struct lws_context_creation_info cinfo;
  memset(&cinfo, 0, sizeof(cinfo));
  cinfo.options =
      LWS_SERVER_OPTION_EXPLICIT_VHOSTS | LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
  cinfo.max_http_header_data2 = 32768;
  cinfo.max_http_header_pool2 = 64;
  cinfo.user = hub;

  pthread_mutex_lock(&er_lws_ctx_mu);
  if (getenv("ENKI_LWS_DEBUG") != NULL)
    lws_set_log_level(LLL_ERR | LLL_WARN | LLL_NOTICE | LLL_INFO | LLL_DEBUG |
                          LLL_PARSER | LLL_HEADER,
                      NULL);
  else
    lws_set_log_level(0, NULL);
  er_lws_ssl_pin_locked();
  struct lws_context* ctx = lws_create_context(&cinfo);
  pthread_mutex_unlock(&er_lws_ctx_mu);

  pthread_mutex_lock(&hub->mu);
  hub->ctx = ctx;
  hub->init_ok = ctx != NULL;
  hub->ready = true;
  pthread_cond_broadcast(&hub->ready_cv);
  pthread_mutex_unlock(&hub->mu);

  if (ctx == NULL)
    return NULL;

  /* lws_service()'s timeout_ms argument is ignored in LWS 4.x; schedule a
   * 20ms lws_sul timer so drain deadlines and accept timeouts always fire. */
  lws_sul_schedule(ctx, 0, &hub->timer_sul, er_lws_timer_sul_cb,
                   20 * LWS_US_PER_MS);

  for (;;) {
    er_lws_drain_cmds(hub);
    er_lws_sweep_timers(hub);

    pthread_mutex_lock(&hub->mu);
    bool stop = hub->shutdown;
    pthread_mutex_unlock(&hub->mu);
    if (stop)
      break;

    (void)lws_service(ctx, 0);
  }

  lws_sul_cancel(&hub->timer_sul);

  /* Drain any residual commands & force-close every remaining vhost. */
  er_lws_drain_cmds(hub);
  while (hub->listeners_head != NULL) {
    er_http_listener* l = hub->listeners_head;
    er_hub_unlink_listener_lws(hub, l);
    er_lws_exec_close_listener(l, true);
  }

  /* Clear hub->ctx under hub->mu before destroying the context so any
   * concurrent lws_cancel_service() call (which holds hub->mu) finishes
   * strictly before lws_context_destroy() closes LWS's internal eventfd. */
  pthread_mutex_lock(&hub->mu);
  hub->ctx = NULL;
  pthread_mutex_unlock(&hub->mu);
  pthread_mutex_lock(&er_lws_ctx_mu);
  lws_context_destroy(ctx);
  pthread_mutex_unlock(&er_lws_ctx_mu);
  return NULL;
}

static er_lws_hub* er_lws_hub_ensure(er_net_device* dev) {
  er_lws_hub* existing = __atomic_load_n(&dev->lws, __ATOMIC_ACQUIRE);
  if (existing != NULL)
    return existing;

  er_lws_hub* hub = calloc(1, sizeof(*hub));
  ax_assume(hub != NULL, "oom");
  ax_assume(pthread_mutex_init(&hub->mu, NULL) == 0, "pthread_mutex_init");
  ax_assume(pthread_cond_init(&hub->ready_cv, NULL) == 0, "pthread_cond_init");

  er_lws_hub* expected = NULL;
  if (!__atomic_compare_exchange_n(&dev->lws, &expected, hub, false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    pthread_cond_destroy(&hub->ready_cv);
    pthread_mutex_destroy(&hub->mu);
    free(hub);
    /* Wait until winner finishes init. */
    pthread_mutex_lock(&expected->mu);
    while (!expected->ready)
      pthread_cond_wait(&expected->ready_cv, &expected->mu);
    pthread_mutex_unlock(&expected->mu);
    return expected->init_ok ? expected : NULL;
  }

  ax_assume(pthread_create(&hub->thread, NULL, er_lws_owner_thread, hub) == 0,
            "pthread_create lws owner");
  pthread_mutex_lock(&hub->mu);
  while (!hub->ready)
    pthread_cond_wait(&hub->ready_cv, &hub->mu);
  bool ok = hub->init_ok;
  pthread_mutex_unlock(&hub->mu);
  return ok ? hub : NULL;
}

void er_net_http_teardown(er_net_device* dev) {
  if (dev == NULL)
    return;
  er_lws_hub* hub = __atomic_exchange_n(&dev->lws, NULL, __ATOMIC_ACQ_REL);
  if (hub == NULL)
    return;
  pthread_mutex_lock(&hub->mu);
  hub->shutdown = true;
  if (hub->ctx != NULL)
    lws_cancel_service(hub->ctx);
  pthread_mutex_unlock(&hub->mu);
  ax_assume(pthread_join(hub->thread, NULL) == 0, "pthread_join lws owner");
  pthread_cond_destroy(&hub->ready_cv);
  pthread_mutex_destroy(&hub->mu);
  free(hub);
}

/* ── PLAN config & argument parsers (§3 & §5) ──────────────────────────── */

static bool er_parse_ip_val(pl_val v, er_ip_addr* out) {
  memset(out, 0, sizeof(*out));
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2)
    return false;
  pl_val tag = pl_app_args(p)[0];
  pl_val bar = pl_app_args(p)[1];
  size_t blen = 0;
  if (!er_net_bar_len(bar, &blen))
    return false;
  if (er_net_nat_eq_cstr(tag, "v4") && blen == 4) {
    out->family = ER_IP_V4;
    er_net_bar_copy(bar, 0, out->bytes, 4);
    return true;
  }
  if (er_net_nat_eq_cstr(tag, "v6") && blen == 16) {
    out->family = ER_IP_V6;
    er_net_bar_copy(bar, 0, out->bytes, 16);
    return true;
  }
  return false;
}

static bool er_parse_port_u16(pl_val v, uint16_t* out) {
  v = pl_resolve(v);
  if (!pl_is_nat(v) || pl_nat_byte_len(v) > 2)
    return false;
  uint64_t p = pl_nat_u64_clamp(v);
  if (p == 0 || p > 65535)
    return false;
  *out = (uint16_t)p;
  return true;
}

static bool er_parse_u64_opt(pl_val v, bool* has_val, uint64_t* out) {
  v = pl_resolve(v);
  if (v == 0) {
    *has_val = false;
    *out = 0;
    return true;
  }
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  pl_val inner = pl_resolve(pl_app_args(p)[0]);
  if (!pl_is_nat(inner) || pl_nat_byte_len(inner) > 8)
    return false;
  *has_val = true;
  *out = pl_nat_u64_clamp(inner);
  return true;
}

static bool er_parse_authority_val(pl_val v, er_http_authority* out) {
  memset(out, 0, sizeof(*out));
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2)
    return false;
  pl_cell* hp = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(p)[0]));
  if (hp == NULL || pl_app_head(hp) != 0 || pl_app_n(hp) != 2)
    return false;
  pl_val htag = pl_app_args(hp)[0];
  pl_val hval = pl_resolve(pl_app_args(hp)[1]);
  if (er_net_nat_eq_cstr(htag, "dns")) {
    if (!pl_is_nat(hval))
      return false;
    size_t n = pl_nat_byte_len(hval);
    if (n == 0 || n > ER_HTTP_MAX_HOST_LEN)
      return false;
    for (size_t i = 0; i < n; i++) {
      uint8_t c = pl_nat_byte_at(hval, i);
      if (c <= 0x20 || c >= 0x7f || c == '/' || c == ':')
        return false;
      out->host_lower[i] = (char)tolower(c);
    }
    out->host_lower[n] = '\0';
    out->is_ip = false;
  } else if (er_net_nat_eq_cstr(htag, "ip")) {
    if (!er_parse_ip_val(hval, &out->ip))
      return false;
    out->is_ip = true;
  } else {
    return false;
  }

  pl_val popt = pl_resolve(pl_app_args(p)[1]);
  if (popt == 0) {
    out->has_port = false;
    out->port = 0;
    return true;
  }
  pl_cell* pp = pl_as(PL_TAG_APP, popt);
  if (pp == NULL || pl_app_head(pp) != 0 || pl_app_n(pp) != 1)
    return false;
  if (!er_parse_port_u16(pl_app_args(pp)[0], &out->port))
    return false;
  out->has_port = true;
  return true;
}

static bool er_parse_listener_limits(pl_val v, er_listener_limits* out,
                                     er_net_error_kind* err_out) {
  /* Default reasonable bounds if caller passes 0 for limits. */
  *out = (er_listener_limits){
      .connections = 1024,
      .concurrent_exchanges = 1024,
      .pending_accepts = 128,
      .pending_accept_waiters = 128,
      .header_bytes = ER_NET_DEFAULT_MAX_HEADER_BYTES,
      .header_fields = 128,
      .request_target_bytes = 8192,
      .has_request_body_bytes = true,
      .request_body_bytes = UINT64_C(64) * 1024 * 1024,
      .has_response_body_bytes = false,
      .response_body_bytes = 0,
      .stream_rx_bytes = ER_NET_DEFAULT_MAX_READ,
      .stream_tx_bytes = ER_NET_DEFAULT_MAX_WRITE,
      .handshake_timeout_ns = UINT64_C(10) * 1000000000,
      .headers_timeout_ns = UINT64_C(10) * 1000000000,
      .idle_timeout_ns = UINT64_C(60) * 1000000000,
      .accept_timeout_ns = UINT64_C(5) * 1000000000,
      .shutdown_timeout_ns = UINT64_C(10) * 1000000000,
  };
  v = pl_resolve(v);
  if (v == 0)
    return true;
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 18) {
    *err_out = ER_NET_ERR_INVALID_ARGUMENT;
    return false;
  }
  const pl_val* f = pl_app_args(p);
  if (!er_net_parse_pos32(f[0], &out->connections) ||
      !er_net_parse_pos32(f[1], &out->concurrent_exchanges) ||
      !er_net_parse_pos32(f[2], &out->pending_accepts) ||
      !er_net_parse_pos32(f[3], &out->pending_accept_waiters) ||
      !er_net_parse_pos32(f[4], &out->header_bytes) ||
      !er_net_parse_pos32(f[5], &out->header_fields) ||
      !er_net_parse_pos32(f[6], &out->request_target_bytes) ||
      !er_parse_u64_opt(f[7], &out->has_request_body_bytes,
                        &out->request_body_bytes) ||
      !er_parse_u64_opt(f[8], &out->has_response_body_bytes,
                        &out->response_body_bytes) ||
      !er_net_parse_pos32(f[9], &out->stream_rx_bytes) ||
      !er_net_parse_pos32(f[10], &out->stream_tx_bytes)) {
    *err_out = ER_NET_ERR_INVALID_ARGUMENT;
    return false;
  }
  for (int i = 11; i <= 15; i++) {
    pl_val dv = pl_resolve(f[i]);
    if (!pl_is_nat(dv) || pl_nat_byte_len(dv) > 8) {
      *err_out = ER_NET_ERR_INVALID_ARGUMENT;
      return false;
    }
  }
  out->handshake_timeout_ns = pl_nat_u64_clamp(f[11]);
  out->headers_timeout_ns = pl_nat_u64_clamp(f[12]);
  out->idle_timeout_ns = pl_nat_u64_clamp(f[13]);
  out->accept_timeout_ns = pl_nat_u64_clamp(f[14]);
  out->shutdown_timeout_ns = pl_nat_u64_clamp(f[15]);
  /* f[17] = sessions: opt[session-limits]; must be none in P1. */
  if (pl_resolve(f[17]) != 0) {
    *err_out = ER_NET_ERR_UNSUPPORTED;
    return false;
  }
  return true;
}

static bool er_parse_http_versions_p1(pl_val v, er_net_error_kind* err_out) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) == 0) {
    *err_out = ER_NET_ERR_INVALID_ARGUMENT;
    return false;
  }
  bool saw_h1 = false;
  for (uint32_t i = 0; i < pl_app_n(p); i++) {
    pl_val item = pl_app_args(p)[i];
    if (er_net_nat_eq_cstr(item, "h1_1")) {
      saw_h1 = true;
    } else if (er_net_nat_eq_cstr(item, "h2") ||
               er_net_nat_eq_cstr(item, "h3")) {
      *err_out = ER_NET_ERR_UNSUPPORTED;
      return false;
    } else {
      *err_out = ER_NET_ERR_INVALID_ARGUMENT;
      return false;
    }
  }
  if (!saw_h1) {
    *err_out = ER_NET_ERR_UNSUPPORTED;
    return false;
  }
  return true;
}

/* ── Cancel callbacks for NetHttpAccept & NetHttpClose ─────────────────── */

static void er_accept_cancel_cb(void* ctx) {
  er_accept_wait_ctx* w = ctx;
  er_http_listener* l = w->listener;
  pthread_mutex_lock(&l->mu);
  if (w->queued) {
    if (w->prev != NULL)
      w->prev->next = w->next;
    else
      l->wait_head = w->next;
    if (w->next != NULL)
      w->next->prev = w->prev;
    else
      l->wait_tail = w->prev;
    w->next = w->prev = NULL;
    w->queued = false;
    if (l->pending_waiter_count > 0)
      l->pending_waiter_count--;
  }
  pthread_mutex_unlock(&l->mu);
  er_async_wait_release(w->wait);
  er_listener_release(l);
  free(w);
}

static void er_close_cancel_cb(void* ctx) {
  er_close_wait_ctx* cw = ctx;
  er_http_listener* l = cw->listener;
  pthread_mutex_lock(&l->mu);
  if (l->close_waiter == cw)
    l->close_waiter = NULL;
  pthread_mutex_unlock(&l->mu);
  er_async_wait_release(cw->wait);
  er_listener_release(l);
  free(cw);
}

/* ── Phase 2 HTTP primop handlers ──────────────────────────────────────── */

static bool er_svc_http_listen(er_scheduler* sys, er_actor* a,
                               const pl_val* args, bool* parked_out,
                               pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  pl_val bind_auth = args[0];
  pl_cell* cfg = pl_as(PL_TAG_APP, pl_resolve(args[1]));
  if (cfg == NULL || pl_app_head(cfg) != 0 || pl_app_n(cfg) != 6) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid listener-config", false, 0);
    return true;
  }
  const pl_val* cf = pl_app_args(cfg);

  /* 0: bind-address */
  pl_cell* ba = pl_as(PL_TAG_APP, pl_resolve(cf[0]));
  if (ba == NULL || pl_app_head(ba) != 0 || pl_app_n(ba) != 2) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid bind-address", false, 0);
    return true;
  }
  bool bind_is_tcp = er_net_nat_eq_cstr(pl_app_args(ba)[0], "tcp");
  bool bind_is_unix = er_net_nat_eq_cstr(pl_app_args(ba)[0], "unix");
  if (!bind_is_tcp && !bind_is_unix) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "unknown bind-address variant", false, 0);
    return true;
  }

  er_ip_addr bind_ip = {0};
  uint16_t bind_port = 0;
  char* unix_path = NULL;
  uint16_t unix_perms = 0600;
  if (bind_is_tcp) {
    pl_cell* tp = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(ba)[1]));
    if (tp == NULL || pl_app_head(tp) != 0 || pl_app_n(tp) != 2 ||
        !er_parse_ip_val(pl_app_args(tp)[0], &bind_ip) ||
        !er_parse_port_u16(pl_app_args(tp)[1], &bind_port)) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid tcp bind-address", false, 0);
      return true;
    }
  } else {
    pl_cell* up = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(ba)[1]));
    if (up == NULL || pl_app_head(up) != 0 || pl_app_n(up) != 2) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid unix bind-address", false, 0);
      return true;
    }
    pl_val pv = pl_resolve(pl_app_args(up)[0]);
    pl_val mv = pl_resolve(pl_app_args(up)[1]);
    if (!pl_is_nat(pv) || !pl_is_nat(mv) || pl_nat_byte_len(mv) > 2) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid unix path or permissions", false, 0);
      return true;
    }
    size_t plen = pl_nat_byte_len(pv);
    if (plen == 0 || plen >= sizeof(((struct sockaddr_un*)0)->sun_path)) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "unix socket path length invalid", false, 0);
      return true;
    }
    unix_path = malloc(plen + 1);
    ax_assume(unix_path != NULL, "oom");
    for (size_t i = 0; i < plen; i++) {
      uint8_t c = pl_nat_byte_at(pv, i);
      if (c == 0) {
        free(unix_path);
        *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                    "NUL in unix path", false, 0);
        return true;
      }
      unix_path[i] = (char)c;
    }
    unix_path[plen] = '\0';
    unix_perms = (uint16_t)pl_nat_u64_clamp(mv);
  }

  /* 1: http-transport (must agree with bind-address). */
  pl_cell* tr = pl_as(PL_TAG_APP, pl_resolve(cf[1]));
  if (tr == NULL || pl_app_head(tr) != 0 || pl_app_n(tr) != 2) {
    free(unix_path);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid http-transport", false, 0);
    return true;
  }
  bool tr_is_tcp = er_net_nat_eq_cstr(pl_app_args(tr)[0], "tcp");
  bool tr_is_unix = er_net_nat_eq_cstr(pl_app_args(tr)[0], "unix");
  if ((bind_is_tcp && !tr_is_tcp) || (bind_is_unix && !tr_is_unix)) {
    free(unix_path);
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                      "bind-address and http-transport disagree", false, 0);
    return true;
  }

  bool has_tls = false;
  er_tls_credential_view cred_view = {0};
  bool req_client_cert = false;
  const uint8_t* ca_pem = NULL;
  size_t ca_pem_len = 0;
  er_net_error_kind verr = ER_NET_ERR_NONE;

  if (tr_is_tcp) {
    pl_cell* tc = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(tr)[1]));
    if (tc == NULL || pl_app_head(tc) != 0 || pl_app_n(tc) != 2) {
      free(unix_path);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid tcp transport config", false, 0);
      return true;
    }
    if (!er_parse_http_versions_p1(pl_app_args(tc)[0], &verr)) {
      free(unix_path);
      *result_out =
          er_net_mk_err(t, verr, "unsupported HTTP version", false, 0);
      return true;
    }
    pl_val tls_v = pl_resolve(pl_app_args(tc)[1]);
    if (er_net_nat_eq_cstr(tls_v, "none")) {
      has_tls = false;
    } else {
      pl_cell* tp = pl_as(PL_TAG_APP, tls_v);
      if (tp == NULL || pl_app_head(tp) != 0 || pl_app_n(tp) != 2 ||
          !er_net_nat_eq_cstr(pl_app_args(tp)[0], "provided")) {
        free(unix_path);
        *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                    "invalid inbound-tls", false, 0);
        return true;
      }
      pl_cell* tprov = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(tp)[1]));
      if (tprov == NULL || pl_app_head(tprov) != 0 || pl_app_n(tprov) != 2) {
        free(unix_path);
        *result_out =
            er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                          "invalid inbound-tls provided record", false, 0);
        return true;
      }
      if (!er_net_tls_credential_get(a, pl_app_args(tprov)[0], &cred_view)) {
        free(unix_path);
        *result_out =
            er_net_mk_err(t, ER_NET_ERR_PERMISSION_DENIED,
                          "invalid or revoked tls-credential", false, 0);
        return true;
      }
      has_tls = true;
      pl_val ca_v = pl_resolve(pl_app_args(tprov)[1]);
      if (er_net_nat_eq_cstr(ca_v, "none")) {
        req_client_cert = false;
      } else {
        pl_cell* cap = pl_as(PL_TAG_APP, ca_v);
        if (cap == NULL || pl_app_head(cap) != 0 || pl_app_n(cap) != 2 ||
            !er_net_nat_eq_cstr(pl_app_args(cap)[0], "required")) {
          free(unix_path);
          *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                      "invalid client-auth", false, 0);
          return true;
        }
        pl_cell* carec = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(cap)[1]));
        pl_val trust_h =
            (carec != NULL && pl_app_head(carec) == 0 && pl_app_n(carec) == 1)
                ? pl_app_args(carec)[0]
                : pl_app_args(cap)[1];
        if (!er_net_tls_trust_store_get(a, trust_h, &ca_pem, &ca_pem_len)) {
          free(unix_path);
          *result_out =
              er_net_mk_err(t, ER_NET_ERR_PERMISSION_DENIED,
                            "invalid or revoked tls-trust-store", false, 0);
          return true;
        }
        req_client_cert = true;
      }
    }
  } else {
    pl_cell* uc = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(tr)[1]));
    if (uc == NULL || pl_app_head(uc) != 0 || pl_app_n(uc) != 1) {
      free(unix_path);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid unix transport config", false, 0);
      return true;
    }
    if (!er_parse_http_versions_p1(pl_app_args(uc)[0], &verr)) {
      free(unix_path);
      *result_out =
          er_net_mk_err(t, verr, "unsupported HTTP version", false, 0);
      return true;
    }
  }

  /* 3 & 4: websocket / webtransport flags. */
  pl_val ws_v = pl_resolve(cf[3]);
  pl_val wt_v = pl_resolve(cf[4]);
  if (!pl_is_nat(ws_v) || ws_v > 1 || !pl_is_nat(wt_v) || wt_v > 1) {
    free(unix_path);
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                      "websocket/webtransport must be bool", false, 0);
    return true;
  }
  if (wt_v == 1) {
    free(unix_path);
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "WebTransport requires HTTP/3 (P3)", false, 0);
    return true;
  }

  /* 5: limits. */
  er_listener_limits limits;
  er_net_error_kind lerr = ER_NET_ERR_NONE;
  if (!er_parse_listener_limits(cf[5], &limits, &lerr)) {
    free(unix_path);
    *result_out = er_net_mk_err(
        t, lerr, "invalid or unsupported listener limits", false, 0);
    return true;
  }

  /* 2: authorities (nonempty list[authority]). */
  pl_cell* auths_row = pl_as(PL_TAG_APP, pl_resolve(cf[2]));
  if (auths_row == NULL || pl_app_head(auths_row) != 0 ||
      pl_app_n(auths_row) == 0) {
    free(unix_path);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "authorities list must be nonempty", false, 0);
    return true;
  }
  size_t acount = pl_app_n(auths_row);
  er_http_authority* authorities = calloc(acount, sizeof(*authorities));
  ax_assume(authorities != NULL, "oom");
  for (size_t i = 0; i < acount; i++) {
    if (!er_parse_authority_val(pl_app_args(auths_row)[i], &authorities[i])) {
      free(authorities);
      free(unix_path);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid authority entry", false, 0);
      return true;
    }
  }

  /* Check bind-authority BEFORE any native bind (A02). */
  bool allowed =
      bind_is_tcp ? er_net_bind_check_tcp(a, bind_auth, &bind_ip, bind_port,
                                          !has_tls, false)
                  : er_net_bind_check_unix(a, bind_auth, unix_path, unix_perms);
  if (!allowed) {
    free(authorities);
    free(unix_path);
    *result_out = er_net_mk_err(t, ER_NET_ERR_PERMISSION_DENIED,
                                "bind denied by bind-authority", false, 0);
    return true;
  }

  er_net_device* dev = er_net_device_get(sys);
  er_lws_hub* hub = er_lws_hub_ensure(dev);
  if (hub == NULL) {
    free(authorities);
    free(unix_path);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INTERNAL,
                                "failed to start LWS I/O thread", false, 0);
    return true;
  }

  /* Allocate listener and submit CMD_LISTEN to LWS owner thread. */
  er_http_listener* l = calloc(1, sizeof(*l));
  ax_assume(l != NULL, "oom");
  ax_assume(pthread_mutex_init(&l->mu, NULL) == 0, "pthread_mutex_init");
  l->sys = sys;
  er_net_device_retain(dev);
  l->dev = dev;
  l->hub = hub;
  __atomic_store_n(&l->refs, 1u, __ATOMIC_RELAXED); /* CMD_LISTEN ref */
  l->state = ER_LS_STARTING;
  l->is_unix = bind_is_unix;
  l->bind_ip = bind_ip;
  l->bind_port = bind_port;
  l->unix_path = unix_path;
  l->unix_perms = unix_perms;
  l->authorities = authorities;
  l->authority_count = acount;
  l->allow_websocket = (ws_v == 1);
  l->limits = limits;
  l->has_tls = has_tls;
  if (has_tls) {
    l->cert_pem = malloc(cred_view.cert_pem_len + 1);
    l->key_pem = malloc(cred_view.key_pem_len + 1);
    ax_assume(l->cert_pem != NULL && l->key_pem != NULL, "oom");
    memcpy(l->cert_pem, cred_view.cert_pem, cred_view.cert_pem_len);
    l->cert_pem[cred_view.cert_pem_len] = '\0';
    l->cert_pem_len = cred_view.cert_pem_len;
    memcpy(l->key_pem, cred_view.key_pem, cred_view.key_pem_len);
    l->key_pem[cred_view.key_pem_len] = '\0';
    l->key_pem_len = cred_view.key_pem_len;
    l->require_client_cert = req_client_cert;
    if (req_client_cert && ca_pem != NULL) {
      l->ca_pem = malloc(ca_pem_len + 1);
      ax_assume(l->ca_pem != NULL, "oom");
      memcpy(l->ca_pem, ca_pem, ca_pem_len);
      l->ca_pem[ca_pem_len] = '\0';
      l->ca_pem_len = ca_pem_len;
    }
  }

  er_async_park_opts opts = {
      .on_cancel = er_net_async_build_cancelled,
  };
  l->listen_actor = a;
  l->listen_wait = er_async_park_opts_start(sys, a, &opts);
  *parked_out = true;

  er_hub_push_cmd(hub, ER_LWS_CMD_LISTEN, l, NULL, false);
  er_listener_release(l); /* transfer sole ownership to CMD_LISTEN */
  return true;
}

static bool er_svc_http_accept(er_scheduler* sys, er_actor* a,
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
      er_resource_lookup(a, args[0], &er_http_listener_kind, &state);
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

  er_http_listener* l = state;
  er_http_exchange* ready_ex = NULL;
  er_net_error_kind err_kind = ER_NET_ERR_NONE;
  const char* err_detail = NULL;

  pthread_mutex_lock(&l->mu);
  if (l->state != ER_LS_OPEN) {
    err_kind = ER_NET_ERR_CLOSED;
    err_detail = "listener closed or draining";
  } else if (l->admitted_head != NULL) {
    ready_ex = l->admitted_head;
    l->admitted_head = ready_ex->qnext;
    if (l->admitted_head == NULL)
      l->admitted_tail = NULL;
    ready_ex->qnext = NULL;
    ready_ex->in_admitted_q = false;
    l->pending_accept_count--;
    er_exch_retain(ready_ex);
    pthread_mutex_lock(&ready_ex->mu);
    if (ready_ex->state == ER_EX_QUEUED)
      ready_ex->state = ER_EX_WAITING_RESPONSE;
    pthread_mutex_unlock(&ready_ex->mu);
  } else if (has_deadline && ax_monotonic_ns() >= deadline_ns) {
    err_kind = ER_NET_ERR_DEADLINE;
    err_detail = "wait deadline exceeded";
  } else if (l->pending_waiter_count >= l->limits.pending_accept_waiters) {
    err_kind = ER_NET_ERR_LIMIT;
    err_detail = "pending accept waiters limit reached";
  } else {
    er_accept_wait_ctx* wctx = calloc(1, sizeof(*wctx));
    ax_assume(wctx != NULL, "oom");
    er_listener_retain(l);
    wctx->listener = l;
    wctx->actor = a;
    wctx->queued = true;
    er_async_park_opts opts = {
        .cancel = er_accept_cancel_cb,
        .cancel_ctx = wctx,
        .on_cancel = er_net_async_build_cancelled,
        .has_deadline = has_deadline,
        .deadline_ns = deadline_ns,
        .on_timeout = er_net_async_build_deadline,
    };
    wctx->wait = er_async_park_opts_start(sys, a, &opts);
    wctx->prev = l->wait_tail;
    if (l->wait_tail != NULL)
      l->wait_tail->next = wctx;
    else
      l->wait_head = wctx;
    l->wait_tail = wctx;
    l->pending_waiter_count++;
    *parked_out = true;
  }
  pthread_mutex_unlock(&l->mu);

  if (*parked_out)
    return true;
  if (ready_ex != NULL) {
    *result_out = er_mk_request_val(t, a, ready_ex);
    er_exch_release(ready_ex);
    return true;
  }
  *result_out = er_net_mk_err(t, err_kind, err_detail, false, 0);
  return true;
}

static bool er_svc_http_reply(er_scheduler* sys, er_actor* a,
                              const pl_val* args, pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_http_exchange_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }
  er_http_exchange* ex = state;

  /* response-head = (0 status headers send-body) */
  pl_cell* rh = pl_as(PL_TAG_APP, pl_resolve(args[1]));
  if (rh == NULL || pl_app_head(rh) != 0 || pl_app_n(rh) != 3) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid response-head", false, 0);
    return true;
  }
  pl_val st_v = pl_resolve(pl_app_args(rh)[0]);
  if (!pl_is_nat(st_v) || pl_nat_byte_len(st_v) > 2) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid HTTP status", false, 0);
    return true;
  }
  uint64_t status = pl_nat_u64_clamp(st_v);
  if (status < 200 || status > 599) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "final HTTP status must be 200..599", false, 0);
    return true;
  }

  /* Parse send-body = "none" | (0 "fixed" u64) | "streamed". */
  er_send_body_mode bmode = ER_SB_NONE;
  uint64_t fixed_len = 0;
  pl_val bv = pl_resolve(pl_app_args(rh)[2]);
  if (er_net_nat_eq_cstr(bv, "none")) {
    bmode = ER_SB_NONE;
  } else if (er_net_nat_eq_cstr(bv, "streamed")) {
    bmode = ER_SB_STREAMED;
  } else {
    pl_cell* bp = pl_as(PL_TAG_APP, bv);
    if (bp == NULL || pl_app_head(bp) != 0 || pl_app_n(bp) != 2 ||
        !er_net_nat_eq_cstr(pl_app_args(bp)[0], "fixed")) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid send-body", false, 0);
      return true;
    }
    pl_val lv = pl_resolve(pl_app_args(bp)[1]);
    if (!pl_is_nat(lv) || pl_nat_byte_len(lv) > 8) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid fixed body length", false, 0);
      return true;
    }
    bmode = ER_SB_FIXED;
    fixed_len = pl_nat_u64_clamp(lv);
  }

  /* HTTP status/method body semantics (§5 & A08). */
  bool is_head = strcmp(ex->method, "HEAD") == 0;
  if (status == 204 && bmode != ER_SB_NONE) {
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                      "204 response requires send-body none", false, 0);
    return true;
  }
  if (status == 205 &&
      !(bmode == ER_SB_NONE || (bmode == ER_SB_FIXED && fixed_len == 0))) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "205 response must have empty body", false, 0);
    return true;
  }
  if ((status == 304 || is_head) && bmode == ER_SB_STREAMED) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "HEAD/304 cannot use streamed body", false, 0);
    return true;
  }
  if (bmode == ER_SB_FIXED && ex->listener->limits.has_response_body_bytes &&
      fixed_len > ex->listener->limits.response_body_bytes) {
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_TOO_LARGE,
                      "response body exceeds configured limit", false, 0);
    return true;
  }

  /* Parse and validate response headers (§5 & A05). */
  pl_val hrow_v = pl_resolve(pl_app_args(rh)[1]);
  er_http_hdr_kv* hdrs = NULL;
  size_t hcount = 0;
  size_t hbytes = 0;
  if (hrow_v != 0) {
    pl_cell* hr = pl_as(PL_TAG_APP, hrow_v);
    if (hr == NULL || pl_app_head(hr) != 0) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid response headers list", false, 0);
      return true;
    }
    uint32_t n = pl_app_n(hr);
    if (n > ex->listener->limits.header_fields) {
      *result_out = er_net_mk_err(t, ER_NET_ERR_TOO_LARGE,
                                  "too many response headers", false, 0);
      return true;
    }
    hdrs = calloc(n, sizeof(*hdrs));
    ax_assume(hdrs != NULL, "oom");
    for (uint32_t i = 0; i < n; i++) {
      pl_cell* kv = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(hr)[i]));
      if (kv == NULL || pl_app_head(kv) != 0 || pl_app_n(kv) != 2) {
        er_http_hdrs_free(hdrs, hcount);
        *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                    "invalid response header pair", false, 0);
        return true;
      }
      pl_val nv = pl_resolve(pl_app_args(kv)[0]);
      pl_val vv = pl_resolve(pl_app_args(kv)[1]);
      size_t vlen = 0;
      if (!pl_is_nat(nv) || !er_net_bar_len(vv, &vlen)) {
        er_http_hdrs_free(hdrs, hcount);
        *result_out =
            er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                          "header name must be nat, value bar", false, 0);
        return true;
      }
      size_t nlen = pl_nat_byte_len(nv);
      if (nlen == 0 ||
          hbytes + nlen + vlen + 4 > ex->listener->limits.header_bytes) {
        er_http_hdrs_free(hdrs, hcount);
        *result_out = er_net_mk_err(
            t, nlen == 0 ? ER_NET_ERR_INVALID_ARGUMENT : ER_NET_ERR_TOO_LARGE,
            "response header size invalid", false, 0);
        return true;
      }
      char* nbuf = malloc(nlen + 1);
      uint8_t* vbuf = malloc(vlen > 0 ? vlen : 1);
      ax_assume(nbuf != NULL && vbuf != NULL, "oom");
      for (size_t k = 0; k < nlen; k++)
        nbuf[k] = (char)pl_nat_byte_at(nv, k);
      nbuf[nlen] = '\0';
      if (vlen > 0)
        er_net_bar_copy(vv, 0, vbuf, vlen);

      if (!er_http_valid_lower_token((const uint8_t*)nbuf, nlen) ||
          er_http_is_forbidden_app_header(nbuf, nlen) ||
          !er_http_valid_header_val(vbuf, vlen)) {
        free(nbuf);
        free(vbuf);
        er_http_hdrs_free(hdrs, hcount);
        *result_out =
            er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                          "invalid or forbidden response header", false, 0);
        return true;
      }
      hbytes += nlen + vlen + 4;
      hdrs[hcount++] = (er_http_hdr_kv){
          .name = nbuf, .name_len = nlen, .val = vbuf, .val_len = vlen};
    }
  }

  bool needs_tx =
      !is_head && status != 204 && status != 304 && status != 205 &&
      (bmode == ER_SB_STREAMED || (bmode == ER_SB_FIXED && fixed_len > 0));

  er_stream_core* tx_core = NULL;
  if (needs_tx) {
    er_exch_retain(ex); /* tx stream backend_ctx ref */
    er_stream_spec tspec = {
        .rx_cap = 64,
        .tx_cap = ex->listener->limits.stream_tx_bytes,
        .has_fixed_tx = (bmode == ER_SB_FIXED),
        .fixed_tx_len = fixed_len,
        .coupled_abort = true,
        .defer_finish = true, /* finish completes when wire bytes flush */
        .ops = &er_http_tx_ops,
        .backend_ctx = ex,
    };
    tx_core = er_stream_core_new(sys, &tspec);
  }

  /* Atomically commit response once (A10). */
  bool committed = false;
  pthread_mutex_lock(&ex->mu);
  if (ex->state == ER_EX_WAITING_RESPONSE) {
    ex->state = ER_EX_RESPONSE_COMMITTED;
    ex->resp_status = (uint16_t)status;
    ex->resp_hdrs = hdrs;
    ex->resp_hdr_count = hcount;
    ex->resp_body_mode = bmode;
    ex->resp_fixed_len = fixed_len;
    ex->resp_no_wire_body = !needs_tx;
    ex->resp_tx = tx_core;
    committed = true;
  }
  pthread_mutex_unlock(&ex->mu);

  if (!committed) {
    er_http_hdrs_free(hdrs, hcount);
    if (tx_core != NULL)
      er_stream_core_release(tx_core);
    *result_out = er_net_mk_err(
        t, ER_NET_ERR_CLOSED, "exchange already replied or aborted", false, 0);
    return true;
  }

  pl_val tx_opt = 0;
  if (tx_core != NULL) {
    tx_opt = er_mk_opt_some(t, er_stream_mint_write(a, tx_core));
  }
  er_hub_push_cmd(ex->listener->hub, ER_LWS_CMD_REPLY, NULL, ex, false);
  *result_out = er_net_mk_ok(t, tx_opt);
  return true;
}

static bool er_svc_http_abort(er_actor* a, const pl_val* args,
                              pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(args[0]));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "http-abort expects (0 \"incoming\" exch) or "
                                "(0 \"outgoing\" out)",
                                false, 0);
    return true;
  }
  if (er_net_nat_eq_cstr(pl_app_args(p)[0], "outgoing")) {
    return er_net_http_client_abort(a, pl_app_args(p)[1], result_out);
  }
  if (!er_net_nat_eq_cstr(pl_app_args(p)[0], "incoming")) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "unknown http-abort variant", false, 0);
    return true;
  }
  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, pl_app_args(p)[1], &er_http_exchange_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }
  er_exch_abort_internal((er_http_exchange*)state, ER_NET_ERR_CLOSED, true);
  *result_out = er_net_mk_ok(t, 0);
  return true;
}

static bool er_svc_http_close(er_scheduler* sys, er_actor* a,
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
      er_resource_lookup(a, args[0], &er_http_listener_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }
  bool immediate = er_net_nat_eq_cstr(args[1], "immediate");
  bool drain = er_net_nat_eq_cstr(args[1], "drain");
  if (!immediate && !drain) {
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                      "close-mode must be immediate or drain", false, 0);
    return true;
  }
  bool has_deadline = false;
  uint64_t deadline_ns = 0;
  if (!er_net_parse_wait_opts(args[2], &has_deadline, &deadline_ns)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  er_http_listener* l = state;
  er_accept_wait_ctx* accept_waiters = NULL;
  bool already_closed = false;
  bool busy = false;

  pthread_mutex_lock(&l->mu);
  if (l->state == ER_LS_CLOSED) {
    already_closed = true;
  } else if (l->state == ER_LS_DRAINING || l->close_waiter != NULL) {
    busy = true;
  } else {
    uint64_t now = ax_monotonic_ns();
    uint64_t shut_dl = l->limits.shutdown_timeout_ns > 0 &&
                               l->limits.shutdown_timeout_ns < UINT64_MAX - now
                           ? now + l->limits.shutdown_timeout_ns
                           : UINT64_MAX;
    uint64_t eff_dl =
        (has_deadline && deadline_ns < shut_dl) ? deadline_ns : shut_dl;

    l->state = immediate ? ER_LS_CLOSED : ER_LS_DRAINING;
    er_listener_wake_all_accepts_locked(l, &accept_waiters);

    er_close_wait_ctx* cw = calloc(1, sizeof(*cw));
    ax_assume(cw != NULL, "oom");
    er_listener_retain(l);
    cw->listener = l;
    cw->is_drain = drain;
    cw->deadline_ns = eff_dl;

    er_async_park_opts opts = {
        .cancel = er_close_cancel_cb,
        .cancel_ctx = cw,
        .on_cancel = er_net_async_build_cancelled,
    };
    cw->wait = er_async_park_opts_start(sys, a, &opts);
    l->close_waiter = cw;
    *parked_out = true;
  }
  pthread_mutex_unlock(&l->mu);

  er_listener_finish_accept_list_closed(accept_waiters);

  if (already_closed) {
    *result_out = er_net_mk_ok(t, 0);
    return true;
  }
  if (busy) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_BUSY,
                                "listener close already in progress", false, 0);
    return true;
  }
  er_hub_push_cmd(l->hub, ER_LWS_CMD_CLOSE_LISTENER, l, NULL, immediate);
  return true;
}

bool er_net_http_service(er_scheduler* sys, er_actor* a, pl_val name,
                         uint32_t argc, const pl_val* args, bool* parked_out,
                         pl_val* result_out) {
  if (er_net_nat_eq_cstr(name, "NetHttpListen")) {
    ax_assume(argc == 2, "NetHttpListen arity");
    return er_svc_http_listen(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpAccept")) {
    ax_assume(argc == 2, "NetHttpAccept arity");
    return er_svc_http_accept(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpReply")) {
    ax_assume(argc == 2, "NetHttpReply arity");
    return er_svc_http_reply(sys, a, args, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpAbort")) {
    ax_assume(argc == 1, "NetHttpAbort arity");
    return er_svc_http_abort(a, args, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpClose")) {
    ax_assume(argc == 3, "NetHttpClose arity");
    return er_svc_http_close(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpOpen")) {
    ax_assume(argc == 3, "NetHttpOpen arity");
    return er_net_http_client_open(sys, a, args, parked_out, result_out);
  }
  if (er_net_nat_eq_cstr(name, "NetHttpAwait")) {
    ax_assume(argc == 2, "NetHttpAwait arity");
    return er_net_http_client_await(sys, a, args, parked_out, result_out);
  }
  return false;
}

#endif /* !ENKI_WASM */
