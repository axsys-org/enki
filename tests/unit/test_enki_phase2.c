#include "test.h"
#include "test_plan.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../pkg/enki/src/actor_internal.h"
#include "../../pkg/enki/src/net_internal.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "enki/actor.h"
#include "enki/net.h"

/* ── PLAN code builders & matchers ─────────────────────────────────────── */

static pl_val code_lit(pl_thread* t, pl_val v) {
  return test_app1(t, 0, v);
}

static pl_val code_app(pl_thread* t, pl_val f, pl_val x) {
  return test_app2(t, 0, f, x);
}

static pl_val code_effect_opset(pl_thread* t, uint64_t opset, pl_val name,
                                size_t n, const pl_val* args) {
  size_t base = t->vsp;
  pl_vpush(t, name);
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, args[i]);
  pl_vpush(t, test_app(t, t->vstack[base], n, &t->vstack[base + 1]));
  pl_vpush(t, code_lit(t, t->vstack[base + 1 + n]));
  pl_vpush(t, pl_pin(t, opset));
  pl_vpush(t, code_lit(t, t->vstack[base + 3 + n]));
  pl_val out = code_app(t, t->vstack[base + 4 + n], t->vstack[base + 2 + n]);
  t->vsp = base;
  return out;
}

static pl_val code_effect82(pl_thread* t, const char* name_c, size_t n,
                            const pl_val* args) {
  size_t base = t->vsp;
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, args[i]);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)name_c, strlen(name_c)));
  pl_val out =
      code_effect_opset(t, 82, t->vstack[base + n], n, &t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val code_effect83(pl_thread* t, const char* name_c, size_t n,
                            const pl_val* args) {
  size_t base = t->vsp;
  for (size_t i = 0; i < n; i++)
    pl_vpush(t, args[i]);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)name_c, strlen(name_c)));
  pl_val out =
      code_effect_opset(t, 83, t->vstack[base + n], n, &t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val code_seq(pl_thread* t, pl_val e1, pl_val e2) {
  size_t base = t->vsp;
  pl_vpush(t, e1);
  pl_vpush(t, e2);
  pl_vpush(t, code_lit(t, ax_s3('S', 'e', 'q')));
  pl_vpush(t, code_app(t, t->vstack[base + 2], t->vstack[base]));
  pl_vpush(t, code_app(t, t->vstack[base + 3], t->vstack[base + 1]));
  pl_vpush(t, code_lit(t, test_p66(t)));
  pl_val out = code_app(t, t->vstack[base + 5], t->vstack[base + 4]);
  t->vsp = base;
  return out;
}

static pl_val actor_fn(pl_thread* t, pl_val body) {
  return test_law(t, 1, 0, body);
}

static er_drive_status drive_code(er_scheduler* sys, er_actor* a, pl_val body) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  t->rplan_f = true;
  pl_vpush(t, actor_fn(t, body));
  pl_vpush(t, 0);
  pl_gc_reserve(t, PL_THKE_CELLS(2));
  pl_val call = pl_mk_thke(t, PL_BAN_FAST, 2, &t->vstack[base]);
  t->vsp = base;
  pl_thread_start(t, call);
  return er_scheduler_drive(sys, a);
}

static pl_val mk_str(pl_thread* t, const char* s) {
  return pl_nat_from_bytes(t, (const uint8_t*)s, strlen(s));
}

static pl_val mk_some(pl_thread* t, pl_val inner) {
  size_t base = t->vsp;
  pl_vpush(t, inner);
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return r;
}

static pl_val mk_row2(pl_thread* t, pl_val a, pl_val b) {
  size_t base = t->vsp;
  pl_vpush(t, a);
  pl_vpush(t, b);
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return r;
}

static pl_val mk_row3(pl_thread* t, pl_val a, pl_val b, pl_val c) {
  size_t base = t->vsp;
  pl_vpush(t, a);
  pl_vpush(t, b);
  pl_vpush(t, c);
  pl_gc_reserve(t, PL_APP_CELLS(3));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 3, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return r;
}

static pl_val mk_wait_deadline(pl_thread* t, uint64_t deadline_ns) {
  pl_gc_reserve(t, PL_NAT_CELLS(1) + 2 * PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val ns = pl_mk_nat_u64(t, deadline_ns);
  pl_val dl = pl_mk_app_from(t, 0, 1, &ns);
  pl_val wo = pl_mk_app_from(t, 0, 1, &dl);
  PL_GC_ALLOW(t);
  return wo;
}

static pl_val mk_ipv4(pl_thread* t, uint8_t a, uint8_t b, uint8_t c,
                      uint8_t d) {
  uint8_t ip[4] = {a, b, c, d};
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "v4"));
  pl_vpush(t, er_net_mk_bar(t, ip, 4));
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_bind_tcp(pl_thread* t, uint16_t port) {
  size_t base = t->vsp;
  pl_vpush(t, mk_ipv4(t, 127, 0, 0, 1));
  pl_vpush(t, pl_mk_nat_u64(t, port));
  pl_val inner = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, inner);
  pl_vpush(t, mk_str(t, "tcp"));
  pl_val out = mk_row2(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_bind_unix(pl_thread* t, const char* path, uint16_t perms) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, path));
  pl_vpush(t, pl_mk_nat_u64(t, perms));
  pl_val inner = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, inner);
  pl_vpush(t, mk_str(t, "unix"));
  pl_val out = mk_row2(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_versions1(pl_thread* t, const char* v) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, v));
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

static pl_val mk_transport_tcp(pl_thread* t, const char* ver, pl_val tls) {
  size_t base = t->vsp;
  pl_vpush(t, tls);
  pl_vpush(t, mk_versions1(t, ver));
  pl_val inner = mk_row2(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  pl_vpush(t, inner);
  pl_vpush(t, mk_str(t, "tcp"));
  pl_val out = mk_row2(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_transport_unix(pl_thread* t, const char* ver) {
  size_t base = t->vsp;
  pl_vpush(t, mk_versions1(t, ver));
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val inner = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  pl_vpush(t, inner);
  pl_vpush(t, mk_str(t, "unix"));
  pl_val out = mk_row2(t, t->vstack[base + 1], t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_auth_dns(pl_thread* t, const char* host, bool has_port,
                          uint16_t port) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "dns"));
  pl_vpush(t, mk_str(t, host));
  pl_val hv = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, hv);
  if (has_port) {
    pl_vpush(t, mk_some(t, pl_mk_nat_u64(t, port)));
  } else {
    pl_vpush(t, 0);
  }
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_auth_list1(pl_thread* t, pl_val auth) {
  size_t base = t->vsp;
  pl_vpush(t, auth);
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

static pl_val mk_listener_cfg(pl_thread* t, pl_val bind_addr, pl_val transport,
                              pl_val authorities, bool ws, bool wt,
                              pl_val limits) {
  size_t base = t->vsp;
  pl_vpush(t, bind_addr);
  pl_vpush(t, transport);
  pl_vpush(t, authorities);
  pl_vpush(t, ws ? 1 : 0);
  pl_vpush(t, wt ? 1 : 0);
  pl_vpush(t, limits);
  pl_gc_reserve(t, PL_APP_CELLS(6));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 6, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

typedef struct test_limits_cfg {
  uint32_t connections;
  uint32_t concurrent_exchanges;
  uint32_t pending_accepts;
  uint32_t pending_accept_waiters;
  uint32_t header_bytes;
  uint32_t header_fields;
  uint32_t request_target_bytes;
  bool has_req_body_bytes;
  uint64_t req_body_bytes;
  uint32_t stream_rx_bytes;
  uint32_t stream_tx_bytes;
  uint64_t accept_timeout_ns;
  uint64_t shutdown_timeout_ns;
} test_limits_cfg;

static pl_val mk_limits_val(pl_thread* t, const test_limits_cfg* c) {
  size_t base = t->vsp;
  pl_vpush(t, pl_mk_nat_u64(t, c->connections));
  pl_vpush(t, pl_mk_nat_u64(t, c->concurrent_exchanges));
  pl_vpush(t, pl_mk_nat_u64(t, c->pending_accepts));
  pl_vpush(t, pl_mk_nat_u64(t, c->pending_accept_waiters));
  pl_vpush(t, pl_mk_nat_u64(t, c->header_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, c->header_fields));
  pl_vpush(t, pl_mk_nat_u64(t, c->request_target_bytes));
  pl_vpush(t, c->has_req_body_bytes
                  ? mk_some(t, pl_mk_nat_u64(t, c->req_body_bytes))
                  : 0);
  pl_vpush(t, 0); /* response-body-bytes: none */
  pl_vpush(t, pl_mk_nat_u64(t, c->stream_rx_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, c->stream_tx_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, UINT64_C(5) * 1000000000));  /* handshake */
  pl_vpush(t, pl_mk_nat_u64(t, UINT64_C(5) * 1000000000));  /* headers */
  pl_vpush(t, pl_mk_nat_u64(t, UINT64_C(30) * 1000000000)); /* idle */
  pl_vpush(t, pl_mk_nat_u64(t, c->accept_timeout_ns));
  pl_vpush(t, pl_mk_nat_u64(t, c->shutdown_timeout_ns));
  pl_vpush(t, 0); /* websocket: none */
  pl_vpush(t, 0); /* sessions: none */
  pl_gc_reserve(t, PL_APP_CELLS(18));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 18, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

static pl_val mk_send_body_none(pl_thread* t) {
  return mk_str(t, "none");
}

static pl_val mk_send_body_streamed(pl_thread* t) {
  return mk_str(t, "streamed");
}

static pl_val mk_send_body_fixed(pl_thread* t, uint64_t len) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "fixed"));
  pl_vpush(t, pl_mk_nat_u64(t, len));
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_resp_head(pl_thread* t, uint16_t status, pl_val headers,
                           pl_val send_body) {
  size_t base = t->vsp;
  pl_vpush(t, headers);
  pl_vpush(t, send_body);
  pl_vpush(t, pl_mk_nat_u64(t, status));
  pl_val out =
      mk_row3(t, t->vstack[base + 2], t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_hdr_kv(pl_thread* t, const char* name, const char* val) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, name));
  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)val, strlen(val)));
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

