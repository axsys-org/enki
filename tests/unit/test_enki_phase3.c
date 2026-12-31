#include "test.h"
#include "test_plan.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../../pkg/enki/src/actor_internal.h"
#include "../../pkg/enki/src/net_internal.h"
#include "axsys/clock.h"
#include "axsys/util.h"
#include "enki/actor.h"
#include "enki/net.h"

/* ── GC1-safe PLAN code builders & matchers ────────────────────────────── */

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

static pl_val mk_row4(pl_thread* t, pl_val a, pl_val b, pl_val c, pl_val d) {
  size_t base = t->vsp;
  pl_vpush(t, a);
  pl_vpush(t, b);
  pl_vpush(t, c);
  pl_vpush(t, d);
  pl_gc_reserve(t, PL_APP_CELLS(4));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 4, &t->vstack[base]);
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

static pl_val mk_url_dns(pl_thread* t, const char* scheme, const char* host,
                         bool has_port, uint16_t port, const char* path_query) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "dns"));
  pl_vpush(t, mk_str(t, host));
  pl_val hv = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, hv);
  if (has_port) {
    pl_vpush(t, pl_mk_nat_u64(t, port));
    pl_val po = mk_some(t, t->vstack[base + 1]);
    t->vstack[base + 1] = po;
  } else {
    pl_vpush(t, 0);
  }
  pl_val auth = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, mk_str(t, scheme));
  pl_vpush(t, auth);
  pl_val orig = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, orig);
  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)path_query, strlen(path_query)));
  pl_val url = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return url;
}

static pl_val mk_url_ipv4(pl_thread* t, const char* scheme, uint8_t a,
                          uint8_t b, uint8_t c, uint8_t d, uint16_t port,
                          const char* path_query) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "ip"));
  pl_vpush(t, mk_ipv4(t, a, b, c, d));
  pl_val hv = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, hv);
  pl_vpush(t, pl_mk_nat_u64(t, port));
  pl_val po = mk_some(t, t->vstack[base + 1]);
  t->vstack[base + 1] = po;
  pl_val auth = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, mk_str(t, scheme));
  pl_vpush(t, auth);
  pl_val orig = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  pl_vpush(t, orig);
  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)path_query, strlen(path_query)));
  pl_val url = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return url;
}

static pl_val mk_hdr_kv(pl_thread* t, const char* name, const char* val) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, name));
  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)val, strlen(val)));
  pl_val kv = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return kv;
}

static pl_val mk_hdrs1(pl_thread* t, const char* name, const char* val) {
  size_t base = t->vsp;
  pl_vpush(t, mk_hdr_kv(t, name, val));
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

static pl_val mk_send_fixed(pl_thread* t, uint64_t len) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, "fixed"));
  pl_vpush(t, pl_mk_nat_u64(t, len));
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_outbound_req(pl_thread* t, const char* method, size_t url_slot,
                              int hdrs_slot, int send_body_slot) {
  size_t base = t->vsp;
  pl_vpush(t, mk_str(t, method));
  pl_vpush(t, t->vstack[url_slot]);
  pl_vpush(t, hdrs_slot >= 0 ? t->vstack[hdrs_slot] : 0);
  if (send_body_slot >= 0)
    pl_vpush(t, t->vstack[send_body_slot]);
  else
    pl_vpush(t, mk_str(t, "none"));
  pl_val out = mk_row4(t, t->vstack[base], t->vstack[base + 1],
                       t->vstack[base + 2], t->vstack[base + 3]);
  t->vsp = base;
  return out;
}

static pl_val mk_outbound_tls(pl_thread* t, int trust_store_slot,
                              int client_cred_slot) {
  size_t base = t->vsp;
  if (trust_store_slot < 0) {
    pl_vpush(t, mk_str(t, "system"));
  } else {
    pl_vpush(t, mk_str(t, "provided"));
    pl_vpush(t, t->vstack[trust_store_slot]);
    pl_val tr = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
    t->vsp = base;
    pl_vpush(t, tr);
  }
  if (client_cred_slot < 0) {
    pl_vpush(t, 0);
  } else {
    pl_vpush(t, mk_some(t, t->vstack[client_cred_slot]));
  }
  pl_val out = mk_row2(t, t->vstack[base], t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

static pl_val mk_client_limits(pl_thread* t, uint32_t hdr_bytes,
                               uint32_t hdr_fields, uint32_t rx_bytes,
                               uint32_t tx_bytes, uint64_t conn_ns,
                               uint64_t idle_ns) {
  size_t base = t->vsp;
  pl_vpush(t, pl_mk_nat_u64(t, hdr_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, hdr_fields));
  pl_vpush(t, 0); /* request-body-bytes: none */
  pl_vpush(t, 0); /* response-body-bytes: none */
  pl_vpush(t, pl_mk_nat_u64(t, rx_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, tx_bytes));
  pl_vpush(t, pl_mk_nat_u64(t, conn_ns));
  pl_vpush(t, pl_mk_nat_u64(t, idle_ns));
  pl_gc_reserve(t, PL_APP_CELLS(8));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 8, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

static pl_val mk_client_opts(pl_thread* t, const char* ver, int trust_slot,
                             int ccred_slot, int limits_slot,
                             uint64_t timeout_ns) {
  size_t base = t->vsp;
  pl_vpush(t, mk_versions1(t, ver));
  pl_vpush(t, mk_outbound_tls(t, trust_slot, ccred_slot));
  pl_vpush(t, limits_slot >= 0 ? t->vstack[limits_slot] : 0);
  if (timeout_ns > 0)
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + timeout_ns));
  else
    pl_vpush(t, 0);
  pl_val out = mk_row4(t, t->vstack[base], t->vstack[base + 1],
                       t->vstack[base + 2], t->vstack[base + 3]);
  t->vsp = base;
  return out;
}

static bool res_is_ok(pl_val v, pl_val* out_val) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  if (out_val != NULL)
    *out_val = pl_resolve(pl_app_args(p)[0]);
  return true;
}

static bool res_is_err(pl_val v, const char* expected_kind) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 1 || pl_app_n(p) != 1)
    return false;
  pl_cell* err = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(p)[0]));
  if (err == NULL || pl_app_head(err) != 0 || pl_app_n(err) != 3)
    return false;
  return er_net_nat_eq_cstr(pl_app_args(err)[0], expected_kind);
}

static bool opt_is_some(pl_val v, pl_val* out) {
  pl_cell* p = pl_as(PL_TAG_APP, pl_resolve(v));
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  if (out != NULL)
    *out = pl_resolve(pl_app_args(p)[0]);
  return true;
}

static bool bar_eq_bytes(pl_val v, const uint8_t* data, size_t len) {
  size_t blen = 0;
  if (!er_net_bar_len(v, &blen) || blen != len)
    return false;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = 0;
    er_net_bar_copy(v, i, &b, 1);
    if (b != data[i])
      return false;
  }
  return true;
}

static bool bar_eq_cstr(pl_val v, const char* s) {
  return bar_eq_bytes(v, (const uint8_t*)s, strlen(s));
}

static bool read_ok_bytes(pl_val res, uint8_t* dst, size_t cap, size_t* out_n) {
  pl_val inner = 0;
  if (!res_is_ok(res, &inner))
    return false;
  pl_cell* p = pl_as(PL_TAG_APP, inner);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 2 ||
      !er_net_nat_eq_cstr(pl_app_args(p)[0], "data"))
    return false;
  size_t n = 0;
  if (!er_net_bar_len(pl_app_args(p)[1], &n) || n > cap)
    return false;
  if (n > 0)
    er_net_bar_copy(pl_app_args(p)[1], 0, dst, n);
  *out_n = n;
  return true;
}

static bool read_ok_eof(pl_val res) {
  pl_val inner = 0;
  return res_is_ok(res, &inner) && er_net_nat_eq_cstr(inner, "eof");
}

static er_drive_status drive_open(er_scheduler* sys, er_actor* a,
                                  size_t auth_slot, size_t req_slot,
                                  size_t opts_slot) {
  pl_thread* t = er_actor_thread(a);
  pl_val args[3] = {t->vstack[auth_slot], t->vstack[req_slot],
                    t->vstack[opts_slot]};
  return drive_code(sys, a, code_effect83(t, "NetHttpOpen", 3, args));
}

static er_drive_status drive_await(er_scheduler* sys, er_actor* a,
                                   size_t out_slot, uint64_t timeout_ns) {
  pl_thread* t = er_actor_thread(a);
  size_t base = t->vsp;
  pl_vpush(t, timeout_ns > 0
                  ? mk_wait_deadline(t, ax_monotonic_ns() + timeout_ns)
                  : 0);
  pl_val args[2] = {t->vstack[out_slot], t->vstack[base]};
  pl_val expr = code_effect83(t, "NetHttpAwait", 2, args);
  t->vsp = base;
  return drive_code(sys, a, expr);
}

