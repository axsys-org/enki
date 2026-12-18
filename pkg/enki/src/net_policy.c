#include "enki/net.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "actor_internal.h"
#include "axsys/assume.h"
#include "net_internal.h"

static const char er_bind_auth_kind;
static const char er_egress_auth_kind;
static const char er_tls_cred_kind;
static const char er_tls_trust_kind;

static void er_secure_zero(void* ptr, size_t len) {
  volatile uint8_t* p = (volatile uint8_t*)ptr;
  for (size_t i = 0; i < len; i++)
    p[i] = 0;
}

static char* er_strdup_nonnull(const char* s) {
  if (s == NULL)
    return NULL;
  size_t n = strlen(s);
  char* out = malloc(n + 1);
  ax_assume(out != NULL, "oom");
  memcpy(out, s, n + 1);
  return out;
}

static bool er_actor_allows_resources(const er_actor* a) {
  return a != NULL && a->t != NULL && !a->t->rplan_no_resources;
}

/* ── IP prefix and SSRF classification ─────────────────────────────────── */

static bool er_ip_prefix_matches(const er_ip_prefix* p, const er_ip_addr* ip) {
  if (p->addr.family != ip->family)
    return false;
  uint8_t max_bits = p->addr.family == ER_IP_V4 ? 32u : 128u;
  if (p->prefix_len > max_bits)
    return false;
  uint8_t full_bytes = p->prefix_len / 8u;
  uint8_t rem_bits = p->prefix_len % 8u;
  if (full_bytes > 0 && memcmp(p->addr.bytes, ip->bytes, full_bytes) != 0)
    return false;
  if (rem_bits > 0) {
    uint8_t mask = (uint8_t)(0xffu << (8u - rem_bits));
    if ((p->addr.bytes[full_bytes] & mask) != (ip->bytes[full_bytes] & mask))
      return false;
  }
  return true;
}

static bool er_ipv4_is_loopback(const uint8_t b[4]) {
  return b[0] == 127u;
}

static bool er_ipv4_is_private(const uint8_t b[4]) {
  if (b[0] == 0u) /* 0.0.0.0/8 unspecified */
    return true;
  if (b[0] == 10u) /* 10.0.0.0/8 RFC1918 */
    return true;
  if (b[0] == 100u && (b[1] & 0xc0u) == 64u) /* 100.64.0.0/10 CGNAT */
    return true;
  if (b[0] == 127u) /* 127.0.0.0/8 loopback */
    return true;
  if (b[0] == 169u && b[1] == 254u) /* 169.254.0.0/16 link-local / metadata */
    return true;
  if (b[0] == 172u && (b[1] & 0xf0u) == 16u) /* 172.16.0.0/12 RFC1918 */
    return true;
  if (b[0] == 192u && b[1] == 0u && b[2] == 0u) /* 192.0.0.0/24 IETF */
    return true;
  if (b[0] == 192u && b[1] == 168u) /* 192.168.0.0/16 RFC1918 */
    return true;
  if (b[0] == 198u && (b[1] & 0xfeu) == 18u) /* 198.18.0.0/15 benchmark */
    return true;
  if (b[0] >= 224u) /* 224.0.0.0/4 multicast + 240.0.0.0/4 reserved/broadcast */
    return true;
  return false;
}

static bool er_ipv6_is_v4_mapped(const uint8_t b[16]) {
  for (size_t i = 0; i < 10; i++)
    if (b[i] != 0u)
      return false;
  return b[10] == 0xffu && b[11] == 0xffu;
}

bool er_net_is_loopback_ip(const er_ip_addr* ip) {
  if (ip == NULL)
    return true;
  if (ip->family == ER_IP_V4)
    return er_ipv4_is_loopback(ip->bytes);
  if (ip->family == ER_IP_V6) {
    if (er_ipv6_is_v4_mapped(ip->bytes))
      return er_ipv4_is_loopback(ip->bytes + 12);
    for (size_t i = 0; i < 15; i++)
      if (ip->bytes[i] != 0u)
        return false;
    return ip->bytes[15] == 1u; /* ::1 */
  }
  return true;
}