/* GC1-safe composite builders (every intermediate allocation is rooted). */
static pl_val mk_tcp_cfg(pl_thread* t, uint16_t port, const char* ver,
                         int tls_slot, int auths_slot, bool ws, bool wt,
                         const test_limits_cfg* lim) {
  size_t base = t->vsp;
  pl_vpush(t, mk_bind_tcp(t, port)); /* base + 0 */
  pl_val tls_v = tls_slot >= 0 ? t->vstack[tls_slot] : mk_str(t, "none");
  pl_vpush(t, mk_transport_tcp(t, ver, tls_v));             /* base + 1 */
  pl_vpush(t, auths_slot >= 0 ? t->vstack[auths_slot] : 0); /* base + 2 */
  pl_vpush(t, lim != NULL ? mk_limits_val(t, lim) : 0);     /* base + 3 */
  pl_val out =
      mk_listener_cfg(t, t->vstack[base], t->vstack[base + 1],
                      t->vstack[base + 2], ws, wt, t->vstack[base + 3]);
  t->vsp = base;
  return out;
}

static pl_val mk_unix_cfg(pl_thread* t, const char* path, uint16_t perms,
                          const char* ver, int auths_slot, bool ws, bool wt,
                          const test_limits_cfg* lim) {
  size_t base = t->vsp;
  pl_vpush(t, mk_bind_unix(t, path, perms));                /* base + 0 */
  pl_vpush(t, mk_transport_unix(t, ver));                   /* base + 1 */
  pl_vpush(t, auths_slot >= 0 ? t->vstack[auths_slot] : 0); /* base + 2 */
  pl_vpush(t, lim != NULL ? mk_limits_val(t, lim) : 0);     /* base + 3 */
  pl_val out =
      mk_listener_cfg(t, t->vstack[base], t->vstack[base + 1],
                      t->vstack[base + 2], ws, wt, t->vstack[base + 3]);
  t->vsp = base;
  return out;
}

static pl_val mk_resp_none(pl_thread* t, uint16_t status, int hdrs_slot) {
  size_t base = t->vsp;
  pl_vpush(t, mk_send_body_none(t));
  pl_val hdrs = hdrs_slot >= 0 ? t->vstack[hdrs_slot] : 0;
  pl_val out = mk_resp_head(t, status, hdrs, t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_resp_fixed(pl_thread* t, uint16_t status, int hdrs_slot,
                            uint64_t len) {
  size_t base = t->vsp;
  pl_vpush(t, mk_send_body_fixed(t, len));
  pl_val hdrs = hdrs_slot >= 0 ? t->vstack[hdrs_slot] : 0;
  pl_val out = mk_resp_head(t, status, hdrs, t->vstack[base]);
  t->vsp = base;
  return out;
}

static pl_val mk_resp_streamed(pl_thread* t, uint16_t status, int hdrs_slot) {
  size_t base = t->vsp;
  pl_vpush(t, mk_send_body_streamed(t));
  pl_val hdrs = hdrs_slot >= 0 ? t->vstack[hdrs_slot] : 0;
  pl_val out = mk_resp_head(t, status, hdrs, t->vstack[base]);
  t->vsp = base;
  return out;
}

static er_drive_status drive_listen_cfg(er_scheduler* sys, er_actor* a,
                                        size_t bind_slot, pl_val cfg) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, cfg);
  pl_val args[2] = {t->vstack[bind_slot], t->vstack[base]};
  pl_val expr = code_effect83(t, "NetHttpListen", 2, args);
  t->vsp = base;
  return drive_code(sys, a, expr);
}

static er_drive_status drive_accept_to(er_scheduler* sys, er_actor* a,
                                       size_t l_slot, uint64_t timeout_ns) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, timeout_ns > 0
                  ? mk_wait_deadline(t, ax_monotonic_ns() + timeout_ns)
                  : 0);
  pl_val args[2] = {t->vstack[l_slot], t->vstack[base]};
  pl_val expr = code_effect83(t, "NetHttpAccept", 2, args);
  t->vsp = base;
  return drive_code(sys, a, expr);
}

static er_drive_status drive_close_l(er_scheduler* sys, er_actor* a,
                                     size_t l_slot, const char* mode,
                                     uint64_t timeout_ns) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, mode));
  pl_vpush(t, timeout_ns > 0
                  ? mk_wait_deadline(t, ax_monotonic_ns() + timeout_ns)
                  : 0);
  pl_val args[3] = {t->vstack[l_slot], t->vstack[base], t->vstack[base + 1]};
  pl_val expr = code_effect83(t, "NetHttpClose", 3, args);
  t->vsp = base;
  return drive_code(sys, a, expr);
}

static er_drive_status drive_reply_head(er_scheduler* sys, er_actor* a,
                                        size_t ex_slot, pl_val head) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, head);
  pl_val args[2] = {t->vstack[ex_slot], t->vstack[base]};
  pl_val expr = code_effect83(t, "NetHttpReply", 2, args);
  t->vsp = base;
  return drive_code(sys, a, expr);
}

static bool res_is_ok(pl_val res, pl_val* out_val) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(res));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  if (out_val != NULL)
    *out_val = pl_resolve(pl_app_args(p)[0]);
  return true;
}

static bool res_is_err(pl_val res, const char* expected_kind) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(res));
  if (p == NULL || pl_app_head(p) != 1 || pl_app_n(p) != 1)
    return false;
  pl_cell* io = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(p)[0]));
  if (io == NULL || pl_app_head(io) != 0 || pl_app_n(io) != 3)
    return false;
  return er_net_nat_eq_cstr(pl_app_args(io)[0], expected_kind);
}

static bool bar_eq_cstr(pl_val bar, const char* expected) {
  size_t blen = 0;
  size_t elen = strlen(expected);
  if (!er_net_bar_len(bar, &blen) || blen != elen)
    return false;
  if (elen == 0)
    return true;
  uint8_t* tmp = malloc(elen);
  ax_assume(tmp != NULL, "oom");
  er_net_bar_copy(bar, 0, tmp, elen);
  bool eq = memcmp(tmp, expected, elen) == 0;
  free(tmp);
  return eq;
}

static bool opt_is_some(pl_val v, pl_val* out) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  if (out != NULL)
    *out = pl_resolve(pl_app_args(p)[0]);
  return true;
}

static bool read_ok_bytes(pl_val res, uint8_t* out, size_t cap,
                          size_t* out_len) {
  pl_val v = 0;
  if (!res_is_ok(res, &v))
    return false;
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2)
    return false;
  if (!er_net_nat_eq_cstr(pl_app_args(p)[0], "data"))
    return false;
  size_t len = 0;
  if (!er_net_bar_len(pl_app_args(p)[1], &len) || len == 0 || len > cap)
    return false;
  er_net_bar_copy(pl_app_args(p)[1], 0, out, len);
  *out_len = len;
  return true;
}

static bool read_ok_eof(pl_val res) {
  pl_val v = 0;
  return res_is_ok(res, &v) && er_net_nat_eq_cstr(v, "eof");
}

/* ── Ephemeral socket/port & raw client helpers ────────────────────────── */

static uint16_t pick_free_tcp_port(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  ax_assume(fd >= 0, "socket");
  int yes = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  struct sockaddr_in sin;
  memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  ax_assume(bind(fd, (struct sockaddr*)&sin, sizeof(sin)) == 0, "bind");
  socklen_t slen = sizeof(sin);
  ax_assume(getsockname(fd, (struct sockaddr*)&sin, &slen) == 0, "getsockname");
  uint16_t port = ntohs(sin.sin_port);
  close(fd);
  return port;
}

static void make_unix_path(char* out, size_t cap, const char* tag) {
  static uint32_t seq = 0;
  uint32_t n = __atomic_add_fetch(&seq, 1u, __ATOMIC_RELAXED);
  snprintf(out, cap, "/tmp/enki_p2_%d_%u_%s.sock", (int)getpid(), n, tag);
  (void)unlink(out);
}