static er_drive_status drive_read_all(er_scheduler* sys, er_actor* a,
                                      size_t rx_slot, uint8_t* buf, size_t cap,
                                      size_t* out_len, size_t step,
                                      size_t* peak_buf_out) {
  pl_thread* t = er_actor_thread(a);
  size_t got = 0;
  size_t peak = 0;
  for (;;) {
    size_t cur = er_net_buffered_bytes(sys);
    if (cur > peak)
      peak = cur;
    size_t base = t->vsp;
    pl_vpush(t, pl_mk_nat_u64(t, step));
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(5000000000)));
    pl_val rargs[3] = {t->vstack[rx_slot], t->vstack[base],
                       t->vstack[base + 1]};
    pl_val expr = code_effect83(t, "NetStreamRead", 3, rargs);
    t->vsp = base;
    er_drive_status st = drive_code(sys, a, expr);
    if (st != ER_DRIVE_DONE)
      return st;
    pl_val res = pl_thread_result(t);
    if (read_ok_eof(res))
      break;
    uint8_t chunk[4096];
    size_t n = 0;
    if (!read_ok_bytes(res, chunk, sizeof(chunk), &n)) {
      if (out_len != NULL)
        *out_len = got;
      if (peak_buf_out != NULL)
        *peak_buf_out = peak;
      return ER_DRIVE_DONE;
    }
    ax_assume(got + n <= cap, "read overflow");
    memcpy(buf + got, chunk, n);
    got += n;
  }
  if (out_len != NULL)
    *out_len = got;
  if (peak_buf_out != NULL)
    *peak_buf_out = peak;
  return ER_DRIVE_DONE;
}

/* ── POSIX test server helpers ─────────────────────────────────────────── */

static int make_listen_tcp(uint16_t* out_port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  ax_assume(fd >= 0, "socket");
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in sin;
  memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  ax_assume(bind(fd, (struct sockaddr*)&sin, sizeof(sin)) == 0, "bind");
  ax_assume(listen(fd, 16) == 0, "listen");
  socklen_t slen = sizeof(sin);
  ax_assume(getsockname(fd, (struct sockaddr*)&sin, &slen) == 0, "getsockname");
  *out_port = ntohs(sin.sin_port);
  return fd;
}

static bool write_all_fd(int fd, const void* buf, size_t len) {
  const uint8_t* p = buf;
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, p + off, len - off, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    off += (size_t)n;
  }
  return true;
}

static size_t read_until_hdr_end(int fd, char* buf, size_t cap) {
  size_t len = 0;
  while (len + 1 < cap) {
    ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
    if (n <= 0)
      break;
    len += (size_t)n;
    buf[len] = '\0';
    if (strstr(buf, "\r\n\r\n") != NULL)
      break;
  }
  return len;
}

/* ── In-memory OpenSSL CA/cert generator with SAN support ──────────────── */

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

static test_pem_pair gen_cert_san(const char* cn, const char* san, bool is_ca,
                                  X509* issuer_cert, EVP_PKEY* issuer_key,
                                  long serial) {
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

  X509V3_CTX v3;
  X509V3_set_ctx_nodb(&v3);
  X509V3_set_ctx(&v3, issuer_cert ? issuer_cert : p.x509, p.x509, NULL, NULL,
                 0);
  if (is_ca) {
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(NULL, &v3, NID_basic_constraints,
                                              "critical,CA:TRUE");
    ax_assume(ext != NULL, "basic_constraints");
    X509_add_ext(p.x509, ext, -1);
    X509_EXTENSION_free(ext);
  }
  if (san != NULL) {
    X509_EXTENSION* ext =
        X509V3_EXT_conf_nid(NULL, &v3, NID_subject_alt_name, san);
    ax_assume(ext != NULL, "subject_alt_name");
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

static void free_pem_pair(test_pem_pair* p) {
  free(p->cert_pem);
  free(p->key_pem);
  X509_free(p->x509);
  EVP_PKEY_free(p->pkey);
  memset(p, 0, sizeof(*p));
}

/* ── 1. Egress policy, SSRF/DNS-rebinding, header/version & sandbox ────── */

typedef struct ssrf_probe_server {
  int listen_fd;
  bool accepted;
} ssrf_probe_server;

static void* ssrf_probe_thread(void* arg) {
  ssrf_probe_server* s = arg;
  struct pollfd pfd = {.fd = s->listen_fd, .events = POLLIN};
  if (poll(&pfd, 1, 200) > 0 && (pfd.revents & POLLIN) != 0) {
    int c = accept(s->listen_fd, NULL, NULL);
    if (c >= 0) {
      s->accepted = true;
      close(c);
    }
  }
  return NULL;
}

TEST(phase3, egress_policy_ssrf_dns_rebinding_validation_and_sandbox) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* Listener on 127.0.0.1:port to prove SSRF blocks BEFORE connect(). */
  uint16_t port = 0;
  int lfd = make_listen_tcp(&port);
  ssrf_probe_server probe = {.listen_fd = lfd, .accepted = false};
  pthread_t pth;
  ASSERT_EQ(pthread_create(&pth, NULL, ssrf_probe_thread, &probe), 0);

  /* Policy A: allows host "localhost" on `port`, but allow_loopback=false and
   * allow_private_ips=false! Passes pre-DNS host check, resolves localhost ->
   * 127.0.0.1 / ::1, MUST fail %permission-denied before connect (A15). */
  er_egress_rule host_rule = {
      .schemes = ER_SCHEME_HTTP,
      .host = "localhost",
      .is_ip_rule = false,
      .port_min = port,
      .port_max = port,
  };
  er_egress_policy no_loopback_pol = {
      .rules = &host_rule,
      .rule_count = 1,
      .allow_loopback = false,
      .allow_private_ips = false,
  };
  pl_vpush(t, er_net_egress_authority(sys, t, &no_loopback_pol)); /* 0: auth */
  pl_vpush(t, mk_url_dns(t, "http", "localhost", true, port, "/ssrf")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                    /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(3000000000)));
  /* 3 */

  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));

  pthread_join(pth, NULL);
  close(lfd);
  ASSERT(!probe.accepted); /* SSRF guard fired BEFORE connect()! */

  /* Unauthorized host / wrong scheme / wrong port -> %permission-denied. */
  t->vsp = 1;
  pl_vpush(t, mk_url_dns(t, "http", "evil.example", true, port, "/")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                   /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0));               /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));

  /* Wrong scheme (https not permitted by host_rule). */
  t->vsp = 1;
  pl_vpush(t, mk_url_dns(t, "https", "localhost", true, port, "/")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                 /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0));             /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));

  /* Cloud metadata IP 169.254.169.254 denied even with wildcard IP rule when
   * allow_private_ips = false (A15). */
  er_egress_rule any_ip = {
      .schemes = ER_SCHEME_HTTP,
      .is_ip_rule = true,
      .prefix = {.addr = {.family = ER_IP_V4, .bytes = {0, 0, 0, 0}},
                 .prefix_len = 0},
      .port_min = 1,
      .port_max = 65535,
  };
  er_egress_policy pub_only = {
      .rules = &any_ip,
      .rule_count = 1,
      .allow_loopback = false,
      .allow_private_ips = false,
  };
  t->vsp = 0;
  pl_vpush(t, er_net_egress_authority(sys, t, &pub_only)); /* 0 */
  pl_vpush(t,
           mk_url_ipv4(t, "http", 169, 254, 169, 254, 80, "/latest")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                   /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0));               /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "permission-denied"));

  /* H2-only version -> %unsupported. */
  t->vsp = 3;
  pl_vpush(t, mk_client_opts(t, "h2", -1, -1, -1, 0)); /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "unsupported"));

  /* Forbidden request header ("Host") -> %invalid-argument. */
  t->vsp = 2;
  pl_vpush(t, mk_hdrs1(t, "Host", "spoof.example"));     /* 2 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, 2, -1));      /* 3 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0)); /* 4 */
  ASSERT_EQ(drive_open(sys, a, 0, 3, 4), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

  /* Header CRLF injection -> %invalid-argument. */
  t->vsp = 2;
  pl_vpush(t, mk_hdrs1(t, "x-test", "ok\r\nEvil: 1"));   /* 2 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, 2, -1));      /* 3 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0)); /* 4 */
  ASSERT_EQ(drive_open(sys, a, 0, 3, 4), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

  /* URL fragment in path-query -> %invalid-argument. */
  t->vsp = 1;
  pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, 80, "/a#frag")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0));            /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "invalid-argument"));

  /* Revoked egress authority -> %revoked. */
  ASSERT(er_resource_revoke(sys, t->vstack[0]));
  t->vsp = 1;
  pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, 80, "/ok")); /* 1 */
  pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));            /* 2 */
  pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, 0));        /* 3 */
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "revoked"));

  /* Sandbox rplan_no_resources -> %unsupported (A29). */
  t->rplan_no_resources = true;
  ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
  ASSERT(res_is_err(pl_thread_result(t), "unsupported"));
  t->rplan_no_resources = false;

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 2. HTTP/1.1 semantics: 1xx, 404/302, duplicate headers, chunked, HEAD ─ */

typedef struct scripted_server {
  int listen_fd;
  int count;
  const char* const* responses;
  char captured[4][1024];
} scripted_server;

