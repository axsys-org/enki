#ifdef ENKI_WASM

#include "internal.h"

#include <stdlib.h>
#include <string.h>

#include "axsys/allocator.h"
#include "axsys/ds.h"
#include "axsys/sha256.h"
#include "axsys/util.h"
#include "host_internal.h"
#include "plan/build.h"
#include "plan/canon.h"
#include "plan/host.h"
#include "plan/nat.h"
#include "plan/rplan.h"
#include "plan/store.h"
#include "plan/wasm_io.h"
#include "silo_internal.h"
#include "store_internal.h"

#define ARG(i) (t->vstack[ab + (i)])

static const pl_wasm_io* rp_need_io(pl_thread* t) {
  if (!pl_host_is_installed())
    pl_raise_msg(t, "op82 browser I/O is not configured");
  return pl_host_process_context();
}

static pl_val rp_want_nat(pl_thread* t, pl_val v) {
  if (!pl_is_nat(v))
    pl_raise_msg(t, "op82 expected nat");
  return v;
}

static uint8_t* rp_nat_bytes(pl_val v, bool drop_top, size_t* out_n) {
  size_t n = pl_nat_byte_len(v);
  if (drop_top && n > 0)
    n -= 1;
  uint8_t* b = malloc(n ? n : 1);
  ax_assume(b != NULL, "oom");
  for (size_t i = 0; i < n; i++)
    b[i] = pl_nat_byte_at(v, i);
  *out_n = n;
  return b;
}

static char* rp_nat_path(pl_val v) {
  size_t n = pl_nat_byte_len(v);
  char* p = malloc(n + 1);
  ax_assume(p != NULL, "oom");
  for (size_t i = 0; i < n; i++)
    p[i] = (char)pl_nat_byte_at(v, i);
  p[n] = '\0';
  return p;
}

static pl_val rp_bar(pl_thread* t, const uint8_t* b, size_t n) {
  uint8_t* bar = malloc(n + 1);
  ax_assume(bar != NULL, "oom");
  memcpy(bar, b, n);
  bar[n] = 0x01;
  pl_val out = pl_nat_from_bytes(t, bar, n + 1);
  free(bar);
  return out;
}

static bool rp_bar_size(pl_val v, size_t* out_n) {
  if (!pl_is_nat(v))
    return false;
  size_t n = pl_nat_byte_len(v);
  if (n == 0 || pl_nat_byte_at(v, n - 1) != 0x01)
    return false;
  *out_n = n - 1;
  return true;
}

/* ── rplan.h helpers ───────────────────────────────────────────────────── */

bool pl_rplan_mount_allowed(pl_file_mounts mounts, const char* prefix) {
  (void)mounts;
  (void)prefix;
  return false;
}

void pl_rplan_unix_tool(void) {}

bool pl_rplan_resolve_path(pl_thread* t, const char* path, bool writing,
                           char** out) {
  (void)t;
  (void)path;
  (void)writing;
  if (out != NULL)
    *out = NULL;
  return false;
}

bool pl_rplan_read_folder(pl_thread* t, pl_val path, pl_val* out) {
  rp_want_nat(t, path);
  if (out != NULL)
    *out = 0;
  return true;
}

pl_val pl_rplan_read_bat(pl_thread* t, pl_val path) {
  rp_want_nat(t, path);
  return 0;
}

/* ── op 82 direct I/O ──────────────────────────────────────────────────── */

pl_val pl_op82_input(pl_thread* t, size_t ab) {
  const pl_wasm_io* io = rp_need_io(t);
  uint64_t n64 = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  if (n64 > (1u << 26))
    n64 = 1u << 26;
  size_t n = (size_t)n64;
  uint8_t* buf = malloc(n ? n : 1);
  ax_assume(buf != NULL, "oom");
  size_t got = io->input != NULL ? io->input(io->ctx, buf, n) : 0;
  if (got > n)
    got = n;
  pl_val out = rp_bar(t, buf, got);
  free(buf);
  return out;
}

static pl_val rp_output(pl_thread* t, size_t ab, pl_wasm_io_channel channel,
                        bool drop_top) {
  const pl_wasm_io* io = rp_need_io(t);
  size_t n;
  uint8_t* b = rp_nat_bytes(rp_want_nat(t, ARG(0)), drop_top, &n);
  if (io->output != NULL)
    io->output(io->ctx, channel, b, n);
  free(b);
  return 0;
}