static int connect_tcp(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in sin;
  memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = htons(port);
  if (connect(fd, (struct sockaddr*)&sin, sizeof(sin)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int connect_unix(const char* path) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_un sun;
  memset(&sun, 0, sizeof(sun));
  sun.sun_family = AF_UNIX;
  ax_assume(strlen(path) < sizeof(sun.sun_path), "unix path too long");
  strcpy(sun.sun_path, path);
  if (connect(fd, (struct sockaddr*)&sun, sizeof(sun)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static bool write_all_fd(int fd, const void* buf, size_t n) {
  const uint8_t* p = buf;
  size_t off = 0;
  while (off < n) {
    ssize_t w = send(fd, p + off, n - off, 0);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (w == 0)
      return false;
    off += (size_t)w;
  }
  return true;
}

static size_t read_until_eof_fd(int fd, char* out, size_t cap) {
  size_t total = 0;
  while (total + 1 < cap) {
    ssize_t r = recv(fd, out + total, cap - 1 - total, 0);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (r == 0)
      break;
    total += (size_t)r;
  }
  out[total] = '\0';
  return total;
}

static size_t read_http_response_fd(int fd, char* out, size_t cap,
                                    bool expect_body) {
  size_t total = 0;
  char* hdr_end = NULL;
  while (total + 1 < cap) {
    ssize_t r = recv(fd, out + total, cap - 1 - total, 0);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (r == 0)
      break;
    total += (size_t)r;
    out[total] = '\0';
    hdr_end = strstr(out, "\r\n\r\n");
    if (hdr_end != NULL) {
      if (!expect_body)
        return total;
      /* Check if Content-Length is satisfied. */
      const char* cl = strcasestr(out, "content-length:");
      if (cl != NULL && cl < hdr_end) {
        unsigned long need = strtoul(cl + 15, NULL, 10);
        size_t body_got = total - (size_t)((hdr_end + 4) - out);
        if (body_got >= need)
          return total;
      } else if (strstr(hdr_end + 4, "0\r\n\r\n") != NULL) {
        return total;
      }
    }
  }
  out[total] = '\0';
  return total;
}

static pl_val mint_allow_all_bind_cap(er_scheduler* sys, pl_thread* t,
                                      const char* unix_dir) {
  er_bind_tcp_rule tcp_rules[1] = {
      {
          .prefix = {.addr = {.family = ER_IP_V4, .bytes = {127, 0, 0, 1}},
                     .prefix_len = 32},
          .port_min = 1024,
          .port_max = 65535,
          .allow_cleartext = true,
          .allow_udp = false,
      },
  };
  er_bind_unix_rule unix_rules[1] = {
      {
          .dir_prefix = unix_dir != NULL ? unix_dir : "/tmp",
          .max_permissions = 0660,
      },
  };
  er_bind_policy pol = {
      .tcp_rules = tcp_rules,
      .tcp_rule_count = 1,
      .unix_rules = unix_rules,
      .unix_rule_count = 1,
  };
  return er_net_bind_authority(sys, t, &pol);
}

/* ── Raw HTTP client pthread helper ────────────────────────────────────── */

typedef struct raw_req_job {
  bool is_unix;
  const char* unix_path;
  uint16_t port;
  const char* req_buf;
  size_t req_len;
  bool expect_body;
  bool read_to_eof;
  char resp[16384];
  size_t resp_len;
  bool ok;
  uint16_t local_port;
} raw_req_job;

static void* raw_req_thread(void* arg) {
  raw_req_job* j = arg;
  int fd = j->is_unix ? connect_unix(j->unix_path) : connect_tcp(j->port);
  if (fd < 0)
    return NULL;
  if (!j->is_unix) {
    struct sockaddr_in sin;
    socklen_t slen = sizeof(sin);
    if (getsockname(fd, (struct sockaddr*)&sin, &slen) == 0)
      j->local_port = ntohs(sin.sin_port);
  }
  if (!write_all_fd(fd, j->req_buf, j->req_len)) {
    close(fd);
    return NULL;
  }
  if (j->read_to_eof)
    j->resp_len = read_until_eof_fd(fd, j->resp, sizeof(j->resp));
  else
    j->resp_len =
        read_http_response_fd(fd, j->resp, sizeof(j->resp), j->expect_body);
  j->ok = j->resp_len > 0;
  close(fd);
  return NULL;
}

/* ── 1. Listen, bind-authority, collision & config validation (A01/A02/A29) */

TEST(phase2, listen_bind_authority_collision_and_config_validation) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  char upath[128];
  make_unix_path(upath, sizeof(upath), "t1");
  uint16_t port = pick_free_tcp_port();

  /* Unauthorized bind-authority (only allows /var/empty) -> %permission-denied
   * BEFORE native bind (no socket file created, A02). */
  er_bind_unix_rule narrow_u[1] = {
      {.dir_prefix = "/var/empty", .max_permissions = 0600},
  };
  er_bind_policy narrow_pol = {
      .unix_rules = narrow_u,
      .unix_rule_count = 1,
  };
  pl_vpush(t, er_net_bind_authority(sys, t, &narrow_pol));
  pl_vpush(t, mint_allow_all_bind_cap(sys, t, "/tmp"));
  pl_vpush(t, mk_auth_list1(t, mk_auth_dns(t, "app.local", false, 0)));

  /* Denied Unix bind. */
  {
    pl_val cfg = mk_unix_cfg(t, upath, 0600, "h1_1", 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));
    struct stat st;
    ASSERT(lstat(upath, &st) != 0);
  }

  /* Denied TCP bind (narrow cap doesn't allow TCP). */
  {
    pl_val cfg = mk_tcp_cfg(t, port, "h1_1", -1, 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));
  }

  /* Config validation: transport mismatch, H2/H3, WebTransport, empty auths. */
  {
    size_t b = t->vsp;
    pl_vpush(t, mk_bind_unix(t, upath, 0600));
    pl_vpush(t, mk_transport_tcp(t, "h1_1", mk_str(t, "none")));
    pl_val cfg_mismatch = mk_listener_cfg(t, t->vstack[b], t->vstack[b + 1],
                                          t->vstack[2], false, false, 0);
    t->vsp = b;
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg_mismatch), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

    pl_val cfg_h2 = mk_tcp_cfg(t, port, "h2", -1, 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg_h2), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "unsupported"));

    pl_val cfg_wt = mk_tcp_cfg(t, port, "h1_1", -1, 2, false, true, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg_wt), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "unsupported"));

    pl_val cfg_empty_auth =
        mk_unix_cfg(t, upath, 0600, "h1_1", -1, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg_empty_auth), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));
  }

  /* Bind Unix socket with perms 0600 -> succeeds; second bind ->
   * %address-in-use (A01). */
  pl_val unix_listener = 0;
  {
    pl_val cfg = mk_unix_cfg(t, upath, 0600, "h1_1", 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), &unix_listener));
    pl_vpush(t, unix_listener); /* vstack[3] */
    struct stat st;
    ASSERT_EQ(lstat(upath, &st), 0);
    ASSERT_EQ(st.st_mode & 0777, 0600);

    /* Second bind on same Unix path must fail with %address-in-use and leave
     * first listener's socket intact. */
    pl_val cfg2 = mk_unix_cfg(t, upath, 0600, "h1_1", 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg2), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "address-in-use"));
    ASSERT_EQ(lstat(upath, &st), 0);
  }

  /* Bind TCP loopback -> succeeds; second bind -> %address-in-use (A01). */
  pl_val tcp_listener = 0;
  {
    pl_val cfg = mk_tcp_cfg(t, port, "h1_1", -1, 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), &tcp_listener));
    pl_vpush(t, tcp_listener); /* vstack[4] */

    pl_val cfg2 = mk_tcp_cfg(t, port, "h1_1", -1, 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg2), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "address-in-use"));
  }

  /* Close both listeners and verify Unix socket file removed & idempotency. */
  {
    ASSERT_EQ(drive_close_l(sys, a, 3, "immediate", 0), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));
    struct stat st;
    ASSERT(lstat(upath, &st) != 0);

    /* Idempotent second close -> ok(()). */
    ASSERT_EQ(drive_close_l(sys, a, 3, "immediate", 0), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    ASSERT_EQ(drive_close_l(sys, a, 4, "immediate", 0), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));
  }

  /* Sandbox fail-closed (A29). */
  t->rplan_no_resources = true;
  {
    pl_val cfg = mk_unix_cfg(t, upath, 0600, "h1_1", 2, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 1, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "unsupported"));
  }
  t->rplan_no_resources = false;

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 2. Unix + TCP HTTP/1.1 roundtrip, headers, query, HEAD/204/304/OPTIONS */