static void* scripted_server_thread(void* arg) {
  scripted_server* s = arg;
  for (int i = 0; i < s->count; i++) {
    int c = accept(s->listen_fd, NULL, NULL);
    if (c < 0)
      break;
    read_until_hdr_end(c, s->captured[i], sizeof(s->captured[i]));
    (void)write_all_fd(c, s->responses[i], strlen(s->responses[i]));
    shutdown(c, SHUT_WR);
    close(c);
  }
  return NULL;
}

TEST(phase3, http1_1xx_404_302_duplicates_chunked_and_bodyless) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  uint16_t port = 0;
  int lfd = make_listen_tcp(&port);

  const char* responses[4] = {
      /* 0: 100 + 103 + 200 with duplicate Set-Cookie, Connection hop header,
       * and chunked response body */
      "HTTP/1.1 100 Continue\r\n\r\n"
      "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
      "HTTP/1.1 200 OK\r\n"
      "Set-Cookie: a=1\r\n"
      "X-Hop: should-be-stripped\r\n"
      "Connection: x-hop, close\r\n"
      "Set-Cookie: b=2\r\n"
      "Transfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n"
      "6;ext=1\r\n world\r\n"
      "0\r\nX-Trailer: ignored\r\n\r\n",
      /* 1: 404 Not Found as normal response data (A13) */
      "HTTP/1.1 404 Not Found\r\nContent-Length: 7\r\n\r\nmissing",
      /* 2: 302 Found NOT auto-followed (A15) */
      "HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\nContent-Length: 0\r\n\r\n",
      /* 3: HEAD response with Content-Length: 42, no body */
      "HTTP/1.1 200 OK\r\nContent-Length: 42\r\nX-Meta: yes\r\n\r\n",
  };
  scripted_server srv = {.listen_fd = lfd, .count = 4, .responses = responses};
  pthread_t sth;
  ASSERT_EQ(pthread_create(&sth, NULL, scripted_server_thread, &srv), 0);

  er_egress_rule rule = {
      .schemes = ER_SCHEME_HTTP,
      .host = "localhost",
      .is_ip_rule = false,
      .port_min = port,
      .port_max = port,
  };
  er_egress_policy pol = {
      .rules = &rule, .rule_count = 1, .allow_loopback = true};
  pl_vpush(t, er_net_egress_authority(sys, t, &pol)); /* 0: auth */

  /* Request 0: 1xx consumed, duplicate set-cookie preserved, chunked decoded */
  {
    pl_vpush(t, mk_url_dns(t, "http", "localhost", true, port, "/items?x=1"));
    /* 1 */
    pl_vpush(t, mk_hdrs1(t, "X-Client", "shrine"));   /* 2 */
    pl_vpush(t, mk_outbound_req(t, "GET", 1, 2, -1)); /* 3 */
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    /* 4 */
    ASSERT_EQ(drive_open(sys, a, 0, 3, 4), ER_DRIVE_DONE);
    pl_val open_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &open_v));
    pl_cell* op = pl_as(PL_TAG_APP, open_v);
    ASSERT_NOT_NULL(op);
    ASSERT_EQ(pl_app_n(op), 2);
    ASSERT_EQ(pl_app_args(op)[1], 0); /* GET %none -> tx = none */
    t->vsp = 1;
    pl_vpush(t, pl_app_args(op)[0]); /* 1: outgoing */

    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val resp_v = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &resp_v));
    pl_cell* rp = pl_as(PL_TAG_APP, resp_v);
    ASSERT_NOT_NULL(rp);
    ASSERT_EQ(pl_app_n(rp), 4);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);

    /* Headers: exactly the 2 set-cookie headers in order (x-hop, connection,
     * transfer-encoding stripped). */
    pl_cell* hdrs = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[1]));
    ASSERT_NOT_NULL(hdrs);
    ASSERT_EQ(pl_app_n(hdrs), 2);
    pl_cell* h0 = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(hdrs)[0]));
    pl_cell* h1 = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(hdrs)[1]));
    ASSERT(er_net_nat_eq_cstr(pl_app_args(h0)[0], "set-cookie"));
    ASSERT(bar_eq_cstr(pl_app_args(h0)[1], "a=1"));
    ASSERT(er_net_nat_eq_cstr(pl_app_args(h1)[0], "set-cookie"));
    ASSERT(bar_eq_cstr(pl_app_args(h1)[1], "b=2"));

    /* recv-body: length=none (chunked), rx=some(stream) */
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    ASSERT_EQ(pl_app_args(rb)[0], 0);
    pl_val rx_h = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rx_h));
    pl_vpush(t, rx_h); /* 2: resp_rx */

    /* Repeat NetHttpAwait after delivery -> %closed */
    ASSERT_EQ(drive_await(sys, a, 1, 0), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "closed"));

    uint8_t body[64];
    size_t blen = 0;
    ASSERT_EQ(drive_read_all(sys, a, 2, body, sizeof(body), &blen, 4, NULL),
              ER_DRIVE_DONE);
    ASSERT_EQ(blen, 11);
    ASSERT_EQ(memcmp(body, "hello world", 11), 0);

    /* Repeatable EOF (A16). */
    pl_val rargs[3] = {t->vstack[2], 64, 0};
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamRead", 3, rargs)),
              ER_DRIVE_DONE);
    ASSERT(read_ok_eof(pl_thread_result(t)));
    t->vsp = 1;
  }

  /* Request 1: 404 Not Found is normal response data (A13). */
  {
    pl_vpush(t, mk_url_dns(t, "http", "localhost", true, port, "/404")); /* 1 */
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));                   /* 2 */
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 1 */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 404);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val cl = 0, rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[0], &cl));
    ASSERT_EQ(pl_nat_u64_clamp(cl), 7);
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 2 */
    uint8_t body[32];
    size_t blen = 0;
    ASSERT_EQ(drive_read_all(sys, a, 2, body, sizeof(body), &blen, 64, NULL),
              ER_DRIVE_DONE);
    ASSERT_EQ(blen, 7);
    ASSERT_EQ(memcmp(body, "missing", 7), 0);
    t->vsp = 1;
  }

  /* Request 2: 302 Found NOT auto-followed (A15). */
  {
    pl_vpush(t, mk_url_dns(t, "http", "localhost", true, port, "/redir"));
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]);
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 302);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val cl = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[0], &cl));
    ASSERT_EQ(pl_nat_u64_clamp(cl), 0);
    ASSERT_EQ(pl_app_args(rb)[1], 0); /* CL == 0 -> rx = none */
    t->vsp = 1;
  }

  /* Request 3: HEAD preserves Content-Length metadata, rx = none. */
  {
    pl_vpush(t, mk_url_dns(t, "http", "localhost", true, port, "/head"));
    pl_vpush(t, mk_outbound_req(t, "HEAD", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]);
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val cl = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[0], &cl));
    ASSERT_EQ(pl_nat_u64_clamp(cl), 42);
    ASSERT_EQ(pl_app_args(rb)[1], 0);
    t->vsp = 1;
  }

  pthread_join(sth, NULL);
  close(lfd);
  ASSERT(strstr(srv.captured[0], "GET /items?x=1 HTTP/1.1\r\n") != NULL);
  ASSERT(strstr(srv.captured[0], "x-client: shrine\r\n") != NULL);

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 3. Full-duplex streaming upload, early 413, & backpressure (A12) ──── */

typedef struct early_413_server {
  int listen_fd;
  bool saw_first_chunk;
} early_413_server;

static void* early_413_server_thread(void* arg) {
  early_413_server* s = arg;
  int c = accept(s->listen_fd, NULL, NULL);
  if (c < 0)
    return NULL;
  char buf[2048];
  size_t len = 0;
  while (len + 1 < sizeof(buf)) {
    ssize_t n = recv(c, buf + len, sizeof(buf) - 1 - len, 0);
    if (n <= 0)
      break;
    len += (size_t)n;
    buf[len] = '\0';
    if (strstr(buf, "first-chunk") != NULL) {
      s->saw_first_chunk = true;
      break;
    }
  }
  const char* resp = "HTTP/1.1 413 Payload Too Large\r\n"
                     "Content-Length: 16\r\n"
                     "Connection: close\r\n\r\n"
                     "payload rejected";
  (void)write_all_fd(c, resp, strlen(resp));
  shutdown(c, SHUT_WR);
  usleep(100000);
  close(c);
  return NULL;
}

typedef struct echo_chunked_server {
  int listen_fd;
  size_t expected_len;
  uint8_t* expected_body;
  bool matched;
} echo_chunked_server;

