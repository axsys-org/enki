#include "net_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "axsys/assume.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "plan/build.h"
#include "plan/nat.h"

#ifdef ENKI_WASM

bool er_net_http_client_open(er_scheduler* sys, er_actor* a, const pl_val* args,
                             bool* parked_out, pl_val* result_out) {
  AX_UNUSED(sys);
  AX_UNUSED(args);
  *parked_out = false;
  *result_out =
      er_net_mk_err(a->t, ER_NET_ERR_UNSUPPORTED,
                    "outbound HTTP is not available in WASM", false, 0);
  return true;
}

bool er_net_http_client_await(er_scheduler* sys, er_actor* a,
                              const pl_val* args, bool* parked_out,
                              pl_val* result_out) {
  AX_UNUSED(sys);
  AX_UNUSED(args);
  *parked_out = false;
  *result_out =
      er_net_mk_err(a->t, ER_NET_ERR_UNSUPPORTED,
                    "outbound HTTP is not available in WASM", false, 0);
  return true;
}

bool er_net_http_client_abort(er_actor* a, pl_val outgoing_handle,
                              pl_val* result_out) {
  AX_UNUSED(outgoing_handle);
  *result_out =
      er_net_mk_err(a->t, ER_NET_ERR_UNSUPPORTED,
                    "outbound HTTP is not available in WASM", false, 0);
  return true;
}

void er_net_http_client_teardown(er_net_device* dev) {
  AX_UNUSED(dev);
}

#else /* !ENKI_WASM */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static const char er_http_outgoing_kind;

#define ER_CLIENT_MAX_METHOD_LEN       ((size_t)31)
#define ER_CLIENT_MAX_HOST_LEN         ((size_t)255)
#define ER_CLIENT_MAX_CANDIDATES       ((size_t)16)
#define ER_CLIENT_TX_CHUNK_BYTES       ((size_t)16384)
#define ER_CLIENT_RX_IO_BYTES          ((size_t)16384)
#define ER_CLIENT_DEFAULT_HEADER_BYTES ((uint32_t)32768)
#define ER_CLIENT_DEFAULT_HEADER_FLDS  ((uint32_t)128)
#define ER_CLIENT_DEFAULT_STREAM_BYTES ((uint32_t)65536)
#define ER_CLIENT_DEFAULT_CONNECT_NS   ((uint64_t)10000000000ULL)
#define ER_CLIENT_DEFAULT_IDLE_NS      ((uint64_t)30000000000ULL)
#define ER_CLIENT_POLL_MAX_MS          ((int)250)

typedef struct er_http_outgoing er_http_outgoing;

typedef struct er_client_hdr_kv {
  char* name; /* lowercase ASCII token */
  size_t name_len;
  uint8_t* val;
  size_t val_len;
} er_client_hdr_kv;

typedef struct er_client_limits {
  uint32_t header_bytes;
  uint32_t header_fields;
  bool has_request_body_bytes;
  uint64_t request_body_bytes;
  bool has_response_body_bytes;
  uint64_t response_body_bytes;
  uint32_t stream_rx_bytes;
  uint32_t stream_tx_bytes;
  uint64_t connect_timeout_ns;
  uint64_t idle_timeout_ns;
} er_client_limits;

typedef enum {
  ER_CSB_NONE = 0,
  ER_CSB_FIXED,
  ER_CSB_STREAMED,
} er_client_send_mode;

typedef enum {
  ER_CRB_NONE = 0,
  ER_CRB_FIXED,
  ER_CRB_CHUNKED,
  ER_CRB_CLOSE_DELIM,
} er_client_recv_mode;

typedef enum {
  ER_OUT_INIT = 0,
  ER_OUT_DNS,
  ER_OUT_CONNECTING,
  ER_OUT_TLS_HANDSHAKE,
  ER_OUT_ACTIVE,
  ER_OUT_DONE,
  ER_OUT_ABORTED,
} er_out_phase;

typedef enum {
  ER_CHK_SIZE_LINE = 0,
  ER_CHK_DATA,
  ER_CHK_DATA_CR,
  ER_CHK_DATA_LF,
  ER_CHK_TRAILERS,
  ER_CHK_DONE,
} er_chunk_state;

typedef struct er_resolved_cand {
  struct sockaddr_storage ss;
  socklen_t slen;
  er_ip_addr ip;
} er_resolved_cand;

typedef struct er_client_peer_info {
  bool has_inet;
  er_ip_addr ip;
  uint16_t port;
  bool has_tls;
  char sni[ER_CLIENT_MAX_HOST_LEN + 1];
  bool has_sni;
  uint8_t alpn[64];
  size_t alpn_len;
  bool has_alpn;
  uint8_t cert_fp[32];
  bool has_cert_fp;
  bool cert_verified;
} er_client_peer_info;

struct er_http_client_hub {
  er_net_device* dev;
  pthread_mutex_t mu;
  pthread_cond_t dns_cv;
  pthread_t thread;
  bool thread_started;
  bool shutdown;
  int wake_pipe[2];
  uint32_t active_dns;
  er_http_outgoing* ex_head;
  er_http_outgoing* ex_tail;
};

struct er_http_outgoing {
  er_scheduler* sys;
  er_net_device* dev;
  er_http_client_hub* hub;
  er_actor* open_actor; /* touched ONLY on scheduler thread in open builder */
  uint32_t refs;        /* atomic */
  pthread_mutex_t mu;

  er_resource* egress_res;

  /* Request specification */
  char method[ER_CLIENT_MAX_METHOD_LEN + 1];
  bool is_https;
  bool host_is_ip;
  char host_str[ER_CLIENT_MAX_HOST_LEN + 1];
  er_ip_addr host_ip;
  uint16_t port;
  bool explicit_port;
  uint8_t* path_query;
  size_t path_query_len;
  er_client_hdr_kv* req_hdrs;
  size_t req_hdr_count;
  er_client_send_mode send_mode;
  uint64_t send_fixed_len;

  /* TLS configuration */
  bool tls_system_trust;
  uint8_t* ca_pem;
  size_t ca_pem_len;
  bool has_client_cred;
  uint8_t* client_cert_pem;
  size_t client_cert_pem_len;
  uint8_t* client_key_pem;
  size_t client_key_pem_len;

  er_client_limits limits;

  /* Connection / poll thread state */
  er_out_phase phase;
  bool in_hub_list;
  er_http_outgoing* hub_prev;
  er_http_outgoing* hub_next;

  /* DNS result staging (written by DNS worker under ex->mu) */
  bool dns_done;
  er_net_error_kind dns_err;
  char dns_err_detail[ER_NET_DETAIL_MAX_BYTES + 1];
  er_resolved_cand cands[ER_CLIENT_MAX_CANDIDATES];
  size_t cand_count;
  size_t cand_idx;

  int fd;
  SSL_CTX* ssl_ctx;
  SSL* ssl;
  bool ssl_want_read_for_tx;
  bool ssl_want_write_for_rx;
  bool tls_want_read;
  bool tls_want_write;
  uint64_t open_deadline_ns;
  uint64_t last_activity_ns;

  /* Request TX state */
  uint8_t* tx_buf;
  size_t tx_len;
  size_t tx_off;
  size_t tx_cap;
  er_stream_core* req_tx;
  uint64_t tx_body_sent;
  bool tx_final_chunk_queued;
  _Atomic bool tx_done;
  _Atomic bool tx_failed;
  bool req_tx_closed_or_aborted;

  /* Response RX state */
  uint8_t* rx_head;
  size_t rx_head_len;
  size_t rx_head_cap;
  bool resp_head_ready;
  uint16_t resp_status;
  er_client_hdr_kv* resp_hdrs;
  size_t resp_hdr_count;
  bool resp_has_content_len;
  uint64_t resp_content_len;
  er_client_recv_mode resp_body_mode;
  uint64_t resp_body_recvd;

  er_chunk_state chk_state;
  uint64_t chk_rem;
  char chk_line[128];
  size_t chk_line_len;
  size_t chk_trailer_bytes;
  bool chk_trailer_line_empty;
  bool chk_trailer_seen_cr;

  uint8_t* rx_pending;
  size_t rx_pending_len;
  size_t rx_pending_off;
  size_t rx_pending_cap;
  er_stream_core* resp_rx;
  _Atomic bool rx_done;
  bool rx_stopped_atomic; /* atomic */
  bool rx_eof_pending;
  bool rx_reset_pending;
  er_net_error_kind rx_reset_kind;

  er_client_peer_info peer;

  /* Waiters & lifecycle flags */
  er_async_wait* open_wait;
  bool open_committed;
  er_async_wait* await_wait;
  er_actor* await_actor;
  bool await_delivered;
  bool outgoing_handle_closed;

  bool resp_err_set;
  er_net_error_kind resp_err_kind;
  char resp_err_detail[ER_NET_DETAIL_MAX_BYTES + 1];
};

static pthread_mutex_t er_client_hub_init_mu = PTHREAD_MUTEX_INITIALIZER;

/* ── Helpers: secure wipe, refcounting, hub wakeup ─────────────────────── */

static void er_client_secure_zero(void* ptr, size_t len) {
  volatile uint8_t* p = (volatile uint8_t*)ptr;
  for (size_t i = 0; i < len; i++)
    p[i] = 0;
}

static void er_client_free_hdrs(er_client_hdr_kv* hdrs, size_t count) {
  if (hdrs == NULL)
    return;
  for (size_t i = 0; i < count; i++) {
    free(hdrs[i].name);
    free(hdrs[i].val);
  }
  free(hdrs);
}

static void er_client_hub_wake(er_http_client_hub* hub) {
  if (hub == NULL || hub->wake_pipe[1] < 0)
    return;
  uint8_t b = 1;
  ssize_t r;
  do {
    r = write(hub->wake_pipe[1], &b, 1);
  } while (r < 0 && errno == EINTR);
  AX_UNUSED(r);
}

static void er_out_retain(er_http_outgoing* ex) {
  __atomic_add_fetch(&ex->refs, 1u, __ATOMIC_RELAXED);
}

static void er_out_close_socket_only(er_http_outgoing* ex) {
  if (ex->ssl != NULL) {
    SSL_free(ex->ssl);
    ex->ssl = NULL;
  }
  if (ex->ssl_ctx != NULL) {
    SSL_CTX_free(ex->ssl_ctx);
    ex->ssl_ctx = NULL;
  }
  if (ex->fd >= 0) {
    close(ex->fd);
    ex->fd = -1;
  }
}

static void er_out_release(er_http_outgoing* ex) {
  if (ex == NULL)
    return;
  if (__atomic_sub_fetch(&ex->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    er_out_close_socket_only(ex);
    if (ex->egress_res != NULL)
      er_resource_release(ex->egress_res);
    if (ex->req_tx != NULL)
      er_stream_core_release(ex->req_tx);
    if (ex->resp_rx != NULL)
      er_stream_core_release(ex->resp_rx);
    if (ex->open_wait != NULL)
      er_async_wait_release(ex->open_wait);
    if (ex->await_wait != NULL)
      er_async_wait_release(ex->await_wait);
    free(ex->path_query);
    er_client_free_hdrs(ex->req_hdrs, ex->req_hdr_count);
    er_client_free_hdrs(ex->resp_hdrs, ex->resp_hdr_count);
    free(ex->ca_pem);
    free(ex->client_cert_pem);
    if (ex->client_key_pem != NULL) {
      er_client_secure_zero(ex->client_key_pem, ex->client_key_pem_len);
      free(ex->client_key_pem);
    }
    free(ex->tx_buf);
    free(ex->rx_head);
    free(ex->rx_pending);
    if (ex->dev != NULL)
      er_net_device_release(ex->dev);
    pthread_mutex_destroy(&ex->mu);
    free(ex);
  }
}

static void er_out_set_resp_err_locked(er_http_outgoing* ex,
                                       er_net_error_kind kind,
                                       const char* detail) {
  if (ex->resp_err_set)
    return;
  ex->resp_err_set = true;
  ex->resp_err_kind = kind;
  if (detail != NULL) {
    size_t n = strlen(detail);
    if (n > ER_NET_DETAIL_MAX_BYTES)
      n = ER_NET_DETAIL_MAX_BYTES;
    memcpy(ex->resp_err_detail, detail, n);
    ex->resp_err_detail[n] = '\0';
  } else {
    ex->resp_err_detail[0] = '\0';
  }
}

static bool er_out_set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0)
    return false;
  if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
    return false;
#ifdef SO_NOSIGPIPE
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  int nodelay = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  return true;
}

static ssize_t er_sock_send_nosigpipe(int fd, const void* buf, size_t len) {
#ifdef MSG_NOSIGNAL
  return send(fd, buf, len, MSG_NOSIGNAL);
#else
  return send(fd, buf, len, 0);
#endif
}

/* ── HTTP token & header validation helpers ────────────────────────────── */

static bool er_is_tchar(uint8_t c) {
  if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
      (c >= '0' && c <= '9'))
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

static bool er_is_valid_hdr_val_bytes(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    uint8_t c = data[i];
    if (c == 0 || c == '\r' || c == '\n')
      return false;
    if (c < 0x20 && c != '\t')
      return false;
    if (c == 0x7f)
      return false;
  }
  return true;
}

static bool er_is_forbidden_req_header(const char* lower, size_t len) {
  if (len == 0 || lower[0] == ':')
    return true;
  static const char* const forbidden[] = {
      "host",       "content-length", "transfer-encoding",
      "connection", "keep-alive",     "proxy-connection",
      "te",         "upgrade",        "trailer",
  };
  for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
    if (strlen(forbidden[i]) == len && memcmp(lower, forbidden[i], len) == 0)
      return true;
  }
  return false;
}

static bool er_is_hop_by_hop_resp_header(const char* lower, size_t len) {
  static const char* const stripped[] = {
      "content-length", "transfer-encoding", "connection",
      "keep-alive",     "proxy-connection",  "te",
      "upgrade",        "trailer",
  };
  for (size_t i = 0; i < sizeof(stripped) / sizeof(stripped[0]); i++) {
    if (strlen(stripped[i]) == len && memcmp(lower, stripped[i], len) == 0)
      return true;
  }
  return false;
}

static bool er_parse_u64_decimal(const char* s, size_t n, uint64_t* out) {
  if (n == 0)
    return false;
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)s[i];
    if (c < '0' || c > '9')
      return false;
    uint64_t d = (uint64_t)(c - '0');
    if (v > (UINT64_MAX - d) / 10)
      return false;
    v = v * 10 + d;
  }
  *out = v;
  return true;
}