TEST(phase2, unix_and_tcp_http1_roundtrip_headers_query_and_methods) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 8});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  char upath[128];
  make_unix_path(upath, sizeof(upath), "t2");
  uint16_t port = pick_free_tcp_port();

  pl_vpush(t, mint_allow_all_bind_cap(sys, t, "/tmp"));                 /* 0 */
  pl_vpush(t, mk_auth_list1(t, mk_auth_dns(t, "app.local", false, 0))); /* 1 */

  /* Start Unix listener. */
  pl_val ul = 0;
  {
    pl_val cfg = mk_unix_cfg(t, upath, 0600, "h1_1", 1, false, false, NULL);
    ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), &ul));
    pl_vpush(t, ul); /* 2 */
  }

  /* A03: Idle NetHttpAccept suspends non-blocking while peer actor runs freely
   * on the same single-threaded scheduler. */
  {
    er_actor* peer = er_scheduler_actor(sys);
    pl_thread* pt = er_actor_thread(peer);
    pl_val zero[1] = {0};
    er_actor_start(peer, actor_fn(pt, code_effect83(pt, "MonoNow", 1, zero)));

    ASSERT_EQ(drive_accept_to(sys, a, 2, UINT64_C(40000000)), ER_DRIVE_DONE);
    ASSERT_EQ(er_actor_state(peer), ER_ACTOR_HALTED);
    ASSERT_EQ(er_async_inflight_count(sys), 0);
    ASSERT(res_is_err(pl_thread_result(t), "deadline"));
  }

  /* Real Unix HTTP/1.1 GET with query + duplicate headers + response validation
   * (A04, A08). */
  {
    const char* raw_req =
        "GET /v1/items%20raw?a=1&b=two%26three&a=2 HTTP/1.1\r\n"
        "Host: APP.LOCAL\r\n"
        "Accept: text/plain\r\n"
        "Accept: application/json\r\n"
        "X-Custom: val1\r\n"
        "Connection: close\r\n\r\n";
    raw_req_job job = {
        .is_unix = true,
        .unix_path = upath,
        .req_buf = raw_req,
        .req_len = strlen(raw_req),
        .expect_body = true,
        .read_to_eof = true,
    };
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 2, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* req = pl_as(PL_TAG_APP, req_v);
    ASSERT(req != NULL && pl_app_n(req) == 5);
    pl_vpush(t, pl_app_args(req)[0]); /* 3: exchange */
    pl_val head_v = pl_resolve(pl_app_args(req)[1]);
    pl_val peer_v = pl_resolve(pl_app_args(req)[3]);
    pl_val upg_v = pl_resolve(pl_app_args(req)[4]);
    ASSERT(er_net_nat_eq_cstr(upg_v, "none"));

    /* Verify request-head fields. */
    pl_cell* head = pl_as(PL_TAG_APP, head_v);
    ASSERT(head != NULL && pl_app_n(head) == 4);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(head)[0], "GET"));

    pl_cell* orig = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(head)[1]));
    ASSERT(orig != NULL && pl_app_n(orig) == 2);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(orig)[0], "http"));

    pl_cell* tgt = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(head)[2]));
    ASSERT(tgt != NULL && pl_app_n(tgt) == 2);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(tgt)[0], "origin"));
    ASSERT(bar_eq_cstr(pl_app_args(tgt)[1],
                       "/v1/items%20raw?a=1&b=two%26three&a=2"));

    /* Verify duplicate Accept headers preserved in order & lowercased, and
     * custom header lowercased, while Host/Connection stripped. */
    pl_cell* hrow = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(head)[3]));
    ASSERT(hrow != NULL);
    int accept_seen = 0;
    bool saw_custom = false;
    for (uint32_t i = 0; i < pl_app_n(hrow); i++) {
      pl_cell* kv = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(hrow)[i]));
      ASSERT(kv != NULL && pl_app_n(kv) == 2);
      ASSERT(!er_net_nat_eq_cstr(pl_app_args(kv)[0], "host"));
      ASSERT(!er_net_nat_eq_cstr(pl_app_args(kv)[0], "connection"));
      if (er_net_nat_eq_cstr(pl_app_args(kv)[0], "accept")) {
        if (accept_seen == 0)
          ASSERT(bar_eq_cstr(pl_app_args(kv)[1], "text/plain"));
        else if (accept_seen == 1)
          ASSERT(bar_eq_cstr(pl_app_args(kv)[1], "application/json"));
        accept_seen++;
      } else if (er_net_nat_eq_cstr(pl_app_args(kv)[0], "x-custom")) {
        ASSERT(bar_eq_cstr(pl_app_args(kv)[1], "val1"));
        saw_custom = true;
      }
    }
    ASSERT_EQ(accept_seen, 2);
    ASSERT(saw_custom);

    /* Verify peer-info: ("h1_1", "local", none). */
    pl_cell* pi = pl_as(PL_TAG_APP, peer_v);
    ASSERT(pi != NULL && pl_app_n(pi) == 3);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(pi)[0], "h1_1"));
    ASSERT(er_net_nat_eq_cstr(pl_app_args(pi)[1], "local"));
    ASSERT_EQ(pl_resolve(pl_app_args(pi)[2]), 0);

    /* Validate forbidden response headers & status rejection BEFORE commit. */
    {
      size_t hb = t->vsp;
      pl_vpush(t, mk_auth_list1(t, mk_hdr_kv(t, "content-length", "5")));
      ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_none(t, 200, (int)hb)),
                ER_DRIVE_DONE);
      ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));
      t->vsp = hb;

      pl_vpush(t, mk_auth_list1(t, mk_hdr_kv(t, "X-Upper", "v")));
      ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_none(t, 200, (int)hb)),
                ER_DRIVE_DONE);
      ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));
      t->vsp = hb;

      pl_vpush(t, mk_auth_list1(t, mk_hdr_kv(t, "x-crlf", "a\r\nb")));
      ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_none(t, 200, (int)hb)),
                ER_DRIVE_DONE);
      ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));
      t->vsp = hb;

      ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_none(t, 100, -1)),
                ER_DRIVE_DONE);
      ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

      ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_fixed(t, 204, -1, 1)),
                ER_DRIVE_DONE);
      ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));
    }

    /* Commit valid 200 response with fixed body "hello". */
    pl_vpush(t, mk_hdr_kv(t, "x-reply", "one")); /* 4 */
    pl_vpush(t, mk_hdr_kv(t, "x-reply", "two")); /* 5 */
    pl_val hdrs = mk_row2(t, t->vstack[4], t->vstack[5]);
    t->vsp = 4;
    pl_vpush(t, hdrs); /* 4 */
    ASSERT_EQ(drive_reply_head(sys, a, 3, mk_resp_fixed(t, 200, 4, 5)),
              ER_DRIVE_DONE);
    pl_val tx_opt = 0;
    pl_val tx_h = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &tx_opt));
    ASSERT(opt_is_some(tx_opt, &tx_h));
    pl_vpush(t, tx_h); /* 5 */

    pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"hello", 5)); /* 6 */
    pl_val wargs[3] = {t->vstack[5], t->vstack[6], 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamWrite", 3, wargs)),
              ER_DRIVE_DONE);
    t->vsp = 6;
    pl_val wn = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &wn));
    ASSERT_EQ(wn, 5);

    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
    pl_val fargs[2] = {t->vstack[5], t->vstack[6]};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fargs)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    pthread_join(cth, NULL);
    ASSERT(job.ok);
    ASSERT(strstr(job.resp, "HTTP/1.1 200") != NULL);
    ASSERT(strcasestr(job.resp, "x-reply: one") != NULL);
    ASSERT(strcasestr(job.resp, "x-reply: two") != NULL);
    ASSERT(strcasestr(job.resp, "content-length: 5") != NULL);
    ASSERT(strstr(job.resp, "\r\n\r\nhello") != NULL);
    t->vsp = 3;
  }

  /* Start TCP listener for HEAD, 204, 304, OPTIONS & real inet peer-info. */
  pl_val tl = 0;
  {
    pl_vpush(t, mk_auth_list1(t, mk_auth_dns(t, "tcp.local", true, port)));
    pl_val cfg = mk_tcp_cfg(t, port, "h1_1", -1, 3, false, false, NULL);
    t->vsp = 3;
    ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), &tl));
    pl_vpush(t, tl); /* 3 */
  }

  /* HEAD with %fixed(42): returns ok(none), sends Content-Length: 42 & 0 body.
   */
  {
    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "HEAD /meta HTTP/1.1\r\nHost: tcp.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    raw_req_job job = {.port = port,
                       .req_buf = req_s,
                       .req_len = strlen(req_s),
                       .read_to_eof = true};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 3, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* req = pl_as(PL_TAG_APP, req_v);
    pl_vpush(t, pl_app_args(req)[0]); /* 4: exchange */

    /* HEAD cannot use %streamed (A08). */
    ASSERT_EQ(drive_reply_head(sys, a, 4, mk_resp_streamed(t, 200, -1)),
              ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

    ASSERT_EQ(drive_reply_head(sys, a, 4, mk_resp_fixed(t, 200, -1, 42)),
              ER_DRIVE_DONE);
    pl_val tx_opt = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &tx_opt));
    ASSERT_EQ(tx_opt, 0); /* none */

    pthread_join(cth, NULL);
    ASSERT(job.ok);
    ASSERT(strstr(job.resp, "HTTP/1.1 200") != NULL);
    ASSERT(strcasestr(job.resp, "content-length: 42") != NULL);
    const char* end = strstr(job.resp, "\r\n\r\n");
    ASSERT(end != NULL && end[4] == '\0');
    t->vsp = 4;
  }

  /* 204 No Content & OPTIONS /caps with real inet peer-info. */
  {
    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "OPTIONS /caps HTTP/1.1\r\nHost: tcp.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    raw_req_job job = {.port = port,
                       .req_buf = req_s,
                       .req_len = strlen(req_s),
                       .read_to_eof = true};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 3, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* req = pl_as(PL_TAG_APP, req_v);
    pl_vpush(t, pl_app_args(req)[0]); /* 4: exchange */
    pl_cell* head = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[1]));
    ASSERT(er_net_nat_eq_cstr(pl_app_args(head)[0], "OPTIONS"));
    pl_cell* tgt = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(head)[2]));
    ASSERT(tgt != NULL && pl_app_n(tgt) == 2);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(tgt)[0], "origin"));
    ASSERT(bar_eq_cstr(pl_app_args(tgt)[1], "/caps"));

    /* Check peer-info has inet 127.0.0.1. */
    pl_cell* pi = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[3]));
    pl_cell* paddr = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(pi)[1]));
    ASSERT(paddr != NULL && pl_app_n(paddr) == 2);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(paddr)[0], "inet"));
    pl_cell* in_rec = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(paddr)[1]));
    ASSERT(in_rec != NULL && pl_app_n(in_rec) == 2);
    pl_cell* ip_v = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(in_rec)[0]));
    ASSERT(ip_v != NULL && er_net_nat_eq_cstr(pl_app_args(ip_v)[0], "v4"));
    uint8_t ipb[4] = {0};
    er_net_bar_copy(pl_app_args(ip_v)[1], 0, ipb, 4);
    ASSERT_EQ(ipb[0], 127);
    ASSERT_EQ(ipb[3], 1);

    ASSERT_EQ(drive_reply_head(sys, a, 4, mk_resp_none(t, 204, -1)),
              ER_DRIVE_DONE);
    pl_val tx_opt = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &tx_opt));
    ASSERT_EQ(tx_opt, 0);

    pthread_join(cth, NULL);
    ASSERT(job.ok);
    ASSERT(strstr(job.resp, "HTTP/1.1 204") != NULL);
    ASSERT(strcasestr(job.resp, "content-length:") == NULL);
    t->vsp = 4;
  }

  /* 304 Not Modified with %fixed(99) -> sends Content-Length: 99 and 0 body. */
  {
    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "GET /cached HTTP/1.1\r\nHost: tcp.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    raw_req_job job = {.port = port,
                       .req_buf = req_s,
                       .req_len = strlen(req_s),
                       .read_to_eof = true};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 3, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* req = pl_as(PL_TAG_APP, req_v);
    pl_vpush(t, pl_app_args(req)[0]); /* 4: exchange */

    ASSERT_EQ(drive_reply_head(sys, a, 4, mk_resp_fixed(t, 304, -1, 99)),
              ER_DRIVE_DONE);
    pl_val tx_opt = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &tx_opt));
    ASSERT_EQ(tx_opt, 0);

    pthread_join(cth, NULL);
    ASSERT(job.ok);
    ASSERT(strstr(job.resp, "HTTP/1.1 304") != NULL);
    ASSERT(strcasestr(job.resp, "content-length: 99") != NULL);
    const char* end = strstr(job.resp, "\r\n\r\n");
    ASSERT(end != NULL && end[4] == '\0');
    t->vsp = 4;
  }

  /* Close both listeners. */
  ASSERT_EQ(drive_close_l(sys, a, 2, "immediate", 0), ER_DRIVE_DONE);
  ASSERT_EQ(drive_close_l(sys, a, 3, "immediate", 0), ER_DRIVE_DONE);

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 3. Malformed HTTP/1.1 & limits rejected BEFORE admission (A05/A06) ── */

