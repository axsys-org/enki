#ifndef ER_NET_H
#define ER_NET_H

/*
 * Host network authority provisioning (Shrine Network I/O Device §2.1 & §3).
 *
 * Embedders mint scoped, unforgeable, non-serializable capability handles
 * (PL_TAG_HANDLE, backed by ER_RES_SHARED resources) and pass them to actors
 * as ordinary PLAN values (or via SendCaps / er_scheduler_inject).
 *
 * All four authorities fail closed when:
 *   - the handle is revoked (er_resource_revoke) or from another scheduler,
 *   - the actor has rplan_no_resources set (record/replay sandbox), or
 *   - the requested bind/destination violates the provisioned policy.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "enki/actor.h"

typedef enum {
  ER_IP_V4 = 4,
  ER_IP_V6 = 6,
} er_ip_family;

typedef struct er_ip_addr {
  er_ip_family family;
  uint8_t bytes[16]; /* V4 uses bytes[0..3], V6 uses bytes[0..15] */
} er_ip_addr;

typedef struct er_ip_prefix {
  er_ip_addr addr;
  uint8_t prefix_len; /* 0..32 for V4, 0..128 for V6 */
} er_ip_prefix;

enum {
  ER_SCHEME_HTTP = 1u << 0,
  ER_SCHEME_HTTPS = 1u << 1,
  ER_SCHEME_WS = 1u << 2,
  ER_SCHEME_WSS = 1u << 3,
};

/* ── Bind authority (cap[bind]) ────────────────────────────────────────── */

typedef struct er_bind_tcp_rule {
  er_ip_prefix prefix;
  uint16_t port_min; /* inclusive; 0..65535 (port 0 allows ephemeral) */
  uint16_t port_max; /* inclusive */
  bool allow_cleartext;
  bool allow_udp; /* required for HTTP/3 / WebTransport binds */
} er_bind_tcp_rule;

typedef struct er_bind_unix_rule {
  const char* dir_prefix;   /* canonical absolute directory prefix */
  uint16_t max_permissions; /* e.g. 0600 or 0660; bits outside mask rejected */
} er_bind_unix_rule;

typedef struct er_bind_policy {
  const er_bind_tcp_rule* tcp_rules;
  size_t tcp_rule_count;
  const er_bind_unix_rule* unix_rules;
  size_t unix_rule_count;
} er_bind_policy;

pl_val er_net_bind_authority(er_scheduler* sys, pl_thread* t,
                             const er_bind_policy* policy);

bool er_net_bind_check_tcp(const er_actor* a, pl_val auth, const er_ip_addr* ip,
                           uint16_t port, bool cleartext, bool udp);

bool er_net_bind_check_unix(const er_actor* a, pl_val auth, const char* path,
                            uint16_t permissions);

/* ── Egress authority (cap[egress]) ────────────────────────────────────── */

typedef struct er_egress_rule {
  uint32_t schemes;    /* bitmask of ER_SCHEME_* */
  const char* host;    /* NULL = any host (when is_ip_rule is false), exact
                        * ASCII hostname, or "*.example.com" suffix wildcard */
  bool is_ip_rule;     /* when true, matches ip_prefix instead of host */
  er_ip_prefix prefix; /* used iff is_ip_rule */
  uint16_t port_min;   /* inclusive, > 0 */
  uint16_t port_max;   /* inclusive, >= port_min */
} er_egress_rule;

typedef struct er_egress_policy {
  const er_egress_rule* rules;
  size_t rule_count;
  bool allow_loopback;    /* default false: blocks 127.0.0.0/8 and ::1 */
  bool allow_private_ips; /* default false: blocks RFC1918/ULA/link-local/etc */
} er_egress_policy;

pl_val er_net_egress_authority(er_scheduler* sys, pl_thread* t,
                               const er_egress_policy* policy);

/* True for loopback, RFC1918, CGNAT, link-local/metadata, multicast,
 * unspecified, ULA, and IPv4-mapped private IPv6 addresses. */
bool er_net_is_private_ip(const er_ip_addr* ip);
bool er_net_is_loopback_ip(const er_ip_addr* ip);

/* Validate destination hostname/scheme/port before DNS resolution. */
bool er_net_egress_check_host(const er_actor* a, pl_val auth, uint32_t scheme,
                              const char* host, uint16_t port);

/* Validate each resolved IP/scheme/port at dial time (SSRF / DNS rebinding). */
bool er_net_egress_check_ip(const er_actor* a, pl_val auth, uint32_t scheme,
                            const er_ip_addr* ip, uint16_t port);