pl_val pl_op82_output(pl_thread* t, size_t ab) {
  return rp_output(t, ab, PL_WASM_IO_STDOUT, true);
}

pl_val pl_op82_warn(pl_thread* t, size_t ab) {
  return rp_output(t, ab, PL_WASM_IO_STDERR, true);
}

pl_val pl_op82_print(pl_thread* t, size_t ab) {
  return rp_output(t, ab, PL_WASM_IO_STDOUT, false);
}

pl_val pl_op82_read_file(pl_thread* t, size_t ab) {
  const pl_wasm_io* io = rp_need_io(t);
  if (io->read_file == NULL)
    return 0;
  char* path = rp_nat_path(rp_want_nat(t, ARG(0)));
  uint8_t* bytes = NULL;
  size_t len = 0;
  bool ok = io->read_file(io->ctx, pl_thread_host_scope(t), path, &bytes, &len);
  free(path);
  if (!ok)
    return 0;
  pl_val out = rp_bar(t, bytes, len);
  free(bytes);
  return out;
}

pl_val pl_op82_write_file(pl_thread* t, size_t ab) {
  const pl_wasm_io* io = rp_need_io(t);
  if (io->write_file == NULL)
    return 0;
  char* path = rp_nat_path(rp_want_nat(t, ARG(0)));
  size_t n;
  uint8_t* b = rp_nat_bytes(rp_want_nat(t, ARG(1)), true, &n);
  bool ok = io->write_file(io->ctx, pl_thread_host_scope(t), path, b, n);
  free(b);
  free(path);
  return ok ? 1 : 0;
}

static pl_val rp_nat_u64(pl_thread* t, uint64_t v) {
  if (v <= PL_NAT63_MAX)
    return (pl_val)v;
  uint8_t bytes[8];
  for (unsigned i = 0; i < 8; i++)
    bytes[i] = (uint8_t)(v >> (8u * i));
  return pl_nat_from_bytes(t, bytes, sizeof(bytes));
}

pl_val pl_op82_stamp(pl_thread* t, size_t ab) {
  const pl_wasm_io* io = rp_need_io(t);
  if (io->stamp == NULL)
    return 0;
  char* path = rp_nat_path(rp_want_nat(t, ARG(0)));
  uint64_t mtime = 0;
  bool ok = io->stamp(io->ctx, pl_thread_host_scope(t), path, &mtime);
  free(path);
  return ok ? rp_nat_u64(t, mtime) : 0;
}

pl_val pl_op82_now(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  const pl_wasm_io* io = rp_need_io(t);
  return io->now != NULL ? rp_nat_u64(t, io->now(io->ctx)) : 0;
}

static pl_val rp_unavailable(pl_thread* t, const char* msg) {
  pl_raise_msg(t, msg);
}

pl_val pl_op82_closefd(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}
pl_val pl_op82_listen(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}
pl_val pl_op82_accept(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}
pl_val pl_op82_connect(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}
pl_val pl_op82_read(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}
pl_val pl_op82_write(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  return rp_unavailable(t,
                        "op82 descriptor/network I/O is unavailable in WASM");
}

/* ── op 83 portable primitives (SHA-256 and pins-as-values) ────────────── */

pl_val pl_op83_sha256(pl_thread* t, size_t ab) {
  if (!pl_is_nat(ARG(0)) || !pl_is_nat(ARG(1))) {
    static const char msg[] = "Sha256: expected a nat buffer and byte length";
    pl_raise(t, pl_nat_from_bytes(t, (const uint8_t*)msg, sizeof(msg) - 1));
  }
  if (!pl_is_nat63(ARG(1)) || ARG(1) > (uint64_t)PL_HDR_META_MAX * 8) {
    static const char msg[] = "Sha256: length too large";
    pl_raise(t, pl_nat_from_bytes(t, (const uint8_t*)msg, sizeof(msg) - 1));
  }
  size_t len = (size_t)ARG(1);
  size_t nat_len = pl_nat_byte_len(ARG(0));
  size_t present = len < nat_len ? len : nat_len;

  ax_sha256_ctx state;
  ax_sha256_init(&state);
  if (present > 0) {
    uint64_t direct = ARG(0);
    const uint8_t* src = pl_is_nat63(ARG(0))
                             ? (const uint8_t*)&direct
                             : (const uint8_t*)pl_nat_limb_ptr(pl_ptr(ARG(0)));
    ax_sha256_update(&state, src, present);
  }
  if (len > present) {
    static const uint8_t zeros[1024] = {0};
    size_t rem = len - present;
    while (rem > 0) {
      size_t chunk = rem < sizeof(zeros) ? rem : sizeof(zeros);
      ax_sha256_update(&state, zeros, chunk);
      rem -= chunk;
    }
  }
  uint8_t digest[32];
  ax_sha256_final(&state, digest);
  return rp_bar(t, digest, sizeof(digest));
}

