#ifndef ER_NET_INTERNAL_H
#define ER_NET_INTERNAL_H

/* Internal declarations shared across Shrine network I/O modules in
 * pkg/enki/src (net_abi.c, net_stream.c, net_policy.c, and future HTTP/WS
 * drivers). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "actor_internal.h"
#include "enki/net.h"

#define ER_NET_DEFAULT_MAX_READ         ((uint32_t)65536)
#define ER_NET_DEFAULT_MAX_WRITE        ((uint32_t)65536)
#define ER_NET_DEFAULT_MAX_HEADER_BYTES ((uint32_t)32768)
#define ER_NET_DEFAULT_MAX_BUFFER_BYTES ((uint64_t)64 * 1024 * 1024)
#define ER_NET_DETAIL_MAX_BYTES         ((size_t)256)

typedef struct er_lws_hub er_lws_hub;
typedef struct er_http_client_hub er_http_client_hub;

struct er_net_device {
  er_net_config cfg;
  uint64_t buffered_bytes;         /* atomic via __atomic_* */
  uint32_t refs;                   /* atomic via __atomic_* */
  er_lws_hub* lws;                 /* lazy LWS I/O owner thread (net_http.c) */
  er_http_client_hub* http_client; /* lazy HTTP client thread */
};

/* Lazy accessor for sys->net (refcounted so stream cores outliving sys
 * during GC2 finalization never touch freed device memory). */
er_net_device* er_net_device_get(er_scheduler* sys);
void er_net_device_retain(er_net_device* dev);
void er_net_device_release(er_net_device* dev);

/* Global buffer quota accounting (lock-free CAS). */
bool er_net_quota_reserve(er_net_device* dev, size_t bytes);
size_t er_net_quota_reserve_up_to(er_net_device* dev, size_t want);
void er_net_quota_release(er_net_device* dev, size_t bytes);

/* ── PLAN ABI helpers (all allocating builders are GC1-safe) ───────────── */

bool er_net_nat_eq_cstr(pl_val v, const char* s);
bool er_net_bar_len(pl_val v, size_t* out_len);
void er_net_bar_copy(pl_val v, size_t offset, uint8_t* dst, size_t n);
pl_val er_net_mk_bar(pl_thread* t, const uint8_t* data, size_t len);

bool er_net_parse_pos32(pl_val v, uint32_t* out_val);
bool er_net_parse_u32_opt(pl_val v, bool* has_val, uint32_t* out_val);
bool er_net_parse_wait_opts(pl_val v, bool* has_deadline,
                            uint64_t* deadline_ns);

pl_val er_net_mk_ok(pl_thread* t, pl_val val);
pl_val er_net_mk_err(pl_thread* t, er_net_error_kind kind, const char* detail,
                     bool has_peer_code, uint64_t peer_code);
er_net_error_kind er_net_res_err(er_resource_status st);

/* Zero-allocation static async completion builders for common outcomes. */
pl_val er_net_async_build_unit_ok(pl_thread* t, void* ctx, bool* is_exn);
pl_val er_net_async_build_deadline(pl_thread* t, void* ctx, bool* is_exn);
pl_val er_net_async_build_cancelled(pl_thread* t, void* ctx, bool* is_exn);
pl_val er_net_async_build_closed(pl_thread* t, void* ctx, bool* is_exn);

typedef struct er_net_err_payload {
  er_net_error_kind kind;
  bool has_peer_code;
  uint64_t peer_code;
  char detail[ER_NET_DETAIL_MAX_BYTES + 1];
} er_net_err_payload;

er_net_err_payload* er_net_err_payload_new(er_net_error_kind kind,
                                           const char* detail,
                                           bool has_peer_code,
                                           uint64_t peer_code);
pl_val er_net_async_build_err_payload(pl_thread* t, void* ctx, bool* is_exn);
void er_net_async_drop_free(void* ctx);

/* Check whether networking is disabled for this actor (replay / sandbox /
 * WASM where native networking is unavailable). */
bool er_net_actor_disabled(const er_actor* a);

/* Stream service & backend transport hooks (net_stream.c). */
bool er_net_stream_service(er_scheduler* sys, er_actor* a, pl_val name,
                           uint32_t argc, const pl_val* args, bool* parked_out,
                           pl_val* result_out);

size_t er_stream_backend_push_rx(er_stream_core* core, const uint8_t* data,
                                 size_t len);
void er_stream_backend_eof_rx(er_stream_core* core);
void er_stream_backend_reset_rx(er_stream_core* core, er_net_error_kind err,
                                bool has_peer_code, uint64_t peer_code);
size_t er_stream_backend_drain_tx(er_stream_core* core, uint8_t* out,
                                  size_t max_len);
void er_stream_backend_reset_tx(er_stream_core* core, er_net_error_kind err,
                                bool has_peer_code, uint64_t peer_code);
bool er_stream_backend_complete_finish(er_stream_core* core);
size_t er_stream_backend_rx_avail(er_stream_core* core);
size_t er_stream_backend_tx_len(er_stream_core* core);
bool er_stream_backend_tx_is_finishing(er_stream_core* core);
bool er_stream_backend_tx_is_finished(er_stream_core* core);
bool er_stream_backend_tx_is_aborted(er_stream_core* core);
void er_stream_backend_abort_all(er_stream_core* core, er_net_error_kind err);

/* Policy/capability internal helpers (net_policy.c). */
er_resource_status er_net_egress_retain(const er_actor* a, pl_val auth,
                                        er_resource** out_res);
bool er_net_egress_check_host_res(const er_resource* res, uint32_t scheme,
                                  const char* host, uint16_t port);
bool er_net_egress_check_ip_res(const er_resource* res, uint32_t scheme,
                                const er_ip_addr* ip, uint16_t port);
er_resource_status er_net_tls_credential_lookup(const er_actor* a, pl_val cap,
                                                er_tls_credential_view* out);
er_resource_status er_net_tls_trust_store_lookup(const er_actor* a, pl_val cap,
                                                 const uint8_t** out_pem,
                                                 size_t* out_len);

/* HTTP server/client service & teardown (net_http.c, net_http_client.c). */
bool er_net_http_is_op(pl_val name);
bool er_net_http_service(er_scheduler* sys, er_actor* a, pl_val name,
                         uint32_t argc, const pl_val* args, bool* parked_out,
                         pl_val* result_out);
void er_net_http_teardown(er_net_device* dev);

bool er_net_http_client_open(er_scheduler* sys, er_actor* a, const pl_val* args,
                             bool* parked_out, pl_val* result_out);
bool er_net_http_client_await(er_scheduler* sys, er_actor* a,
                              const pl_val* args, bool* parked_out,
                              pl_val* result_out);
bool er_net_http_client_abort(er_actor* a, pl_val outgoing_handle,
                              pl_val* result_out);
void er_net_http_client_teardown(er_net_device* dev);

#endif