bool er_net_is_private_ip(const er_ip_addr* ip) {
  if (ip == NULL)
    return true;
  if (ip->family == ER_IP_V4)
    return er_ipv4_is_private(ip->bytes);
  if (ip->family == ER_IP_V6) {
    const uint8_t* b = ip->bytes;
    if (er_ipv6_is_v4_mapped(b))
      return er_ipv4_is_private(b + 12);
    bool all_zero = true;
    for (size_t i = 0; i < 15; i++)
      if (b[i] != 0u)
        all_zero = false;
    if (all_zero && (b[15] == 0u || b[15] == 1u)) /* :: or ::1 */
      return true;
    if ((b[0] & 0xfeu) == 0xfcu) /* fc00::/7 ULA */
      return true;
    if (b[0] == 0xfeu && (b[1] & 0xc0u) == 0x80u) /* fe80::/10 link-local */
      return true;
    if (b[0] == 0xffu) /* ff00::/8 multicast */
      return true;
    if (b[0] == 0x01u && b[1] == 0x00u && b[2] == 0x00u && b[3] == 0x00u)
      return true; /* 100::/64 discard-only */
    return false;
  }
  return true;
}

/* ── Bind authority ────────────────────────────────────────────────────── */

typedef struct er_bind_unix_owned {
  char* dir_prefix;
  uint16_t max_permissions;
} er_bind_unix_owned;

typedef struct er_bind_auth_state {
  er_bind_tcp_rule* tcp_rules;
  size_t tcp_count;
  er_bind_unix_owned* unix_rules;
  size_t unix_count;
} er_bind_auth_state;

static void er_bind_auth_drop(void* ptr) {
  er_bind_auth_state* st = ptr;
  if (st == NULL)
    return;
  free(st->tcp_rules);
  for (size_t i = 0; i < st->unix_count; i++)
    free(st->unix_rules[i].dir_prefix);
  free(st->unix_rules);
  free(st);
}

pl_val er_net_bind_authority(er_scheduler* sys, pl_thread* t,
                             const er_bind_policy* policy) {
  ax_assume(sys != NULL && t != NULL && policy != NULL,
            "er_net_bind_authority: invalid arguments");
  er_bind_auth_state* st = calloc(1, sizeof(*st));
  ax_assume(st != NULL, "oom");
  if (policy->tcp_rule_count > 0) {
    ax_assume(policy->tcp_rules != NULL, "missing tcp_rules");
    st->tcp_rules = malloc(policy->tcp_rule_count * sizeof(*st->tcp_rules));
    ax_assume(st->tcp_rules != NULL, "oom");
    memcpy(st->tcp_rules, policy->tcp_rules,
           policy->tcp_rule_count * sizeof(*st->tcp_rules));
    st->tcp_count = policy->tcp_rule_count;
  }
  if (policy->unix_rule_count > 0) {
    ax_assume(policy->unix_rules != NULL, "missing unix_rules");
    st->unix_rules = calloc(policy->unix_rule_count, sizeof(*st->unix_rules));
    ax_assume(st->unix_rules != NULL, "oom");
    for (size_t i = 0; i < policy->unix_rule_count; i++) {
      st->unix_rules[i].dir_prefix =
          er_strdup_nonnull(policy->unix_rules[i].dir_prefix);
      st->unix_rules[i].max_permissions = policy->unix_rules[i].max_permissions;
    }
    st->unix_count = policy->unix_rule_count;
  }
  return er_resource_new_shared(sys, t, &er_bind_auth_kind, st, NULL,
                                er_bind_auth_drop);
}

bool er_net_bind_check_tcp(const er_actor* a, pl_val auth, const er_ip_addr* ip,
                           uint16_t port, bool cleartext, bool udp) {
  if (!er_actor_allows_resources(a) || ip == NULL)
    return false;
  const er_bind_auth_state* st = er_resource_get(a, auth, &er_bind_auth_kind);
  if (st == NULL)
    return false;
  for (size_t i = 0; i < st->tcp_count; i++) {
    const er_bind_tcp_rule* r = &st->tcp_rules[i];
    if (port < r->port_min || port > r->port_max)
      continue;
    if (cleartext && !r->allow_cleartext)
      continue;
    if (udp && !r->allow_udp)
      continue;
    if (er_ip_prefix_matches(&r->prefix, ip))
      return true;
  }
  return false;
}

static bool er_path_has_dotdot(const char* path) {
  const char* p = path;
  while (*p != '\0') {
    while (*p == '/')
      p++;
    if (*p == '\0')
      break;
    const char* start = p;
    while (*p != '\0' && *p != '/')
      p++;
    size_t len = (size_t)(p - start);
    if ((len == 1 && start[0] == '.') ||
        (len == 2 && start[0] == '.' && start[1] == '.'))
      return true;
  }
  return false;
}