static int send_raw_and_get_status(uint16_t port, const char* req) {
  int fd = connect_tcp(port);
  if (fd < 0)
    return -1;
  if (!write_all_fd(fd, req, strlen(req))) {
    close(fd);
    return -1;
  }
  char buf[4096];
  size_t n = read_until_eof_fd(fd, buf, sizeof(buf));
  close(fd);
  if (n < 12)
    return -2; /* connection closed without HTTP status */
  int code = 0;
  if (sscanf(buf, "HTTP/%*d.%*d %d", &code) == 1)
    return code;
  return -3;
}

TEST(phase2, malformed_requests_and_limits_rejected_before_admission) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  uint16_t port = pick_free_tcp_port();
  pl_vpush(t, mint_allow_all_bind_cap(sys, t, "/tmp")); /* 0 */

  test_limits_cfg lim = {
      .connections = 32,
      .concurrent_exchanges = 16,
      .pending_accepts = 1,
      .pending_accept_waiters = 8,
      .header_bytes = 512,
      .header_fields = 4,
      .request_target_bytes = 64,
      .has_req_body_bytes = true,
      .req_body_bytes = 128,
      .stream_rx_bytes = 8192,
      .stream_tx_bytes = 8192,
      .accept_timeout_ns = UINT64_C(5) * 1000000000,
      .shutdown_timeout_ns = UINT64_C(2) * 1000000000,
  };
  pl_vpush(t, mk_auth_list1(t, mk_auth_dns(t, "ok.local", true, port))); /* 1 */
  pl_val cfg = mk_tcp_cfg(t, port, "h1_1", -1, 1, false, false, &lim);
  t->vsp = 1;
  ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
  pl_val tl = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &tl));
  pl_vpush(t, tl); /* 1 */

  char req[1024];

  /* 1. Missing Host header -> 400 (or closed by LWS). */
  int st = send_raw_and_get_status(port, "GET / HTTP/1.1\r\n\r\n");
  ASSERT(st == 400 || st == -2);

  /* 2. Unauthorized Host -> 421. */
  snprintf(req, sizeof(req),
           "GET / HTTP/1.1\r\nHost: evil.local:%u\r\nConnection: close\r\n\r\n",
           port);
  ASSERT_EQ(send_raw_and_get_status(port, req), 421);

  /* 3. Conflicting Content-Length -> 400. */
  snprintf(req, sizeof(req),
           "POST / HTTP/1.1\r\nHost: ok.local:%u\r\nContent-Length: "
           "5\r\nContent-Length: 6\r\n\r\nhello",
           port);
  st = send_raw_and_get_status(port, req);
  ASSERT(st == 400 || st == -2);

  /* 4. Content-Length + Transfer-Encoding -> 400. */
  snprintf(req, sizeof(req),
           "POST / HTTP/1.1\r\nHost: ok.local:%u\r\nContent-Length: "
           "5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
           port);
  st = send_raw_and_get_status(port, req);
  ASSERT(st == 400 || st == -2);

  /* 5. Oversized request-target (> 64 bytes) -> 414. */
  snprintf(req, sizeof(req),
           "GET /aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
           "aaaaaaaaaa HTTP/1.1\r\nHost: ok.local:%u\r\n\r\n",
           port);
  ASSERT_EQ(send_raw_and_get_status(port, req), 414);

  /* 6. Too many header fields (> 4) -> 431. */
  snprintf(req, sizeof(req),
           "GET / HTTP/1.1\r\nHost: ok.local:%u\r\n"
           "X-A: 1\r\nX-B: 2\r\nX-C: 3\r\nX-D: 4\r\nX-E: 5\r\n\r\n",
           port);
  ASSERT_EQ(send_raw_and_get_status(port, req), 431);

  /* 7. Oversized declared Content-Length (> 128) -> 413. */
  snprintf(req, sizeof(req),
           "POST / HTTP/1.1\r\nHost: ok.local:%u\r\nContent-Length: "
           "200\r\n\r\n",
           port);
  ASSERT_EQ(send_raw_and_get_status(port, req), 413);

  /* None of those 7 bad requests were admitted: immediate deadline accept must
   * time out! */
  {
    ASSERT_EQ(drive_accept_to(sys, a, 1, UINT64_C(30000000)), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "deadline"));
  }

  /* 8. Saturation (pending_accepts == 1): 1st valid request queues, 2nd gets
   * 503. */
  snprintf(req, sizeof(req),
           "GET /ok HTTP/1.1\r\nHost: ok.local:%u\r\nConnection: close\r\n\r\n",
           port);
  raw_req_job job1 = {.port = port,
                      .req_buf = req,
                      .req_len = strlen(req),
                      .read_to_eof = true};
  pthread_t cth1;
  ASSERT_EQ(pthread_create(&cth1, NULL, raw_req_thread, &job1), 0);
  /* Wait briefly for job1 to land in pending_accepts. */
  usleep(50000);
  ASSERT_EQ(send_raw_and_get_status(port, req), 503);

  /* Accept & reply to job1 cleanly. */
  {
    ASSERT_EQ(drive_accept_to(sys, a, 1, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* rcell = pl_as(PL_TAG_APP, req_v);
    pl_vpush(t, pl_app_args(rcell)[0]); /* 2: exchange */
    ASSERT_EQ(drive_reply_head(sys, a, 2, mk_resp_none(t, 200, -1)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));
    t->vsp = 2;
  }
  pthread_join(cth1, NULL);
  ASSERT(job1.ok && strstr(job1.resp, "HTTP/1.1 200") != NULL);

  ASSERT_EQ(drive_close_l(sys, a, 1, "immediate", 0), ER_DRIVE_DONE);
  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 4. Streaming RX backpressure, chunked TX, reply-once & abort ──────── */

typedef struct upload_job {
  uint16_t port;
  size_t body_len;
  uint8_t* payload;
  char resp[16384];
  size_t resp_len;
  bool ok;
} upload_job;

static void* upload_client_thread(void* arg) {
  upload_job* j = arg;
  int fd = connect_tcp(j->port);
  if (fd < 0)
    return NULL;
  char hdr[256];
  int hlen = snprintf(hdr, sizeof(hdr),
                      "POST /upload HTTP/1.1\r\nHost: stream.local:%u\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                      j->port, j->body_len);
  if (!write_all_fd(fd, hdr, (size_t)hlen)) {
    close(fd);
    return NULL;
  }
  /* Send payload in 8 KiB pieces so accept happens before upload finishes. */
  size_t off = 0;
  while (off < j->body_len) {
    size_t n = j->body_len - off;
    if (n > 8192)
      n = 8192;
    if (!write_all_fd(fd, j->payload + off, n)) {
      close(fd);
      return NULL;
    }
    off += n;
    usleep(1000);
  }
  j->resp_len = read_until_eof_fd(fd, j->resp, sizeof(j->resp));
  j->ok = j->resp_len > 0;
  close(fd);
  return NULL;
}

TEST(phase2, streaming_rx_backpressure_chunked_tx_reply_once_and_abort) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  uint16_t port = pick_free_tcp_port();
  pl_vpush(t, mint_allow_all_bind_cap(sys, t, "/tmp")); /* 0 */

  test_limits_cfg lim = {
      .connections = 32,
      .concurrent_exchanges = 16,
      .pending_accepts = 8,
      .pending_accept_waiters = 8,
      .header_bytes = 8192,
      .header_fields = 32,
      .request_target_bytes = 1024,
      .has_req_body_bytes = true,
      .req_body_bytes = 256 * 1024,
      .stream_rx_bytes = 8192,
      .stream_tx_bytes = 8192,
      .accept_timeout_ns = UINT64_C(5) * 1000000000,
      .shutdown_timeout_ns = UINT64_C(2) * 1000000000,
  };
  pl_vpush(t, mk_auth_list1(t, mk_auth_dns(t, "stream.local", true, port)));
  pl_val cfg = mk_tcp_cfg(t, port, "h1_1", -1, 1, false, false, &lim);
  t->vsp = 1;
  ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
  pl_val tl = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &tl));
  pl_vpush(t, tl); /* 1 */

  /* Part A (A07, A10, §9): 96 KiB streaming upload -> bounded RX buffer,
   * duplicate reply returns %closed, disposing exchange handle after commit
   * preserves chunked response write-stream! */
  const size_t total_len = 96 * 1024;
  uint8_t* payload = malloc(total_len);
  uint8_t* received = malloc(total_len);
  ax_assume(payload != NULL && received != NULL, "oom");
  for (size_t i = 0; i < total_len; i++)
    payload[i] = (uint8_t)((i * 31u + 7u) & 0xffu);

  upload_job ujob = {.port = port, .body_len = total_len, .payload = payload};
  pthread_t uth;
  ASSERT_EQ(pthread_create(&uth, NULL, upload_client_thread, &ujob), 0);

  ASSERT_EQ(drive_accept_to(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
  pl_val req_v = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &req_v));
  pl_cell* req = pl_as(PL_TAG_APP, req_v);
  pl_vpush(t, pl_app_args(req)[0]); /* 2: exchange */
  pl_cell* rbody = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[2]));
  pl_val cl_val = 0;
  ASSERT(opt_is_some(pl_app_args(rbody)[0], &cl_val));
  ASSERT_EQ(pl_nat_u64_clamp(cl_val), total_len);
  pl_val rx_h = 0;
  ASSERT(opt_is_some(pl_app_args(rbody)[1], &rx_h));
  pl_vpush(t, rx_h); /* 3: req_rx */

  size_t got_total = 0;
  size_t peak_buf = 0;
  for (;;) {
    size_t cur_buf = er_net_buffered_bytes(sys);
    if (cur_buf > peak_buf)
      peak_buf = cur_buf;
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(5000000000)));
    pl_val rargs[3] = {t->vstack[3], 4096, t->vstack[4]};
    pl_val rexpr = code_effect83(t, "NetStreamRead", 3, rargs);
    t->vsp = 4;
    ASSERT_EQ(drive_code(sys, a, rexpr), ER_DRIVE_DONE);
    pl_val res = pl_thread_result(t);
    if (read_ok_eof(res))
      break;
    uint8_t chunk[4096];
    size_t n = 0;
    ASSERT(read_ok_bytes(res, chunk, sizeof(chunk), &n));
    ASSERT(got_total + n <= total_len);
    memcpy(received + got_total, chunk, n);
    got_total += n;
  }
  ASSERT_EQ(got_total, total_len);
  ASSERT_EQ(memcmp(received, payload, total_len), 0);
  ASSERT(peak_buf <= 16384); /* bounded well below 96 KiB */

  /* Commit %streamed chunked reply. */
  ASSERT_EQ(drive_reply_head(sys, a, 2, mk_resp_streamed(t, 200, -1)),
            ER_DRIVE_DONE);
  pl_val tx_opt = 0;
  pl_val tx_h = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &tx_opt));
  ASSERT(opt_is_some(tx_opt, &tx_h));
  pl_vpush(t, tx_h); /* 4: resp_tx */

  /* A10: Second reply on same exchange returns %closed. */
  ASSERT_EQ(drive_reply_head(sys, a, 2, mk_resp_none(t, 200, -1)),
            ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "closed"));

  /* §9: Dispose exchange handle via CloseHandle AFTER response commit ->
   * resp_tx write-stream MUST stay valid and complete chunked body! */
  pl_val clh[1] = {t->vstack[2]};
  ASSERT_EQ(drive_code(sys, a, code_effect82(t, "CloseHandle", 1, clh)),
            ER_DRIVE_DONE);

  const char* parts[3] = {"chunk-one|", "chunk-two|", "chunk-three"};
  for (int i = 0; i < 3; i++) {
    pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)parts[i], strlen(parts[i])));
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
    pl_val wargs[3] = {t->vstack[4], t->vstack[5], t->vstack[6]};
    pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
    t->vsp = 5;
    ASSERT_EQ(drive_code(sys, a, wexpr), ER_DRIVE_DONE);
    pl_val wn = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &wn));
    ASSERT_EQ(wn, strlen(parts[i]));
  }
  pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
  pl_val fargs[2] = {t->vstack[4], t->vstack[5]};
  pl_val fexpr = code_effect83(t, "NetStreamFinish", 2, fargs);
  t->vsp = 5;
  ASSERT_EQ(drive_code(sys, a, fexpr), ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));

  pthread_join(uth, NULL);
  ASSERT(ujob.ok);
  ASSERT(strstr(ujob.resp, "HTTP/1.1 200") != NULL);
  ASSERT(strcasestr(ujob.resp, "transfer-encoding: chunked") != NULL);
  ASSERT(strstr(ujob.resp, "chunk-one|") != NULL);
  ASSERT(strstr(ujob.resp, "chunk-two|") != NULL);
  ASSERT(strstr(ujob.resp, "chunk-three") != NULL);
  ASSERT(strstr(ujob.resp, "0\r\n\r\n") != NULL);
  free(payload);
  free(received);
  t->vsp = 2;

  /* Part B (A09): Short fixed response -> NetStreamFinish returns %truncated.
   */
  {
    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "GET /short HTTP/1.1\r\nHost: stream.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    raw_req_job job = {.port = port,
                       .req_buf = req_s,
                       .req_len = strlen(req_s),
                       .read_to_eof = true};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 1, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_s_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_s_v));
    pl_cell* rc = pl_as(PL_TAG_APP, req_s_v);
    pl_vpush(t, pl_app_args(rc)[0]); /* 2: exchange */

    ASSERT_EQ(drive_reply_head(sys, a, 2, mk_resp_fixed(t, 200, -1, 10)),
              ER_DRIVE_DONE);
    pl_val topt = 0, th = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &topt));
    ASSERT(opt_is_some(topt, &th));
    pl_vpush(t, th); /* 3: resp_tx */

    pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"1234", 4)); /* 4 */
    pl_val wargs[3] = {t->vstack[3], t->vstack[4], 0};
    pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
    t->vsp = 4;
    ASSERT_EQ(drive_code(sys, a, wexpr), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    pl_val fin[2] = {t->vstack[3], 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fin)),
              ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "truncated"));
    pthread_join(cth, NULL);
    t->vsp = 2;
  }

  /* Part C (A11): NetHttpAbort(%incoming(exch)) aborts body stream & peer. */
  {
    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "POST /ab HTTP/1.1\r\nHost: stream.local:%u\r\nContent-Length: "
             "100\r\n\r\nabcd",
             port);
    int cfd = connect_tcp(port);
    ASSERT(cfd >= 0);
    ASSERT(write_all_fd(cfd, req_s, strlen(req_s)));

    ASSERT_EQ(drive_accept_to(sys, a, 1, UINT64_C(3000000000)), ER_DRIVE_DONE);
    pl_val req_ab_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_ab_v));
    pl_cell* rc = pl_as(PL_TAG_APP, req_ab_v);
    pl_vpush(t, pl_app_args(rc)[0]); /* 2: exchange */
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rc)[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 3: req_rx */

    pl_vpush(t, mk_str(t, "incoming")); /* 4 */
    pl_val ab_arg[1] = {mk_row2(t, t->vstack[4], t->vstack[2])};
    t->vsp = 4;
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetHttpAbort", 1, ab_arg)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    /* Reading from aborted req_rx returns %closed (or %aborted). */
    pl_val rargs[3] = {t->vstack[3], 64, 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, rargs)),
              ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "closed"));
    close(cfd);
    t->vsp = 2;
  }

  ASSERT_EQ(drive_close_l(sys, a, 1, "immediate", 0), ER_DRIVE_DONE);
  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 5. Direct TLS & mTLS with peer-info verification ──────────────────── */