static bool er_parse_u64_hex(const char* s, size_t n, uint64_t* out) {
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

static bool er_ascii_eq_ci_n(const char* a, size_t an, const char* b) {
  size_t bn = strlen(b);
  if (an != bn)
    return false;
  for (size_t i = 0; i < an; i++) {
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
      return false;
  }
  return true;
}

static bool er_connection_lists_header(const char* conn_val, size_t conn_len,
                                       const char* lower_name,
                                       size_t name_len) {
  size_t i = 0;
  while (i < conn_len) {
    while (i < conn_len &&
           (conn_val[i] == ',' || conn_val[i] == ' ' || conn_val[i] == '\t'))
      i++;
    size_t start = i;
    while (i < conn_len && conn_val[i] != ',')
      i++;
    size_t end = i;
    while (end > start &&
           (conn_val[end - 1] == ' ' || conn_val[end - 1] == '\t'))
      end--;
    if (end - start == name_len &&
        er_ascii_eq_ci_n(conn_val + start, end - start, lower_name))
      return true;
  }
  return false;
}

/* ── PLAN value builders (GC1-safe, scheduler thread only) ─────────────── */

static pl_val er_c_mk_opt_some(pl_thread* t, pl_val inner) {
  size_t base = t->vsp;
  pl_vpush(t, inner);
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val opt = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return opt;
}

static pl_val er_c_mk_ip_val(pl_thread* t, const er_ip_addr* ip) {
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

static pl_val er_c_mk_peer_info(pl_thread* t, const er_client_peer_info* p) {
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"h1_1", 4));

  if (p->has_inet) {
    size_t ab = t->vsp;
    pl_vpush(t, er_c_mk_ip_val(t, &p->ip));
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
  } else {
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"unavailable", 11));
  }

  if (!p->has_tls) {
    pl_vpush(t, 0);
  } else {
    size_t tb = t->vsp;
    if (p->has_sni)
      pl_vpush(t,
               er_c_mk_opt_some(t, pl_nat_from_bytes(t, (const uint8_t*)p->sni,
                                                     strlen(p->sni))));
    else
      pl_vpush(t, 0);
    if (p->has_alpn)
      pl_vpush(t, er_c_mk_opt_some(t, er_net_mk_bar(t, p->alpn, p->alpn_len)));
    else
      pl_vpush(t, 0);
    if (p->has_cert_fp)
      pl_vpush(t, er_c_mk_opt_some(t, er_net_mk_bar(t, p->cert_fp, 32)));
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

/* ── Outgoing handle close/drop & abort ────────────────────────────────── */

static void er_out_abort_internal(er_http_outgoing* ex, er_net_error_kind err,
                                  const char* detail);

static void er_out_res_close(void* state) {
  er_http_outgoing* ex = state;
  er_async_wait* aw = NULL;
  bool should_abort = false;

  pthread_mutex_lock(&ex->mu);
  ex->outgoing_handle_closed = true;
  if (!ex->await_delivered) {
    aw = ex->await_wait;
    ex->await_wait = NULL;
    ex->await_actor = NULL;
    if (ex->req_tx == NULL || ex->req_tx_closed_or_aborted || ex->tx_done ||
        ex->tx_failed)
      should_abort = true;
  }
  pthread_mutex_unlock(&ex->mu);

  if (aw != NULL) {
    er_async_complete(aw, er_net_async_build_closed, NULL, NULL);
    er_async_wait_release(aw);
  }
  if (should_abort) {
    er_out_abort_internal(ex, ER_NET_ERR_CLOSED, "outgoing handle closed");
  } else {
    er_client_hub_wake(ex->hub);
  }
}

static void er_out_res_drop(void* state) {
  er_out_release((er_http_outgoing*)state);
}

/* ── Stream backend ops for outbound req_tx & resp_rx ──────────────────── */

static void er_client_tx_wake(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_http_outgoing* ex = ctx;
  er_client_hub_wake(ex->hub);
}

static void er_client_tx_abort(void* ctx, er_stream_core* core, bool is_write,
                               bool has_code, uint32_t code) {
  AX_UNUSED(core);
  AX_UNUSED(is_write);
  AX_UNUSED(has_code);
  AX_UNUSED(code);
  er_http_outgoing* ex = ctx;
  bool abort_whole = false;
  pthread_mutex_lock(&ex->mu);
  ex->req_tx_closed_or_aborted = true;
  ex->tx_failed = true;
  if (!ex->resp_head_ready ||
      (ex->outgoing_handle_closed && !ex->await_delivered))
    abort_whole = true;
  pthread_mutex_unlock(&ex->mu);
  if (abort_whole)
    er_out_abort_internal(ex, ER_NET_ERR_CLOSED, "request stream aborted");
  else
    er_client_hub_wake(ex->hub);
}

static void er_client_stream_drop(void* ctx) {
  er_out_release((er_http_outgoing*)ctx);
}

static const er_stream_backend_ops er_client_tx_ops = {
    .on_tx_data = er_client_tx_wake,
    .on_finish = er_client_tx_wake,
    .on_abort = er_client_tx_abort,
    .drop = er_client_stream_drop,
};

static void er_client_rx_consumed(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_http_outgoing* ex = ctx;
  er_client_hub_wake(ex->hub);
}

static void er_client_rx_stop(void* ctx, er_stream_core* core) {
  AX_UNUSED(core);
  er_http_outgoing* ex = ctx;
  __atomic_store_n(&ex->rx_stopped_atomic, true, __ATOMIC_RELEASE);
  er_client_hub_wake(ex->hub);
}

static void er_client_rx_abort(void* ctx, er_stream_core* core, bool is_write,
                               bool has_code, uint32_t code) {
  AX_UNUSED(core);
  AX_UNUSED(is_write);
  AX_UNUSED(has_code);
  AX_UNUSED(code);
  er_http_outgoing* ex = ctx;
  __atomic_store_n(&ex->rx_stopped_atomic, true, __ATOMIC_RELEASE);
  er_out_abort_internal(ex, ER_NET_ERR_CLOSED, "response stream aborted");
}

static const er_stream_backend_ops er_client_rx_ops = {
    .on_rx_consumed = er_client_rx_consumed,
    .on_stop = er_client_rx_stop,
    .on_abort = er_client_rx_abort,
    .drop = er_client_stream_drop,
};

/* ── Async completion builders for NetHttpOpen & NetHttpAwait ──────────── */

typedef struct er_open_ok_ctx {
  er_http_outgoing* ex;
  er_actor* owner;
} er_open_ok_ctx;

static pl_val er_build_open_ok(pl_thread* t, void* ctx, bool* is_exn) {
  er_open_ok_ctx* c = ctx;
  er_http_outgoing* ex = c->ex;
  er_actor* owner = c->owner;
  *is_exn = false;

  size_t base = t->vsp;
  er_out_retain(ex);
  pl_vpush(t, er_resource_new_owned(owner, &er_http_outgoing_kind, ex,
                                    er_out_res_close, er_out_res_drop));

  er_stream_core* tx = NULL;
  pthread_mutex_lock(&ex->mu);
  tx = ex->req_tx;
  pthread_mutex_unlock(&ex->mu);

  if (tx != NULL)
    pl_vpush(t, er_c_mk_opt_some(t, er_stream_mint_write(owner, tx)));
  else
    pl_vpush(t, 0);

  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val pair = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return er_net_mk_ok(t, pair);
}

static void er_drop_open_ok(void* ctx) {
  er_open_ok_ctx* c = ctx;
  if (c != NULL) {
    er_out_release(c->ex);
    free(c);
  }
}

typedef struct er_await_ok_ctx {
  er_http_outgoing* ex;
  er_actor* owner;
} er_await_ok_ctx;

static pl_val er_build_await_ok(pl_thread* t, void* ctx, bool* is_exn) {
  er_await_ok_ctx* c = ctx;
  er_http_outgoing* ex = c->ex;
  er_actor* owner = c->owner;
  *is_exn = false;

  size_t base = t->vsp;

  /* 0: status */
  pl_gc_reserve(t, PL_NAT_CELLS(1));
  PL_GC_FORBID(t);
  pl_val status_v = pl_mk_nat_u64(t, ex->resp_status);
  PL_GC_ALLOW(t);
  pl_vpush(t, status_v);

  /* 1: headers */
  if (ex->resp_hdr_count == 0) {
    pl_vpush(t, 0);
  } else {
    size_t lb = t->vsp;
    for (size_t i = 0; i < ex->resp_hdr_count; i++) {
      size_t kvb = t->vsp;
      pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)ex->resp_hdrs[i].name,
                                    ex->resp_hdrs[i].name_len));
      pl_vpush(
          t, er_net_mk_bar(t, ex->resp_hdrs[i].val, ex->resp_hdrs[i].val_len));
      pl_gc_reserve(t, PL_APP_CELLS(2));
      PL_GC_FORBID(t);
      pl_val kv = pl_mk_app_from(t, 0, 2, &t->vstack[kvb]);
      PL_GC_ALLOW(t);
      t->vsp = kvb;
      pl_vpush(t, kv);
    }
    pl_gc_reserve(t, PL_APP_CELLS((uint32_t)ex->resp_hdr_count));
    PL_GC_FORBID(t);
    pl_val hrow =
        pl_mk_app_from(t, 0, (uint32_t)ex->resp_hdr_count, &t->vstack[lb]);
    PL_GC_ALLOW(t);
    t->vsp = lb;
    pl_vpush(t, hrow);
  }

  /* 2: recv-body = (0 length-opt rx-opt) */
  {
    size_t bb = t->vsp;
    if (ex->resp_has_content_len) {
      pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
      PL_GC_FORBID(t);
      pl_val lv = pl_mk_nat_u64(t, ex->resp_content_len);
      pl_val lopt = pl_mk_app_from(t, 0, 1, &lv);
      PL_GC_ALLOW(t);
      pl_vpush(t, lopt);
    } else {
      pl_vpush(t, 0);
    }
    if (ex->resp_rx != NULL)
      pl_vpush(t, er_c_mk_opt_some(t, er_stream_mint_read(owner, ex->resp_rx)));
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
  pl_vpush(t, er_c_mk_peer_info(t, &ex->peer));

  pl_gc_reserve(t, PL_APP_CELLS(4));
  PL_GC_FORBID(t);
  pl_val resp = pl_mk_app_from(t, 0, 4, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return er_net_mk_ok(t, resp);
}

static void er_drop_await_ok(void* ctx) {
  er_await_ok_ctx* c = ctx;
  if (c != NULL) {
    er_out_release(c->ex);
    free(c);
  }
}

/* ── Outgoing abort & waiter completion helpers ────────────────────────── */

static void er_out_try_deliver_await(er_http_outgoing* ex) {
  er_async_wait* aw = NULL;
  er_actor* actor = NULL;
  bool ok = false;
  er_net_error_kind ek = ER_NET_ERR_NONE;
  char detail[ER_NET_DETAIL_MAX_BYTES + 1];
  detail[0] = '\0';

  pthread_mutex_lock(&ex->mu);
  if (ex->await_wait != NULL) {
    if (ex->resp_head_ready) {
      aw = ex->await_wait;
      actor = ex->await_actor;
      ex->await_wait = NULL;
      ex->await_actor = NULL;
      ex->await_delivered = true;
      ok = true;
    } else if (ex->resp_err_set) {
      aw = ex->await_wait;
      ex->await_wait = NULL;
      ex->await_actor = NULL;
      ek = ex->resp_err_kind;
      memcpy(detail, ex->resp_err_detail, sizeof(detail));
    }
  }
  pthread_mutex_unlock(&ex->mu);

  if (aw == NULL)
    return;
  if (ok) {
    er_await_ok_ctx* ctx = calloc(1, sizeof(*ctx));
    ax_assume(ctx != NULL, "oom");
    er_out_retain(ex);
    ctx->ex = ex;
    ctx->owner = actor;
    if (!er_async_complete(aw, er_build_await_ok, er_drop_await_ok, ctx)) {
      /* Wait was cancelled/timed out right before delivery -> allow retry! */
      er_drop_await_ok(ctx);
      pthread_mutex_lock(&ex->mu);
      ex->await_delivered = false;
      pthread_mutex_unlock(&ex->mu);
    }
  } else {
    er_net_err_payload* ep = er_net_err_payload_new(ek, detail, false, 0);
    if (!er_async_complete(aw, er_net_async_build_err_payload,
                           er_net_async_drop_free, ep))
      free(ep);
  }
  er_async_wait_release(aw);
}

static void er_out_fail_open(er_http_outgoing* ex, er_net_error_kind kind,
                             const char* detail) {
  er_async_wait* ow = NULL;
  er_stream_core* tx = NULL;

  pthread_mutex_lock(&ex->mu);
  if (ex->phase != ER_OUT_ABORTED && ex->phase != ER_OUT_DONE)
    ex->phase = ER_OUT_ABORTED;
  er_out_set_resp_err_locked(ex, kind, detail);
  ow = ex->open_wait;
  ex->open_wait = NULL;
  ex->open_actor = NULL;
  tx = ex->req_tx;
  if (tx != NULL)
    er_stream_core_retain(tx);
  pthread_mutex_unlock(&ex->mu);

  if (tx != NULL) {
    er_stream_backend_abort_all(tx, kind);
    er_stream_core_release(tx);
  }
  if (ow != NULL) {
    er_net_err_payload* ep = er_net_err_payload_new(kind, detail, false, 0);
    if (!er_async_complete(ow, er_net_async_build_err_payload,
                           er_net_async_drop_free, ep))
      free(ep);
    er_async_wait_release(ow);
  }
  er_out_try_deliver_await(ex);
  er_client_hub_wake(ex->hub);
}

static void er_out_abort_internal(er_http_outgoing* ex, er_net_error_kind err,
                                  const char* detail) {
  er_async_wait* ow = NULL;
  er_async_wait* aw = NULL;
  er_stream_core* tx = NULL;
  er_stream_core* rx = NULL;

  pthread_mutex_lock(&ex->mu);
  if (ex->phase != ER_OUT_ABORTED && ex->phase != ER_OUT_DONE)
    ex->phase = ER_OUT_ABORTED;
  er_out_set_resp_err_locked(ex, err, detail);
  ex->tx_failed = true;
  ex->rx_done = true;
  ow = ex->open_wait;
  ex->open_wait = NULL;
  ex->open_actor = NULL;
  aw = ex->await_wait;
  ex->await_wait = NULL;
  ex->await_actor = NULL;
  tx = ex->req_tx;
  rx = ex->resp_rx;
  if (tx != NULL)
    er_stream_core_retain(tx);
  if (rx != NULL)
    er_stream_core_retain(rx);
  pthread_mutex_unlock(&ex->mu);

  if (tx != NULL) {
    er_stream_backend_abort_all(tx, err);
    er_stream_core_release(tx);
  }
  if (rx != NULL) {
    er_stream_backend_abort_all(rx, err);
    er_stream_core_release(rx);
  }
  if (ow != NULL) {
    er_net_err_payload* ep = er_net_err_payload_new(err, detail, false, 0);
    if (!er_async_complete(ow, er_net_async_build_err_payload,
                           er_net_async_drop_free, ep))
      free(ep);
    er_async_wait_release(ow);
  }
  if (aw != NULL) {
    er_net_err_payload* ep = er_net_err_payload_new(err, detail, false, 0);
    if (!er_async_complete(aw, er_net_async_build_err_payload,
                           er_net_async_drop_free, ep))
      free(ep);
    er_async_wait_release(aw);
  }
  er_client_hub_wake(ex->hub);
}

static void er_out_drop_ref(void* ctx) {
  er_out_release((er_http_outgoing*)ctx);
}

static void er_open_cancel_cb(void* ctx) {
  er_http_outgoing* ex = ctx;
  er_out_abort_internal(ex, ER_NET_ERR_CANCELLED, "http-open cancelled");
}

static void er_await_cancel_cb(void* ctx) {
  er_http_outgoing* ex = ctx;
  er_async_wait* aw = NULL;
  pthread_mutex_lock(&ex->mu);
  /* Precommit timeout/cancel detaches the waiter WITHOUT aborting exchange. */
  aw = ex->await_wait;
  ex->await_wait = NULL;
  ex->await_actor = NULL;
  pthread_mutex_unlock(&ex->mu);
  if (aw != NULL)
    er_async_wait_release(aw);
}

/* ── Request head serialization ────────────────────────────────────────── */

static void er_buf_ensure(uint8_t** buf, size_t* cap, size_t need) {
  if (need <= *cap)
    return;
  size_t nc = *cap == 0 ? 1024 : *cap;
  while (nc < need)
    nc *= 2;
  uint8_t* nb = realloc(*buf, nc);
  ax_assume(nb != NULL, "oom");
  *buf = nb;
  *cap = nc;
}

static void er_buf_append(uint8_t** buf, size_t* len, size_t* cap,
                          const void* data, size_t n) {
  if (n == 0)
    return;
  er_buf_ensure(buf, cap, *len + n);
  memcpy(*buf + *len, data, n);
  *len += n;
}

static void er_buf_append_cstr(uint8_t** buf, size_t* len, size_t* cap,
                               const char* s) {
  er_buf_append(buf, len, cap, s, strlen(s));
}

static void er_out_serialize_request_head(er_http_outgoing* ex) {
  ex->tx_len = 0;
  ex->tx_off = 0;

  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, ex->method);
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, " ");
  er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, ex->path_query,
                ex->path_query_len);
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, " HTTP/1.1\r\n");

  /* Host header */
  char host_hdr[ER_CLIENT_MAX_HOST_LEN + 32];
  uint16_t def_port = ex->is_https ? 443 : 80;
  bool include_port = ex->explicit_port || ex->port != def_port;
  if (ex->host_is_ip && ex->host_ip.family == ER_IP_V6) {
    char ip6[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, ex->host_ip.bytes, ip6, sizeof(ip6));
    if (include_port)
      snprintf(host_hdr, sizeof(host_hdr), "[%s]:%u", ip6, ex->port);
    else
      snprintf(host_hdr, sizeof(host_hdr), "[%s]", ip6);
  } else if (ex->host_is_ip && ex->host_ip.family == ER_IP_V4) {
    char ip4[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, ex->host_ip.bytes, ip4, sizeof(ip4));
    if (include_port)
      snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ip4, ex->port);
    else
      snprintf(host_hdr, sizeof(host_hdr), "%s", ip4);
  } else {
    if (include_port)
      snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ex->host_str, ex->port);
    else
      snprintf(host_hdr, sizeof(host_hdr), "%s", ex->host_str);
  }
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "host: ");
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, host_hdr);
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "\r\n");
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap,
                     "connection: close\r\n");

  /* Framing header */
  if (ex->send_mode == ER_CSB_FIXED) {
    char cl[64];
    snprintf(cl, sizeof(cl), "content-length: %llu\r\n",
             (unsigned long long)ex->send_fixed_len);
    er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, cl);
  } else if (ex->send_mode == ER_CSB_STREAMED) {
    er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap,
                       "transfer-encoding: chunked\r\n");
  } else {
    if (strcmp(ex->method, "POST") == 0 || strcmp(ex->method, "PUT") == 0 ||
        strcmp(ex->method, "PATCH") == 0) {
      er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap,
                         "content-length: 0\r\n");
    }
  }

  for (size_t i = 0; i < ex->req_hdr_count; i++) {
    er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, ex->req_hdrs[i].name,
                  ex->req_hdrs[i].name_len);
    er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, ": ");
    er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, ex->req_hdrs[i].val,
                  ex->req_hdrs[i].val_len);
    er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "\r\n");
  }
  er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "\r\n");
}