bool er_net_bind_check_unix(const er_actor* a, pl_val auth, const char* path,
                            uint16_t permissions) {
  if (!er_actor_allows_resources(a) || path == NULL || path[0] != '/' ||
      er_path_has_dotdot(path))
    return false;
  const er_bind_auth_state* st = er_resource_get(a, auth, &er_bind_auth_kind);
  if (st == NULL)
    return false;
  for (size_t i = 0; i < st->unix_count; i++) {
    const er_bind_unix_owned* r = &st->unix_rules[i];
    if (r->dir_prefix == NULL || r->dir_prefix[0] != '/')
      continue;
    if ((permissions & ~r->max_permissions) != 0)
      continue;
    size_t plen = strlen(r->dir_prefix);
    while (plen > 1 && r->dir_prefix[plen - 1] == '/')
      plen--;
    if (strncmp(path, r->dir_prefix, plen) != 0)
      continue;
    if (path[plen] == '/' && path[plen + 1] != '\0')
      return true;
  }
  return false;
}

/* ── Egress authority ──────────────────────────────────────────────────── */

typedef struct er_egress_rule_owned {
  uint32_t schemes;
  char* host;
  bool is_ip_rule;
  er_ip_prefix prefix;
  uint16_t port_min;
  uint16_t port_max;
} er_egress_rule_owned;

typedef struct er_egress_auth_state {
  er_egress_rule_owned* rules;
  size_t rule_count;
  bool allow_loopback;
  bool allow_private_ips;
} er_egress_auth_state;

static void er_egress_auth_drop(void* ptr) {
  er_egress_auth_state* st = ptr;
  if (st == NULL)
    return;
  for (size_t i = 0; i < st->rule_count; i++)
    free(st->rules[i].host);
  free(st->rules);
  free(st);
}

pl_val er_net_egress_authority(er_scheduler* sys, pl_thread* t,
                               const er_egress_policy* policy) {
  ax_assume(sys != NULL && t != NULL && policy != NULL,
            "er_net_egress_authority: invalid arguments");
  er_egress_auth_state* st = calloc(1, sizeof(*st));
  ax_assume(st != NULL, "oom");
  st->allow_loopback = policy->allow_loopback;
  st->allow_private_ips = policy->allow_private_ips;
  if (policy->rule_count > 0) {
    ax_assume(policy->rules != NULL, "missing egress rules");
    st->rules = calloc(policy->rule_count, sizeof(*st->rules));
    ax_assume(st->rules != NULL, "oom");
    for (size_t i = 0; i < policy->rule_count; i++) {
      st->rules[i].schemes = policy->rules[i].schemes;
      st->rules[i].host = er_strdup_nonnull(policy->rules[i].host);
      st->rules[i].is_ip_rule = policy->rules[i].is_ip_rule;
      st->rules[i].prefix = policy->rules[i].prefix;
      st->rules[i].port_min = policy->rules[i].port_min;
      st->rules[i].port_max = policy->rules[i].port_max;
    }
    st->rule_count = policy->rule_count;
  }
  return er_resource_new_shared(sys, t, &er_egress_auth_kind, st, NULL,
                                er_egress_auth_drop);
}

static bool er_ascii_eq_ci(const char* a, const char* b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
      return false;
  }
  return true;
}

static bool er_host_pattern_matches(const char* pattern, const char* host) {
  if (pattern == NULL)
    return true; /* wildcard any host */
  size_t plen = strlen(pattern);
  size_t hlen = strlen(host);
  if (hlen == 0 || plen == 0)
    return false;
  if (hlen > 0 && host[hlen - 1] == '.')
    hlen--; /* normalize trailing dot */
  if (plen > 2 && pattern[0] == '*' && pattern[1] == '.') {
    /* "*.example.com" matches "a.example.com" (must have a non-empty label). */
    const char* suffix = pattern + 1; /* ".example.com" */
    size_t slen = plen - 1;
    if (hlen <= slen)
      return false;
    return er_ascii_eq_ci(host + (hlen - slen), suffix, slen);
  }
  return hlen == plen && er_ascii_eq_ci(host, pattern, plen);
}