static void pin_observe(pl_thread* t, size_t ab, const char* name) {
  if (pl_as(PL_TAG_PIN, ARG(0)) == NULL) {
    pl_val pin = pl_pin(t, ARG(0));
    ARG(0) = pin;
  }
  if (pl_pin_is_hashed(ARG(0)))
    return;
  t->effect_epoch++;
  char err[192] = {0};
  if (!pl_store_save_pin(pl_heap_store(t->heap), ARG(0), NULL, err,
                         sizeof(err)))
    pl_raise_msgf(t, "%s: %s", name, err[0] != '\0' ? err : "store failure");
}

pl_val pl_op83_pin_hash(pl_thread* t, size_t ab) {
  pin_observe(t, ab, "PinHash");
  uint8_t digest[33];
  memcpy(digest, pl_pin_hash(ARG(0)), 32);
  digest[32] = 1;
  return pl_nat_from_bytes(t, digest, sizeof(digest));
}

pl_val pl_op83_pin_bytes(pl_thread* t, size_t ab) {
  pin_observe(t, ab, "PinBytes");
  pl_store* s = pl_heap_store(t->heap);
  pl_cell* p = pl_pin_resolved(pl_ptr(ARG(0)));
  uint8_t* bytes = NULL;
  size_t n = 0;
  if (s->format == PL_STORE_FORMAT_NATIVE_V1 ||
      s->format == PL_STORE_FORMAT_SILO_V1 ||
      s->format == PL_STORE_FORMAT_BUNDLE_V1) {
    uint8_t hash[32];
    char err[192] = {0};
    if (!pl_silo_encode_buffer(pl_pin_body(p), pl_pin_subpins(p),
                               pl_pin_npins(p), NULL, NULL, &bytes, &n, hash,
                               err, sizeof(err))) {
      ax_arrfree(bytes);
      pl_raise_msgf(t, "PinBytes: %s", err);
    }
    if (memcmp(hash, pl_pin_hash(ARG(0)), sizeof(hash)) != 0) {
      ax_arrfree(bytes);
      pl_raise_msg(t, "PinBytes: stream does not hash to the pin");
    }
  } else {
    char* text = pl_canonize(ax_allocator_system(), pl_pin_body(p), &n);
    ax_arrsetlen(bytes, n);
    memcpy(bytes, text, n);
    ax_free(ax_allocator_system(), text);
  }
  if (n >= (uint64_t)PL_HDR_META_MAX * 8) {
    ax_arrfree(bytes);
    pl_raise_msg(t, "PinBytes: output too large");
  }
  ax_arrpush(bytes, 1);
  pl_val out = pl_nat_from_bytes(t, bytes, n + 1);
  ax_arrfree(bytes);
  return out;
}

typedef struct rp_stream_reader {
  const uint8_t* b;
  size_t n;
  size_t pos;
} rp_stream_reader;

static bool rp_stream_read(void* ctx, uint8_t* bytes, size_t len) {
  rp_stream_reader* r = ctx;
  if (len > r->n - r->pos)
    return false;
  memcpy(bytes, r->b + r->pos, len);
  r->pos += len;
  return true;
}

static bool rp_stream_rewind(void* ctx) {
  rp_stream_reader* r = ctx;
  r->pos = 0;
  return true;
}