/* ── OpenSSL client context setup (verified TLS, no bypass) ────────────── */

static bool er_out_start_tls(er_http_outgoing* ex, er_net_error_kind* out_err,
                             char* detail, size_t detail_cap) {
  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  if (ctx == NULL) {
    *out_err = ER_NET_ERR_TLS;
    snprintf(detail, detail_cap, "failed to create OpenSSL client context");
    return false;
  }
  SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
  /* Always enforce peer certificate verification (spec §3, A14). */
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

  if (ex->tls_system_trust) {
    if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_CONFIGURATION;
      snprintf(detail, detail_cap, "failed to load system CA trust store");
      return false;
    }
  } else {
    X509_STORE* store = SSL_CTX_get_cert_store(ctx);
    BIO* cbio = BIO_new_mem_buf(ex->ca_pem, (int)ex->ca_pem_len);
    if (store == NULL || cbio == NULL) {
      if (cbio != NULL)
        BIO_free(cbio);
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_CONFIGURATION;
      snprintf(detail, detail_cap, "failed to initialize trust store BIO");
      return false;
    }
    size_t loaded = 0;
    X509* cert = NULL;
    while ((cert = PEM_read_bio_X509(cbio, NULL, NULL, NULL)) != NULL) {
      if (X509_STORE_add_cert(store, cert) == 1)
        loaded++;
      X509_free(cert);
    }
    ERR_clear_error();
    BIO_free(cbio);
    if (loaded == 0) {
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_CONFIGURATION;
      snprintf(detail, detail_cap, "provided trust-store contains no valid CA");
      return false;
    }
  }

  if (ex->has_client_cred) {
    BIO* cert_bio =
        BIO_new_mem_buf(ex->client_cert_pem, (int)ex->client_cert_pem_len);
    X509* leaf =
        cert_bio != NULL ? PEM_read_bio_X509(cert_bio, NULL, NULL, NULL) : NULL;
    if (leaf == NULL || SSL_CTX_use_certificate(ctx, leaf) != 1) {
      if (leaf != NULL)
        X509_free(leaf);
      if (cert_bio != NULL)
        BIO_free(cert_bio);
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_CONFIGURATION;
      snprintf(detail, detail_cap, "invalid client TLS certificate");
      return false;
    }
    X509_free(leaf);
    X509* ca = NULL;
    while ((ca = PEM_read_bio_X509(cert_bio, NULL, NULL, NULL)) != NULL) {
      if (SSL_CTX_add_extra_chain_cert(ctx, ca) != 1)
        X509_free(ca);
    }
    ERR_clear_error();
    BIO_free(cert_bio);

    BIO* key_bio =
        BIO_new_mem_buf(ex->client_key_pem, (int)ex->client_key_pem_len);
    EVP_PKEY* pkey = key_bio != NULL
                         ? PEM_read_bio_PrivateKey(key_bio, NULL, NULL, NULL)
                         : NULL;
    if (key_bio != NULL)
      BIO_free(key_bio);
    if (pkey == NULL || SSL_CTX_use_PrivateKey(ctx, pkey) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
      if (pkey != NULL)
        EVP_PKEY_free(pkey);
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_CONFIGURATION;
      snprintf(detail, detail_cap, "invalid client TLS private key");
      return false;
    }
    EVP_PKEY_free(pkey);
  }

  static const unsigned char alpn_h1[] = {8,   'h', 't', 't', 'p',
                                          '/', '1', '.', '1'};
  (void)SSL_CTX_set_alpn_protos(ctx, alpn_h1, (unsigned int)sizeof(alpn_h1));

  SSL* ssl = SSL_new(ctx);
  if (ssl == NULL) {
    SSL_CTX_free(ctx);
    *out_err = ER_NET_ERR_TLS;
    snprintf(detail, detail_cap, "SSL_new failed");
    return false;
  }

  /* Bind identity check to the URL's original hostname or IP (spec §3). */
  X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
  X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
  if (ex->host_is_ip) {
    size_t iplen = ex->host_ip.family == ER_IP_V4 ? 4 : 16;
    if (X509_VERIFY_PARAM_set1_ip(param, ex->host_ip.bytes, iplen) != 1) {
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_TLS;
      snprintf(detail, detail_cap, "failed to set TLS IP verification param");
      return false;
    }
  } else {
    (void)SSL_set_tlsext_host_name(ssl, ex->host_str);
    if (X509_VERIFY_PARAM_set1_host(param, ex->host_str,
                                    strlen(ex->host_str)) != 1) {
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      *out_err = ER_NET_ERR_TLS;
      snprintf(detail, detail_cap, "failed to set TLS host verification param");
      return false;
    }
  }

  if (SSL_set_fd(ssl, ex->fd) != 1) {
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    *out_err = ER_NET_ERR_TLS;
    snprintf(detail, detail_cap, "SSL_set_fd failed");
    return false;
  }

  ex->ssl_ctx = ctx;
  ex->ssl = ssl;
  return true;
}

static void er_out_capture_peer_info(er_http_outgoing* ex) {
  memset(&ex->peer, 0, sizeof(ex->peer));
  struct sockaddr_storage ss;
  socklen_t slen = sizeof(ss);
  if (ex->fd >= 0 && getpeername(ex->fd, (struct sockaddr*)&ss, &slen) == 0) {
    if (ss.ss_family == AF_INET) {
      const struct sockaddr_in* s4 = (const struct sockaddr_in*)&ss;
      ex->peer.has_inet = true;
      ex->peer.ip.family = ER_IP_V4;
      memcpy(ex->peer.ip.bytes, &s4->sin_addr, 4);
      ex->peer.port = ntohs(s4->sin_port);
    } else if (ss.ss_family == AF_INET6) {
      const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)&ss;
      ex->peer.has_inet = true;
      ex->peer.ip.family = ER_IP_V6;
      memcpy(ex->peer.ip.bytes, &s6->sin6_addr, 16);
      ex->peer.port = ntohs(s6->sin6_port);
    }
  }
  if (ex->ssl != NULL) {
    ex->peer.has_tls = true;
    if (!ex->host_is_ip && ex->host_str[0] != '\0') {
      size_t n = strlen(ex->host_str);
      if (n > ER_CLIENT_MAX_HOST_LEN)
        n = ER_CLIENT_MAX_HOST_LEN;
      memcpy(ex->peer.sni, ex->host_str, n);
      ex->peer.sni[n] = '\0';
      ex->peer.has_sni = true;
    }
    const unsigned char* alpn = NULL;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ex->ssl, &alpn, &alpn_len);
    if (alpn != NULL && alpn_len > 0 && alpn_len <= sizeof(ex->peer.alpn)) {
      memcpy(ex->peer.alpn, alpn, alpn_len);
      ex->peer.alpn_len = alpn_len;
      ex->peer.has_alpn = true;
    }
    X509* cert = SSL_get1_peer_certificate(ex->ssl);
    if (cert != NULL) {
      unsigned int fp_len = 0;
      if (X509_digest(cert, EVP_sha256(), ex->peer.cert_fp, &fp_len) == 1 &&
          fp_len == 32) {
        ex->peer.has_cert_fp = true;
      }
      ex->peer.cert_verified = (SSL_get_verify_result(ex->ssl) == X509_V_OK);
      X509_free(cert);
    }
  }
}

/* ── DNS worker thread (off poll loop) ─────────────────────────────────── */

static void* er_client_dns_thread_main(void* arg) {
  er_http_outgoing* ex = arg;
  er_http_client_hub* hub = ex->hub;

  char port_str[16];
  snprintf(port_str, sizeof(port_str), "%u", ex->port);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;

  struct addrinfo* res = NULL;
  int gai = getaddrinfo(ex->host_str, port_str, &hints, &res);

  er_resolved_cand v4_cands[ER_CLIENT_MAX_CANDIDATES];
  size_t v4_n = 0;
  er_resolved_cand v6_cands[ER_CLIENT_MAX_CANDIDATES];
  size_t v6_n = 0;
  bool saw_denied = false;
  bool revoked = false;
  uint32_t scheme = ex->is_https ? ER_SCHEME_HTTPS : ER_SCHEME_HTTP;

  if (gai == 0 && res != NULL) {
    if (!er_resource_is_alive(ex->egress_res)) {
      revoked = true;
    } else {
      for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        er_ip_addr ip;
        memset(&ip, 0, sizeof(ip));
        if (ai->ai_family == AF_INET &&
            ai->ai_addrlen == sizeof(struct sockaddr_in)) {
          const struct sockaddr_in* s4 = (const struct sockaddr_in*)ai->ai_addr;
          ip.family = ER_IP_V4;
          memcpy(ip.bytes, &s4->sin_addr, 4);
        } else if (ai->ai_family == AF_INET6 &&
                   ai->ai_addrlen == sizeof(struct sockaddr_in6)) {
          const struct sockaddr_in6* s6 =
              (const struct sockaddr_in6*)ai->ai_addr;
          ip.family = ER_IP_V6;
          memcpy(ip.bytes, &s6->sin6_addr, 16);
        } else {
          continue;
        }
        /* Re-validate every resolved IP against egress authority (A02/A15). */
        if (!er_net_egress_check_ip_res(ex->egress_res, scheme, &ip,
                                        ex->port)) {
          saw_denied = true;
          continue;
        }
        if (ip.family == ER_IP_V4 && v4_n < ER_CLIENT_MAX_CANDIDATES) {
          memcpy(&v4_cands[v4_n].ss, ai->ai_addr, ai->ai_addrlen);
          v4_cands[v4_n].slen = ai->ai_addrlen;
          v4_cands[v4_n].ip = ip;
          v4_n++;
        } else if (ip.family == ER_IP_V6 && v6_n < ER_CLIENT_MAX_CANDIDATES) {
          memcpy(&v6_cands[v6_n].ss, ai->ai_addr, ai->ai_addrlen);
          v6_cands[v6_n].slen = ai->ai_addrlen;
          v6_cands[v6_n].ip = ip;
          v6_n++;
        }
      }
    }
    freeaddrinfo(res);
  }

  pthread_mutex_lock(&ex->mu);
  ex->dns_done = true;
  if (revoked) {
    ex->dns_err = ER_NET_ERR_REVOKED;
    snprintf(ex->dns_err_detail, sizeof(ex->dns_err_detail),
             "egress authority revoked during DNS lookup");
  } else if (gai != 0) {
    ex->dns_err = ER_NET_ERR_DNS;
    snprintf(ex->dns_err_detail, sizeof(ex->dns_err_detail),
             "DNS resolution failed: %s", gai_strerror(gai));
  } else if (v4_n + v6_n == 0) {
    if (saw_denied) {
      ex->dns_err = ER_NET_ERR_PERMISSION_DENIED;
      snprintf(ex->dns_err_detail, sizeof(ex->dns_err_detail),
               "resolved IP address denied by egress policy");
    } else {
      ex->dns_err = ER_NET_ERR_DNS;
      snprintf(ex->dns_err_detail, sizeof(ex->dns_err_detail),
               "DNS resolution returned no usable addresses");
    }
  } else {
    size_t n = 0;
    for (size_t i = 0; i < v4_n && n < ER_CLIENT_MAX_CANDIDATES; i++)
      ex->cands[n++] = v4_cands[i];
    for (size_t i = 0; i < v6_n && n < ER_CLIENT_MAX_CANDIDATES; i++)
      ex->cands[n++] = v6_cands[i];
    ex->cand_count = n;
    ex->cand_idx = 0;
    ex->dns_err = ER_NET_ERR_NONE;
  }
  pthread_mutex_unlock(&ex->mu);

  er_client_hub_wake(hub);
  er_out_release(ex);

  pthread_mutex_lock(&hub->mu);
  ax_assume(hub->active_dns > 0, "active_dns underflow");
  hub->active_dns--;
  if (hub->active_dns == 0)
    pthread_cond_broadcast(&hub->dns_cv);
  pthread_mutex_unlock(&hub->mu);
  return NULL;
}

/* ── Connection establishment & commit (poll thread) ───────────────────── */

static void er_out_step_tx(er_http_outgoing* ex);
static void er_out_step_tls_handshake(er_http_outgoing* ex);

static void er_out_commit_open(er_http_outgoing* ex) {
  er_out_capture_peer_info(ex);
  er_out_serialize_request_head(ex);
  ex->last_activity_ns = ax_monotonic_ns();

  er_async_wait* ow = NULL;
  er_actor* owner = NULL;
  pthread_mutex_lock(&ex->mu);
  if (ex->phase == ER_OUT_ABORTED) {
    pthread_mutex_unlock(&ex->mu);
    return;
  }
  ex->phase = ER_OUT_ACTIVE;
  ex->open_committed = true;
  ow = ex->open_wait;
  owner = ex->open_actor;
  ex->open_wait = NULL;
  ex->open_actor = NULL;
  pthread_mutex_unlock(&ex->mu);

  if (ow != NULL) {
    er_open_ok_ctx* ctx = calloc(1, sizeof(*ctx));
    ax_assume(ctx != NULL, "oom");
    er_out_retain(ex);
    ctx->ex = ex;
    ctx->owner = owner;
    if (!er_async_complete(ow, er_build_open_ok, er_drop_open_ok, ctx)) {
      er_drop_open_ok(ctx);
      er_out_abort_internal(ex, ER_NET_ERR_CANCELLED,
                            "http-open cancelled before delivery");
      er_async_wait_release(ow);
      return;
    }
    er_async_wait_release(ow);
  }
  er_out_step_tx(ex);
}