static bool er_egress_check_host_state(const er_egress_auth_state* st,
                                       uint32_t scheme, const char* host,
                                       uint16_t port) {
  if (st == NULL || host == NULL || host[0] == '\0' || port == 0 || scheme == 0)
    return false;
  for (size_t i = 0; i < st->rule_count; i++) {
    const er_egress_rule_owned* r = &st->rules[i];
    if (r->is_ip_rule)
      continue;
    if ((r->schemes & scheme) == 0)
      continue;
    if (port < r->port_min || port > r->port_max)
      continue;
    if (er_host_pattern_matches(r->host, host))
      return true;
  }
  return false;
}

static bool er_egress_check_ip_state(const er_egress_auth_state* st,
                                     uint32_t scheme, const er_ip_addr* ip,
                                     uint16_t port) {
  if (st == NULL || ip == NULL || port == 0 || scheme == 0)
    return false;
  if (er_net_is_loopback_ip(ip)) {
    if (!st->allow_loopback && !st->allow_private_ips)
      return false;
  } else if (er_net_is_private_ip(ip)) {
    if (!st->allow_private_ips)
      return false;
  }
  for (size_t i = 0; i < st->rule_count; i++) {
    const er_egress_rule_owned* r = &st->rules[i];
    if ((r->schemes & scheme) == 0)
      continue;
    if (port < r->port_min || port > r->port_max)
      continue;
    if (r->is_ip_rule) {
      if (er_ip_prefix_matches(&r->prefix, ip))
        return true;
    } else {
      /* Host-based rules permit dials to any resolved IP that passed the
       * loopback/private SSRF guard above. */
      return true;
    }
  }
  return false;
}

er_resource_status er_net_egress_retain(const er_actor* a, pl_val auth,
                                        er_resource** out_res) {
  if (out_res != NULL)
    *out_res = NULL;
  if (!er_actor_allows_resources(a))
    return ER_RES_ERR_REVOKED;
  return er_resource_lookup_retain(a, auth, &er_egress_auth_kind, out_res);
}

bool er_net_egress_check_host_res(const er_resource* res, uint32_t scheme,
                                  const char* host, uint16_t port) {
  if (!er_resource_is_alive(res) || res->kind != &er_egress_auth_kind)
    return false;
  return er_egress_check_host_state((const er_egress_auth_state*)res->state,
                                    scheme, host, port);
}

bool er_net_egress_check_ip_res(const er_resource* res, uint32_t scheme,
                                const er_ip_addr* ip, uint16_t port) {
  if (!er_resource_is_alive(res) || res->kind != &er_egress_auth_kind)
    return false;
  return er_egress_check_ip_state((const er_egress_auth_state*)res->state,
                                  scheme, ip, port);
}

bool er_net_egress_check_host(const er_actor* a, pl_val auth, uint32_t scheme,
                              const char* host, uint16_t port) {
  if (!er_actor_allows_resources(a))
    return false;
  const er_egress_auth_state* st =
      er_resource_get(a, auth, &er_egress_auth_kind);
  return er_egress_check_host_state(st, scheme, host, port);
}

bool er_net_egress_check_ip(const er_actor* a, pl_val auth, uint32_t scheme,
                            const er_ip_addr* ip, uint16_t port) {
  if (!er_actor_allows_resources(a))
    return false;
  const er_egress_auth_state* st =
      er_resource_get(a, auth, &er_egress_auth_kind);
  return er_egress_check_ip_state(st, scheme, ip, port);
}

/* ── TLS credentials & trust stores ────────────────────────────────────── */

typedef struct er_tls_cred_state {
  uint8_t* cert_pem;
  size_t cert_pem_len;
  uint8_t* key_pem;
  size_t key_pem_len;
} er_tls_cred_state;

static void er_tls_cred_close(void* ptr) {
  er_tls_cred_state* st = ptr;
  if (st != NULL && st->key_pem != NULL)
    er_secure_zero(st->key_pem, st->key_pem_len);
}

static void er_tls_cred_drop(void* ptr) {
  er_tls_cred_state* st = ptr;
  if (st == NULL)
    return;
  if (st->key_pem != NULL) {
    er_secure_zero(st->key_pem, st->key_pem_len);
    free(st->key_pem);
  }
  free(st->cert_pem);
  free(st);
}