/* ── TLS credentials & trust stores (cap[tls-credential], cap[tls-trust-store])
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct er_tls_credential_spec {
  const uint8_t* cert_pem;
  size_t cert_pem_len;
  const uint8_t* key_pem;
  size_t key_pem_len;
} er_tls_credential_spec;

typedef struct er_tls_credential_view {
  const uint8_t* cert_pem;
  size_t cert_pem_len;
  const uint8_t* key_pem;
  size_t key_pem_len;
} er_tls_credential_view;

/* Mints an opaque TLS credential capability. Private key bytes are copied into
 * host memory, never exposed to PLAN, and wiped on close/drop. */
pl_val er_net_tls_credential(er_scheduler* sys, pl_thread* t,
                             const er_tls_credential_spec* spec);

bool er_net_tls_credential_get(const er_actor* a, pl_val cap,
                               er_tls_credential_view* out);

/* Mints an opaque TLS trust-store capability holding PEM CA certificates. */
pl_val er_net_tls_trust_store(er_scheduler* sys, pl_thread* t,
                              const uint8_t* ca_pem, size_t ca_pem_len);

bool er_net_tls_trust_store_get(const er_actor* a, pl_val cap,
                                const uint8_t** out_pem, size_t* out_len);

/* ── Shrine Network I/O error kinds (§2) ───────────────────────────────── */

typedef enum {
  ER_NET_ERR_NONE = 0,
  ER_NET_ERR_INVALID_ARGUMENT,
  ER_NET_ERR_UNSUPPORTED,
  ER_NET_ERR_PERMISSION_DENIED,
  ER_NET_ERR_STALE_CAPABILITY,
  ER_NET_ERR_REVOKED,
  ER_NET_ERR_BUSY,
  ER_NET_ERR_CLOSED,
  ER_NET_ERR_CANCELLED,
  ER_NET_ERR_DEADLINE,
  ER_NET_ERR_LIMIT,
  ER_NET_ERR_WOULD_BLOCK,
  ER_NET_ERR_ADDRESS_IN_USE,
  ER_NET_ERR_DNS,
  ER_NET_ERR_CONNECT,
  ER_NET_ERR_TLS,
  ER_NET_ERR_PROTOCOL,
  ER_NET_ERR_PEER_RESET,
  ER_NET_ERR_TRUNCATED,
  ER_NET_ERR_TOO_LARGE,
  ER_NET_ERR_RESOURCE,
  ER_NET_ERR_CONFIGURATION,
  ER_NET_ERR_INTERNAL,
} er_net_error_kind;

const char* er_net_error_name(er_net_error_kind kind);

/* ── Device configuration, feature bits, and global quotas (§9) ────────── */

#define ER_NET_ABI_VERSION 1u

enum {
  ER_NET_FEAT_HTTP1 = 1u << 0,
  ER_NET_FEAT_HTTP2 = 1u << 1,
  ER_NET_FEAT_HTTP3 = 1u << 2,
  ER_NET_FEAT_WEBSOCKET1 = 1u << 3,
  ER_NET_FEAT_WEBSOCKET2 = 1u << 4,
  ER_NET_FEAT_WEBSOCKET3 = 1u << 5,
  ER_NET_FEAT_WEBTRANSPORT = 1u << 6,
  ER_NET_FEAT_HTTP_INFORM = 1u << 7,
  ER_NET_FEAT_HTTP_TRAILERS = 1u << 8,
  ER_NET_FEAT_UNIX = 1u << 9,
  ER_NET_FEAT_DIRECT_TLS = 1u << 10,
  ER_NET_FEAT_VERIFIED_CLIENT_TLS = 1u << 11,
};

typedef struct er_net_config {
  uint32_t features;         /* ER_NET_FEAT_* bitmask */
  uint32_t max_read;         /* default 65536 (pos32) */
  uint32_t max_write;        /* default 65536 (pos32) */
  uint32_t max_header_bytes; /* default 32768 (pos32) */
  uint64_t max_buffer_bytes; /* default 64 MiB */
} er_net_config;

/* Override the scheduler's network device limits/features (0 fields keep
 * defaults).  Safe to call before or between runs. */
void er_net_set_config(er_scheduler* sys, const er_net_config* cfg);

/* Current native bytes buffered across all live network streams on `sys`. */
uint64_t er_net_buffered_bytes(const er_scheduler* sys);

/* ── Generic byte streams (§4) & pluggable backend vtable ──────────────── */

typedef struct er_stream_core er_stream_core;

typedef struct er_stream_backend_ops {
  /* Called outside the stream mutex whenever new TX bytes are accepted,
   * RX space opens up, finish is requested, or stop/abort occurs. */
  void (*on_tx_data)(void* ctx, er_stream_core* core);
  void (*on_rx_consumed)(void* ctx, er_stream_core* core);
  void (*on_finish)(void* ctx, er_stream_core* core);
  void (*on_stop)(void* ctx, er_stream_core* core);
  void (*on_abort)(void* ctx, er_stream_core* core, bool is_write,
                   bool has_code, uint32_t code);
  void (*drop)(void* ctx);
} er_stream_backend_ops;