static void er_out_begin_connect_next(er_http_outgoing* ex) {
  uint32_t scheme = ex->is_https ? ER_SCHEME_HTTPS : ER_SCHEME_HTTP;
  while (ex->cand_idx < ex->cand_count) {
    const er_resolved_cand* c = &ex->cands[ex->cand_idx++];
    /* Re-check authority right before each dial (A02/A15). */
    if (!er_resource_is_alive(ex->egress_res)) {
      er_out_fail_open(ex, ER_NET_ERR_REVOKED, "egress authority revoked");
      return;
    }
    if (!er_net_egress_check_ip_res(ex->egress_res, scheme, &c->ip, ex->port)) {
      er_out_fail_open(ex, ER_NET_ERR_PERMISSION_DENIED,
                       "target IP denied by egress policy");
      return;
    }
    int fd = socket(c->ss.ss_family, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0)
      continue;
    if (!er_out_set_nonblocking(fd)) {
      close(fd);
      continue;
    }
    int rc = connect(fd, (const struct sockaddr*)&c->ss, c->slen);
    if (rc == 0) {
      ex->fd = fd;
      if (ex->is_https) {
        er_net_error_kind err = ER_NET_ERR_TLS;
        char detail[ER_NET_DETAIL_MAX_BYTES + 1];
        detail[0] = '\0';
        if (!er_out_start_tls(ex, &err, detail, sizeof(detail))) {
          er_out_close_socket_only(ex);
          er_out_fail_open(ex, err, detail);
          return;
        }
        pthread_mutex_lock(&ex->mu);
        if (ex->phase != ER_OUT_ABORTED)
          ex->phase = ER_OUT_TLS_HANDSHAKE;
        pthread_mutex_unlock(&ex->mu);
        ex->tls_want_write = true;
        ex->tls_want_read = false;
        er_out_step_tls_handshake(ex);
      } else {
        er_out_commit_open(ex);
      }
      return;
    }
    if (errno == EINPROGRESS) {
      ex->fd = fd;
      pthread_mutex_lock(&ex->mu);
      if (ex->phase != ER_OUT_ABORTED)
        ex->phase = ER_OUT_CONNECTING;
      pthread_mutex_unlock(&ex->mu);
      return;
    }
    close(fd);
  }
  er_out_fail_open(ex, ER_NET_ERR_CONNECT, "failed to connect to peer");
}

static void er_out_step_tls_handshake(er_http_outgoing* ex) {
  int rc = SSL_connect(ex->ssl);
  if (rc == 1) {
    /* Double-check certificate verification succeeded (A14). */
    X509* peer_cert = SSL_get1_peer_certificate(ex->ssl);
    long vr = SSL_get_verify_result(ex->ssl);
    if (peer_cert == NULL || vr != X509_V_OK) {
      if (peer_cert != NULL)
        X509_free(peer_cert);
      char detail[ER_NET_DETAIL_MAX_BYTES + 1];
      snprintf(detail, sizeof(detail),
               "TLS certificate verification failed: %s",
               X509_verify_cert_error_string(vr));
      er_out_close_socket_only(ex);
      er_out_fail_open(ex, ER_NET_ERR_TLS, detail);
      return;
    }
    X509_free(peer_cert);
    ex->tls_want_read = false;
    ex->tls_want_write = false;
    er_out_commit_open(ex);
    return;
  }

  int ssl_err = SSL_get_error(ex->ssl, rc);
  if (ssl_err == SSL_ERROR_WANT_READ) {
    ex->tls_want_read = true;
    ex->tls_want_write = false;
    return;
  }
  if (ssl_err == SSL_ERROR_WANT_WRITE) {
    ex->tls_want_read = false;
    ex->tls_want_write = true;
    return;
  }

  unsigned long e = ERR_get_error();
  char detail[ER_NET_DETAIL_MAX_BYTES + 1];
  if (e != 0)
    ERR_error_string_n(e, detail, sizeof(detail));
  else if (ssl_err == SSL_ERROR_SYSCALL && errno != 0)
    snprintf(detail, sizeof(detail), "TLS handshake I/O error: %s",
             strerror(errno));
  else
    snprintf(detail, sizeof(detail), "TLS handshake failed");
  ERR_clear_error();
  er_out_close_socket_only(ex);
  er_out_fail_open(ex, ER_NET_ERR_TLS, detail);
}

/* ── Response body delivery & chunked decoding (poll thread) ───────────── */

static void er_out_flush_rx_pending(er_http_outgoing* ex) {
  if (ex->resp_rx == NULL) {
    ex->rx_pending_len = 0;
    ex->rx_pending_off = 0;
    return;
  }
  if (__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE)) {
    ex->rx_pending_len = 0;
    ex->rx_pending_off = 0;
    ex->rx_done = true;
    return;
  }
  while (ex->rx_pending_off < ex->rx_pending_len) {
    size_t rem = ex->rx_pending_len - ex->rx_pending_off;
    size_t pushed = er_stream_backend_push_rx(
        ex->resp_rx, ex->rx_pending + ex->rx_pending_off, rem);
    if (pushed == 0)
      break;
    ex->rx_pending_off += pushed;
  }
  if (ex->rx_pending_off == ex->rx_pending_len) {
    ex->rx_pending_len = 0;
    ex->rx_pending_off = 0;
  } else if (ex->rx_pending_off > 4096) {
    size_t rem = ex->rx_pending_len - ex->rx_pending_off;
    memmove(ex->rx_pending, ex->rx_pending + ex->rx_pending_off, rem);
    ex->rx_pending_len = rem;
    ex->rx_pending_off = 0;
  }

  if (ex->rx_pending_len == 0) {
    if (ex->rx_eof_pending) {
      ex->rx_eof_pending = false;
      er_stream_backend_eof_rx(ex->resp_rx);
      ex->rx_done = true;
    } else if (ex->rx_reset_pending) {
      ex->rx_reset_pending = false;
      er_stream_backend_reset_rx(ex->resp_rx, ex->rx_reset_kind, false, 0);
      ex->rx_done = true;
    }
  }
}

static void er_out_queue_rx_body_bytes(er_http_outgoing* ex,
                                       const uint8_t* data, size_t len) {
  if (len == 0 || ex->resp_rx == NULL ||
      __atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))
    return;
  if (ex->rx_pending_len == 0) {
    size_t pushed = er_stream_backend_push_rx(ex->resp_rx, data, len);
    data += pushed;
    len -= pushed;
  }
  if (len > 0)
    er_buf_append(&ex->rx_pending, &ex->rx_pending_len, &ex->rx_pending_cap,
                  data, len);
}

static void er_out_fail_rx_body(er_http_outgoing* ex, er_net_error_kind err) {
  if (ex->rx_done)
    return;
  er_out_flush_rx_pending(ex);
  if (ex->resp_rx == NULL) {
    ex->rx_done = true;
    return;
  }
  if (ex->rx_pending_len == 0) {
    er_stream_backend_reset_rx(ex->resp_rx, err, false, 0);
    ex->rx_done = true;
  } else {
    ex->rx_reset_pending = true;
    ex->rx_reset_kind = err;
  }
}

static void er_out_finish_rx_body_eof(er_http_outgoing* ex) {
  if (ex->rx_done)
    return;
  er_out_flush_rx_pending(ex);
  if (ex->resp_rx == NULL) {
    ex->rx_done = true;
    return;
  }
  if (ex->rx_pending_len == 0) {
    er_stream_backend_eof_rx(ex->resp_rx);
    ex->rx_done = true;
  } else {
    ex->rx_eof_pending = true;
  }
}

static void er_out_feed_resp_body(er_http_outgoing* ex, const uint8_t* data,
                                  size_t len) {
  if (len == 0 || ex->rx_done)
    return;
  if (__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE)) {
    ex->rx_done = true;
    return;
  }

  if (ex->resp_body_mode == ER_CRB_FIXED) {
    uint64_t rem = ex->resp_content_len - ex->resp_body_recvd;
    size_t take = (uint64_t)len < rem ? len : (size_t)rem;
    if (take > 0) {
      ex->resp_body_recvd += take;
      er_out_queue_rx_body_bytes(ex, data, take);
    }
    if (ex->resp_body_recvd == ex->resp_content_len)
      er_out_finish_rx_body_eof(ex);
    return;
  }

  if (ex->resp_body_mode == ER_CRB_CLOSE_DELIM) {
    if (ex->limits.has_response_body_bytes &&
        (uint64_t)len > ex->limits.response_body_bytes - ex->resp_body_recvd) {
      er_out_fail_rx_body(ex, ER_NET_ERR_TOO_LARGE);
      return;
    }
    ex->resp_body_recvd += len;
    er_out_queue_rx_body_bytes(ex, data, len);
    return;
  }

  if (ex->resp_body_mode == ER_CRB_CHUNKED) {
    size_t pos = 0;
    while (pos < len && !ex->rx_done && !ex->rx_eof_pending &&
           !ex->rx_reset_pending) {
      switch (ex->chk_state) {
      case ER_CHK_SIZE_LINE: {
        uint8_t c = data[pos++];
        if (c == '\n') {
          if (ex->chk_line_len == 0 ||
              ex->chk_line[ex->chk_line_len - 1] != '\r') {
            er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
            return;
          }
          size_t n = ex->chk_line_len - 1;
          /* Optional chunk extensions after ';' */
          const char* semi = memchr(ex->chk_line, ';', n);
          if (semi != NULL)
            n = (size_t)(semi - ex->chk_line);
          while (n > 0 &&
                 (ex->chk_line[n - 1] == ' ' || ex->chk_line[n - 1] == '\t'))
            n--;
          uint64_t csz = 0;
          if (!er_parse_u64_hex(ex->chk_line, n, &csz)) {
            er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
            return;
          }
          ex->chk_line_len = 0;
          if (csz == 0) {
            ex->chk_state = ER_CHK_TRAILERS;
            ex->chk_trailer_bytes = 0;
            ex->chk_trailer_line_empty = true;
            ex->chk_trailer_seen_cr = false;
          } else {
            if (ex->limits.has_response_body_bytes &&
                csz > ex->limits.response_body_bytes - ex->resp_body_recvd) {
              er_out_fail_rx_body(ex, ER_NET_ERR_TOO_LARGE);
              return;
            }
            ex->chk_rem = csz;
            ex->chk_state = ER_CHK_DATA;
          }
        } else {
          if (ex->chk_line_len + 1 >= sizeof(ex->chk_line)) {
            er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
            return;
          }
          ex->chk_line[ex->chk_line_len++] = (char)c;
        }
        break;
      }
      case ER_CHK_DATA: {
        size_t avail = len - pos;
        size_t take =
            (uint64_t)avail < ex->chk_rem ? avail : (size_t)ex->chk_rem;
        ex->resp_body_recvd += take;
        ex->chk_rem -= take;
        er_out_queue_rx_body_bytes(ex, data + pos, take);
        pos += take;
        if (ex->chk_rem == 0)
          ex->chk_state = ER_CHK_DATA_CR;
        break;
      }
      case ER_CHK_DATA_CR: {
        if (data[pos++] != '\r') {
          er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
          return;
        }
        ex->chk_state = ER_CHK_DATA_LF;
        break;
      }
      case ER_CHK_DATA_LF: {
        if (data[pos++] != '\n') {
          er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
          return;
        }
        ex->chk_state = ER_CHK_SIZE_LINE;
        break;
      }
      case ER_CHK_TRAILERS: {
        uint8_t c = data[pos++];
        ex->chk_trailer_bytes++;
        if (ex->chk_trailer_bytes > ex->limits.header_bytes) {
          er_out_fail_rx_body(ex, ER_NET_ERR_TOO_LARGE);
          return;
        }
        if (ex->chk_trailer_seen_cr) {
          if (c != '\n') {
            er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
            return;
          }
          if (ex->chk_trailer_line_empty) {
            ex->chk_state = ER_CHK_DONE;
            er_out_finish_rx_body_eof(ex);
            return;
          }
          ex->chk_trailer_line_empty = true;
          ex->chk_trailer_seen_cr = false;
        } else if (c == '\r') {
          ex->chk_trailer_seen_cr = true;
        } else if (c == '\n' || c == 0) {
          er_out_fail_rx_body(ex, ER_NET_ERR_PROTOCOL);
          return;
        } else {
          ex->chk_trailer_line_empty = false;
        }
        break;
      }
      case ER_CHK_DONE:
        return;
      }
    }
  }
}

/* ── Response header parsing (loops over 1xx, RFC 9110/9112) ───────────── */

static const uint8_t* er_find_crlf(const uint8_t* p, size_t n) {
  for (size_t i = 0; i + 1 < n; i++) {
    if (p[i] == '\r' && p[i + 1] == '\n')
      return p + i;
  }
  return NULL;
}