static void* echo_chunked_server_thread(void* arg) {
  echo_chunked_server* s = arg;
  int c = accept(s->listen_fd, NULL, NULL);
  if (c < 0)
    return NULL;
  /* Read request headers + fixed Content-Length body. */
  size_t cap = s->expected_len + 4096;
  uint8_t* buf = malloc(cap);
  ax_assume(buf != NULL, "oom");
  size_t len = 0;
  uint8_t* body_start = NULL;
  while (len < cap) {
    ssize_t n = recv(c, buf + len, cap - len, 0);
    if (n <= 0)
      break;
    len += (size_t)n;
    if (body_start == NULL && len >= 4) {
      for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
            buf[i + 3] == '\n') {
          body_start = buf + i + 4;
          break;
        }
      }
    }
    if (body_start != NULL &&
        (size_t)(buf + len - body_start) >= s->expected_len)
      break;
  }
  if (body_start != NULL &&
      (size_t)(buf + len - body_start) == s->expected_len &&
      memcmp(body_start, s->expected_body, s->expected_len) == 0)
    s->matched = true;

  /* Echo payload back in 4 KiB HTTP/1.1 chunks. */
  const char* rh =
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: "
      "close\r\n\r\n";
  (void)write_all_fd(c, rh, strlen(rh));
  size_t off = 0;
  while (off < s->expected_len) {
    size_t n = s->expected_len - off;
    if (n > 4096)
      n = 4096;
    char ch[32];
    int clen = snprintf(ch, sizeof(ch), "%zx\r\n", n);
    (void)write_all_fd(c, ch, (size_t)clen);
    (void)write_all_fd(c, s->expected_body + off, n);
    (void)write_all_fd(c, "\r\n", 2);
    off += n;
  }
  (void)write_all_fd(c, "0\r\n\r\n", 5);
  shutdown(c, SHUT_WR);
  close(c);
  free(buf);
  return NULL;
}

TEST(phase3, streaming_upload_early_413_and_bounded_backpressure) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* Part A (A12): Streamed POST receives early 413 response while upload
   * write-stream is still open (never finished)! */
  {
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);
    early_413_server srv = {.listen_fd = lfd, .saw_first_chunk = false};
    pthread_t sth;
    ASSERT_EQ(pthread_create(&sth, NULL, early_413_server_thread, &srv), 0);

    er_egress_rule rule = {
        .schemes = ER_SCHEME_HTTP,
        .is_ip_rule = true,
        .prefix = {.addr = {.family = ER_IP_V4, .bytes = {127, 0, 0, 1}},
                   .prefix_len = 32},
        .port_min = port,
        .port_max = port,
    };
    er_egress_policy pol = {
        .rules = &rule, .rule_count = 1, .allow_loopback = true};
    pl_vpush(t, er_net_egress_authority(sys, t, &pol));                 /* 0 */
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/upload")); /* 1 */
    pl_vpush(t, mk_str(t, "streamed"));                                 /* 2 */
    pl_vpush(t, mk_outbound_req(t, "POST", 1, -1, 2));                  /* 3 */
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    /* 4 */

    ASSERT_EQ(drive_open(sys, a, 0, 3, 4), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    pl_cell* op = pl_as(PL_TAG_APP, ov);
    pl_val tx_h = 0;
    ASSERT(opt_is_some(pl_app_args(op)[1], &tx_h));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(op)[0]); /* 1: outgoing */
    pl_vpush(t, tx_h);               /* 2: req_tx */

    /* Write first chunk WITHOUT calling NetStreamFinish! */
    pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"first-chunk", 11)); /* 3 */
    pl_val wargs[3] = {t->vstack[2], t->vstack[3], 0};
    pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
    t->vsp = 3;
    ASSERT_EQ(drive_code(sys, a, wexpr), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    /* Await early 413 response while req_tx is still open (A12)! */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 413);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 3: resp_rx */

    uint8_t body[64];
    size_t blen = 0;
    ASSERT_EQ(drive_read_all(sys, a, 3, body, sizeof(body), &blen, 64, NULL),
              ER_DRIVE_DONE);
    ASSERT_EQ(blen, 16);
    ASSERT_EQ(memcmp(body, "payload rejected", 16), 0);

    /* Abort the unfinished request write-stream cleanly. */
    pl_vpush(t, mk_str(t, "outgoing")); /* 4 */
    pl_val ab[1] = {mk_row2(t, t->vstack[4], t->vstack[1])};
    t->vsp = 4;
    ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetHttpAbort", 1, ab)),
              ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    pthread_join(sth, NULL);
    close(lfd);
    ASSERT(srv.saw_first_chunk);
    t->vsp = 0;
  }

  /* Part B: 64 KiB fixed POST + 64 KiB chunked response with small 8 KiB
   * stream buffers verifying exact byte fidelity and bounded RX buffering. */
  {
    const size_t total = 64 * 1024;
    uint8_t* payload = malloc(total);
    uint8_t* echoed = malloc(total);
    ax_assume(payload != NULL && echoed != NULL, "oom");
    for (size_t i = 0; i < total; i++)
      payload[i] = (uint8_t)((i * 29u + 13u) & 0xffu);

    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);
    echo_chunked_server srv = {.listen_fd = lfd,
                               .expected_len = total,
                               .expected_body = payload,
                               .matched = false};
    pthread_t sth;
    ASSERT_EQ(pthread_create(&sth, NULL, echo_chunked_server_thread, &srv), 0);

    er_egress_rule rule = {
        .schemes = ER_SCHEME_HTTP,
        .is_ip_rule = true,
        .prefix = {.addr = {.family = ER_IP_V4, .bytes = {127, 0, 0, 1}},
                   .prefix_len = 32},
        .port_min = port,
        .port_max = port,
    };
    er_egress_policy pol = {
        .rules = &rule, .rule_count = 1, .allow_loopback = true};
    pl_vpush(t, er_net_egress_authority(sys, t, &pol));               /* 0 */
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/echo")); /* 1 */
    pl_vpush(t, mk_send_fixed(t, total));                             /* 2 */
    pl_vpush(t, mk_outbound_req(t, "POST", 1, -1, 2));                /* 3 */
    pl_vpush(t, mk_client_limits(t, 8192, 32, 8192, 8192, UINT64_C(5000000000),
                                 UINT64_C(5000000000)));
    /* 4 */
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, 4, UINT64_C(5000000000)));
    /* 5 */

    ASSERT_EQ(drive_open(sys, a, 0, 3, 5), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    pl_cell* op = pl_as(PL_TAG_APP, ov);
    pl_val tx_h = 0;
    ASSERT(opt_is_some(pl_app_args(op)[1], &tx_h));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(op)[0]); /* 1: outgoing */
    pl_vpush(t, tx_h);               /* 2: req_tx */

    size_t sent = 0;
    while (sent < total) {
      size_t n = total - sent;
      if (n > 4096)
        n = 4096;
      pl_vpush(t, er_net_mk_bar(t, payload + sent, n)); /* 3 */
      pl_vpush(t,
               mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(5000000000)));
      /* 4 */
      pl_val wargs[3] = {t->vstack[2], t->vstack[3], t->vstack[4]};
      pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
      t->vsp = 3;
      ASSERT_EQ(drive_code(sys, a, wexpr), ER_DRIVE_DONE);
      pl_val wv = 0;
      ASSERT(res_is_ok(pl_thread_result(t), &wv));
      uint64_t wrote = pl_nat_u64_clamp(wv);
      ASSERT(wrote > 0 && wrote <= n);
      sent += (size_t)wrote;
    }

    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(5000000000)));
    pl_val fargs[2] = {t->vstack[2], t->vstack[3]};
    pl_val fexpr = code_effect83(t, "NetStreamFinish", 2, fargs);
    t->vsp = 3;
    ASSERT_EQ(drive_code(sys, a, fexpr), ER_DRIVE_DONE);
    ASSERT(res_is_ok(pl_thread_result(t), NULL));

    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 3: resp_rx */

    size_t got = 0;
    size_t peak = 0;
    ASSERT_EQ(drive_read_all(sys, a, 3, echoed, total, &got, 2048, &peak),
              ER_DRIVE_DONE);
    ASSERT_EQ(got, total);
    ASSERT_EQ(memcmp(echoed, payload, total), 0);
    ASSERT(peak <= 16384); /* bounded well below 64 KiB */

    pthread_join(sth, NULL);
    close(lfd);
    ASSERT(srv.matched);
    free(payload);
    free(echoed);
    t->vsp = 0;
  }

  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 4. Verified client TLS & mTLS (A14) ───────────────────────────────── */

typedef struct tls_test_server {
  int listen_fd;
  const test_pem_pair* srv_cert;
  const test_pem_pair* ca_cert; /* non-NULL => require mTLS */
  int accept_count;
  int succeeded;
} tls_test_server;

static int test_alpn_select_cb(SSL* ssl, const unsigned char** out,
                               unsigned char* outlen, const unsigned char* in,
                               unsigned int inlen, void* arg) {
  AX_UNUSED(ssl);
  AX_UNUSED(arg);
  static const unsigned char h1[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
  unsigned char* sel = NULL;
  unsigned char slen = 0;
  if (SSL_select_next_proto(&sel, &slen, h1, sizeof(h1), in, inlen) ==
      OPENSSL_NPN_NEGOTIATED) {
    *out = sel;
    *outlen = slen;
    return SSL_TLSEXT_ERR_OK;
  }
  return SSL_TLSEXT_ERR_NOACK;
}

static void* tls_test_server_thread(void* arg) {
  tls_test_server* s = arg;
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  ax_assume(ctx != NULL, "SSL_CTX_new");
  SSL_CTX_set_alpn_select_cb(ctx, test_alpn_select_cb, NULL);
  ax_assume(SSL_CTX_use_certificate(ctx, s->srv_cert->x509) == 1, "use_cert");
  ax_assume(SSL_CTX_use_PrivateKey(ctx, s->srv_cert->pkey) == 1, "use_key");
  if (s->ca_cert != NULL) {
    X509_STORE* store = SSL_CTX_get_cert_store(ctx);
    ax_assume(X509_STORE_add_cert(store, s->ca_cert->x509) == 1, "add_ca");
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                       NULL);
  }

  for (int i = 0; i < s->accept_count; i++) {
    int c = accept(s->listen_fd, NULL, NULL);
    if (c < 0)
      break;
    SSL* ssl = SSL_new(ctx);
    SSL_set_fd(ssl, c);
    if (SSL_accept(ssl) == 1) {
      char buf[1024];
      int n = SSL_read(ssl, buf, sizeof(buf) - 1);
      if (n > 0) {
        s->succeeded++;
        const char* resp =
            "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\n"
            "tls-ok";
        (void)SSL_write(ssl, resp, (int)strlen(resp));
      }
      SSL_shutdown(ssl);
    }
    ERR_clear_error();
    SSL_free(ssl);
    close(c);
  }
  SSL_CTX_free(ctx);
  return NULL;
}

