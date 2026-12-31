#include "net_internal.h"

#include <stdlib.h>
#include <string.h>

#include "axsys/assume.h"
#include "axsys/util.h"
#include "plan/build.h"
#include "plan/nat.h"

/* ── Error kind vocabulary (§2) ────────────────────────────────────────── */

const char* er_net_error_name(er_net_error_kind kind) {
  switch (kind) {
  case ER_NET_ERR_INVALID_ARGUMENT:
    return "invalid-argument";
  case ER_NET_ERR_UNSUPPORTED:
    return "unsupported";
  case ER_NET_ERR_PERMISSION_DENIED:
    return "permission-denied";
  case ER_NET_ERR_STALE_CAPABILITY:
    return "stale-capability";
  case ER_NET_ERR_REVOKED:
    return "revoked";
  case ER_NET_ERR_BUSY:
    return "busy";
  case ER_NET_ERR_CLOSED:
    return "closed";
  case ER_NET_ERR_CANCELLED:
    return "cancelled";
  case ER_NET_ERR_DEADLINE:
    return "deadline";
  case ER_NET_ERR_LIMIT:
    return "limit";
  case ER_NET_ERR_WOULD_BLOCK:
    return "would-block";
  case ER_NET_ERR_ADDRESS_IN_USE:
    return "address-in-use";
  case ER_NET_ERR_DNS:
    return "dns";
  case ER_NET_ERR_CONNECT:
    return "connect";
  case ER_NET_ERR_TLS:
    return "tls";
  case ER_NET_ERR_PROTOCOL:
    return "protocol";
  case ER_NET_ERR_PEER_RESET:
    return "peer-reset";
  case ER_NET_ERR_TRUNCATED:
    return "truncated";
  case ER_NET_ERR_TOO_LARGE:
    return "too-large";
  case ER_NET_ERR_RESOURCE:
    return "resource";
  case ER_NET_ERR_CONFIGURATION:
    return "configuration";
  case ER_NET_ERR_INTERNAL:
  case ER_NET_ERR_NONE:
  default:
    return "internal";
  }
}

/* ── Device configuration & global buffer quota ────────────────────────── */

static er_net_config er_net_default_config(void) {
  return (er_net_config){
#ifdef ENKI_WASM
      .features = 0,
#else
      .features = ER_NET_FEAT_HTTP1 | ER_NET_FEAT_UNIX |
                  ER_NET_FEAT_DIRECT_TLS | ER_NET_FEAT_VERIFIED_CLIENT_TLS,
#endif
      .max_read = ER_NET_DEFAULT_MAX_READ,
      .max_write = ER_NET_DEFAULT_MAX_WRITE,
      .max_header_bytes = ER_NET_DEFAULT_MAX_HEADER_BYTES,
      .max_buffer_bytes = ER_NET_DEFAULT_MAX_BUFFER_BYTES,
  };
}