static bool er_out_try_parse_response_head(er_http_outgoing* ex) {
  for (;;) {
    /* Find end of header block ("\r\n\r\n"). */
    size_t hdr_end = 0;
    bool found = false;
    for (size_t i = 0; i + 3 < ex->rx_head_len; i++) {
      if (ex->rx_head[i] == '\r' && ex->rx_head[i + 1] == '\n' &&
          ex->rx_head[i + 2] == '\r' && ex->rx_head[i + 3] == '\n') {
        hdr_end = i + 4;
        found = true;
        break;
      }
    }
    if (!found) {
      if (ex->rx_head_len > (size_t)ex->limits.header_bytes + 4) {
        pthread_mutex_lock(&ex->mu);
        er_out_set_resp_err_locked(ex, ER_NET_ERR_TOO_LARGE,
                                   "response headers exceed header-bytes");
        ex->rx_done = true;
        pthread_mutex_unlock(&ex->mu);
        er_out_try_deliver_await(ex);
        return false;
      }
      return true; /* need more bytes */
    }
    if (hdr_end > (size_t)ex->limits.header_bytes + 4) {
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(ex, ER_NET_ERR_TOO_LARGE,
                                 "response headers exceed header-bytes");
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }

    const uint8_t* p = ex->rx_head;
    const uint8_t* end = ex->rx_head + hdr_end;

    /* Parse status line: HTTP/1.x DDD[ reason]\r\n */
    const uint8_t* line_end = er_find_crlf(p, (size_t)(end - p));
    if (line_end == NULL) {
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(ex, ER_NET_ERR_PROTOCOL,
                                 "malformed HTTP response status line");
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }
    size_t sl_len = (size_t)(line_end - p);
    if (sl_len < 12 || memcmp(p, "HTTP/1.", 7) != 0 ||
        (p[7] != '0' && p[7] != '1') || p[8] != ' ' || p[9] < '1' ||
        p[9] > '5' || p[10] < '0' || p[10] > '9' || p[11] < '0' ||
        p[11] > '9' || (sl_len > 12 && p[12] != ' ')) {
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(ex, ER_NET_ERR_PROTOCOL,
                                 "invalid HTTP/1.x status line");
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }
    uint16_t status =
        (uint16_t)((p[9] - '0') * 100 + (p[10] - '0') * 10 + (p[11] - '0'));
    p = line_end + 2;

    /* Collect raw headers */
    er_client_hdr_kv* raw = NULL;
    size_t raw_n = 0;
    size_t raw_cap = 0;
    bool has_cl = false;
    uint64_t cl_val = 0;
    bool has_te = false;
    bool te_chunked = false;
    char* conn_tokens = NULL;
    size_t conn_tokens_len = 0;
    er_net_error_kind parse_err = ER_NET_ERR_NONE;
    const char* parse_detail = NULL;

    while (p < end - 2) {
      const uint8_t* le = er_find_crlf(p, (size_t)(end - p));
      if (le == NULL) {
        parse_err = ER_NET_ERR_PROTOCOL;
        parse_detail = "unterminated response header line";
        break;
      }
      size_t llen = (size_t)(le - p);
      if (llen == 0)
        break;
      if (p[0] == ' ' || p[0] == '\t') {
        parse_err = ER_NET_ERR_PROTOCOL;
        parse_detail = "obsolete line folding in response header";
        break;
      }
      const uint8_t* colon = memchr(p, ':', llen);
      if (colon == NULL || colon == p) {
        parse_err = ER_NET_ERR_PROTOCOL;
        parse_detail = "missing colon in response header";
        break;
      }
      size_t nlen = (size_t)(colon - p);
      if (raw_n >= ex->limits.header_fields) {
        parse_err = ER_NET_ERR_TOO_LARGE;
        parse_detail = "response header count exceeds header-fields";
        break;
      }
      char* lname = malloc(nlen + 1);
      ax_assume(lname != NULL, "oom");
      bool name_ok = true;
      for (size_t i = 0; i < nlen; i++) {
        if (!er_is_tchar(p[i])) {
          name_ok = false;
          break;
        }
        lname[i] = (char)tolower(p[i]);
      }
      lname[nlen] = '\0';
      if (!name_ok) {
        free(lname);
        parse_err = ER_NET_ERR_PROTOCOL;
        parse_detail = "invalid response header name";
        break;
      }

      const uint8_t* vs = colon + 1;
      const uint8_t* ve = le;
      while (vs < ve && (*vs == ' ' || *vs == '\t'))
        vs++;
      while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t'))
        ve--;
      size_t vlen = (size_t)(ve - vs);
      if (!er_is_valid_hdr_val_bytes(vs, vlen)) {
        free(lname);
        parse_err = ER_NET_ERR_PROTOCOL;
        parse_detail = "invalid control byte in response header value";
        break;
      }

      if (nlen == 14 && memcmp(lname, "content-length", 14) == 0) {
        /* Handle comma-separated identical values or single value. */
        uint64_t parsed = 0;
        if (!er_parse_u64_decimal((const char*)vs, vlen, &parsed)) {
          free(lname);
          parse_err = ER_NET_ERR_PROTOCOL;
          parse_detail = "invalid Content-Length value";
          break;
        }
        if (has_cl && cl_val != parsed) {
          free(lname);
          parse_err = ER_NET_ERR_PROTOCOL;
          parse_detail = "conflicting Content-Length headers";
          break;
        }
        has_cl = true;
        cl_val = parsed;
      } else if (nlen == 17 && memcmp(lname, "transfer-encoding", 17) == 0) {
        has_te = true;
        /* Check final coding is chunked. */
        const uint8_t* tok_start = vs;
        const uint8_t* tok_end = ve;
        for (const uint8_t* q = ve; q > vs; q--) {
          if (q[-1] == ',') {
            tok_start = q;
            break;
          }
        }
        while (tok_start < tok_end && (*tok_start == ' ' || *tok_start == '\t'))
          tok_start++;
        while (tok_end > tok_start &&
               (tok_end[-1] == ' ' || tok_end[-1] == '\t'))
          tok_end--;
        te_chunked = er_ascii_eq_ci_n((const char*)tok_start,
                                      (size_t)(tok_end - tok_start), "chunked");
      } else if (nlen == 10 && memcmp(lname, "connection", 10) == 0 &&
                 vlen > 0) {
        char* nc = realloc(conn_tokens, conn_tokens_len + vlen + 2);
        ax_assume(nc != NULL, "oom");
        conn_tokens = nc;
        if (conn_tokens_len > 0)
          conn_tokens[conn_tokens_len++] = ',';
        memcpy(conn_tokens + conn_tokens_len, vs, vlen);
        conn_tokens_len += vlen;
        conn_tokens[conn_tokens_len] = '\0';
      }

      if (raw_n == raw_cap) {
        size_t nc = raw_cap == 0 ? 16 : raw_cap * 2;
        er_client_hdr_kv* nr = realloc(raw, nc * sizeof(*raw));
        ax_assume(nr != NULL, "oom");
        raw = nr;
        raw_cap = nc;
      }
      uint8_t* vcopy = malloc(vlen + 1);
      ax_assume(vcopy != NULL, "oom");
      if (vlen > 0)
        memcpy(vcopy, vs, vlen);
      vcopy[vlen] = 0;
      raw[raw_n++] = (er_client_hdr_kv){
          .name = lname,
          .name_len = nlen,
          .val = vcopy,
          .val_len = vlen,
      };
      p = le + 2;
    }

    if (parse_err != ER_NET_ERR_NONE) {
      er_client_free_hdrs(raw, raw_n);
      free(conn_tokens);
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(ex, parse_err, parse_detail);
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }

    /* Consume this header block from rx_head. */
    size_t leftover = ex->rx_head_len - hdr_end;
    if (leftover > 0)
      memmove(ex->rx_head, ex->rx_head + hdr_end, leftover);
    ex->rx_head_len = leftover;

    /* 1xx informational responses: consume internally (spec §6). */
    if (status >= 100 && status < 200) {
      er_client_free_hdrs(raw, raw_n);
      free(conn_tokens);
      if (status == 101) {
        pthread_mutex_lock(&ex->mu);
        er_out_set_resp_err_locked(ex, ER_NET_ERR_PROTOCOL,
                                   "unexpected 101 Switching Protocols");
        ex->rx_done = true;
        pthread_mutex_unlock(&ex->mu);
        er_out_try_deliver_await(ex);
        return false;
      }
      continue;
    }

    /* Validate framing consistency (RFC 9112 §6.3). */
    if (has_te && has_cl) {
      er_client_free_hdrs(raw, raw_n);
      free(conn_tokens);
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(
          ex, ER_NET_ERR_PROTOCOL,
          "response contains both Transfer-Encoding and Content-Length");
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }
    if (has_te && !te_chunked) {
      er_client_free_hdrs(raw, raw_n);
      free(conn_tokens);
      pthread_mutex_lock(&ex->mu);
      er_out_set_resp_err_locked(ex, ER_NET_ERR_PROTOCOL,
                                 "unsupported Transfer-Encoding coding");
      ex->rx_done = true;
      pthread_mutex_unlock(&ex->mu);
      er_out_try_deliver_await(ex);
      return false;
    }

    /* Filter out framing and hop-by-hop headers while preserving order &
     * duplicates (A04). */
    er_client_hdr_kv* out_hdrs = NULL;
    size_t out_n = 0;
    if (raw_n > 0) {
      out_hdrs = calloc(raw_n, sizeof(*out_hdrs));
      ax_assume(out_hdrs != NULL, "oom");
    }
    for (size_t i = 0; i < raw_n; i++) {
      bool drop = er_is_hop_by_hop_resp_header(raw[i].name, raw[i].name_len);
      if (!drop && conn_tokens != NULL &&
          er_connection_lists_header(conn_tokens, conn_tokens_len, raw[i].name,
                                     raw[i].name_len))
        drop = true;
      if (drop) {
        free(raw[i].name);
        free(raw[i].val);
      } else {
        out_hdrs[out_n++] = raw[i];
      }
    }
    free(raw);
    free(conn_tokens);

    /* Determine response body mode & check response-body-bytes. */
    bool no_body_status =
        (strcmp(ex->method, "HEAD") == 0) || status == 204 || status == 304;
    er_client_recv_mode rb_mode = ER_CRB_NONE;
    bool rb_has_cl = false;
    uint64_t rb_cl = 0;

    if (no_body_status) {
      rb_mode = ER_CRB_NONE;
      if (has_cl && (strcmp(ex->method, "HEAD") == 0 || status == 304)) {
        rb_has_cl = true;
        rb_cl = cl_val;
      }
    } else if (has_te) {
      rb_mode = ER_CRB_CHUNKED;
    } else if (has_cl) {
      if (ex->limits.has_response_body_bytes &&
          cl_val > ex->limits.response_body_bytes) {
        er_client_free_hdrs(out_hdrs, out_n);
        pthread_mutex_lock(&ex->mu);
        er_out_set_resp_err_locked(ex, ER_NET_ERR_TOO_LARGE,
                                   "response Content-Length exceeds limit");
        ex->rx_done = true;
        pthread_mutex_unlock(&ex->mu);
        er_out_try_deliver_await(ex);
        return false;
      }
      rb_has_cl = true;
      rb_cl = cl_val;
      rb_mode = cl_val == 0 ? ER_CRB_NONE : ER_CRB_FIXED;
    } else {
      rb_mode = ER_CRB_CLOSE_DELIM;
    }

    er_stream_core* rx_core = NULL;
    if (rb_mode != ER_CRB_NONE) {
      er_out_retain(ex);
      er_stream_spec rspec = {
          .rx_cap = ex->limits.stream_rx_bytes,
          .tx_cap = 0,
          .has_fixed_rx = (rb_mode == ER_CRB_FIXED),
          .fixed_rx_len = rb_cl,
          .ops = &er_client_rx_ops,
          .backend_ctx = ex,
      };
      rx_core = er_stream_core_new(ex->sys, &rspec);
    }

    pthread_mutex_lock(&ex->mu);
    ex->resp_status = status;
    ex->resp_hdrs = out_hdrs;
    ex->resp_hdr_count = out_n;
    ex->resp_has_content_len = rb_has_cl;
    ex->resp_content_len = rb_cl;
    ex->resp_body_mode = rb_mode;
    ex->resp_body_recvd = 0;
    ex->chk_state = ER_CHK_SIZE_LINE;
    ex->chk_line_len = 0;
    ex->resp_rx = rx_core;
    ex->resp_head_ready = true;
    if (rb_mode == ER_CRB_NONE)
      ex->rx_done = true;
    pthread_mutex_unlock(&ex->mu);

    /* Feed any body bytes that arrived in the same read as the headers. */
    if (leftover > 0 && rb_mode != ER_CRB_NONE)
      er_out_feed_resp_body(ex, ex->rx_head, leftover);
    ex->rx_head_len = 0;

    er_out_try_deliver_await(ex);
    return true;
  }
}

/* ── Full-duplex TX & RX drivers on poll thread ────────────────────────── */

static void er_out_fail_tx_only(er_http_outgoing* ex, er_net_error_kind err) {
  er_stream_core* tx = NULL;
  pthread_mutex_lock(&ex->mu);
  ex->tx_failed = true;
  tx = ex->req_tx;
  if (tx != NULL)
    er_stream_core_retain(tx);
  pthread_mutex_unlock(&ex->mu);
  if (tx != NULL) {
    er_stream_backend_reset_tx(tx, err, false, 0);
    er_stream_core_release(tx);
  }
}

static void er_out_refill_tx_buf(er_http_outgoing* ex) {
  if (ex->tx_off < ex->tx_len || ex->tx_done || ex->tx_failed)
    return;
  ex->tx_len = 0;
  ex->tx_off = 0;

  if (ex->req_tx == NULL) {
    ex->tx_done = true;
    return;
  }

  if (er_stream_backend_tx_is_aborted(ex->req_tx)) {
    ex->tx_failed = true;
    return;
  }

  uint8_t tmp[ER_CLIENT_TX_CHUNK_BYTES];
  size_t n = er_stream_backend_drain_tx(ex->req_tx, tmp, sizeof(tmp));
  if (n > 0) {
    if (ex->send_mode == ER_CSB_FIXED) {
      if ((uint64_t)n > ex->send_fixed_len - ex->tx_body_sent) {
        er_out_fail_tx_only(ex, ER_NET_ERR_PROTOCOL);
        return;
      }
      ex->tx_body_sent += n;
      er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, tmp, n);
    } else {
      if (ex->limits.has_request_body_bytes &&
          (uint64_t)n > ex->limits.request_body_bytes - ex->tx_body_sent) {
        er_out_fail_tx_only(ex, ER_NET_ERR_TOO_LARGE);
        return;
      }
      ex->tx_body_sent += n;
      char hdr[32];
      int hlen = snprintf(hdr, sizeof(hdr), "%zx\r\n", n);
      er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, hdr, (size_t)hlen);
      er_buf_append(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, tmp, n);
      er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "\r\n");
    }
    return;
  }

  if (er_stream_backend_tx_is_finishing(ex->req_tx)) {
    if (ex->send_mode == ER_CSB_FIXED) {
      if (ex->tx_body_sent != ex->send_fixed_len) {
        er_out_fail_tx_only(ex, ER_NET_ERR_TRUNCATED);
        return;
      }
      (void)er_stream_backend_complete_finish(ex->req_tx);
      ex->tx_done = true;
    } else if (ex->send_mode == ER_CSB_STREAMED) {
      if (!ex->tx_final_chunk_queued) {
        ex->tx_final_chunk_queued = true;
        er_buf_append_cstr(&ex->tx_buf, &ex->tx_len, &ex->tx_cap, "0\r\n\r\n");
      } else {
        (void)er_stream_backend_complete_finish(ex->req_tx);
        ex->tx_done = true;
      }
    }
  }
}

static void er_out_step_tx(er_http_outgoing* ex) {
  if (ex->fd < 0 || ex->tx_done || ex->tx_failed)
    return;
  ex->ssl_want_read_for_tx = false;

  for (;;) {
    er_out_refill_tx_buf(ex);
    if (ex->tx_off >= ex->tx_len || ex->tx_done || ex->tx_failed)
      break;
    size_t rem = ex->tx_len - ex->tx_off;
    ssize_t wr = 0;
    if (ex->ssl != NULL) {
      int rc = SSL_write(ex->ssl, ex->tx_buf + ex->tx_off, (int)rem);
      if (rc > 0) {
        wr = rc;
      } else {
        int se = SSL_get_error(ex->ssl, rc);
        if (se == SSL_ERROR_WANT_WRITE)
          break;
        if (se == SSL_ERROR_WANT_READ) {
          ex->ssl_want_read_for_tx = true;
          break;
        }
        ERR_clear_error();
        er_out_fail_tx_only(ex, ER_NET_ERR_PEER_RESET);
        break;
      }
    } else {
      wr = er_sock_send_nosigpipe(ex->fd, ex->tx_buf + ex->tx_off, rem);
      if (wr < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        if (errno == EINTR)
          continue;
        er_out_fail_tx_only(ex, ER_NET_ERR_PEER_RESET);
        break;
      }
      if (wr == 0)
        break;
    }
    ex->tx_off += (size_t)wr;
    ex->last_activity_ns = ax_monotonic_ns();
    if (ex->tx_off == ex->tx_len && ex->tx_final_chunk_queued &&
        ex->req_tx != NULL) {
      (void)er_stream_backend_complete_finish(ex->req_tx);
      ex->tx_done = true;
      break;
    }
  }
}