TEST(phase3, verified_client_tls_and_mtls) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  test_pem_pair ca = gen_cert_san("Test CA", NULL, true, NULL, NULL, 1);
  test_pem_pair srv_good = gen_cert_san(
      "localhost", "DNS:localhost,IP:127.0.0.1", false, ca.x509, ca.pkey, 2);
  test_pem_pair srv_wrong_host = gen_cert_san(
      "wrong.example", "DNS:wrong.example", false, ca.x509, ca.pkey, 3);
  test_pem_pair srv_rogue = gen_cert_san(
      "localhost", "DNS:localhost,IP:127.0.0.1", false, NULL, NULL, 4);
  test_pem_pair cli_good =
      gen_cert_san("client.shrine", NULL, false, ca.x509, ca.pkey, 5);

  pl_vpush(t, er_net_tls_trust_store(sys, t, ca.cert_pem, ca.cert_len)); /* 0 */
  er_tls_credential_spec cspec = {
      .cert_pem = cli_good.cert_pem,
      .cert_pem_len = cli_good.cert_len,
      .key_pem = cli_good.key_pem,
      .key_pem_len = cli_good.key_len,
  };
  pl_vpush(t, er_net_tls_credential(sys, t, &cspec)); /* 1 */

  /* Case 1 & 2: mTLS server with valid cert (DNS:localhost, IP:127.0.0.1):
   * - Valid CA + client cert -> 200 OK + verified peer-info.tls!
   * - Valid CA WITHOUT client cert -> %tls failure (mTLS rejected)! */
  {
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);
    tls_test_server srv = {.listen_fd = lfd,
                           .srv_cert = &srv_good,
                           .ca_cert = &ca,
                           .accept_count = 2,
                           .succeeded = 0};
    pthread_t sth;
    ASSERT_EQ(pthread_create(&sth, NULL, tls_test_server_thread, &srv), 0);

    er_egress_rule rule = {
        .schemes = ER_SCHEME_HTTPS,
        .host = "localhost",
        .is_ip_rule = false,
        .port_min = port,
        .port_max = port,
    };
    er_egress_policy pol = {
        .rules = &rule, .rule_count = 1, .allow_loopback = true};
    pl_vpush(t, er_net_egress_authority(sys, t, &pol)); /* 2: auth */
    pl_vpush(t,
             mk_url_dns(t, "https", "localhost", true, port, "/mtls")); /* 3 */
    pl_vpush(t, mk_outbound_req(t, "GET", 3, -1, -1));                  /* 4 */
    pl_vpush(t, mk_client_opts(t, "h1_1", 0, 1, -1, UINT64_C(5000000000)));
    /* 5 */

    ASSERT_EQ(drive_open(sys, a, 2, 4, 5), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 6: outgoing */

    ASSERT_EQ(drive_await(sys, a, 6, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);

    /* Verify peer-info.tls: sni=some("localhost"), alpn=some("http/1.1"),
     * cert_fp=some(srv_good.sha256_fp), verified=true. */
    pl_cell* peer = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[3]));
    ASSERT_NOT_NULL(peer);
    ASSERT(er_net_nat_eq_cstr(pl_app_args(peer)[0], "h1_1"));
    pl_val tls_v = 0;
    ASSERT(opt_is_some(pl_app_args(peer)[2], &tls_v));
    pl_cell* tp = pl_as(PL_TAG_APP, tls_v);
    ASSERT_NOT_NULL(tp);
    pl_val sni_v = 0, alpn_v = 0, fp_v = 0;
    ASSERT(opt_is_some(pl_app_args(tp)[0], &sni_v));
    ASSERT(er_net_nat_eq_cstr(sni_v, "localhost"));
    ASSERT(opt_is_some(pl_app_args(tp)[1], &alpn_v));
    ASSERT(bar_eq_cstr(alpn_v, "http/1.1"));
    ASSERT(opt_is_some(pl_app_args(tp)[2], &fp_v));
    ASSERT(bar_eq_bytes(fp_v, srv_good.sha256_fp, 32));
    ASSERT_EQ(pl_app_args(tp)[3], 1); /* verified = true */

    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 7 */
    uint8_t body[32];
    size_t blen = 0;
    ASSERT_EQ(drive_read_all(sys, a, 7, body, sizeof(body), &blen, 64, NULL),
              ER_DRIVE_DONE);
    ASSERT_EQ(blen, 6);
    ASSERT_EQ(memcmp(body, "tls-ok", 6), 0);

    /* Case 2: No client cert against mTLS server -> fails (TLS/reset). */
    t->vsp = 5;
    pl_vpush(t, mk_client_opts(t, "h1_1", 0, -1, -1, UINT64_C(5000000000)));
    /* 5: no client cert */
    ASSERT_EQ(drive_open(sys, a, 2, 4, 5), ER_DRIVE_DONE);
    /* Under TLS 1.3 the server may send the certificate_required alert right
     * after the handshake finishes (so open succeeds and await fails), OR
     * during handshake (so open fails %tls). Either way, no HTTP response is
     * ever returned and srv.succeeded stays 1! */
    pl_val ov2 = 0;
    if (res_is_ok(pl_thread_result(t), &ov2)) {
      pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov2))[0]); /* 6 */
      ASSERT_EQ(drive_await(sys, a, 6, UINT64_C(5000000000)), ER_DRIVE_DONE);
      ASSERT(!res_is_ok(pl_thread_result(t), NULL));
    } else {
      ASSERT(res_is_err(pl_thread_result(t), "tls"));
    }

    pthread_join(sth, NULL);
    close(lfd);
    ASSERT_EQ(srv.succeeded, 1);
    t->vsp = 2;
  }

  /* Case 3: Untrusted rogue self-signed server cert -> %tls (A14). */
  {
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);
    tls_test_server srv = {.listen_fd = lfd,
                           .srv_cert = &srv_rogue,
                           .ca_cert = NULL,
                           .accept_count = 1};
    pthread_t sth;
    ASSERT_EQ(pthread_create(&sth, NULL, tls_test_server_thread, &srv), 0);

    er_egress_rule rule = {
        .schemes = ER_SCHEME_HTTPS,
        .host = "localhost",
        .is_ip_rule = false,
        .port_min = port,
        .port_max = port,
    };
    er_egress_policy pol = {
        .rules = &rule, .rule_count = 1, .allow_loopback = true};
    pl_vpush(t, er_net_egress_authority(sys, t, &pol)); /* 2 */
    pl_vpush(t,
             mk_url_dns(t, "https", "localhost", true, port, "/rogue")); /* 3 */
    pl_vpush(t, mk_outbound_req(t, "GET", 3, -1, -1));                   /* 4 */
    pl_vpush(t, mk_client_opts(t, "h1_1", 0, -1, -1, UINT64_C(5000000000)));
    /* 5 */

    ASSERT_EQ(drive_open(sys, a, 2, 4, 5), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "tls"));

    pthread_join(sth, NULL);
    close(lfd);
    ASSERT_EQ(srv.succeeded, 0);
    t->vsp = 2;
  }

  /* Case 4: Valid CA-signed server cert with wrong SAN hostname -> %tls (A14).
   */
  {
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);
    tls_test_server srv = {.listen_fd = lfd,
                           .srv_cert = &srv_wrong_host,
                           .ca_cert = NULL,
                           .accept_count = 1};
    pthread_t sth;
    ASSERT_EQ(pthread_create(&sth, NULL, tls_test_server_thread, &srv), 0);

    er_egress_rule rule = {
        .schemes = ER_SCHEME_HTTPS,
        .host = "localhost",
        .is_ip_rule = false,
        .port_min = port,
        .port_max = port,
    };
    er_egress_policy pol = {
        .rules = &rule, .rule_count = 1, .allow_loopback = true};
    pl_vpush(t, er_net_egress_authority(sys, t, &pol)); /* 2 */
    pl_vpush(t,
             mk_url_dns(t, "https", "localhost", true, port, "/badcn")); /* 3 */
    pl_vpush(t, mk_outbound_req(t, "GET", 3, -1, -1));                   /* 4 */
    pl_vpush(t, mk_client_opts(t, "h1_1", 0, -1, -1, UINT64_C(5000000000)));
    /* 5 */

    ASSERT_EQ(drive_open(sys, a, 2, 4, 5), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "tls"));

    pthread_join(sth, NULL);
    close(lfd);
    ASSERT_EQ(srv.succeeded, 0);
    t->vsp = 2;
  }

  free_pem_pair(&ca);
  free_pem_pair(&srv_good);
  free_pem_pair(&srv_wrong_host);
  free_pem_pair(&srv_rogue);
  free_pem_pair(&cli_good);

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 5. Truncation, peer-reset, await timeout-retry, CloseHandle & exit ── */