er_net_device* er_net_device_get(er_scheduler* sys) {
  ax_assume(sys != NULL, "er_net_device_get: scheduler required");
  er_net_device* dev = __atomic_load_n(&sys->net, __ATOMIC_ACQUIRE);
  if (dev != NULL)
    return dev;
  er_net_device* fresh = calloc(1, sizeof(*fresh));
  ax_assume(fresh != NULL, "oom");
  fresh->cfg = er_net_default_config();
  __atomic_store_n(&fresh->refs, 1u, __ATOMIC_RELAXED);
  er_net_device* expected = NULL;
  if (__atomic_compare_exchange_n(&sys->net, &expected, fresh, false,
                                  __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return fresh;
  free(fresh);
  return expected;
}

void er_net_device_retain(er_net_device* dev) {
  ax_assume(dev != NULL, "er_net_device_retain: NULL");
  __atomic_add_fetch(&dev->refs, 1u, __ATOMIC_RELAXED);
}

void er_net_device_release(er_net_device* dev) {
  if (dev == NULL)
    return;
  if (__atomic_sub_fetch(&dev->refs, 1u, __ATOMIC_ACQ_REL) == 0)
    free(dev);
}

void er_net_teardown(er_scheduler* sys) {
  if (sys == NULL)
    return;
  er_net_device* dev = __atomic_exchange_n(&sys->net, NULL, __ATOMIC_ACQ_REL);
  if (dev != NULL) {
    er_net_http_client_teardown(dev);
    er_net_http_teardown(dev);
    er_net_device_release(dev);
  }
}

void er_net_set_config(er_scheduler* sys, const er_net_config* cfg) {
  ax_assume(sys != NULL && cfg != NULL, "er_net_set_config: invalid args");
  er_net_device* dev = er_net_device_get(sys);
  er_net_config def = er_net_default_config();
  dev->cfg.features = cfg->features;
  dev->cfg.max_read = cfg->max_read > 0 ? cfg->max_read : def.max_read;
  dev->cfg.max_write = cfg->max_write > 0 ? cfg->max_write : def.max_write;
  dev->cfg.max_header_bytes =
      cfg->max_header_bytes > 0 ? cfg->max_header_bytes : def.max_header_bytes;
  dev->cfg.max_buffer_bytes =
      cfg->max_buffer_bytes > 0 ? cfg->max_buffer_bytes : def.max_buffer_bytes;
}

uint64_t er_net_buffered_bytes(const er_scheduler* sys) {
  if (sys == NULL)
    return 0;
  er_net_device* dev = __atomic_load_n(&sys->net, __ATOMIC_ACQUIRE);
  if (dev == NULL)
    return 0;
  return __atomic_load_n(&dev->buffered_bytes, __ATOMIC_ACQUIRE);
}

bool er_net_quota_reserve(er_net_device* dev, size_t bytes) {
  if (bytes == 0)
    return true;
  uint64_t limit = dev->cfg.max_buffer_bytes;
  uint64_t cur = __atomic_load_n(&dev->buffered_bytes, __ATOMIC_RELAXED);
  for (;;) {
    if ((uint64_t)bytes > limit || cur > limit - (uint64_t)bytes)
      return false;
    uint64_t next = cur + (uint64_t)bytes;
    if (__atomic_compare_exchange_n(&dev->buffered_bytes, &cur, next, true,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return true;
  }
}

size_t er_net_quota_reserve_up_to(er_net_device* dev, size_t want) {
  if (want == 0)
    return 0;
  uint64_t limit = dev->cfg.max_buffer_bytes;
  uint64_t cur = __atomic_load_n(&dev->buffered_bytes, __ATOMIC_RELAXED);
  for (;;) {
    if (cur >= limit)
      return 0;
    uint64_t avail = limit - cur;
    uint64_t take = (uint64_t)want < avail ? (uint64_t)want : avail;
    uint64_t next = cur + take;
    if (__atomic_compare_exchange_n(&dev->buffered_bytes, &cur, next, true,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return (size_t)take;
  }
}

void er_net_quota_release(er_net_device* dev, size_t bytes) {
  if (dev == NULL || bytes == 0)
    return;
  uint64_t prev = __atomic_fetch_sub(&dev->buffered_bytes, (uint64_t)bytes,
                                     __ATOMIC_ACQ_REL);
  ax_assume(prev >= (uint64_t)bytes, "er_net_quota_release: underflow");
}

/* ── PLAN value parsing & construction ─────────────────────────────────── */

bool er_net_nat_eq_cstr(pl_val v, const char* s) {
  v = pl_resolve(v);
  if (!pl_is_nat(v))
    return false;
  size_t n = strlen(s);
  if (pl_nat_byte_len(v) != n)
    return false;
  for (size_t i = 0; i < n; i++)
    if (pl_nat_byte_at(v, i) != (uint8_t)s[i])
      return false;
  return true;
}

bool er_net_bar_len(pl_val v, size_t* out_len) {
  v = pl_resolve(v);
  if (!pl_is_nat(v) || v == 0)
    return false;
  size_t total = pl_nat_byte_len(v);
  if (total == 0 || pl_nat_byte_at(v, total - 1) != 0x01)
    return false;
  *out_len = total - 1;
  return true;
}

void er_net_bar_copy(pl_val v, size_t offset, uint8_t* dst, size_t n) {
  v = pl_resolve(v);
  for (size_t i = 0; i < n; i++)
    dst[i] = pl_nat_byte_at(v, offset + i);
}

pl_val er_net_mk_bar(pl_thread* t, const uint8_t* data, size_t len) {
  if (len == 0)
    return 1; /* canonical empty bar [0x01] */
  size_t total = len + 1;
  uint8_t stack_buf[512];
  uint8_t* buf = total <= sizeof(stack_buf) ? stack_buf : malloc(total);
  ax_assume(buf != NULL, "oom");
  memcpy(buf, data, len);
  buf[len] = 0x01;
  pl_val bar = pl_nat_from_bytes(t, buf, total);
  if (buf != stack_buf)
    free(buf);
  return bar;
}

bool er_net_parse_pos32(pl_val v, uint32_t* out_val) {
  v = pl_resolve(v);
  if (!pl_is_nat(v) || pl_nat_byte_len(v) > 4)
    return false;
  uint64_t n = pl_nat_u64_clamp(v);
  if (n == 0 || n > UINT32_MAX)
    return false;
  *out_val = (uint32_t)n;
  return true;
}

bool er_net_parse_u32_opt(pl_val v, bool* has_val, uint32_t* out_val) {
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
  if (!pl_is_nat(inner) || pl_nat_byte_len(inner) > 4)
    return false;
  uint64_t n = pl_nat_u64_clamp(inner);
  if (n > UINT32_MAX)
    return false;
  *has_val = true;
  *out_val = (uint32_t)n;
  return true;
}

bool er_net_parse_wait_opts(pl_val v, bool* has_deadline,
                            uint64_t* deadline_ns) {
  v = pl_resolve(v);
  if (v == 0) {
    *has_deadline = false;
    *deadline_ns = 0;
    return true;
  }
  pl_cell* p = pl_as(PL_TAG_APP, v);
  if (p == NULL || pl_app_head(p) != 0 || pl_app_n(p) != 1)
    return false;
  pl_val dl = pl_resolve(pl_app_args(p)[0]);
  if (dl == 0) {
    *has_deadline = false;
    *deadline_ns = 0;
    return true;
  }
  pl_cell* dp = pl_as(PL_TAG_APP, dl);
  if (dp == NULL || pl_app_head(dp) != 0 || pl_app_n(dp) != 1)
    return false;
  pl_val inst = pl_resolve(pl_app_args(dp)[0]);
  if (!pl_is_nat(inst) || pl_nat_byte_len(inst) > 8)
    return false;
  *has_deadline = true;
  *deadline_ns = pl_nat_u64_clamp(inst);
  return true;
}

pl_val er_net_mk_ok(pl_thread* t, pl_val val) {
  size_t base = t->vsp;
  pl_vpush(t, val);
  pl_gc_reserve(t, PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, 0, 1, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return r;
}

pl_val er_net_mk_err(pl_thread* t, er_net_error_kind kind, const char* detail,
                     bool has_peer_code, uint64_t peer_code) {
  size_t base = t->vsp;
  const char* kstr = er_net_error_name(kind);
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)kstr, strlen(kstr)));

  if (detail != NULL && detail[0] != '\0') {
    size_t dlen = strlen(detail);
    if (dlen > ER_NET_DETAIL_MAX_BYTES)
      dlen = ER_NET_DETAIL_MAX_BYTES;
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)detail, dlen));
    pl_gc_reserve(t, PL_APP_CELLS(1));
    PL_GC_FORBID(t);
    pl_val opt = pl_mk_app_from(t, 0, 1, &t->vstack[base + 1]);
    PL_GC_ALLOW(t);
    t->vstack[base + 1] = opt;
  } else {
    pl_vpush(t, 0);
  }

  if (has_peer_code) {
    pl_gc_reserve(t, PL_NAT_CELLS(1) + PL_APP_CELLS(1));
    PL_GC_FORBID(t);
    pl_val code_v = pl_mk_nat_u64(t, peer_code);
    pl_val opt = pl_mk_app_from(t, 0, 1, &code_v);
    PL_GC_ALLOW(t);
    pl_vpush(t, opt);
  } else {
    pl_vpush(t, 0);
  }

  pl_gc_reserve(t, PL_APP_CELLS(3) + PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val io_err = pl_mk_app_from(t, 0, 3, &t->vstack[base]);
  pl_val res = pl_mk_app_from(t, 1, 1, &io_err);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return res;
}

er_net_error_kind er_net_res_err(er_resource_status st) {
  switch (st) {
  case ER_RES_ERR_STALE:
    return ER_NET_ERR_STALE_CAPABILITY;
  case ER_RES_ERR_REVOKED:
    return ER_NET_ERR_REVOKED;
  case ER_RES_ERR_CLOSED:
    return ER_NET_ERR_CLOSED;
  case ER_RES_ERR_NOT_HANDLE:
  case ER_RES_OK:
  default:
    return ER_NET_ERR_INVALID_ARGUMENT;
  }
}

/* ── Shared async result builders ──────────────────────────────────────── */

pl_val er_net_async_build_unit_ok(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(ctx);
  *is_exn = false;
  return er_net_mk_ok(t, 0);
}

pl_val er_net_async_build_deadline(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(ctx);
  *is_exn = false;
  return er_net_mk_err(t, ER_NET_ERR_DEADLINE, "wait deadline exceeded", false,
                       0);
}

pl_val er_net_async_build_cancelled(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(ctx);
  *is_exn = false;
  return er_net_mk_err(t, ER_NET_ERR_CANCELLED, "wait cancelled", false, 0);
}

pl_val er_net_async_build_closed(pl_thread* t, void* ctx, bool* is_exn) {
  AX_UNUSED(ctx);
  *is_exn = false;
  return er_net_mk_err(t, ER_NET_ERR_CLOSED, "stream closed", false, 0);
}

er_net_err_payload* er_net_err_payload_new(er_net_error_kind kind,
                                           const char* detail,
                                           bool has_peer_code,
                                           uint64_t peer_code) {
  er_net_err_payload* p = calloc(1, sizeof(*p));
  ax_assume(p != NULL, "oom");
  p->kind = kind;
  p->has_peer_code = has_peer_code;
  p->peer_code = peer_code;
  if (detail != NULL) {
    size_t n = strlen(detail);
    if (n > ER_NET_DETAIL_MAX_BYTES)
      n = ER_NET_DETAIL_MAX_BYTES;
    memcpy(p->detail, detail, n);
    p->detail[n] = '\0';
  }
  return p;
}

pl_val er_net_async_build_err_payload(pl_thread* t, void* ctx, bool* is_exn) {
  *is_exn = false;
  const er_net_err_payload* p = ctx;
  return er_net_mk_err(t, p->kind, p->detail[0] != '\0' ? p->detail : NULL,
                       p->has_peer_code, p->peer_code);
}

void er_net_async_drop_free(void* ctx) {
  free(ctx);
}

bool er_net_actor_disabled(const er_actor* a) {
  return a == NULL || a->sys == NULL || a->t == NULL ||
         a->t->rplan_no_resources || a->sys->mode != ER_MODE_LIVE;
}

/* ── NetInfo (§9) ──────────────────────────────────────────────────────── */

typedef struct feat_entry {
  uint32_t bit;
  const char* name;
} feat_entry;

static const feat_entry er_net_feat_table[] = {
    {ER_NET_FEAT_HTTP1, "http1"},
    {ER_NET_FEAT_HTTP2, "http2"},
    {ER_NET_FEAT_HTTP3, "http3"},
    {ER_NET_FEAT_WEBSOCKET1, "websocket1"},
    {ER_NET_FEAT_WEBSOCKET2, "websocket2"},
    {ER_NET_FEAT_WEBSOCKET3, "websocket3"},
    {ER_NET_FEAT_WEBTRANSPORT, "webtransport"},
    {ER_NET_FEAT_HTTP_INFORM, "http-inform"},
    {ER_NET_FEAT_HTTP_TRAILERS, "http-trailers"},
    {ER_NET_FEAT_UNIX, "unix"},
    {ER_NET_FEAT_DIRECT_TLS, "direct-tls"},
    {ER_NET_FEAT_VERIFIED_CLIENT_TLS, "verified-client-tls"},
};

static pl_val er_net_info_build(er_scheduler* sys, er_actor* a, pl_val arg0) {
  pl_thread* t = a->t;
  if (er_net_actor_disabled(a))
    return er_net_mk_err(t, ER_NET_ERR_UNSUPPORTED,
                         "network device disabled in sandbox/replay", false, 0);
  if (pl_resolve(arg0) != 0)
    return er_net_mk_err(t, ER_NET_ERR_INVALID_ARGUMENT,
                         "NetInfo expects unit (0)", false, 0);

  er_net_device* dev = er_net_device_get(sys);
  er_net_config cfg = dev->cfg;
  size_t base = t->vsp;

  /* Build features list row (0 if empty). */
  uint32_t fcount = 0;
  for (size_t i = 0;
       i < sizeof(er_net_feat_table) / sizeof(er_net_feat_table[0]); i++) {
    if ((cfg.features & er_net_feat_table[i].bit) != 0) {
      const char* s = er_net_feat_table[i].name;
      pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)s, strlen(s)));
      fcount++;
    }
  }
  pl_val features_row = 0;
  if (fcount > 0) {
    pl_gc_reserve(t, PL_APP_CELLS(fcount));
    PL_GC_FORBID(t);
    features_row = pl_mk_app_from(t, 0, fcount, &t->vstack[base]);
    PL_GC_ALLOW(t);
  }
  t->vsp = base;
  pl_vpush(t, features_row);

  /* device-info = (0 abi-version features max-read max-write max-header
   *                   max-buffer) */
  pl_gc_reserve(t, 5 * PL_NAT_CELLS(1) + PL_APP_CELLS(6) + PL_APP_CELLS(1));
  PL_GC_FORBID(t);
  pl_val fields[6] = {
      pl_mk_nat_u64(t, ER_NET_ABI_VERSION),
      t->vstack[base],
      pl_mk_nat_u64(t, cfg.max_read),
      pl_mk_nat_u64(t, cfg.max_write),
      pl_mk_nat_u64(t, cfg.max_header_bytes),
      pl_mk_nat_u64(t, cfg.max_buffer_bytes),
  };
  pl_val info = pl_mk_app_from(t, 0, 6, fields);
  pl_val ok = pl_mk_app_from(t, 0, 1, &info);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return ok;
}

/* ── Top-level Shrine network op router ────────────────────────────────── */

bool er_net_is_op(pl_val name) {
  return er_net_nat_eq_cstr(name, "NetInfo") ||
         er_net_nat_eq_cstr(name, "NetStreamRead") ||
         er_net_nat_eq_cstr(name, "NetStreamWrite") ||
         er_net_nat_eq_cstr(name, "NetStreamFinish") ||
         er_net_nat_eq_cstr(name, "NetStreamStop") ||
         er_net_nat_eq_cstr(name, "NetStreamAbort") || er_net_http_is_op(name);
}

bool er_net_service(er_scheduler* sys, er_actor* a, pl_val name, uint32_t argc,
                    const pl_val* args, bool* parked_out, pl_val* result_out) {
  *parked_out = false;
  *result_out = 0;
  if (er_net_nat_eq_cstr(name, "NetInfo")) {
    ax_assume(argc == 1, "NetInfo arity");
    *result_out = er_net_info_build(sys, a, args[0]);
    return true;
  }
  if (er_net_http_is_op(name))
    return er_net_http_service(sys, a, name, argc, args, parked_out,
                               result_out);
  return er_net_stream_service(sys, a, name, argc, args, parked_out,
                               result_out);
}