static void er_out_handle_rx_eof(er_http_outgoing* ex, bool is_reset) {
  if (ex->rx_done)
    return;
  if (!ex->resp_head_ready) {
    er_net_error_kind ek =
        is_reset ? ER_NET_ERR_PEER_RESET : ER_NET_ERR_TRUNCATED;
    const char* msg = is_reset ? "peer reset before response headers"
                               : "unexpected EOF before response headers";
    pthread_mutex_lock(&ex->mu);
    er_out_set_resp_err_locked(ex, ek, msg);
    ex->rx_done = true;
    pthread_mutex_unlock(&ex->mu);
    er_out_try_deliver_await(ex);
    return;
  }

  if (is_reset) {
    er_out_fail_rx_body(ex, ER_NET_ERR_PEER_RESET);
    return;
  }

  if (ex->resp_body_mode == ER_CRB_CLOSE_DELIM) {
    er_out_finish_rx_body_eof(ex);
  } else if (ex->resp_body_mode == ER_CRB_FIXED) {
    if (ex->resp_body_recvd < ex->resp_content_len)
      er_out_fail_rx_body(ex, ER_NET_ERR_TRUNCATED);
    else
      er_out_finish_rx_body_eof(ex);
  } else if (ex->resp_body_mode == ER_CRB_CHUNKED) {
    if (ex->chk_state != ER_CHK_DONE)
      er_out_fail_rx_body(ex, ER_NET_ERR_TRUNCATED);
    else
      er_out_finish_rx_body_eof(ex);
  } else {
    ex->rx_done = true;
  }
}

static bool er_out_rx_backpressured(er_http_outgoing* ex) {
  if (!ex->resp_head_ready || ex->resp_rx == NULL)
    return false;
  if (__atomic_load_n(&ex->rx_stopped_atomic, __ATOMIC_ACQUIRE))
    return false;
  if (ex->rx_pending_len > 0)
    return true;
  return er_stream_backend_rx_avail(ex->resp_rx) == 0;
}

static void er_out_step_rx(er_http_outgoing* ex) {
  if (ex->fd < 0 || ex->rx_done)
    return;
  ex->ssl_want_write_for_rx = false;

  er_out_flush_rx_pending(ex);
  if (ex->rx_done || ex->rx_eof_pending || ex->rx_reset_pending)
    return;
  if (er_out_rx_backpressured(ex))
    return;

  uint8_t buf[ER_CLIENT_RX_IO_BYTES];
  for (int iter = 0; iter < 8; iter++) {
    if (ex->rx_done || ex->rx_eof_pending || ex->rx_reset_pending)
      break;
    if (er_out_rx_backpressured(ex))
      break;

    ssize_t rd = 0;
    if (ex->ssl != NULL) {
      int rc = SSL_read(ex->ssl, buf, (int)sizeof(buf));
      if (rc > 0) {
        rd = rc;
      } else {
        int se = SSL_get_error(ex->ssl, rc);
        if (se == SSL_ERROR_WANT_READ)
          break;
        if (se == SSL_ERROR_WANT_WRITE) {
          ex->ssl_want_write_for_rx = true;
          break;
        }
        if (se == SSL_ERROR_ZERO_RETURN) {
          er_out_handle_rx_eof(ex, false);
          break;
        }
        unsigned long e = ERR_get_error();
        bool is_reset =
            (se == SSL_ERROR_SYSCALL &&
             (errno == ECONNRESET || errno == EPIPE || errno == ECONNABORTED));
        if (se == SSL_ERROR_SYSCALL && errno == 0)
          is_reset = false;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        if (se == SSL_ERROR_SSL &&
            ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
          is_reset = false;
#endif
        AX_UNUSED(e);
        ERR_clear_error();
        er_out_handle_rx_eof(ex, is_reset);
        break;
      }
    } else {
      rd = recv(ex->fd, buf, sizeof(buf), 0);
      if (rd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        if (errno == EINTR)
          continue;
        bool is_reset =
            (errno == ECONNRESET || errno == EPIPE || errno == ECONNABORTED);
        er_out_handle_rx_eof(ex, is_reset);
        break;
      }
      if (rd == 0) {
        er_out_handle_rx_eof(ex, false);
        break;
      }
    }

    ex->last_activity_ns = ax_monotonic_ns();
    if (!ex->resp_head_ready) {
      er_buf_append(&ex->rx_head, &ex->rx_head_len, &ex->rx_head_cap, buf,
                    (size_t)rd);
      if (!er_out_try_parse_response_head(ex))
        break;
    } else {
      er_out_feed_resp_body(ex, buf, (size_t)rd);
    }
  }
}

/* ── Hub poll loop thread ──────────────────────────────────────────────── */

static void er_hub_unlink_locked(er_http_client_hub* hub,
                                 er_http_outgoing* ex) {
  if (!ex->in_hub_list)
    return;
  if (ex->hub_prev != NULL)
    ex->hub_prev->hub_next = ex->hub_next;
  else
    hub->ex_head = ex->hub_next;
  if (ex->hub_next != NULL)
    ex->hub_next->hub_prev = ex->hub_prev;
  else
    hub->ex_tail = ex->hub_prev;
  ex->hub_prev = ex->hub_next = NULL;
  ex->in_hub_list = false;
}

static void* er_client_hub_thread_main(void* arg) {
  er_http_client_hub* hub = arg;

  for (;;) {
    /* Snapshot active exchanges under hub->mu so we never hold hub->mu
     * across poll() or I/O. */
    er_http_outgoing** snap = NULL;
    size_t snap_n = 0;
    size_t snap_cap = 0;
    bool shutting_down = false;

    pthread_mutex_lock(&hub->mu);
    shutting_down = hub->shutdown;
    for (er_http_outgoing* ex = hub->ex_head; ex != NULL; ex = ex->hub_next) {
      if (snap_n == snap_cap) {
        size_t nc = snap_cap == 0 ? 16 : snap_cap * 2;
        er_http_outgoing** ns = realloc(snap, nc * sizeof(*ns));
        ax_assume(ns != NULL, "oom");
        snap = ns;
        snap_cap = nc;
      }
      er_out_retain(ex);
      snap[snap_n++] = ex;
    }
    pthread_mutex_unlock(&hub->mu);

    if (shutting_down && snap_n == 0) {
      free(snap);
      break;
    }

    uint64_t now = ax_monotonic_ns();
    int timeout_ms = ER_CLIENT_POLL_MAX_MS;

    struct pollfd* pfds = calloc(snap_n + 1, sizeof(*pfds));
    size_t* pfd_to_snap = calloc(snap_n + 1, sizeof(*pfd_to_snap));
    ax_assume(pfds != NULL && pfd_to_snap != NULL, "oom");

    pfds[0].fd = hub->wake_pipe[0];
    pfds[0].events = POLLIN;
    size_t nfds = 1;

    for (size_t i = 0; i < snap_n; i++) {
      er_http_outgoing* ex = snap[i];
      if (shutting_down) {
        er_out_abort_internal(ex, ER_NET_ERR_CLOSED, "scheduler shutting down");
      }

      pthread_mutex_lock(&ex->mu);
      er_out_phase phase = ex->phase;
      bool dns_done = ex->dns_done;
      er_net_error_kind dns_err = ex->dns_err;
      char dns_detail[ER_NET_DETAIL_MAX_BYTES + 1];
      memcpy(dns_detail, ex->dns_err_detail, sizeof(dns_detail));
      bool handle_closed = ex->outgoing_handle_closed;
      bool await_delivered = ex->await_delivered;
      pthread_mutex_unlock(&ex->mu);

      if (phase == ER_OUT_ABORTED || phase == ER_OUT_DONE) {
        er_out_close_socket_only(ex);
        pthread_mutex_lock(&hub->mu);
        if (ex->in_hub_list) {
          er_hub_unlink_locked(hub, ex);
          er_out_release(ex); /* drop hub list ref */
        }
        pthread_mutex_unlock(&hub->mu);
        continue;
      }

      if (phase == ER_OUT_INIT) {
        er_out_begin_connect_next(ex);
        timeout_ms = 0;
        continue;
      }

      if (phase == ER_OUT_DNS) {
        if (now >= ex->open_deadline_ns) {
          er_out_fail_open(ex, ER_NET_ERR_DEADLINE,
                           "connect timeout during DNS lookup");
          continue;
        }
        if (dns_done) {
          if (dns_err != ER_NET_ERR_NONE)
            er_out_fail_open(ex, dns_err, dns_detail);
          else
            er_out_begin_connect_next(ex);
          timeout_ms = 0;
        } else {
          uint64_t rem_ms = (ex->open_deadline_ns - now) / 1000000ULL + 1;
          if ((uint64_t)timeout_ms > rem_ms)
            timeout_ms = (int)rem_ms;
        }
        continue;
      }

      if (phase == ER_OUT_CONNECTING || phase == ER_OUT_TLS_HANDSHAKE) {
        if (now >= ex->open_deadline_ns) {
          er_out_close_socket_only(ex);
          er_out_fail_open(ex, ER_NET_ERR_DEADLINE, "connect/TLS timeout");
          continue;
        }
        uint64_t rem_ms = (ex->open_deadline_ns - now) / 1000000ULL + 1;
        if ((uint64_t)timeout_ms > rem_ms)
          timeout_ms = (int)rem_ms;

        if (ex->fd >= 0) {
          short ev = 0;
          if (phase == ER_OUT_CONNECTING) {
            ev = POLLOUT;
          } else {
            if (ex->tls_want_read)
              ev |= POLLIN;
            if (ex->tls_want_write || ev == 0)
              ev |= POLLOUT;
          }
          pfds[nfds].fd = ex->fd;
          pfds[nfds].events = ev;
          pfd_to_snap[nfds] = i;
          nfds++;
        }
        continue;
      }

      if (phase == ER_OUT_ACTIVE) {
        /* Flush any pending RX bytes if reader drained space. */
        er_out_flush_rx_pending(ex);
        /* Drain decrypted bytes buffered inside OpenSSL (invisible to poll). */
        if (ex->ssl != NULL && !ex->rx_done && !ex->rx_eof_pending &&
            !ex->rx_reset_pending && !er_out_rx_backpressured(ex) &&
            SSL_pending(ex->ssl) > 0) {
          er_out_step_rx(ex);
          if (!ex->rx_done && !er_out_rx_backpressured(ex) && ex->ssl != NULL &&
              SSL_pending(ex->ssl) > 0)
            timeout_ms = 0;
        }
        /* Try pushing any newly available TX bytes without waiting. */
        er_out_refill_tx_buf(ex);

        /* If outgoing handle closed before await and TX is finished/failed,
         * tear down cleanly. */
        if (handle_closed && !await_delivered &&
            (ex->tx_done || ex->tx_failed)) {
          er_out_abort_internal(ex, ER_NET_ERR_CLOSED,
                                "outgoing handle closed");
          timeout_ms = 0;
          continue;
        }

        /* Complete exchange cleanly when both directions are done and all
         * buffered RX bytes have been delivered. */
        if ((ex->tx_done || ex->tx_failed) && ex->rx_done &&
            ex->rx_pending_len == 0) {
          er_out_close_socket_only(ex);
          pthread_mutex_lock(&ex->mu);
          if (ex->phase == ER_OUT_ACTIVE)
            ex->phase = ER_OUT_DONE;
          pthread_mutex_unlock(&ex->mu);
          pthread_mutex_lock(&hub->mu);
          if (ex->in_hub_list) {
            er_hub_unlink_locked(hub, ex);
            er_out_release(ex);
          }
          pthread_mutex_unlock(&hub->mu);
          continue;
        }

        /* Idle timeout check */
        if (ex->limits.idle_timeout_ns > 0 &&
            now - ex->last_activity_ns >= ex->limits.idle_timeout_ns) {
          er_out_close_socket_only(ex);
          er_out_abort_internal(ex, ER_NET_ERR_DEADLINE, "HTTP idle timeout");
          continue;
        }

        if (ex->fd >= 0) {
          short ev = 0;
          bool need_tx =
              !ex->tx_done && !ex->tx_failed && (ex->tx_off < ex->tx_len);
          bool need_rx = !ex->rx_done && !ex->rx_eof_pending &&
                         !ex->rx_reset_pending && !er_out_rx_backpressured(ex);
          if (need_tx) {
            if (ex->ssl_want_read_for_tx)
              ev |= POLLIN;
            else
              ev |= POLLOUT;
          }
          if (need_rx) {
            if (ex->ssl_want_write_for_rx)
              ev |= POLLOUT;
            else
              ev |= POLLIN;
          }
          if (ev != 0) {
            pfds[nfds].fd = ex->fd;
            pfds[nfds].events = ev;
            pfd_to_snap[nfds] = i;
            nfds++;
          }
        }
      }
    }

    int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (prc > 0) {
      /* Drain wakeup pipe. */
      if ((pfds[0].revents & POLLIN) != 0) {
        uint8_t drain[64];
        while (read(hub->wake_pipe[0], drain, sizeof(drain)) > 0) {
        }
      }

      for (size_t k = 1; k < nfds; k++) {
        short rev = pfds[k].revents;
        if (rev == 0)
          continue;
        er_http_outgoing* ex = snap[pfd_to_snap[k]];
        pthread_mutex_lock(&ex->mu);
        er_out_phase phase = ex->phase;
        pthread_mutex_unlock(&ex->mu);

        if (phase == ER_OUT_CONNECTING) {
          int so_err = 0;
          socklen_t slen = sizeof(so_err);
          if (getsockopt(ex->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 ||
              so_err != 0) {
            er_out_close_socket_only(ex);
            /* Try next candidate before request commitment (spec §3). */
            er_out_begin_connect_next(ex);
          } else if (ex->is_https) {
            er_net_error_kind err = ER_NET_ERR_TLS;
            char detail[ER_NET_DETAIL_MAX_BYTES + 1];
            detail[0] = '\0';
            if (!er_out_start_tls(ex, &err, detail, sizeof(detail))) {
              er_out_close_socket_only(ex);
              er_out_fail_open(ex, err, detail);
            } else {
              pthread_mutex_lock(&ex->mu);
              if (ex->phase != ER_OUT_ABORTED)
                ex->phase = ER_OUT_TLS_HANDSHAKE;
              pthread_mutex_unlock(&ex->mu);
              er_out_step_tls_handshake(ex);
            }
          } else {
            er_out_commit_open(ex);
          }
        } else if (phase == ER_OUT_TLS_HANDSHAKE) {
          er_out_step_tls_handshake(ex);
        } else if (phase == ER_OUT_ACTIVE) {
          if ((rev & (POLLOUT | POLLERR | POLLHUP)) != 0 ||
              (ex->ssl_want_read_for_tx && (rev & POLLIN) != 0))
            er_out_step_tx(ex);
          if ((rev & (POLLIN | POLLERR | POLLHUP)) != 0 ||
              (ex->ssl_want_write_for_rx && (rev & POLLOUT) != 0))
            er_out_step_rx(ex);
        }
      }
    }

    free(pfds);
    free(pfd_to_snap);
    for (size_t i = 0; i < snap_n; i++)
      er_out_release(snap[i]);
    free(snap);
  }

  return NULL;
}

static er_http_client_hub* er_client_hub_get(er_net_device* dev) {
  er_http_client_hub* hub =
      __atomic_load_n(&dev->http_client, __ATOMIC_ACQUIRE);
  if (hub != NULL)
    return hub;

  pthread_mutex_lock(&er_client_hub_init_mu);
  hub = __atomic_load_n(&dev->http_client, __ATOMIC_RELAXED);
  if (hub == NULL) {
    hub = calloc(1, sizeof(*hub));
    ax_assume(hub != NULL, "oom");
    hub->dev = dev;
    hub->wake_pipe[0] = -1;
    hub->wake_pipe[1] = -1;
    pthread_mutex_init(&hub->mu, NULL);
    pthread_cond_init(&hub->dns_cv, NULL);
    int prc = pipe(hub->wake_pipe);
    ax_assume(prc == 0, "pipe failed");
    (void)fcntl(hub->wake_pipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(hub->wake_pipe[1], F_SETFL, O_NONBLOCK);
    int trc =
        pthread_create(&hub->thread, NULL, er_client_hub_thread_main, hub);
    ax_assume(trc == 0, "pthread_create failed for HTTP client hub");
    hub->thread_started = true;
    __atomic_store_n(&dev->http_client, hub, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&er_client_hub_init_mu);
  return hub;
}

void er_net_http_client_teardown(er_net_device* dev) {
  if (dev == NULL)
    return;
  er_http_client_hub* hub =
      __atomic_exchange_n(&dev->http_client, NULL, __ATOMIC_ACQ_REL);
  if (hub == NULL)
    return;

  pthread_mutex_lock(&hub->mu);
  hub->shutdown = true;
  pthread_mutex_unlock(&hub->mu);
  er_client_hub_wake(hub);

  if (hub->thread_started)
    pthread_join(hub->thread, NULL);

  /* Wait for any in-flight detached DNS resolver threads to finish before
   * destroying hub synchronization primitives. */
  pthread_mutex_lock(&hub->mu);
  while (hub->active_dns > 0)
    pthread_cond_wait(&hub->dns_cv, &hub->mu);
  pthread_mutex_unlock(&hub->mu);

  if (hub->wake_pipe[0] >= 0)
    close(hub->wake_pipe[0]);
  if (hub->wake_pipe[1] >= 0)
    close(hub->wake_pipe[1]);
  pthread_cond_destroy(&hub->dns_cv);
  pthread_mutex_destroy(&hub->mu);
  free(hub);
}

/* ── PLAN argument parsers for NetHttpOpen ─────────────────────────────── */

static bool er_parse_ip_val(pl_val v, er_ip_addr* out) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2)
    return false;
  size_t blen = 0;
  if (!er_net_bar_len(pl_app_args(p)[1], &blen))
    return false;
  memset(out, 0, sizeof(*out));
  if (er_net_nat_eq_cstr(pl_app_args(p)[0], "v4") && blen == 4) {
    out->family = ER_IP_V4;
    er_net_bar_copy(pl_app_args(p)[1], 0, out->bytes, 4);
    return true;
  }
  if (er_net_nat_eq_cstr(pl_app_args(p)[0], "v6") && blen == 16) {
    out->family = ER_IP_V6;
    er_net_bar_copy(pl_app_args(p)[1], 0, out->bytes, 16);
    return true;
  }
  return false;
}

static bool er_parse_u64_opt(pl_val v, bool* has_val, uint64_t* out_val) {
  v = pl_resolve(v);
  if (v == 0) {
    *has_val = false;
    *out_val = 0;
    return true;
  }
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  pl_val inner = pl_resolve(pl_app_args(p)[0]);
  if (!pl_is_nat(inner) || pl_nat_byte_len(inner) > 8)
    return false;
  *has_val = true;
  *out_val = pl_nat_u64_clamp(inner);
  return true;
}

static bool er_parse_duration_ns(pl_val v, uint64_t* out_ns) {
  v = pl_resolve(v);
  if (!pl_is_nat(v) || pl_nat_byte_len(v) > 8)
    return false;
  *out_ns = pl_nat_u64_clamp(v);
  return true;
}

static bool er_parse_client_limits(pl_val v, const er_net_device* dev,
                                   er_client_limits* out) {
  *out = (er_client_limits){
      .header_bytes = dev->cfg.max_header_bytes < ER_CLIENT_DEFAULT_HEADER_BYTES
                          ? dev->cfg.max_header_bytes
                          : ER_CLIENT_DEFAULT_HEADER_BYTES,
      .header_fields = ER_CLIENT_DEFAULT_HEADER_FLDS,
      .has_request_body_bytes = false,
      .request_body_bytes = 0,
      .has_response_body_bytes = false,
      .response_body_bytes = 0,
      .stream_rx_bytes = ER_CLIENT_DEFAULT_STREAM_BYTES,
      .stream_tx_bytes = ER_CLIENT_DEFAULT_STREAM_BYTES,
      .connect_timeout_ns = ER_CLIENT_DEFAULT_CONNECT_NS,
      .idle_timeout_ns = ER_CLIENT_DEFAULT_IDLE_NS,
  };
  v = pl_resolve(v);
  if (v == 0)
    return true;
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 8)
    return false;
  const pl_val* f = pl_app_args(p);
  if (!er_net_parse_pos32(f[0], &out->header_bytes) ||
      !er_net_parse_pos32(f[1], &out->header_fields) ||
      !er_parse_u64_opt(f[2], &out->has_request_body_bytes,
                        &out->request_body_bytes) ||
      !er_parse_u64_opt(f[3], &out->has_response_body_bytes,
                        &out->response_body_bytes) ||
      !er_net_parse_pos32(f[4], &out->stream_rx_bytes) ||
      !er_net_parse_pos32(f[5], &out->stream_tx_bytes) ||
      !er_parse_duration_ns(f[6], &out->connect_timeout_ns) ||
      !er_parse_duration_ns(f[7], &out->idle_timeout_ns))
    return false;
  if (out->header_bytes > dev->cfg.max_header_bytes)
    out->header_bytes = dev->cfg.max_header_bytes;
  return true;
}

static bool er_parse_send_body(pl_val v, er_client_send_mode* mode,
                               uint64_t* fixed_len) {
  v = pl_resolve(v);
  if (er_net_nat_eq_cstr(v, "none")) {
    *mode = ER_CSB_NONE;
    *fixed_len = 0;
    return true;
  }
  if (er_net_nat_eq_cstr(v, "streamed")) {
    *mode = ER_CSB_STREAMED;
    *fixed_len = 0;
    return true;
  }
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p != NULL && pl_app_head(p) == 0 && pl_app_n(p) == 2 &&
      er_net_nat_eq_cstr(pl_app_args(p)[0], "fixed")) {
    pl_val lv = pl_resolve(pl_app_args(p)[1]);
    if (!pl_is_nat(lv) || pl_nat_byte_len(lv) > 8)
      return false;
    *mode = ER_CSB_FIXED;
    *fixed_len = pl_nat_u64_clamp(lv);
    return true;
  }
  return false;
}