typedef struct test_pem_pair {
  uint8_t* cert_pem;
  size_t cert_len;
  uint8_t* key_pem;
  size_t key_len;
  uint8_t sha256_fp[32];
  EVP_PKEY* pkey;
  X509* x509;
} test_pem_pair;

static void bio_to_buf(BIO* bio, uint8_t** out, size_t* len) {
  char* data = NULL;
  long n = BIO_get_mem_data(bio, &data);
  ax_assume(n > 0 && data != NULL, "BIO_get_mem_data");
  *out = malloc((size_t)n);
  ax_assume(*out != NULL, "oom");
  memcpy(*out, data, (size_t)n);
  *len = (size_t)n;
}

static test_pem_pair gen_cert(const char* cn, bool is_ca, X509* issuer_cert,
                              EVP_PKEY* issuer_key, long serial) {
  test_pem_pair p;
  memset(&p, 0, sizeof(p));

  EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
  ax_assume(kctx != NULL, "EVP_PKEY_CTX_new_id");
  ax_assume(EVP_PKEY_keygen_init(kctx) == 1, "keygen_init");
  ax_assume(
      EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) == 1,
      "curve");
  ax_assume(EVP_PKEY_keygen(kctx, &p.pkey) == 1, "keygen");
  EVP_PKEY_CTX_free(kctx);

  p.x509 = X509_new();
  ax_assume(p.x509 != NULL, "X509_new");
  X509_set_version(p.x509, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(p.x509), serial);
  X509_gmtime_adj(X509_get_notBefore(p.x509), -60);
  X509_gmtime_adj(X509_get_notAfter(p.x509), 3600);
  X509_set_pubkey(p.x509, p.pkey);

  X509_NAME* subj = X509_get_subject_name(p.x509);
  X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char*)cn,
                             -1, -1, 0);
  X509_set_issuer_name(
      p.x509, issuer_cert != NULL ? X509_get_subject_name(issuer_cert) : subj);

  if (is_ca) {
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, issuer_cert ? issuer_cert : p.x509, p.x509, NULL, NULL,
                   0);
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(NULL, &v3, NID_basic_constraints,
                                              "critical,CA:TRUE");
    ax_assume(ext != NULL, "basic_constraints");
    X509_add_ext(p.x509, ext, -1);
    X509_EXTENSION_free(ext);
  }

  ax_assume(X509_sign(p.x509, issuer_key != NULL ? issuer_key : p.pkey,
                      EVP_sha256()) != 0,
            "X509_sign");

  unsigned int dlen = 0;
  ax_assume(X509_digest(p.x509, EVP_sha256(), p.sha256_fp, &dlen) == 1 &&
                dlen == 32,
            "X509_digest");

  BIO* cb = BIO_new(BIO_s_mem());
  BIO* kb = BIO_new(BIO_s_mem());
  ax_assume(PEM_write_bio_X509(cb, p.x509) == 1, "PEM_write_bio_X509");
  ax_assume(PEM_write_bio_PrivateKey(kb, p.pkey, NULL, NULL, 0, NULL, NULL) ==
                1,
            "PEM_write_bio_PrivateKey");
  bio_to_buf(cb, &p.cert_pem, &p.cert_len);
  bio_to_buf(kb, &p.key_pem, &p.key_len);
  BIO_free(cb);
  BIO_free(kb);
  return p;
}