pl_val pl_op83_pin_from(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  size_t n;
  if (!rp_bar_size(ARG(0), &n))
    return 0;
  uint8_t* bytes = rp_nat_bytes(ARG(0), true, &n);
  char err[192] = {0};
  rp_stream_reader mem = {.b = bytes, .n = n, .pos = 0};
  pl_silo_reader reader = {.ctx = &mem,
                           .read = rp_stream_read,
                           .rewind = rp_stream_rewind,
                           .len = n,
                           .pos = 0};
  pl_silo_scan scan = {0};
  bool ok = pl_silo_scan_stream(&reader, true, &scan, err, sizeof(err));
  if (ok && scan.has_law)
    ok = false;
  pl_silo_scan_free(&scan);
  pl_val out = 0;
  if (ok)
    ok = pl_store_load_silo_stream(t, pl_heap_store(t->heap), bytes, n, &out,
                                   err, sizeof(err));
  free(bytes);
  return ok ? out : 0;
}

pl_val pl_op83_pin_names(pl_thread* t, size_t ab) {
  size_t n;
  if (!rp_bar_size(ARG(0), &n))
    return 0;
  uint8_t* bytes = rp_nat_bytes(ARG(0), true, &n);
  char err[192] = {0};
  rp_stream_reader mem = {.b = bytes, .n = n, .pos = 0};
  pl_silo_reader reader = {.ctx = &mem,
                           .read = rp_stream_read,
                           .rewind = rp_stream_rewind,
                           .len = n,
                           .pos = 0};
  pl_silo_scan scan = {0};
  bool ok = pl_silo_scan_stream(&reader, true, &scan, err, sizeof(err));
  free(bytes);
  if (!ok || scan.used_count == 0 || scan.used_count > UINT32_MAX) {
    pl_silo_scan_free(&scan);
    return 0;
  }
  uint32_t count = (uint32_t)scan.used_count;
  size_t base = t->vsp;
  for (uint32_t i = 0; i < count; i++)
    pl_vpush(t, rp_bar(t, scan.pins[scan.used[i]].b, 32));
  pl_silo_scan_free(&scan);
  pl_gc_reserve(t, PL_APP_CELLS(count));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, count, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

pl_val pl_op83_pin_parts(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  if (pl_as(PL_TAG_PIN, ARG(0)) == NULL)
    pl_raise_msg(t, "PinParts: expected a pin");
  uint8_t hash[32];
  char err[192] = {0};
  if (!pl_store_save_pin(pl_heap_store(t->heap), ARG(0), hash, err,
                         sizeof(err)))
    pl_raise_msgf(t, "PinParts: %s", err[0] != '\0' ? err : "store failure");
  pl_cell* p = pl_pin_resolved(pl_ptr(ARG(0)));
  uint32_t count = (uint32_t)pl_pin_npins(p);
  if (count == 0)
    return 0;
  size_t base = t->vsp;
  for (uint32_t i = 0; i < count; i++) {
    p = pl_pin_resolved(pl_ptr(ARG(0)));
    pl_vpush(t, pl_pin_subpins(p)[i]);
  }
  pl_gc_reserve(t, PL_APP_CELLS(count));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, count, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

/* ── op 83 native-library stubs (unavailable on zero-dependency WASM) ──── */

#define RP_WASM_UNAVAIL(fn, msg)                                               \
  pl_val fn(pl_thread* t, size_t ab) {                                         \
    AX_UNUSED(ab);                                                             \
    return rp_unavailable(t, msg);                                             \
  }

RP_WASM_UNAVAIL(pl_op83_blake3, "Blake3 is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_blake3_keyed, "Blake3Keyed is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_hmac_sha256, "HmacSha256 is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_ed25519_public_key,
                "Ed25519PublicKey is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_ed25519_sign, "Ed25519Sign is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_ed25519_verify, "Ed25519Verify is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_ed25519_add_scalar_pub,
                "Ed25519AddScalarPub is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_ed25519_add_scalar_sec,
                "Ed25519AddScalarSec is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_box_key, "BoxKey is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_secret_seal, "SecretSeal is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_secret_open, "SecretOpen is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_public_key,
                "Bip340PublicKey is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_keygen, "Bip340Keygen is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_sign, "Bip340Sign is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_verify, "Bip340Verify is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_tweak_secret_key,
                "Bip340TweakSecretKey is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_bip340_tweak_public_key,
                "Bip340TweakPublicKey is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_send_to, "SendTo is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_read_all, "ReadAll is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_entropy, "Entropy is unavailable in WASM")
RP_WASM_UNAVAIL(pl_op83_folder, "Folder is unavailable in WASM")

#endif