static er_net_error_kind er_parse_versions_h1(pl_val v) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) == 0)
    return ER_NET_ERR_INVALID_ARGUMENT;
  bool has_h1 = false;
  bool has_other_valid = false;
  uint32_t n = pl_app_n(p);
  const pl_val* items = pl_app_args(p);
  for (uint32_t i = 0; i < n; i++) {
    if (er_net_nat_eq_cstr(items[i], "h1_1"))
      has_h1 = true;
    else if (er_net_nat_eq_cstr(items[i], "h2") ||
             er_net_nat_eq_cstr(items[i], "h3"))
      has_other_valid = true;
    else
      return ER_NET_ERR_INVALID_ARGUMENT;
  }
  if (has_h1)
    return ER_NET_ERR_NONE;
  return has_other_valid ? ER_NET_ERR_UNSUPPORTED : ER_NET_ERR_INVALID_ARGUMENT;
}

static bool er_parse_req_headers(pl_val v, const er_client_limits* lim,
                                 er_client_hdr_kv** out_hdrs, size_t* out_n,
                                 er_net_error_kind* out_err,
                                 const char** out_detail) {
  *out_hdrs = NULL;
  *out_n = 0;
  v = pl_resolve(v);
  if (v == 0)
    return true;
  pl_cell* list = pl_as(PL_TAG_APP, v);
  if (list == NULL || pl_app_head(list) != 0) {
    *out_err = ER_NET_ERR_INVALID_ARGUMENT;
    *out_detail = "headers must be a list of (0 name value-bar) pairs";
    return false;
  }
  uint32_t count = pl_app_n(list);
  if (count > lim->header_fields) {
    *out_err = ER_NET_ERR_TOO_LARGE;
    *out_detail = "request header count exceeds header-fields";
    return false;
  }
  er_client_hdr_kv* arr = calloc(count, sizeof(*arr));
  ax_assume(arr != NULL, "oom");
  size_t total_bytes = 0;
  const pl_val* items = pl_app_args(list);
  for (uint32_t i = 0; i < count; i++) {
    pl_cell* kv = pl_as(PL_TAG_APP, pl_resolve(items[i]));
    if (kv == NULL || pl_app_head(kv) != 0 || pl_app_n(kv) != 2) {
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_INVALID_ARGUMENT;
      *out_detail = "malformed header pair";
      return false;
    }
    pl_val nv = pl_resolve(pl_app_args(kv)[0]);
    if (!pl_is_nat(nv)) {
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_INVALID_ARGUMENT;
      *out_detail = "header name must be a nat";
      return false;
    }
    size_t nlen = pl_nat_byte_len(nv);
    size_t vlen = 0;
    if (nlen == 0 || !er_net_bar_len(pl_app_args(kv)[1], &vlen)) {
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_INVALID_ARGUMENT;
      *out_detail = "invalid header name or value bar";
      return false;
    }
    total_bytes += nlen + vlen + 4;
    if (total_bytes > lim->header_bytes) {
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_TOO_LARGE;
      *out_detail = "request headers exceed header-bytes";
      return false;
    }
    char* lname = malloc(nlen + 1);
    ax_assume(lname != NULL, "oom");
    for (size_t j = 0; j < nlen; j++) {
      uint8_t c = pl_nat_byte_at(nv, j);
      if (!er_is_tchar(c)) {
        free(lname);
        er_client_free_hdrs(arr, i);
        *out_err = ER_NET_ERR_INVALID_ARGUMENT;
        *out_detail = "invalid character in request header name";
        return false;
      }
      lname[j] = (char)tolower(c);
    }
    lname[nlen] = '\0';
    if (er_is_forbidden_req_header(lname, nlen)) {
      free(lname);
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_INVALID_ARGUMENT;
      *out_detail = "forbidden framing/authority/hop-by-hop request header";
      return false;
    }
    uint8_t* vbuf = malloc(vlen + 1);
    ax_assume(vbuf != NULL, "oom");
    if (vlen > 0)
      er_net_bar_copy(pl_app_args(kv)[1], 0, vbuf, vlen);
    vbuf[vlen] = 0;
    if (!er_is_valid_hdr_val_bytes(vbuf, vlen)) {
      free(lname);
      free(vbuf);
      er_client_free_hdrs(arr, i);
      *out_err = ER_NET_ERR_INVALID_ARGUMENT;
      *out_detail = "invalid control byte in request header value";
      return false;
    }
    arr[i] = (er_client_hdr_kv){
        .name = lname, .name_len = nlen, .val = vbuf, .val_len = vlen};
  }
  *out_hdrs = arr;
  *out_n = count;
  return true;
}

/* ── Service handlers: NetHttpOpen, NetHttpAwait, NetHttpAbort ─────────── */