static void free_cert(test_pem_pair* p) {
  free(p->cert_pem);
  free(p->key_pem);
  X509_free(p->x509);
  EVP_PKEY_free(p->pkey);
}

typedef struct tls_req_job {
  uint16_t port;
  const char* sni;
  const test_pem_pair* client_cert; /* NULL -> no client cert */
  const char* req;
  char resp[8192];
  size_t resp_len;
  bool handshake_ok;
  bool got_http;
} tls_req_job;

static void* tls_client_thread(void* arg) {
  tls_req_job* j = arg;
  int fd = connect_tcp(j->port);
  if (fd < 0)
    return NULL;
  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  ax_assume(ctx != NULL, "SSL_CTX_new");
  SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
  if (j->client_cert != NULL) {
    ax_assume(SSL_CTX_use_certificate(ctx, j->client_cert->x509) == 1,
              "use_cert");
    ax_assume(SSL_CTX_use_PrivateKey(ctx, j->client_cert->pkey) == 1,
              "use_key");
  }
  static const unsigned char alpn[] = {8,   'h', 't', 't', 'p',
                                       '/', '1', '.', '1'};
  SSL_CTX_set_alpn_protos(ctx, alpn, sizeof(alpn));

  SSL* ssl = SSL_new(ctx);
  SSL_set_fd(ssl, fd);
  if (j->sni != NULL)
    SSL_set_tlsext_host_name(ssl, j->sni);
  if (SSL_connect(ssl) == 1) {
    j->handshake_ok = true;
    int w = SSL_write(ssl, j->req, (int)strlen(j->req));
    if (w > 0) {
      size_t tot = 0;
      while (tot + 1 < sizeof(j->resp)) {
        int r = SSL_read(ssl, j->resp + tot, (int)(sizeof(j->resp) - 1 - tot));
        if (r <= 0)
          break;
        tot += (size_t)r;
      }
      j->resp[tot] = '\0';
      j->resp_len = tot;
      j->got_http = tot > 0;
    }
  }
  SSL_shutdown(ssl);
  SSL_free(ssl);
  SSL_CTX_free(ctx);
  close(fd);
  return NULL;
}