pl_val er_net_tls_credential(er_scheduler* sys, pl_thread* t,
                             const er_tls_credential_spec* spec) {
  ax_assume(sys != NULL && t != NULL && spec != NULL &&
                spec->cert_pem != NULL && spec->cert_pem_len > 0 &&
                spec->key_pem != NULL && spec->key_pem_len > 0,
            "er_net_tls_credential: invalid spec");
  er_tls_cred_state* st = calloc(1, sizeof(*st));
  ax_assume(st != NULL, "oom");
  st->cert_pem = malloc(spec->cert_pem_len + 1);
  st->key_pem = malloc(spec->key_pem_len + 1);
  ax_assume(st->cert_pem != NULL && st->key_pem != NULL, "oom");
  memcpy(st->cert_pem, spec->cert_pem, spec->cert_pem_len);
  st->cert_pem[spec->cert_pem_len] = 0;
  st->cert_pem_len = spec->cert_pem_len;
  memcpy(st->key_pem, spec->key_pem, spec->key_pem_len);
  st->key_pem[spec->key_pem_len] = 0;
  st->key_pem_len = spec->key_pem_len;
  return er_resource_new_shared(sys, t, &er_tls_cred_kind, st,
                                er_tls_cred_close, er_tls_cred_drop);
}

er_resource_status er_net_tls_credential_lookup(const er_actor* a, pl_val cap,
                                                er_tls_credential_view* out) {
  if (out == NULL)
    return ER_RES_ERR_NOT_HANDLE;
  if (!er_actor_allows_resources(a))
    return ER_RES_ERR_REVOKED;
  void* state = NULL;
  er_resource_status st = er_resource_lookup(a, cap, &er_tls_cred_kind, &state);
  if (st != ER_RES_OK)
    return st;
  const er_tls_cred_state* cred = state;
  out->cert_pem = cred->cert_pem;
  out->cert_pem_len = cred->cert_pem_len;
  out->key_pem = cred->key_pem;
  out->key_pem_len = cred->key_pem_len;
  return ER_RES_OK;
}

bool er_net_tls_credential_get(const er_actor* a, pl_val cap,
                               er_tls_credential_view* out) {
  return er_net_tls_credential_lookup(a, cap, out) == ER_RES_OK;
}

typedef struct er_tls_trust_state {
  uint8_t* ca_pem;
  size_t ca_pem_len;
} er_tls_trust_state;

static void er_tls_trust_drop(void* ptr) {
  er_tls_trust_state* st = ptr;
  if (st == NULL)
    return;
  free(st->ca_pem);
  free(st);
}

pl_val er_net_tls_trust_store(er_scheduler* sys, pl_thread* t,
                              const uint8_t* ca_pem, size_t ca_pem_len) {
  ax_assume(sys != NULL && t != NULL && ca_pem != NULL && ca_pem_len > 0,
            "er_net_tls_trust_store: invalid PEM");
  er_tls_trust_state* st = calloc(1, sizeof(*st));
  ax_assume(st != NULL, "oom");
  st->ca_pem = malloc(ca_pem_len + 1);
  ax_assume(st->ca_pem != NULL, "oom");
  memcpy(st->ca_pem, ca_pem, ca_pem_len);
  st->ca_pem[ca_pem_len] = 0;
  st->ca_pem_len = ca_pem_len;
  return er_resource_new_shared(sys, t, &er_tls_trust_kind, st, NULL,
                                er_tls_trust_drop);
}

er_resource_status er_net_tls_trust_store_lookup(const er_actor* a, pl_val cap,
                                                 const uint8_t** out_pem,
                                                 size_t* out_len) {
  if (out_pem == NULL || out_len == NULL)
    return ER_RES_ERR_NOT_HANDLE;
  if (!er_actor_allows_resources(a))
    return ER_RES_ERR_REVOKED;
  void* state = NULL;
  er_resource_status st =
      er_resource_lookup(a, cap, &er_tls_trust_kind, &state);
  if (st != ER_RES_OK)
    return st;
  const er_tls_trust_state* trust = state;
  *out_pem = trust->ca_pem;
  *out_len = trust->ca_pem_len;
  return ER_RES_OK;
}

bool er_net_tls_trust_store_get(const er_actor* a, pl_val cap,
                                const uint8_t** out_pem, size_t* out_len) {
  return er_net_tls_trust_store_lookup(a, cap, out_pem, out_len) == ER_RES_OK;
}