typedef struct fault_server {
  int listen_fd;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  bool allow_rst;
  bool allow_slow_reply;
} fault_server;

static void fault_server_wait_flag(fault_server* s, const bool* flag) {
  pthread_mutex_lock(&s->mu);
  while (!*flag)
    pthread_cond_wait(&s->cv, &s->mu);
  pthread_mutex_unlock(&s->mu);
}

static void fault_server_signal_flag(fault_server* s, bool* flag) {
  pthread_mutex_lock(&s->mu);
  *flag = true;
  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);
}

static void* fault_server_thread(void* arg) {
  fault_server* s = arg;
  char req[1024];

  /* 0: Truncated fixed Content-Length (promises 50, sends 10, clean FIN) */
  int c0 = accept(s->listen_fd, NULL, NULL);
  if (c0 >= 0) {
    read_until_hdr_end(c0, req, sizeof(req));
    const char* r = "HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\n0123456789";
    (void)write_all_fd(c0, r, strlen(r));
    shutdown(c0, SHUT_WR);
    close(c0);
  }

  /* 1: Truncated chunked body (clean FIN mid-chunk) */
  int c1 = accept(s->listen_fd, NULL, NULL);
  if (c1 >= 0) {
    read_until_hdr_end(c1, req, sizeof(req));
    const char* r = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                    "a\r\nhello";
    (void)write_all_fd(c1, r, strlen(r));
    shutdown(c1, SHUT_WR);
    close(c1);
  }

  /* 2: Abrupt TCP RST (SO_LINGER {1, 0}) after client receives headers */
  int c2 = accept(s->listen_fd, NULL, NULL);
  if (c2 >= 0) {
    read_until_hdr_end(c2, req, sizeof(req));
    const char* r = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n";
    (void)write_all_fd(c2, r, strlen(r));
    fault_server_wait_flag(s, &s->allow_rst);
    struct linger lg = {.l_onoff = 1, .l_linger = 0};
    (void)setsockopt(c2, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(c2);
  }

  /* 3: Slow response for NetHttpAwait timeout-then-retry + CloseHandle(out) */
  int c3 = accept(s->listen_fd, NULL, NULL);
  if (c3 >= 0) {
    read_until_hdr_end(c3, req, sizeof(req));
    fault_server_wait_flag(s, &s->allow_slow_reply);
    const char* r = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nstill-good";
    (void)write_all_fd(c3, r, strlen(r));
    shutdown(c3, SHUT_WR);
    close(c3);
  }

  /* 4: Hung connection for spawned actor exit cleanup (A19) */
  int c4 = accept(s->listen_fd, NULL, NULL);
  if (c4 >= 0) {
    read_until_hdr_end(c4, req, sizeof(req));
    /* Wait until client closes socket on actor exit. */
    char tmp[16];
    (void)recv(c4, tmp, sizeof(tmp), 0);
    close(c4);
  }
  return NULL;
}

TEST(phase3, truncation_peer_reset_await_retry_close_handle_and_actor_exit) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  uint16_t port = 0;
  int lfd = make_listen_tcp(&port);
  fault_server srv = {.listen_fd = lfd};
  pthread_mutex_init(&srv.mu, NULL);
  pthread_cond_init(&srv.cv, NULL);
  pthread_t sth;
  ASSERT_EQ(pthread_create(&sth, NULL, fault_server_thread, &srv), 0);

  er_egress_rule rule = {
      .schemes = ER_SCHEME_HTTP,
      .is_ip_rule = true,
      .prefix = {.addr = {.family = ER_IP_V4, .bytes = {127, 0, 0, 1}},
                 .prefix_len = 32},
      .port_min = port,
      .port_max = port,
  };
  er_egress_policy pol = {
      .rules = &rule, .rule_count = 1, .allow_loopback = true};
  pl_vpush(t, er_net_egress_authority(sys, t, &pol)); /* 0: auth */

  /* 0: Fixed-length premature EOF -> read 10 bytes then %truncated (A16). */
  {
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/trunc-fixed"));
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 1 */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rb =
        pl_as(PL_TAG_APP, pl_resolve(pl_app_args(pl_as(PL_TAG_APP, rv))[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 2: resp_rx */

    uint8_t got[32];
    size_t total = 0;
    bool saw_trunc = false;
    for (int i = 0; i < 8; i++) {
      pl_vpush(t,
               mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
      pl_val rargs[3] = {t->vstack[2], 64, t->vstack[3]};
      pl_val expr = code_effect83(t, "NetStreamRead", 3, rargs);
      t->vsp = 3;
      ASSERT_EQ(drive_code(sys, a, expr), ER_DRIVE_DONE);
      pl_val res = pl_thread_result(t);
      if (res_is_err(res, "truncated")) {
        saw_trunc = true;
        break;
      }
      size_t n = 0;
      ASSERT(read_ok_bytes(res, got + total, sizeof(got) - total, &n));
      total += n;
    }
    ASSERT(saw_trunc);
    ASSERT_EQ(total, 10);
    ASSERT_EQ(memcmp(got, "0123456789", 10), 0);
    t->vsp = 1;
  }

  /* 1: Chunked premature EOF -> %truncated (A16). */
  {
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/trunc-chunk"));
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 1 */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rb =
        pl_as(PL_TAG_APP, pl_resolve(pl_app_args(pl_as(PL_TAG_APP, rv))[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 2 */

    bool saw_trunc = false;
    for (int i = 0; i < 8; i++) {
      pl_vpush(t,
               mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
      pl_val rargs[3] = {t->vstack[2], 64, t->vstack[3]};
      pl_val expr = code_effect83(t, "NetStreamRead", 3, rargs);
      t->vsp = 3;
      ASSERT_EQ(drive_code(sys, a, expr), ER_DRIVE_DONE);
      pl_val res = pl_thread_result(t);
      if (res_is_err(res, "truncated")) {
        saw_trunc = true;
        break;
      }
      uint8_t tmp[64];
      size_t n = 0;
      ASSERT(read_ok_bytes(res, tmp, sizeof(tmp), &n));
    }
    ASSERT(saw_trunc);
    t->vsp = 1;
  }

  /* 2: Abrupt TCP RST -> %peer-reset (A16). */
  {
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/rst"));
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 1 */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rb =
        pl_as(PL_TAG_APP, pl_resolve(pl_app_args(pl_as(PL_TAG_APP, rv))[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 2 */

    /* Now that headers are parsed & delivered, trigger abrupt RST. */
    fault_server_signal_flag(&srv, &srv.allow_rst);

    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
    pl_val rargs[3] = {t->vstack[2], 64, t->vstack[3]};
    pl_val expr = code_effect83(t, "NetStreamRead", 3, rargs);
    t->vsp = 3;
    ASSERT_EQ(drive_code(sys, a, expr), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "peer-reset"));
    t->vsp = 1;
  }

  /* 3: NetHttpAwait precommit timeout returns %deadline WITHOUT aborting
   * exchange, retry succeeds, AND CloseHandle(outgoing) leaves resp_rx valid
   * (§6, §9). */
  {
    pl_vpush(t, mk_url_ipv4(t, "http", 127, 0, 0, 1, port, "/slow"));
    pl_vpush(t, mk_outbound_req(t, "GET", 1, -1, -1));
    pl_vpush(t, mk_client_opts(t, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    ASSERT_EQ(drive_open(sys, a, 0, 2, 3), ER_DRIVE_DONE);
    pl_val ov = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &ov));
    t->vsp = 1;
    pl_vpush(t, pl_app_args(pl_as(PL_TAG_APP, ov))[0]); /* 1: outgoing */

    /* Short 20 ms await while server waits on flag -> guaranteed %deadline! */
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(20000000)), ER_DRIVE_DONE);
    ASSERT(res_is_err(pl_thread_result(t), "deadline"));

    /* Release server response and retry await -> succeeds with 200 OK! */
    fault_server_signal_flag(&srv, &srv.allow_slow_reply);
    ASSERT_EQ(drive_await(sys, a, 1, UINT64_C(5000000000)), ER_DRIVE_DONE);
    pl_val rv = 0;
    ASSERT(res_is_ok(pl_thread_result(t), &rv));
    pl_cell* rp = pl_as(PL_TAG_APP, rv);
    ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);
    pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
    pl_val rxh = 0;
    ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
    pl_vpush(t, rxh); /* 2: resp_rx */

    /* CloseHandle(outgoing) after await MUST keep resp_rx readable (§9). */
    pl_val clh[1] = {t->vstack[1]};
    ASSERT_EQ(drive_code(sys, a, code_effect82(t, "CloseHandle", 1, clh)),
              ER_DRIVE_DONE);

    uint8_t body[32];
    size_t blen = 0;
    ASSERT_EQ(drive_read_all(sys, a, 2, body, sizeof(body), &blen, 64, NULL),
              ER_DRIVE_DONE);
    ASSERT_EQ(blen, 10);
    ASSERT_EQ(memcmp(body, "still-good", 10), 0);
    t->vsp = 1;
  }

  /* 4: Actor opens a hung request and halts immediately -> actor scope
   * exit tears down the socket so fault_server's recv() unblocks (A19)! */
  {
    er_scheduler* sys_c = er_scheduler_new(rt.store, (er_config){.quantum = 4});
    er_actor* child = er_scheduler_actor(sys_c);
    pl_thread* ct = er_actor_thread(child);
    pl_vpush(ct, er_net_egress_authority(sys_c, ct, &pol));             /* 0 */
    pl_vpush(ct, mk_url_ipv4(ct, "http", 127, 0, 0, 1, port, "/hang")); /* 1 */
    pl_vpush(ct, mk_outbound_req(ct, "GET", 1, -1, -1));                /* 2 */
    pl_vpush(ct, mk_client_opts(ct, "h1_1", -1, -1, -1, UINT64_C(5000000000)));
    /* 3 */
    pl_val oargs[3] = {ct->vstack[0], ct->vstack[2], ct->vstack[3]};
    pl_val open_expr = code_effect83(ct, "NetHttpOpen", 3, oargs);
    ct->vsp = 0;
    er_actor_start(child, actor_fn(ct, open_expr));
    ASSERT_EQ(er_scheduler_run(sys_c), ER_RUN_IDLE);
    ASSERT_EQ(er_actor_state(child), ER_ACTOR_HALTED);
    ASSERT(res_is_ok(er_actor_result(child), NULL));
    ASSERT_EQ(er_net_buffered_bytes(sys_c), 0);
    er_scheduler_free(sys_c);
  }

  pthread_join(sth, NULL);
  pthread_cond_destroy(&srv.cv);
  pthread_mutex_destroy(&srv.mu);
  close(lfd);

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}

/* ── 6. End-to-end Phase 3 client <-> Phase 2 HTTPS+mTLS server ────────── */

typedef struct p2_mtls_srv_args {
  uint16_t port;
  const test_pem_pair* srv_cert;
  const test_pem_pair* ca_cert;
  const uint8_t* expected_cli_fp;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  bool ready;
  bool ok;
} p2_mtls_srv_args;

static void* p2_mtls_server_thread(void* arg) {
  p2_mtls_srv_args* sa = arg;
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  er_bind_tcp_rule trule = {
      .prefix = {.addr = {.family = ER_IP_V4, .bytes = {127, 0, 0, 1}},
                 .prefix_len = 32},
      .port_min = sa->port,
      .port_max = sa->port,
      .allow_cleartext = false,
      .allow_udp = false,
  };
  er_bind_policy bpol = {.tcp_rules = &trule, .tcp_rule_count = 1};
  pl_vpush(t, er_net_bind_authority(sys, t, &bpol)); /* 0: bind_auth */

  er_tls_credential_spec sspec = {
      .cert_pem = sa->srv_cert->cert_pem,
      .cert_pem_len = sa->srv_cert->cert_len,
      .key_pem = sa->srv_cert->key_pem,
      .key_pem_len = sa->srv_cert->key_len,
  };
  pl_vpush(t, er_net_tls_credential(sys, t, &sspec)); /* 1: srv_cred */
  pl_vpush(t, er_net_tls_trust_store(sys, t, sa->ca_cert->cert_pem,
                                     sa->ca_cert->cert_len)); /* 2: ca */

  /* Build listener-config for TCP + H1.1 + mTLS required(ca). */
  size_t b = t->vsp;
  pl_vpush(t, mk_ipv4(t, 127, 0, 0, 1));
  pl_vpush(t, pl_mk_nat_u64(t, sa->port));
  pl_val tcp_in = mk_row2(t, t->vstack[b], t->vstack[b + 1]);
  t->vsp = b;
  pl_vpush(t, tcp_in);
  pl_vpush(t, mk_str(t, "tcp"));
  pl_val bind_v = mk_row2(t, t->vstack[b + 1], t->vstack[b]);
  t->vsp = b;
  pl_vpush(t, bind_v); /* 3: bind */

  /* inbound-tls = (0 "provided" (0 srv_cred (0 "required" (0 ca)))) */
  b = t->vsp;
  pl_vpush(t, mk_str(t, "required"));
  pl_vpush(t, mk_some(t, t->vstack[2]));
  pl_val cauth = mk_row2(t, t->vstack[b], t->vstack[b + 1]);
  t->vsp = b;
  pl_vpush(t, t->vstack[1]);
  pl_vpush(t, cauth);
  pl_val tpair = mk_row2(t, t->vstack[b], t->vstack[b + 1]);
  t->vsp = b;
  pl_vpush(t, tpair);
  pl_vpush(t, mk_str(t, "provided"));
  pl_val itls = mk_row2(t, t->vstack[b + 1], t->vstack[b]);
  t->vsp = b;
  pl_vpush(t, itls);
  pl_vpush(t, mk_versions1(t, "h1_1"));
  pl_val tin = mk_row2(t, t->vstack[b + 1], t->vstack[b]);
  t->vsp = b;
  pl_vpush(t, tin);
  pl_vpush(t, mk_str(t, "tcp"));
  pl_val trans = mk_row2(t, t->vstack[b + 1], t->vstack[b]);
  t->vsp = b;
  pl_vpush(t, trans); /* 4: transport */

  /* authorities = [(0 (0 "dns" "localhost") (0 port))] */
  b = t->vsp;
  pl_vpush(t, mk_str(t, "dns"));
  pl_vpush(t, mk_str(t, "localhost"));
  pl_val hv = mk_row2(t, t->vstack[b], t->vstack[b + 1]);
  t->vsp = b;
  pl_vpush(t, hv);
  pl_vpush(t, pl_mk_nat_u64(t, sa->port));
  pl_val po = mk_some(t, t->vstack[b + 1]);
  t->vstack[b + 1] = po;
  pl_val au = mk_row2(t, t->vstack[b], t->vstack[b + 1]);
  t->vsp = b;
  pl_vpush(t, mk_some(t, au)); /* 5: authorities (1-element row) */

  /* listener-config = (0 bind transport authorities ws=0 wt=0 limits=0) */
  b = t->vsp;
  pl_vpush(t, t->vstack[3]);
  pl_vpush(t, t->vstack[4]);
  pl_vpush(t, t->vstack[5]);
  pl_vpush(t, 0);
  pl_vpush(t, 0);
  pl_vpush(t, 0);
  pl_gc_reserve(t, PL_APP_CELLS(6));
  PL_GC_FORBID(t);
  pl_val cfg = pl_mk_app_from(t, 0, 6, &t->vstack[b]);
  PL_GC_ALLOW(t);
  t->vsp = 3;
  pl_vpush(t, cfg); /* 3: cfg */

  pl_val largs[2] = {t->vstack[0], t->vstack[3]};
  bool ok = (drive_code(sys, a, code_effect83(t, "NetHttpListen", 2, largs)) ==
             ER_DRIVE_DONE);
  pl_val lh = 0;
  ok = ok && res_is_ok(pl_thread_result(t), &lh);
  t->vsp = 0;
  pl_vpush(t, lh); /* 0: listener */

  pthread_mutex_lock(&sa->mu);
  sa->ready = true;
  pthread_cond_broadcast(&sa->cv);
  pthread_mutex_unlock(&sa->mu);

  if (ok) {
    /* Accept one mTLS request from Phase 3 client. */
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(5000000000)));
    pl_val aargs[2] = {t->vstack[0], t->vstack[1]};
    pl_val aexpr = code_effect83(t, "NetHttpAccept", 2, aargs);
    t->vsp = 1;
    ok = (drive_code(sys, a, aexpr) == ER_DRIVE_DONE);
    pl_val req_v = 0;
    ok = ok && res_is_ok(pl_thread_result(t), &req_v);
    if (ok) {
      pl_cell* req = pl_as(PL_TAG_APP, req_v);
      pl_vpush(t, pl_app_args(req)[0]); /* 1: exchange */
      /* Verify server saw client cert fingerprint & verified=true. */
      pl_cell* peer = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[3]));
      pl_val tv = 0, fpv = 0, sniv = 0;
      ok = ok && peer != NULL && opt_is_some(pl_app_args(peer)[2], &tv);
      if (ok) {
        pl_cell* tp = pl_as(PL_TAG_APP, tv);
        ok = tp != NULL && opt_is_some(pl_app_args(tp)[0], &sniv) &&
             er_net_nat_eq_cstr(sniv, "localhost") &&
             opt_is_some(pl_app_args(tp)[2], &fpv) &&
             bar_eq_bytes(fpv, sa->expected_cli_fp, 32) &&
             pl_app_args(tp)[3] == 1;
      }

      /* Read client's streamed POST body. */
      pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(req)[2]));
      pl_val rxh = 0;
      ok = ok && opt_is_some(pl_app_args(rb)[1], &rxh);
      if (ok) {
        pl_vpush(t, rxh); /* 2: req_rx */
        uint8_t rbuf[64];
        size_t rlen = 0;
        ok = (drive_read_all(sys, a, 2, rbuf, sizeof(rbuf), &rlen, 64, NULL) ==
              ER_DRIVE_DONE) &&
             rlen == 15 && memcmp(rbuf, "from-p3-client!", 15) == 0;
      }

      /* Reply with chunked 200 OK. */
      if (ok) {
        size_t rb2 = t->vsp;
        pl_vpush(t, pl_mk_nat_u64(t, 200));
        pl_vpush(t, mk_hdrs1(t, "x-srv", "phase2"));
        pl_vpush(t, mk_str(t, "streamed"));
        pl_gc_reserve(t, PL_APP_CELLS(3));
        PL_GC_FORBID(t);
        pl_val rhead = pl_mk_app_from(t, 0, 3, &t->vstack[rb2]);
        PL_GC_ALLOW(t);
        t->vsp = rb2;
        pl_vpush(t, rhead);
        pl_val rpargs[2] = {t->vstack[1], t->vstack[rb2]};
        pl_val rpexpr = code_effect83(t, "NetHttpReply", 2, rpargs);
        t->vsp = rb2;
        ok = (drive_code(sys, a, rpexpr) == ER_DRIVE_DONE);
        pl_val txopt = 0, txh = 0;
        ok = ok && res_is_ok(pl_thread_result(t), &txopt) &&
             opt_is_some(txopt, &txh);
        if (ok) {
          pl_vpush(t, txh); /* tx_slot = rb2 */
          pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"hello-from-p2!", 14));
          pl_val wargs[3] = {t->vstack[rb2], t->vstack[rb2 + 1], 0};
          pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
          t->vsp = rb2 + 1;
          ok = (drive_code(sys, a, wexpr) == ER_DRIVE_DONE) &&
               res_is_ok(pl_thread_result(t), NULL);
          pl_val fargs[2] = {t->vstack[rb2], 0};
          ok = ok &&
               (drive_code(sys, a,
                           code_effect83(t, "NetStreamFinish", 2, fargs)) ==
                ER_DRIVE_DONE) &&
               res_is_ok(pl_thread_result(t), NULL);
        }
      }
    }

    pl_vpush(t, mk_str(t, "drain"));
    pl_vpush(t, mk_wait_deadline(t, ax_monotonic_ns() + UINT64_C(3000000000)));
    size_t cb = t->vsp - 2;
    pl_val cargs[3] = {t->vstack[0], t->vstack[cb], t->vstack[cb + 1]};
    pl_val cexpr = code_effect83(t, "NetHttpClose", 3, cargs);
    t->vsp = 1;
    (void)drive_code(sys, a, cexpr);
  }

  sa->ok = ok;
  t->vsp = 0;
  er_scheduler_free(sys);
  test_rt_free(&rt);
  return NULL;
}