typedef struct er_stream_spec {
  uint32_t rx_cap;       /* RX ring capacity in bytes (default 65536) */
  uint32_t tx_cap;       /* TX ring capacity in bytes (default 65536) */
  bool has_fixed_rx;     /* enforce exact incoming content length */
  uint64_t fixed_rx_len; /* expected incoming octets when has_fixed_rx */
  bool has_fixed_tx;     /* enforce exact outgoing content length */
  uint64_t fixed_tx_len; /* promised outgoing octets when has_fixed_tx */
  bool allow_reset_code; /* true only for WebTransport streams (§4) */
  bool coupled_abort;    /* true if aborting one end aborts the peer end */
  bool defer_finish;     /* true if stream-finish waits for backend ack */
  const er_stream_backend_ops* ops;
  void* backend_ctx;
} er_stream_spec;

typedef struct er_stream_duplex {
  pl_val rx; /* owned cap[read-stream] */
  pl_val tx; /* owned cap[write-stream] */
} er_stream_duplex;

/* Mint actor-owned read/write stream capability handles backed by `core`. */
er_stream_core* er_stream_core_new(er_scheduler* sys,
                                   const er_stream_spec* spec);
void er_stream_core_retain(er_stream_core* core);
void er_stream_core_release(er_stream_core* core);

pl_val er_stream_mint_read(er_actor* owner, er_stream_core* core);
pl_val er_stream_mint_write(er_actor* owner, er_stream_core* core);
er_stream_duplex er_stream_mint_duplex(er_actor* owner, er_stream_core* core);

/* ── Deterministic fake stream backend & in-memory duplex pipe (tests) ─── */

typedef struct er_net_fake_stream er_net_fake_stream;

/* Create a scriptable fake duplex stream controlled from C/worker threads
 * while exposing standard cap[read-stream] / cap[write-stream] handles to
 * PLAN actors.  Caller owns the returned controller and must free it with
 * er_net_fake_free (safe before or after actor/scheduler teardown). */
er_net_fake_stream* er_net_fake_duplex_new(er_actor* owner,
                                           const er_stream_spec* spec,
                                           er_stream_duplex* out_handles);
void er_net_fake_free(er_net_fake_stream* fake);

/* Configure deterministic step limits (0 = unlimited) and deferred finish. */
void er_net_fake_set_rx_step(er_net_fake_stream* fake, uint32_t max_bytes);
void er_net_fake_set_tx_step(er_net_fake_stream* fake, uint32_t max_bytes);
void er_net_fake_set_defer_finish(er_net_fake_stream* fake, bool defer);

/* Push incoming bytes from the simulated peer into the RX ring; returns
 * number of bytes accepted (respecting RX capacity & global buffer ceiling). */
size_t er_net_fake_feed_rx(er_net_fake_stream* fake, const uint8_t* data,
                           size_t len);
/* Signal clean peer EOF on the RX side (checks fixed_rx_len on drain). */
void er_net_fake_eof_rx(er_net_fake_stream* fake);
/* Signal peer reset/error on RX (delivers buffered valid data first). */
void er_net_fake_reset_rx(er_net_fake_stream* fake, er_net_error_kind err,
                          bool has_peer_code, uint64_t peer_code);

/* Drain up to `max_len` bytes written by PLAN from the TX ring; wakes any
 * suspended writer or finishing stream. */
size_t er_net_fake_drain_tx(er_net_fake_stream* fake, uint8_t* out,
                            size_t max_len);
/* Signal peer reset/error on TX; wakes any pending write/finish waiter. */
void er_net_fake_reset_tx(er_net_fake_stream* fake, er_net_error_kind err,
                          bool has_peer_code, uint64_t peer_code);
/* Complete a deferred stream-finish (no-op if not finishing). */
bool er_net_fake_complete_finish(er_net_fake_stream* fake);

/* Introspection helpers for assertions. */
size_t er_net_fake_rx_buffered(er_net_fake_stream* fake);
size_t er_net_fake_tx_buffered(er_net_fake_stream* fake);
bool er_net_fake_is_stopped(er_net_fake_stream* fake);
bool er_net_fake_is_finished(er_net_fake_stream* fake);
bool er_net_fake_is_aborted(er_net_fake_stream* fake);

/* Create a connected in-memory full-duplex pair of streams between two actors
 * (writes to `a->tx` feed `b->rx` and vice versa) with bounded flow control. */
void er_net_pipe_new(er_actor* owner_a, er_actor* owner_b, uint32_t cap_bytes,
                     er_stream_duplex* out_a, er_stream_duplex* out_b);

#endif