TEST(phase2, direct_tls_and_mtls_peer_info_and_verification) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  test_pem_pair ca = gen_cert("Enki Test CA", true, NULL, NULL, 1);
  test_pem_pair srv = gen_cert("tls.local", false, ca.x509, ca.pkey, 2);
  test_pem_pair cli = gen_cert("client.local", false, ca.x509, ca.pkey, 3);
  test_pem_pair rogue = gen_cert("rogue.local", false, NULL, NULL, 4);

  uint16_t port = pick_free_tcp_port();
  pl_vpush(t, mint_allow_all_bind_cap(sys, t, "/tmp")); /* 0 */
  er_tls_credential_spec cspec = {
      .cert_pem = srv.cert_pem,
      .cert_pem_len = srv.cert_len,
      .key_pem = srv.key_pem,
      .key_pem_len = srv.key_len,
  };
  pl_vpush(t, er_net_tls_credential(sys, t, &cspec));                    /* 1 */
  pl_vpush(t, er_net_tls_trust_store(sys, t, ca.cert_pem, ca.cert_len)); /* 2 */

  /* inbound-tls = ("provided", (cred, ("required", trust))) */
  pl_vpush(t, mk_str(t, "required")); /* 3 */
  pl_val req_ca = mk_row2(t, t->vstack[3], t->vstack[2]);
  t->vsp = 3;
  pl_vpush(t, req_ca); /* 3 */
  pl_val prov_in = mk_row2(t, t->vstack[1], t->vstack[3]);
  t->vsp = 3;
  pl_vpush(t, prov_in);               /* 3 */
  pl_vpush(t, mk_str(t, "provided")); /* 4 */
  pl_val prov = mk_row2(t, t->vstack[4], t->vstack[3]);
  t->vsp = 3;
  pl_vpush(t, prov); /* 3: prov */
  pl_vpush(t,
           mk_auth_list1(t, mk_auth_dns(t, "tls.local", true, port))); /* 4 */
  pl_val cfg = mk_tcp_cfg(t, port, "h1_1", 3, 4, false, false, NULL);
  t->vsp = 3;
  ASSERT_EQ(drive_listen_cfg(sys, a, 0, cfg), ER_DRIVE_DONE);
  pl_val tl = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &tl));
  pl_vpush(t, tl); /* 3 */

  char req_s[256];
  snprintf(req_s, sizeof(req_s),
           "GET /secure HTTP/1.1\r\nHost: tls.local:%u\r\nConnection: "
           "close\r\n\r\n",
           port);

  /* 1. Untrusted client cert & missing client cert must be rejected by mTLS. */
  {
    tls_req_job rogue_job = {
        .port = port, .sni = "tls.local", .client_cert = &rogue, .req = req_s};
    pthread_t rth;
    ASSERT_EQ(pthread_create(&rth, NULL, tls_client_thread, &rogue_job), 0);
    pthread_join(rth, NULL);
    ASSERT(!rogue_job.got_http);

    tls_req_job nocert_job = {
        .port = port, .sni = "tls.local", .client_cert = NULL, .req = req_s};
    pthread_t nth;
    ASSERT_EQ(pthread_create(&nth, NULL, tls_client_thread, &nocert_job), 0);
    pthread_join(nth, NULL);
    ASSERT(!nocert_job.got_http);
  }

  /* 2. Valid CA-signed client cert succeeds & populates peer-info.tls. */
  {
    tls_req_job ok_job = {
        .port = port, .sni = "tls.local", .client_cert = &cli, .req = req_s};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, tls_client_thread, &ok_job), 0);

    ASSERT_EQ(drive_accept_to(sys, a, 3, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val req_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &req_v));
    pl_cell* req = pl_as(PL_TAG_APP, req_v);
    pl_vpush(t, pl_app_args(req)[0]); /* 4: exchange */

    /* Check origin scheme is "https". */
    pl_cell* head = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[1]));
    pl_cell* orig = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(head)[1]));
    ASSERT(er_net_nat_eq_cstr(pl_app_args(orig)[0], "https"));

    /* Check peer-info.tls: (sni=some("tls.local"), alpn=some("http/1.1"),
     * fp=some(cli.sha256_fp), verified=true). */
    pl_cell* pi = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[3]));
    pl_val tls_v = 0;
    ASSERT(opt_is_some(pl_app_args(pi)[2], &tls_v));
    pl_cell* tp = pl_as(PL_TAG_APP, tls_v);
    ASSERT(tp != NULL && pl_app_n(tp) == 4);
    pl_val sni_v = 0, alpn_v = 0, fp_v = 0;
    ASSERT(opt_is_some(pl_app_args(tp)[0], &sni_v));
    ASSERT(er_net_nat_eq_cstr(sni_v, "tls.local"));
    ASSERT(opt_is_some(pl_app_args(tp)[1], &alpn_v));
    ASSERT(bar_eq_cstr(alpn_v, "http/1.1"));
    ASSERT(opt_is_some(pl_app_args(tp)[2], &fp_v));
    size_t fplen = 0;
    ASSERT(er_net_bar_len(fp_v, &fplen) && fplen == 32);
    uint8_t got_fp[32];
    er_net_bar_copy(fp_v, 0, got_fp, 32);
    ASSERT_EQ(memcmp(got_fp, cli.sha256_fp, 32), 0);
    ASSERT_EQ(pl_resolve(pl_app_args(tp)[3]), 1);

    ASSERT_EQ(drive_reply_head(sys, a, 4, mk_resp_none(t, 200, -1)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    pthread_join(cth, NULL);
    ASSERT(ok_job.handshake_ok && ok_job.got_http);
    ASSERT(strstr(ok_job.resp, "HTTP/1.1 200") != NULL);
    t->vsp = 4;
  }

  ASSERT_EQ(drive_close_l(sys, a, 3, "immediate", 0), ER_DRIVE_DONE);
  t->vsp = 0;
  free_cert(&ca);
  free_cert(&srv);
  free_cert(&cli);
  free_cert(&rogue);
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 6. Close immediate/drain/timeout & actor-exit teardown (A18/A20) ──── */

TEST(phase2, close_immediate_drain_timeout_and_actor_exit_cleanup) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){.quantum = 4});
  er_actor* srv = er_scheduler_adopt(sys, rt.t);
  pl_thread* st = rt.t;

  /* Part A (A20): Drain waits for active exchange to finish -> ok(()). */
  {
    er_actor* closer = er_scheduler_actor(sys);
    pl_thread* ct = er_actor_thread(closer);
    uint16_t port = pick_free_tcp_port();

    pl_vpush(st, mint_allow_all_bind_cap(sys, st, "/tmp"));
    pl_vpush(st, mk_auth_list1(st, mk_auth_dns(st, "c1.local", true, port)));
    pl_val cfg = mk_tcp_cfg(st, port, "h1_1", -1, 1, false, false, NULL);
    st->vsp = 1;
    ASSERT_EQ(drive_listen_cfg(sys, srv, 0, cfg), ER_DRIVE_DONE);
    pl_val l_h = 0;
    ASSERT(res_is_ok(pl_thread_result(st), &l_h));
    st->vsp = 0;

    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "GET /drain-ok HTTP/1.1\r\nHost: c1.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    raw_req_job job = {.port = port,
                       .req_buf = req_s,
                       .req_len = strlen(req_s),
                       .read_to_eof = true};
    pthread_t cth;
    ASSERT_EQ(pthread_create(&cth, NULL, raw_req_thread, &job), 0);

    pl_vpush(st, l_h); /* 0 */
    ASSERT_EQ(drive_accept_to(sys, srv, 0, UINT64_C(3000000000)),
              ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(st), &rv));
    pl_cell* rc = pl_as(PL_TAG_APP, rv);
    pl_vpush(st, pl_app_args(rc)[0]); /* 1: exchange */

    /* Transfer exchange to `closer` via SendCaps(dest, msg, capsRow) so `srv`
     * can call NetHttpClose(%drain) concurrently while `closer` sleeps 30ms
     * and then replies! */
    pl_vpush(st, er_actor_handle(srv, closer));    /* 2 */
    pl_vpush(st, test_app1(st, 0, st->vstack[1])); /* 3: (0 exchange) */
    pl_val send_a[3] = {st->vstack[2], 0, st->vstack[3]};
    ASSERT_EQ(drive_code(sys, srv, code_effect82(st, "SendCaps", 3, send_a)),
              ER_DRIVE_DONE);
    ASSERT_EQ(pl_thread_result(st), 0);

    /* Closer runs:
     *   Seq (SleepMs 30)
     *       (pin(83) ("NetHttpReply" (Ix0 (Ix1 (Recv 0))) resp_head)) */
    {
      pl_val slp[1] = {30};
      pl_vpush(ct, code_effect83(ct, "SleepMs", 1, slp)); /* 0 */
      pl_val z[1] = {0};
      pl_vpush(ct, code_effect82(ct, "Recv", 1, z));            /* 1 */
      pl_vpush(ct, code_lit(ct, ax_s3('I', 'x', '1')));         /* 2 */
      pl_vpush(ct, code_app(ct, ct->vstack[2], ct->vstack[1])); /* 3 */
      pl_vpush(ct, code_lit(ct, test_p66(ct)));                 /* 4 */
      pl_vpush(ct, code_app(ct, ct->vstack[4], ct->vstack[3])); /* 5: capsRow */
      pl_vpush(ct, code_lit(ct, ax_s3('I', 'x', '0')));         /* 6 */
      pl_vpush(ct, code_app(ct, ct->vstack[6], ct->vstack[5])); /* 7 */
      pl_vpush(ct, code_lit(ct, test_p66(ct)));                 /* 8 */
      pl_vpush(ct, code_app(ct, ct->vstack[8], ct->vstack[7])); /* 9: exch */
      pl_vpush(ct, mk_resp_none(ct, 200, -1));                  /* 10 */
      pl_vpush(ct, code_lit(ct, ct->vstack[10]));               /* 11 */
      pl_vpush(ct, code_lit(ct, mk_str(ct, "NetHttpReply")));   /* 12 */
      pl_vpush(ct, code_app(ct, ct->vstack[12], ct->vstack[9]));  /* 13 */
      pl_vpush(ct, code_app(ct, ct->vstack[13], ct->vstack[11])); /* 14 */
      pl_vpush(ct, code_lit(ct, pl_pin(ct, 83)));                 /* 15 */
      pl_vpush(ct, code_app(ct, ct->vstack[15], ct->vstack[14])); /* 16 */
      pl_val cbody = code_seq(ct, ct->vstack[0], ct->vstack[16]);
      ct->vsp = 0;
      er_actor_start(closer, actor_fn(ct, cbody));
    }

    /* srv calls NetHttpClose(l, "drain", deadline=+3s); er_scheduler_drive
     * runs `closer` while `srv` waits for drain completion! */
    ASSERT_EQ(drive_close_l(sys, srv, 0, "drain", UINT64_C(3000000000)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(st), NULL));
    ASSERT_EQ(er_actor_state(closer), ER_ACTOR_HALTED);
    ASSERT(res_is_ok(er_actor_result(closer), NULL));
    st->vsp = 0;

    pthread_join(cth, NULL);
    ASSERT(job.ok && strstr(job.resp, "HTTP/1.1 200") != NULL);
  }

  /* Part B (A20): Drain with stalled exchange times out at deadline ->
   * %deadline and force-closes listener. */
  {
    uint16_t port = pick_free_tcp_port();

    pl_vpush(st, mint_allow_all_bind_cap(sys, st, "/tmp"));
    pl_vpush(st, mk_auth_list1(st, mk_auth_dns(st, "c2.local", true, port)));
    pl_val cfg = mk_tcp_cfg(st, port, "h1_1", -1, 1, false, false, NULL);
    st->vsp = 1;
    ASSERT_EQ(drive_listen_cfg(sys, srv, 0, cfg), ER_DRIVE_DONE);
    pl_val l_h = 0;
    ASSERT(res_is_ok(pl_thread_result(st), &l_h));
    st->vsp = 0;
    pl_vpush(st, l_h); /* 0 */

    char req_s[256];
    snprintf(req_s, sizeof(req_s),
             "GET /stall HTTP/1.1\r\nHost: c2.local:%u\r\nConnection: "
             "close\r\n\r\n",
             port);
    int cfd = connect_tcp(port);
    ASSERT(cfd >= 0);
    ASSERT(write_all_fd(cfd, req_s, strlen(req_s)));

    ASSERT_EQ(drive_accept_to(sys, srv, 0, UINT64_C(3000000000)),
              ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(st), &rv));
    pl_cell* rc = pl_as(PL_TAG_APP, rv);
    pl_vpush(st, pl_app_args(rc)[0]); /* 1: stalled exchange */

    /* Drain with 60ms deadline -> must return %deadline and close listener. */
    ASSERT_EQ(drive_close_l(sys, srv, 0, "drain", UINT64_C(60000000)),
              ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(st), "deadline"));

    /* Subsequent NetHttpAccept returns %closed. */
    ASSERT_EQ(drive_accept_to(sys, srv, 0, 0), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(st), "closed"));
    close(cfd);
    st->vsp = 0;
  }

  /* Part C (A18): Actor owning Unix listener exits without closing ->
   * scope cleanup destroys vhost & removes Unix socket file! */
  {
    er_scheduler* sys_c = er_scheduler_new(rt.store, (er_config){.quantum = 4});
    char upath[128];
    make_unix_path(upath, sizeof(upath), "crash");
    er_actor* owner = er_scheduler_actor(sys_c);
    pl_thread* ot = er_actor_thread(owner);

    pl_vpush(ot, mint_allow_all_bind_cap(sys_c, ot, "/tmp"));
    pl_vpush(ot, mk_auth_list1(ot, mk_auth_dns(ot, "crash.local", false, 0)));
    pl_val cfg = mk_unix_cfg(ot, upath, 0600, "h1_1", 1, false, false, NULL);
    ot->vsp = 1;
    pl_vpush(ot, cfg);
    pl_val largs[2] = {ot->vstack[0], ot->vstack[1]};
    pl_val listen_expr = code_effect83(ot, "NetHttpListen", 2, largs);
    ot->vsp = 0;
    er_actor_start(owner, actor_fn(ot, listen_expr));
    ASSERT_EQ(er_scheduler_run(sys_c), ER_RUN_IDLE);
    ASSERT_EQ(er_actor_state(owner), ER_ACTOR_HALTED);
    ASSERT(res_is_ok(er_actor_result(owner), NULL));

    /* Wait up to 500ms for LWS owner thread to process CMD_CLOSE_LISTENER and
     * unlink the Unix socket file. */
    struct stat st_u;
    bool unlinked = false;
    for (int i = 0; i < 50; i++) {
      if (lstat(upath, &st_u) != 0) {
        unlinked = true;
        break;
      }
      usleep(10000);
    }
    ASSERT(unlinked);
    ASSERT_EQ(er_net_buffered_bytes(sys_c), 0);
    er_scheduler_free(sys_c);
  }

  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