bool er_net_http_client_open(er_scheduler* sys, er_actor* a, const pl_val* args,
                             bool* parked_out, pl_val* result_out) {
  pl_thread* t = a->t;
  *parked_out = false;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  /* 0: retain egress-authority handle */
  er_resource* egress_res = NULL;
  er_resource_status est = er_net_egress_retain(a, args[0], &egress_res);
  if (est != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(est), NULL, false, 0);
    return true;
  }

  /* 1: outbound-request = (0 method url headers send-body) */
  pl_cell* req = pl_as(PL_TAG_APP, pl_resolve(args[1]));
  if (req == NULL || pl_app_head(req) != 0 || pl_app_n(req) != 4) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid outbound-request tuple", false, 0);
    return true;
  }
  const pl_val* rf = pl_app_args(req);

  /* method */
  pl_val mv = pl_resolve(rf[0]);
  if (!pl_is_nat(mv)) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "request method must be a nat", false, 0);
    return true;
  }
  size_t mlen = pl_nat_byte_len(mv);
  if (mlen == 0 || mlen > ER_CLIENT_MAX_METHOD_LEN) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid request method length", false, 0);
    return true;
  }
  char method[ER_CLIENT_MAX_METHOD_LEN + 1];
  for (size_t i = 0; i < mlen; i++) {
    uint8_t c = pl_nat_byte_at(mv, i);
    if (!er_is_tchar(c)) {
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid character in method", false, 0);
      return true;
    }
    method[i] = (char)c;
  }
  method[mlen] = '\0';
  if (strcmp(method, "CONNECT") == 0) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "CONNECT tunnels are out of scope", false, 0);
    return true;
  }

  /* url = (0 origin path-query-bar) */
  pl_cell* url = pl_as(PL_TAG_APP, pl_resolve(rf[1]));
  if (url == NULL || pl_app_head(url) != 0 || pl_app_n(url) != 2) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid url tuple", false, 0);
    return true;
  }
  pl_cell* orig = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(url)[0]));
  if (orig == NULL || pl_app_head(orig) != 0 || pl_app_n(orig) != 2) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid origin tuple", false, 0);
    return true;
  }
  bool is_https = false;
  if (er_net_nat_eq_cstr(pl_app_args(orig)[0], "https")) {
    is_https = true;
  } else if (!er_net_nat_eq_cstr(pl_app_args(orig)[0], "http")) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "scheme must be http or https", false, 0);
    return true;
  }

  pl_cell* auth = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(orig)[1]));
  if (auth == NULL || pl_app_head(auth) != 0 || pl_app_n(auth) != 2) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid authority tuple", false, 0);
    return true;
  }
  pl_cell* host = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(auth)[0]));
  if (host == NULL || pl_app_head(host) != 0 || pl_app_n(host) != 2) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid host variant", false, 0);
    return true;
  }
  bool host_is_ip = false;
  char host_str[ER_CLIENT_MAX_HOST_LEN + 1];
  host_str[0] = '\0';
  er_ip_addr host_ip;
  memset(&host_ip, 0, sizeof(host_ip));

  if (er_net_nat_eq_cstr(pl_app_args(host)[0], "dns")) {
    pl_val hv = pl_resolve(pl_app_args(host)[1]);
    if (!pl_is_nat(hv)) {
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "dns host must be a nat", false, 0);
      return true;
    }
    size_t hlen = pl_nat_byte_len(hv);
    if (hlen == 0 || hlen > ER_CLIENT_MAX_HOST_LEN) {
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid dns host length", false, 0);
      return true;
    }
    for (size_t i = 0; i < hlen; i++) {
      uint8_t c = pl_nat_byte_at(hv, i);
      if (c <= 0x20 || c >= 0x7f || c == '/' || c == '@' || c == '\\' ||
          c == ':' || c == '[' || c == ']') {
        er_resource_release(egress_res);
        *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                    "invalid character in dns host", false, 0);
        return true;
      }
      host_str[i] = (char)tolower(c);
    }
    host_str[hlen] = '\0';
  } else if (er_net_nat_eq_cstr(pl_app_args(host)[0], "ip")) {
    if (!er_parse_ip_val(pl_app_args(host)[1], &host_ip)) {
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid ip-address", false, 0);
      return true;
    }
    host_is_ip = true;
  } else {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "host must be dns or ip", false, 0);
    return true;
  }

  bool explicit_port = false;
  uint32_t port32 = 0;
  if (!er_net_parse_u32_opt(pl_app_args(auth)[1], &explicit_port, &port32) ||
      (explicit_port && (port32 == 0 || port32 > 65535))) {
    er_resource_release(egress_res);
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT, "invalid port", false, 0);
    return true;
  }
  uint16_t port = explicit_port ? (uint16_t)port32 : (is_https ? 443 : 80);

  /* path-query bar */
  size_t pq_len = 0;
  if (!er_net_bar_len(pl_app_args(url)[1], &pq_len) || pq_len == 0 ||
      pq_len > 32768) {
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid path-query bar", false, 0);
    return true;
  }
  uint8_t* pq = malloc(pq_len + 1);
  ax_assume(pq != NULL, "oom");
  er_net_bar_copy(pl_app_args(url)[1], 0, pq, pq_len);
  pq[pq_len] = 0;
  bool pq_ok = true;
  if (pq_len == 1 && pq[0] == '*') {
    pq_ok = (strcmp(method, "OPTIONS") == 0);
  } else if (pq[0] != '/') {
    pq_ok = false;
  }
  for (size_t i = 0; pq_ok && i < pq_len; i++) {
    if (pq[i] <= 0x20 || pq[i] >= 0x7f || pq[i] == '#')
      pq_ok = false;
  }
  if (!pq_ok) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "malformed request path-query", false, 0);
    return true;
  }

  /* send-body */
  er_client_send_mode send_mode = ER_CSB_NONE;
  uint64_t send_fixed_len = 0;
  if (!er_parse_send_body(rf[3], &send_mode, &send_fixed_len)) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid send-body", false, 0);
    return true;
  }

  /* 2: client-options = (0 versions outbound-tls client-limits wait-options) */
  pl_cell* opts = pl_as(PL_TAG_APP, pl_resolve(args[2]));
  if (opts == NULL || pl_app_head(opts) != 0 || pl_app_n(opts) != 4) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid client-options tuple", false, 0);
    return true;
  }
  const pl_val* of = pl_app_args(opts);

  er_net_error_kind verr = er_parse_versions_h1(of[0]);
  if (verr != ER_NET_ERR_NONE) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, verr,
                                verr == ER_NET_ERR_UNSUPPORTED
                                    ? "only HTTP/1.1 is supported"
                                    : "invalid http-version list",
                                false, 0);
    return true;
  }

  er_net_device* dev = er_net_device_get(sys);
  er_client_limits lim;
  if (!er_parse_client_limits(of[2], dev, &lim)) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid client-limits", false, 0);
    return true;
  }

  bool has_wait_dl = false;
  uint64_t wait_dl_ns = 0;
  if (!er_net_parse_wait_opts(of[3], &has_wait_dl, &wait_dl_ns)) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  /* outbound-tls = (0 trust client-cred-opt) */
  pl_cell* otls = pl_as(PL_TAG_APP, pl_resolve(of[1]));
  if (otls == NULL || pl_app_head(otls) != 0 || pl_app_n(otls) != 2) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid outbound-tls tuple", false, 0);
    return true;
  }
  bool tls_system = false;
  const uint8_t* ca_pem_view = NULL;
  size_t ca_pem_len = 0;
  pl_val trust_v = pl_resolve(pl_app_args(otls)[0]);
  if (er_net_nat_eq_cstr(trust_v, "system")) {
    tls_system = true;
  } else {
    pl_cell* tp = pl_as(PL_TAG_APP, trust_v);
    if (tp == NULL || pl_app_head(tp) != 0 || pl_app_n(tp) != 2 ||
        !er_net_nat_eq_cstr(pl_app_args(tp)[0], "provided")) {
      free(pq);
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid outbound-tls trust", false, 0);
      return true;
    }
    er_resource_status tst = er_net_tls_trust_store_lookup(
        a, pl_app_args(tp)[1], &ca_pem_view, &ca_pem_len);
    if (tst != ER_RES_OK) {
      free(pq);
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, er_net_res_err(tst), NULL, false, 0);
      return true;
    }
  }

  bool has_ccred = false;
  er_tls_credential_view ccred_view = {0};
  pl_val ccred_opt = pl_resolve(pl_app_args(otls)[1]);
  if (ccred_opt != 0) {
    pl_cell* cp = pl_as(PL_TAG_APP, ccred_opt);
    if (cp == NULL || pl_app_head(cp) != 0 || pl_app_n(cp) != 1) {
      free(pq);
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                  "invalid client-credential opt", false, 0);
      return true;
    }
    er_resource_status cst =
        er_net_tls_credential_lookup(a, pl_app_args(cp)[0], &ccred_view);
    if (cst != ER_RES_OK) {
      free(pq);
      er_resource_release(egress_res);
      *result_out = er_net_mk_err(t, er_net_res_err(cst), NULL, false, 0);
      return true;
    }
    has_ccred = true;
  }

  /* Check request-body-bytes ceiling for %fixed(n). */
  if (send_mode == ER_CSB_FIXED && lim.has_request_body_bytes &&
      send_fixed_len > lim.request_body_bytes) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_TOO_LARGE,
                                "request fixed body exceeds request-body-bytes",
                                false, 0);
    return true;
  }

  /* Validate request headers */
  er_client_hdr_kv* req_hdrs = NULL;
  size_t req_hdr_count = 0;
  er_net_error_kind herr = ER_NET_ERR_NONE;
  const char* hdetail = NULL;
  if (!er_parse_req_headers(rf[2], &lim, &req_hdrs, &req_hdr_count, &herr,
                            &hdetail)) {
    free(pq);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, herr, hdetail, false, 0);
    return true;
  }

  /* Pre-DNS / pre-connect egress authorization check (A02/A15). */
  uint32_t scheme = is_https ? ER_SCHEME_HTTPS : ER_SCHEME_HTTP;
  bool egress_ok =
      host_is_ip
          ? er_net_egress_check_ip_res(egress_res, scheme, &host_ip, port)
          : er_net_egress_check_host_res(egress_res, scheme, host_str, port);
  if (!egress_ok) {
    free(pq);
    er_client_free_hdrs(req_hdrs, req_hdr_count);
    er_resource_release(egress_res);
    *result_out =
        er_net_mk_err(t, ER_NET_ERR_PERMISSION_DENIED,
                      "destination denied by egress authority", false, 0);
    return true;
  }

  /* Check immediate caller deadline expiry before starting I/O. */
  uint64_t now = ax_monotonic_ns();
  if (has_wait_dl && wait_dl_ns <= now) {
    free(pq);
    er_client_free_hdrs(req_hdrs, req_hdr_count);
    er_resource_release(egress_res);
    *result_out = er_net_mk_err(t, ER_NET_ERR_DEADLINE,
                                "wait deadline exceeded", false, 0);
    return true;
  }

  /* Allocate outgoing exchange & wire to hub. */
  er_http_client_hub* hub = er_client_hub_get(dev);
  er_http_outgoing* ex = calloc(1, sizeof(*ex));
  ax_assume(ex != NULL, "oom");
  ex->sys = sys;
  er_net_device_retain(dev);
  ex->dev = dev;
  ex->hub = hub;
  ex->open_actor = a;
  __atomic_store_n(&ex->refs, 1u, __ATOMIC_RELAXED); /* hub list ref */
  pthread_mutex_init(&ex->mu, NULL);
  ex->egress_res = egress_res;
  memcpy(ex->method, method, mlen + 1);
  ex->is_https = is_https;
  ex->host_is_ip = host_is_ip;
  memcpy(ex->host_str, host_str, sizeof(ex->host_str));
  ex->host_ip = host_ip;
  ex->port = port;
  ex->explicit_port = explicit_port;
  ex->path_query = pq;
  ex->path_query_len = pq_len;
  ex->req_hdrs = req_hdrs;
  ex->req_hdr_count = req_hdr_count;
  ex->send_mode = send_mode;
  ex->send_fixed_len = send_fixed_len;
  ex->tls_system_trust = tls_system;
  if (!tls_system && ca_pem_view != NULL && ca_pem_len > 0) {
    ex->ca_pem = malloc(ca_pem_len + 1);
    ax_assume(ex->ca_pem != NULL, "oom");
    memcpy(ex->ca_pem, ca_pem_view, ca_pem_len);
    ex->ca_pem[ca_pem_len] = 0;
    ex->ca_pem_len = ca_pem_len;
  }
  if (has_ccred) {
    ex->has_client_cred = true;
    ex->client_cert_pem = malloc(ccred_view.cert_pem_len + 1);
    ex->client_key_pem = malloc(ccred_view.key_pem_len + 1);
    ax_assume(ex->client_cert_pem != NULL && ex->client_key_pem != NULL, "oom");
    memcpy(ex->client_cert_pem, ccred_view.cert_pem, ccred_view.cert_pem_len);
    ex->client_cert_pem[ccred_view.cert_pem_len] = 0;
    ex->client_cert_pem_len = ccred_view.cert_pem_len;
    memcpy(ex->client_key_pem, ccred_view.key_pem, ccred_view.key_pem_len);
    ex->client_key_pem[ccred_view.key_pem_len] = 0;
    ex->client_key_pem_len = ccred_view.key_pem_len;
  }
  ex->limits = lim;
  ex->fd = -1;

  /* Effective open deadline = min(caller deadline, now + connect_timeout). */
  uint64_t conn_dl =
      lim.connect_timeout_ns > 0 && lim.connect_timeout_ns < UINT64_MAX - now
          ? now + lim.connect_timeout_ns
          : UINT64_MAX;
  ex->open_deadline_ns =
      (has_wait_dl && wait_dl_ns < conn_dl) ? wait_dl_ns : conn_dl;
  ex->last_activity_ns = now;

  /* Mint request write-stream core if body is streamed or fixed > 0. */
  if (send_mode == ER_CSB_STREAMED ||
      (send_mode == ER_CSB_FIXED && send_fixed_len > 0)) {
    er_out_retain(ex);
    er_stream_spec tspec = {
        .rx_cap = 0,
        .tx_cap = lim.stream_tx_bytes,
        .has_fixed_tx = (send_mode == ER_CSB_FIXED),
        .fixed_tx_len = send_fixed_len,
        .defer_finish = true,
        .ops = &er_client_tx_ops,
        .backend_ctx = ex,
    };
    ex->req_tx = er_stream_core_new(sys, &tspec);
  }

  /* Prepare direct IP candidate or DNS phase. */
  if (host_is_ip) {
    ex->phase = ER_OUT_INIT;
    ex->cand_count = 1;
    ex->cand_idx = 0;
    ex->cands[0].ip = host_ip;
    if (host_ip.family == ER_IP_V4) {
      struct sockaddr_in* s4 = (struct sockaddr_in*)&ex->cands[0].ss;
      s4->sin_family = AF_INET;
      s4->sin_port = htons(port);
      memcpy(&s4->sin_addr, host_ip.bytes, 4);
      ex->cands[0].slen = sizeof(*s4);
    } else {
      struct sockaddr_in6* s6 = (struct sockaddr_in6*)&ex->cands[0].ss;
      s6->sin6_family = AF_INET6;
      s6->sin6_port = htons(port);
      memcpy(&s6->sin6_addr, host_ip.bytes, 16);
      ex->cands[0].slen = sizeof(*s6);
    }
  } else {
    ex->phase = ER_OUT_DNS;
  }

  /* Park caller with deadline + live cancellation. Retain ex for the wait's
   * lifetime so er_open_cancel_cb can never touch a freed exchange. */
  er_out_retain(ex);
  er_async_park_opts popts = {
      .cancel = er_open_cancel_cb,
      .cancel_ctx = ex,
      .on_cancel = er_net_async_build_cancelled,
      .drop_cancel = er_out_drop_ref,
      .cancel_result_ctx = ex,
      .has_deadline = ex->open_deadline_ns < UINT64_MAX,
      .deadline_ns = ex->open_deadline_ns,
      .on_timeout = er_net_async_build_deadline,
  };
  ex->open_wait = er_async_park_opts_start(sys, a, &popts);
  *parked_out = true;

  /* Register exchange on hub list before starting DNS / waking poll thread. */
  pthread_mutex_lock(&hub->mu);
  ex->hub_prev = hub->ex_tail;
  ex->hub_next = NULL;
  if (hub->ex_tail != NULL)
    hub->ex_tail->hub_next = ex;
  else
    hub->ex_head = ex;
  hub->ex_tail = ex;
  ex->in_hub_list = true;
  if (!host_is_ip)
    hub->active_dns++;
  pthread_mutex_unlock(&hub->mu);

  if (!host_is_ip) {
    er_out_retain(ex);
    pthread_t dt;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int trc = pthread_create(&dt, &attr, er_client_dns_thread_main, ex);
    pthread_attr_destroy(&attr);
    if (trc != 0) {
      pthread_mutex_lock(&hub->mu);
      hub->active_dns--;
      if (hub->active_dns == 0)
        pthread_cond_broadcast(&hub->dns_cv);
      pthread_mutex_unlock(&hub->mu);
      er_out_release(ex);
      er_out_fail_open(ex, ER_NET_ERR_RESOURCE,
                       "failed to spawn DNS resolver thread");
    }
  } else {
    er_client_hub_wake(hub);
  }
  return true;
}

bool er_net_http_client_await(er_scheduler* sys, er_actor* a,
                              const pl_val* args, bool* parked_out,
                              pl_val* result_out) {
  pl_thread* t = a->t;
  *parked_out = false;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }

  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, args[0], &er_http_outgoing_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }

  bool has_dl = false;
  uint64_t dl_ns = 0;
  if (!er_net_parse_wait_opts(args[1], &has_dl, &dl_ns)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                                "invalid wait-options", false, 0);
    return true;
  }

  er_http_outgoing* ex = state;
  bool deliver_now = false;
  bool err_now = false;
  bool busy = false;
  bool already_delivered = false;
  bool deadline_now = false;
  er_net_error_kind ek = ER_NET_ERR_NONE;
  char detail[ER_NET_DETAIL_MAX_BYTES + 1];
  detail[0] = '\0';

  pthread_mutex_lock(&ex->mu);
  if (ex->await_delivered) {
    already_delivered = true;
  } else if (ex->await_wait != NULL) {
    busy = true;
  } else if (ex->resp_head_ready) {
    ex->await_delivered = true;
    deliver_now = true;
  } else if (ex->resp_err_set) {
    err_now = true;
    ek = ex->resp_err_kind;
    memcpy(detail, ex->resp_err_detail, sizeof(detail));
  } else if (has_dl && dl_ns <= ax_monotonic_ns()) {
    deadline_now = true;
  } else {
    er_out_retain(ex);
    er_async_park_opts popts = {
        .cancel = er_await_cancel_cb,
        .cancel_ctx = ex,
        .on_cancel = er_net_async_build_cancelled,
        .drop_cancel = er_out_drop_ref,
        .cancel_result_ctx = ex,
        .has_deadline = has_dl,
        .deadline_ns = dl_ns,
        .on_timeout = er_net_async_build_deadline,
    };
    ex->await_wait = er_async_park_opts_start(sys, a, &popts);
    ex->await_actor = a;
    *parked_out = true;
  }
  pthread_mutex_unlock(&ex->mu);

  if (already_delivered) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_CLOSED,
                                "response already awaited", false, 0);
    return true;
  }
  if (busy) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_BUSY,
                                "http-await already in progress", false, 0);
    return true;
  }
  if (deadline_now) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_DEADLINE,
                                "wait deadline exceeded", false, 0);
    return true;
  }
  if (deliver_now) {
    er_await_ok_ctx ctx = {.ex = ex, .owner = a};
    bool is_exn = false;
    *result_out = er_build_await_ok(t, &ctx, &is_exn);
    return true;
  }
  if (err_now) {
    *result_out = er_net_mk_err(t, ek, detail, false, 0);
    return true;
  }
  return true;
}

bool er_net_http_client_abort(er_actor* a, pl_val outgoing_handle,
                              pl_val* result_out) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a)) {
    *result_out = er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                                "network device disabled", false, 0);
    return true;
  }
  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, outgoing_handle, &er_http_outgoing_kind, &state);
  if (st != ER_RES_OK) {
    *result_out = er_net_mk_err(t, er_net_res_err(st), NULL, false, 0);
    return true;
  }
  er_out_abort_internal((er_http_outgoing*)state, ER_NET_ERR_CLOSED,
                        "aborted by http-abort");
  *result_out = er_net_mk_ok(t, 0);
  return true;
}

#endif /* !ENKI_WASM */