TEST(phase3, end_to_end_phase3_client_and_phase2_https_mtls_server) {
  signal(SIGPIPE, SIG_IGN);
  test_rt rt = test_rt_new();
  er_scheduler* sys = er_scheduler_new(rt.store, (er_config){0});
  er_actor* a = er_scheduler_adopt(sys, rt.t);
  pl_thread* t = rt.t;

  /* Pick a free port for the Phase 2 HTTPS+mTLS listener. */
  uint16_t port = 0;
  int tmp_fd = make_listen_tcp(&port);
  close(tmp_fd);

  test_pem_pair ca = gen_cert_san("E2E CA", NULL, true, NULL, NULL, 10);
  test_pem_pair srv_cert = gen_cert_san(
      "localhost", "DNS:localhost,IP:127.0.0.1", false, ca.x509, ca.pkey, 11);
  test_pem_pair cli_cert =
      gen_cert_san("p3-client", NULL, false, ca.x509, ca.pkey, 12);

  p2_mtls_srv_args sa = {
      .port = port,
      .srv_cert = &srv_cert,
      .ca_cert = &ca,
      .expected_cli_fp = cli_cert.sha256_fp,
      .ready = false,
      .ok = false,
  };
  pthread_mutex_init(&sa.mu, NULL);
  pthread_cond_init(&sa.cv, NULL);
  pthread_t sth;
  ASSERT_EQ(pthread_create(&sth, NULL, p2_mtls_server_thread, &sa), 0);

  pthread_mutex_lock(&sa.mu);
  while (!sa.ready)
    pthread_cond_wait(&sa.cv, &sa.mu);
  pthread_mutex_unlock(&sa.mu);

  er_egress_rule rule = {
      .schemes = ER_SCHEME_HTTPS,
      .host = "localhost",
      .is_ip_rule = false,
      .port_min = port,
      .port_max = port,
  };
  er_egress_policy pol = {
      .rules = &rule, .rule_count = 1, .allow_loopback = true};
  pl_vpush(t, er_net_egress_authority(sys, t, &pol));                    /* 0 */
  pl_vpush(t, er_net_tls_trust_store(sys, t, ca.cert_pem, ca.cert_len)); /* 1 */
  er_tls_credential_spec cspec = {
      .cert_pem = cli_cert.cert_pem,
      .cert_pem_len = cli_cert.cert_len,
      .key_pem = cli_cert.key_pem,
      .key_pem_len = cli_cert.key_len,
  };
  pl_vpush(t, er_net_tls_credential(sys, t, &cspec));                   /* 2 */
  pl_vpush(t, mk_url_dns(t, "https", "localhost", true, port, "/e2e")); /* 3 */
  pl_vpush(t, mk_str(t, "streamed"));                                   /* 4 */
  pl_vpush(t, mk_outbound_req(t, "POST", 3, -1, 4));                    /* 5 */
  pl_vpush(t,
           mk_client_opts(t, "h1_1", 1, 2, -1, UINT64_C(5000000000))); /* 6 */

  ASSERT_EQ(drive_open(sys, a, 0, 5, 6), ER_DRIVE_DONE);
  pl_val ov = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &ov));
  pl_cell* op = pl_as(PL_TAG_APP, ov);
  pl_val txh = 0;
  ASSERT(opt_is_some(pl_app_args(op)[1], &txh));
  t->vsp = 0;
  pl_vpush(t, pl_app_args(op)[0]); /* 0: outgoing */
  pl_vpush(t, txh);                /* 1: req_tx */

  pl_vpush(t, er_net_mk_bar(t, (const uint8_t*)"from-p3-client!", 15)); /* 2 */
  pl_val wargs[3] = {t->vstack[1], t->vstack[2], 0};
  pl_val wexpr = code_effect83(t, "NetStreamWrite", 3, wargs);
  t->vsp = 2;
  ASSERT_EQ(drive_code(sys, a, wexpr), ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));

  pl_val fargs[2] = {t->vstack[1], 0};
  ASSERT_EQ(drive_code(sys, a, code_effect83(t, "NetStreamFinish", 2, fargs)),
            ER_DRIVE_DONE);
  ASSERT(res_is_ok(pl_thread_result(t), NULL));

  ASSERT_EQ(drive_await(sys, a, 0, UINT64_C(5000000000)), ER_DRIVE_DONE);
  pl_val rv = 0;
  ASSERT(res_is_ok(pl_thread_result(t), &rv));
  pl_cell* rp = pl_as(PL_TAG_APP, rv);
  ASSERT_EQ(pl_nat_u64_clamp(pl_app_args(rp)[0]), 200);

  /* Verify client saw server's SHA-256 cert fingerprint & verified=true. */
  pl_cell* peer = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[3]));
  pl_val tv = 0, fpv = 0;
  ASSERT(opt_is_some(pl_app_args(peer)[2], &tv));
  pl_cell* tp = pl_as(PL_TAG_APP, tv);
  ASSERT(opt_is_some(pl_app_args(tp)[2], &fpv));
  ASSERT(bar_eq_bytes(fpv, srv_cert.sha256_fp, 32));
  ASSERT_EQ(pl_app_args(tp)[3], 1);

  pl_cell* rb = pl_as(PL_TAG_APP, pl_resolve(pl_app_args(rp)[2]));
  pl_val rxh = 0;
  ASSERT(opt_is_some(pl_app_args(rb)[1], &rxh));
  pl_vpush(t, rxh); /* 2: resp_rx */

  uint8_t body[64];
  size_t blen = 0;
  ASSERT_EQ(drive_read_all(sys, a, 2, body, sizeof(body), &blen, 64, NULL),
            ER_DRIVE_DONE);
  ASSERT_EQ(blen, 14);
  ASSERT_EQ(memcmp(body, "hello-from-p2!", 14), 0);

  pthread_join(sth, NULL);
  ASSERT(sa.ok);
  pthread_cond_destroy(&sa.cv);
  pthread_mutex_destroy(&sa.mu);

  free_pem_pair(&ca);
  free_pem_pair(&srv_cert);
  free_pem_pair(&cli_cert);

  t->vsp = 0;
  ASSERT_EQ(er_net_buffered_bytes(sys), 0);
  er_scheduler_free(sys);
  test_rt_free(&rt);
}
