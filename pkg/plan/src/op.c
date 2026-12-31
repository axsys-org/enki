#ifndef ENKI_WASM
#include <gmp.h>
#endif
#include <math.h>
#include "plan/bat.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "axsys/allocator.h"
#include "axsys/assume.h"
#include "axsys/base58.h"
#include "axsys/diag.h"
#include "plan/law_prof.h"
#include "axsys/sha256.h"
#include "axsys/util.h"
#include "gc2_internal.h"
#include "internal.h"
#include "plan/build.h"
#include "plan/canon.h"
#include "plan/debug.h"
#include "plan/value.h"
#include "plan/nat.h"
#include "plan/store.h"
#ifdef ENKI_WASM
#include "plan/host.h"
#include "plan/wasm_io.h"
#endif
#include "store_internal.h"

/*
 * Primops, normative semantics from the Haskell reference (Plan.hs).
 * op 0:  core PLAN ops (pin / law / case).
 * op 66: named extended ops.
 * op 82: rplan I/O (rplan.c) — RPLAN-mode gated.  Console/file/socket
 *        ops run inline; the actor ops are coordination effects that
 *        suspend the thread for an executor to service.
 * op 83: staging area for provisional primops whose PLAN-level semantics
 *        are not yet settled.  Includes local primitives and executor effects.
 */

#define ARG(i) (t->vstack[ab + (i)])

/* ── Small helpers ─────────────────────────────────────────────────────── */

/* Equal compares identity after both evaluator indirections and published
 * PIN-proxy indirections.  Save deliberately preserves the public proxy
 * values while making equal proxies point at one canonical store PIN; chase
 * that target here so those values still take Equal's pointer fast path. */
static pl_val pl_eq_resolve_pin(pl_val v) {
  pl_val target = pl_pin_proxy_target(pl_ptr(v));
  return target != 0 ? target : v;
}

/* ── op 0 / shared bodies ──────────────────────────────────────────────── */

static pl_val op_pin(pl_thread* t, size_t ab) {
  return pl_pin(t, ARG(0));
}

static pl_val op_law(pl_thread* t, size_t ab) {
  uint64_t arity = pl_nat_u64_clamp(pl_nat_coerce(ARG(0)));
  ax_assume(arity < PL_NAT63_MAX, "law arity out of range");
  arity += 1; /* reference: L (nat a + 1) m b */
  pl_gc_reserve(t, PL_LAW_CELLS);
  PL_GC_FORBID(t);
  pl_val r = pl_mk_law(t, arity, ARG(1), ARG(2));
  PL_GC_ALLOW(t);
  return r;
}

/* match p l a z m o — strict only in the scrutinee o. */
static pl_val op_elim(pl_thread* t, size_t ab) {
  pl_val o = ARG(5);
  if (pl_is_nat(o)) {
    if (o == 0)
      return ARG(3);
    pl_val om1 = pl_nat_dec(t, &ARG(5));
    pl_push_apply(t, om1);
    return ARG(4);
  }
  switch (pl_tag(o)) {
  case PL_TAG_PIN:
    pl_push_apply(t, pl_pin_body(pl_ptr(o)));
    return ARG(0);
  case PL_TAG_LAW: {
    pl_cell* lp = pl_ptr(o);
    uint64_t a = pl_law_arity(lp);
    ax_assume(a <= PL_NAT63_MAX, "law arity out of range");
    pl_push_apply(t, pl_law_body(lp));
    pl_push_apply(t, pl_law_name(lp));
    pl_push_apply(t, a);
    return ARG(1);
  }
  case PL_TAG_APP: {
    pl_cell* p = pl_ptr(o);
    uint32_t n = pl_app_n(p);
    pl_val ini, last;
    if (n == 1) {
      ini = pl_app_head(p);
      last = pl_app_args(p)[0];
    } else {
      pl_gc_reserve(t, PL_APP_CELLS(n - 1));
      PL_GC_FORBID(t);
      ini = pl_mk_app_take(t, ARG(5), n - 1);
      PL_GC_ALLOW(t);
      last = pl_app_args(pl_ptr(ARG(5)))[n - 1];
    }
    pl_push_apply(t, last);
    pl_push_apply(t, ini);
    return ARG(2);
  }
  case PL_TAG_HANDLE:
    pl_raise_msg(t, "Elim: opaque handle");
  default:
    ax_abort("match: bad scrutinee tag");
  }
}

/* ── Arithmetic / bit ops ──────────────────────────────────────────────── */

#define COERCE(i) (ARG(i) = pl_nat_coerce(ARG(i)))

static pl_val op_inc(pl_thread* t, size_t ab) {
  COERCE(0);
  return pl_nat_inc(t, &ARG(0));
}
static pl_val op_dec(pl_thread* t, size_t ab) {
  COERCE(0);
  return pl_nat_dec(t, &ARG(0));
}
static pl_val op_add(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_add(t, &ARG(0), &ARG(1));
}
static pl_val op_sub(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_sub(t, &ARG(0), &ARG(1));
}
static pl_val op_mul(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_mul(t, &ARG(0), &ARG(1));
}
static pl_val op_div(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_div(t, &ARG(0), &ARG(1));
}
static pl_val op_mod(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_mod(t, &ARG(0), &ARG(1));
}
static pl_val op_rsh(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_rsh(t, &ARG(0), &ARG(1));
}
static pl_val op_lsh(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_lsh(t, &ARG(0), &ARG(1));
}
static pl_val op_bex(pl_thread* t, size_t ab) {
  COERCE(0);
  return pl_nat_bex(t, &ARG(0));
}
static pl_val op_test(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_test_bit(ARG(0), ARG(1)) ? 1 : 0;
}
static pl_val op_set(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_set_bit(t, &ARG(0), &ARG(1));
}
static pl_val op_clear(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_clear_bit(t, &ARG(0), &ARG(1));
}
static pl_val op_nib(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  uint64_t i = pl_nat_u64_clamp(ARG(0));
  uint8_t byte = pl_nat_byte_at(ARG(1), i / 2);
  return (byte >> (4 * (i % 2))) & 0xF;
}
static pl_val op_load8(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_byte_at(ARG(1), pl_nat_u64_clamp(ARG(0)));
}

static pl_val op_loadvar(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  COERCE(2);
  return pl_nat_load_var(t, &ARG(0), &ARG(1), &ARG(2));
}

static pl_val op_store8(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  COERCE(2);
  return pl_nat_store_byte(t, &ARG(0), &ARG(1), &ARG(2));
}
static pl_val op_trunc(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_trunc(t, &ARG(0), &ARG(1));
}
static pl_val op_trunc_k(pl_thread* t, size_t ab, uint64_t w) {
  COERCE(0);
  pl_val width = w;
  return pl_nat_trunc(t, &width, &ARG(0));
}
static pl_val op_trunc8(pl_thread* t, size_t ab) {
  return op_trunc_k(t, ab, 8);
}
static pl_val op_trunc16(pl_thread* t, size_t ab) {
  return op_trunc_k(t, ab, 16);
}
static pl_val op_trunc32(pl_thread* t, size_t ab) {
  return op_trunc_k(t, ab, 32);
}
static pl_val op_trunc64(pl_thread* t, size_t ab) {
  return op_trunc_k(t, ab, 64);
}
static pl_val op_bits(pl_thread* t, size_t ab) {
  COERCE(0);
  AX_UNUSED(t);
  return pl_nat_bit_len(ARG(0));
}
static pl_val op_bytes(pl_thread* t, size_t ab) {
  COERCE(0);
  AX_UNUSED(t);
  return pl_nat_byte_len(ARG(0));
}

/* ── Byte scanning / cord trees ───────────────────────────────────────── */

/* scan8 src start class-mask polarity */
static pl_val op_scan8(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  COERCE(2);
  COERCE(3);

  size_t src_len = pl_nat_byte_len(ARG(0));
  uint64_t start = pl_nat_u64_clamp(ARG(1));
  bool polarity = ARG(3) != 0;
  size_t end = 0;
  size_t newlines = 0;
  size_t final_column = 0;
  bool preserve_start = start >= (uint64_t)src_len;

  if (!preserve_start) {
    /* Hoist the 256-bit class mask and the source limbs out of the loop:
     * nothing below allocates, so the limb pointer stays valid.  Bytes are
     * little-endian within limbs, so byte i lives in limb i/8. */
    uint64_t cls[4];
    for (size_t k = 0; k < 4; k++)
      cls[k] = pl_nat_limb_at(ARG(2), k);
    uint64_t src_word = ARG(0);
    const uint64_t* limbs =
        pl_is_nat63(ARG(0)) ? &src_word : pl_nat_limb_ptr(pl_ptr(ARG(0)));
    end = (size_t)start;
    while (end < src_len) {
      uint8_t byte = (uint8_t)(limbs[end / 8] >> ((end % 8) * 8));
      bool in_class = ((cls[byte / 64u] >> (byte % 64u)) & 1u) != 0;
      if (in_class != polarity)
        break;
      end++;
      if (byte == '\n') {
        newlines++;
        final_column = 0;
      } else {
        final_column++;
      }
    }
  }

  pl_gc_reserve(t, PL_APP_CELLS(3));
  PL_GC_FORBID(t);
  pl_val fields[3] = {
      preserve_start ? ARG(1) : pl_mk_nat_u64(t, (uint64_t)end),
      pl_mk_nat_u64(t, (uint64_t)newlines),
      pl_mk_nat_u64(t, (uint64_t)final_column),
  };
  pl_val out = pl_mk_app_from(t, 0, 3, fields);
  PL_GC_ALLOW(t);
  return out;
}

/* CordTree/BAT flattening is deliberately bounded by the nat representation.
 * Streaming consumers use the same validated cursor without this bound. */
static pl_val op_strtree(pl_thread* t, size_t ab) {
  pl_bat_cursor c;
  if (!pl_bat_open(&c, ARG(0)))
    return 0;
  if (c.length > (uint64_t)PL_HDR_META_MAX * 8) {
    pl_bat_close(&c);
    pl_raise_msg(t, "StrTree: output too large");
  }
  size_t n = (size_t)c.length;
  uint8_t* bytes = malloc(n ? n : 1);
  if (!bytes) {
    pl_bat_close(&c);
    pl_raise_msg(t, "StrTree: temporary allocation failed");
  }
  pl_bat_read(&c, bytes, n);
  pl_bat_close(&c);
  pl_val out = pl_nat_from_bytes(t, bytes, n);
  free(bytes);
  return out;
}

static pl_val op_bateq(pl_thread* t, size_t ab) {
  pl_bat_cursor a, b;
  if (!pl_bat_open(&a, ARG(0)))
    return 0;
  if (!pl_bat_open(&b, ARG(1))) {
    pl_bat_close(&a);
    return 0;
  }
  bool equal = a.length == b.length;
  uint8_t x[16384], y[16384];
  while (equal) {
    size_t n = pl_bat_read(&a, x, sizeof(x));
    if (!n)
      break;
    equal = pl_bat_read(&b, y, n) == n && memcmp(x, y, n) == 0;
  }
  pl_bat_close(&a);
  pl_bat_close(&b);
  return equal;
}

static pl_val op_bathash(pl_thread* t, size_t ab) {
  pl_bat_cursor c;
  if (!pl_bat_open(&c, ARG(0))) {
    static const char message[] = "BatHash: malformed BAT";
    pl_raise(
        t, pl_nat_from_bytes(t, (const uint8_t*)message, sizeof(message) - 1));
  }
  ax_sha256_ctx state;
  ax_sha256_init(&state);
  uint8_t buf[16384], digest[33];
  size_t n;
  while ((n = pl_bat_read(&c, buf, sizeof(buf))) != 0)
    ax_sha256_update(&state, buf, n);
  pl_bat_close(&c);
  ax_sha256_final(&state, digest);
  digest[32] = 1; /* same byte-bar convention as Sha256 */
  return pl_nat_from_bytes(t, digest, sizeof(digest));
}

/* ── Comparisons ───────────────────────────────────────────────────────── */

static int nat_cmp_args(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_cmp(ARG(0), ARG(1));
}
static pl_val op_eq(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_eq(ARG(0), ARG(1)) ? 1 : 0;
}
static pl_val op_ne(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  return pl_nat_eq(ARG(0), ARG(1)) ? 0 : 1;
}
static pl_val op_lt(pl_thread* t, size_t ab) {
  return nat_cmp_args(t, ab) < 0 ? 1 : 0;
}
static pl_val op_le(pl_thread* t, size_t ab) {
  return nat_cmp_args(t, ab) <= 0 ? 1 : 0;
}
static pl_val op_gt(pl_thread* t, size_t ab) {
  return nat_cmp_args(t, ab) > 0 ? 1 : 0;
}
static pl_val op_ge(pl_thread* t, size_t ab) {
  return nat_cmp_args(t, ab) >= 0 ? 1 : 0;
}
static pl_val op_cmp(pl_thread* t, size_t ab) {
  int c = nat_cmp_args(t, ab);
  return c < 0 ? 0 : (c == 0 ? 1 : 2);
}

/* ── Booleans / branches (laziness boundaries) ─────────────────────────── */

static pl_val op_nil(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) == 0 ? 1 : 0;
}
static pl_val op_truth(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) == 0 ? 0 : 1;
}
static pl_val op_or(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) == 0 ? ARG(1) : ARG(0);
}
static pl_val op_and(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) == 0 ? 0 : ARG(1);
}
static pl_val op_nor(pl_thread* t, size_t ab) {
  if (ARG(0) != 0)
    return 0;
  /* conditional strictness through a frame: the machine forces y
   * at depth 0 and the F_NIL frame maps it to planNil y */
  pl_frame* fr = pl_fpush(t);
  fr->kind = PL_F_NIL;
  return ARG(1);
}
static pl_val op_if(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) != 0 ? ARG(1) : ARG(2);
}
static pl_val op_ifz(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(0) == 0 ? ARG(1) : ARG(2);
}

/* CaseK x b0 .. b(K-2) fb — strict ONLY in the scrutinee. */
static pl_val op_case_k(pl_thread* t, size_t ab, uint32_t argc) {
  AX_UNUSED(t);
  pl_val x = ARG(0);
  if (pl_is_nat63(x) && x < argc - 2)
    return ARG(1 + x);
  return ARG(argc - 1);
}
#define DEF_CASE(K, ARGC)                                                      \
  static pl_val op_case##K(pl_thread* t, size_t ab) {                          \
    return op_case_k(t, ab, ARGC);                                             \
  }
DEF_CASE(2, 3)
DEF_CASE(3, 4)
DEF_CASE(4, 5)
DEF_CASE(5, 6)
DEF_CASE(6, 7)
DEF_CASE(7, 8)
DEF_CASE(8, 9)
DEF_CASE(9, 10)
DEF_CASE(10, 11)
DEF_CASE(11, 12)
DEF_CASE(12, 13)
DEF_CASE(13, 14)
DEF_CASE(14, 15)
DEF_CASE(15, 16)
DEF_CASE(16, 17)

/* Case ix cs f */
static pl_val op_case(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* cp = pl_as(PL_TAG_APP, ARG(1));
  if (cp != NULL && pl_is_nat63(ARG(0)) && ARG(0) < pl_app_n(cp))
    return pl_app_args(cp)[ARG(0)];
  return ARG(2);
}

/* ── Inspection ────────────────────────────────────────────────────────── */

static pl_val op_type(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_val x = ARG(0);
  if (pl_is_nat(x))
    return 0;
  switch (pl_tag(x)) {
  case PL_TAG_PIN:
    return 1;
  case PL_TAG_LAW:
    return 2;
  case PL_TAG_APP:
    return 3;
  case PL_TAG_HANDLE:
    return 4;
  default:
    return 0;
  }
}
static pl_val op_is_pin(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return pl_as(PL_TAG_PIN, ARG(0)) != NULL ? 1 : 0;
}
static pl_val op_is_law(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return pl_as(PL_TAG_LAW, ARG(0)) != NULL ? 1 : 0;
}
static pl_val op_is_app(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return pl_as(PL_TAG_APP, ARG(0)) != NULL ? 1 : 0;
}
static pl_val op_is_nat(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return pl_is_nat(ARG(0)) ? 1 : 0;
}
static pl_val op_nat(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return pl_nat_coerce(ARG(0));
}
static pl_val op_arity(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* lp = pl_as(PL_TAG_LAW, ARG(0));
  return lp != NULL ? pl_law_arity(lp) : 0;
}
static pl_val op_name(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* lp = pl_as(PL_TAG_LAW, ARG(0));
  return lp != NULL ? pl_law_name(lp) : 0;
}
static pl_val op_body(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* lp = pl_as(PL_TAG_LAW, ARG(0));
  return lp != NULL ? pl_law_body(lp) : 0;
}
static pl_val op_unpin(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* pp = pl_as(PL_TAG_PIN, ARG(0));
  return pp != NULL ? pl_pin_body(pp) : 0;
}

/* ── Rows ──────────────────────────────────────────────────────────────── */

static pl_val op_sz(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(0));
  return p != NULL ? pl_app_n(p) : 0;
}
static pl_val op_hd(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(0));
  return p != NULL ? pl_app_head(p) : ARG(0);
}
static pl_val op_last(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(0));
  return p != NULL ? pl_app_args(p)[pl_app_n(p) - 1] : 0;
}
static pl_val op_init(pl_thread* t, size_t ab) {
  pl_cell* p = pl_as(PL_TAG_APP, ARG(0));
  if (p == NULL)
    return 0;
  uint32_t n = pl_app_n(p);
  if (n == 1)
    return pl_app_head(p);
  pl_gc_reserve(t, PL_APP_CELLS(n - 1));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_take(t, ARG(0), n - 1);
  PL_GC_ALLOW(t);
  return r;
}
static pl_val op_ix(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  COERCE(0);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(1));
  uint64_t i = pl_nat_u64_clamp(ARG(0));
  if (p != NULL && i < pl_app_n(p))
    return pl_app_args(p)[i];
  return 0;
}
static pl_val op_ix_k(pl_thread* t, size_t ab, uint64_t i) {
  AX_UNUSED(t);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(0));
  if (p == NULL)
    return 0;
  if (i == 0)
    return pl_app_args(p)[0];
  return i < pl_app_n(p) ? pl_app_args(p)[i] : 0;
}
#define DEF_IX(K)                                                              \
  static pl_val op_ix##K(pl_thread* t, size_t ab) {                            \
    return op_ix_k(t, ab, K);                                                  \
  }
DEF_IX(0)
DEF_IX(1)
DEF_IX(2)
DEF_IX(3)
DEF_IX(4)
DEF_IX(5)
DEF_IX(6)
DEF_IX(7)

/* planUp: functional update of slot i; v stays lazy. */
static pl_val op_up(pl_thread* t, size_t ab) {
  COERCE(0);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(2));
  uint64_t i = pl_nat_u64_clamp(ARG(0));
  if (p == NULL || i >= pl_app_n(p))
    return ARG(2);
  uint32_t n = pl_app_n(p);
  pl_gc_reserve(t, PL_APP_CELLS(n));
  PL_GC_FORBID(t);
  pl_cell* sp = pl_ptr(ARG(2));
  pl_val r = pl_mk_app_from(t, pl_app_head(sp), n, pl_app_args(sp));
  pl_app_args(pl_ptr(r))[i] = ARG(1);
  PL_GC_ALLOW(t);
  return r;
}

/* planSlice o n v — note the result head is N 0. */
static pl_val op_slice(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  pl_cell* p = pl_as(PL_TAG_APP, ARG(2));
  if (p == NULL)
    return 0;
  uint64_t o = pl_nat_u64_clamp(ARG(0));
  uint64_t n = pl_nat_u64_clamp(ARG(1));
  uint64_t sz = pl_app_n(p);
  if (o > sz)
    return 0;
  uint64_t rsz = sz - o < n ? sz - o : n;
  if (rsz == 0)
    return 0;
  /* Slice resets the result head to 0.  A complete slice of a row that
   * already has that head is therefore the exact result. */
  if (o == 0 && rsz == sz && pl_app_head(p) == 0)
    return ARG(2);
  pl_gc_reserve(t, PL_APP_CELLS(rsz));
  PL_GC_FORBID(t);
  pl_val r =
      pl_mk_app_from(t, 0, (uint32_t)rsz, pl_app_args(pl_ptr(ARG(2))) + o);
  PL_GC_ALLOW(t);
  return r;
}

/* planWeld x y — concatenate rows under head 0; an empty result is 0. */
static pl_val op_weld(pl_thread* t, size_t ab) {
  pl_cell* xp = pl_as(PL_TAG_APP, ARG(0));
  pl_cell* yp = pl_as(PL_TAG_APP, ARG(1));
  uint32_t nx = xp ? pl_app_n(xp) : 0;
  uint32_t ny = yp ? pl_app_n(yp) : 0;
  if (nx == 0 && ny == 0)
    return 0;
  pl_gc_reserve(t, PL_APP_CELLS(nx + ny));
  PL_GC_FORBID(t);
  pl_cell* p = pl_bump(t, PL_APP_CELLS(nx + ny));
  pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(nx + ny));
  p[0] = pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(nx + ny));
  p[1] = 0;
  xp = pl_as(PL_TAG_APP, ARG(0));
  yp = pl_as(PL_TAG_APP, ARG(1));
  if (nx)
    memcpy(p + 2, pl_app_args(xp), nx * sizeof(pl_val));
  if (ny)
    memcpy(p + 2 + nx, pl_app_args(yp), ny * sizeof(pl_val));
  PL_GC_ALLOW(t);
  return pl_make(PL_TAG_APP, p);
}

/* planRep hd item sz — item replicated unforced. */
static pl_val op_rep(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(2);
  uint64_t n = pl_nat_u64_clamp(ARG(2));
  if (n == 0)
    return ARG(0);
  ax_assume(n < (1u << 24), "Rep size too large");
  pl_gc_reserve(t, PL_APP_CELLS(n));
  PL_GC_FORBID(t);
  pl_cell* p = pl_bump(t, PL_APP_CELLS(n));
  pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(n));
  p[0] = pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(n));
  p[1] = ARG(0);
  for (uint64_t i = 0; i < n; i++)
    p[2 + i] = ARG(1);
  PL_GC_ALLOW(t);
  return pl_make(PL_TAG_APP, p);
}

/*
 * planRow hd sz xs — elements stay LAZY: element k is the unforced
 * `Ix0 (Ix1^k xs)`.  Encoded with the store-resident ix0/ix1 law-body
 * expressions over tiny shared envs (see pl_store_ix?_expr).
 */
static pl_val op_row(pl_thread* t, size_t ab) {
  COERCE(0);
  COERCE(1);
  uint64_t n = pl_nat_u64_clamp(ARG(1));
  if (n == 0)
    return ARG(0);
  ax_assume(n < (1u << 22), "Row size too large");
  pl_store* s = pl_heap_store(t->heap);
  ax_assume(s != NULL, "Row requires a store");
  size_t per = PL_ENV_CELLS(2) + 2 * PL_THUNK_CELLS;
  pl_gc_reserve(t, n * per + PL_APP_CELLS(n));
  pl_val ix0e = pl_store_ix0_expr(s);
  pl_val ix1e = pl_store_ix1_expr(s);
  PL_GC_FORBID(t);
  pl_cell* p = pl_bump(t, PL_APP_CELLS(n));
  pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(n));
  p[0] = pl_hdr_make(PL_K_APP, 0, 0, PL_APP_CELLS(n));
  p[1] = ARG(0);
  pl_val prefix = ARG(2);
  for (uint64_t k = 0; k < n; k++) {
    pl_val env = pl_mk_env(t, 2);
    pl_env_slots(pl_ptr(env))[1] = prefix;
    p[2 + k] = pl_mk_thunk(t, env, ix0e);
    if (k + 1 < n)
      prefix = pl_mk_thunk(t, env, ix1e);
  }
  PL_GC_ALLOW(t);
  return pl_make(PL_TAG_APP, p);
}

/* planCoup hd x */
static pl_val op_coup(pl_thread* t, size_t ab) {
  pl_cell* xp = pl_as(PL_TAG_APP, ARG(1));
  if (xp == NULL)
    return ARG(0);
  uint32_t n = pl_app_n(xp);
  if (pl_arity(ARG(0)) > n) {
    pl_gc_reserve(t, PL_APP_CELLS(n));
    PL_GC_FORBID(t);
    xp = pl_ptr(ARG(1));
    pl_val r = pl_mk_app_from(t, ARG(0), n, pl_app_args(xp));
    PL_GC_ALLOW(t);
    return r;
  }
  /* apple (hd : args): fold the applications through the machine */
  for (uint32_t i = n; i > 0; i--)
    pl_push_apply(t, pl_app_args(xp)[i - 1]);
  return ARG(0);
}

/* ── Forcing / sequencing ──────────────────────────────────────────────── */

static pl_val op_seq(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(1);
}
static pl_val op_seq2(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(2);
}
static pl_val op_seq3(pl_thread* t, size_t ab) {
  AX_UNUSED(t);
  return ARG(3);
}
static pl_val op_sap(pl_thread* t, size_t ab) {
  pl_push_apply(t, ARG(1));
  return ARG(0);
}
static pl_val op_sap2(pl_thread* t, size_t ab) {
  pl_push_apply(t, ARG(2));
  pl_push_apply(t, ARG(1));
  return ARG(0);
}
static pl_val op_force(pl_thread* t, size_t ab) {
  pl_push_nf(t);
  return ARG(0);
}
static pl_val op_deepseq(pl_thread* t, size_t ab) {
  pl_push_seq(t, ARG(1));
  pl_push_nf(t);
  return ARG(0);
}

/* ── Exceptions ────────────────────────────────────────────────────────── */

static pl_val op_throw(pl_thread* t, size_t ab) {
  pl_raise(t, ARG(0)); /* arg 0 already deeply forced (deep flag) */
}

/*
 * Frame-based Try: push the F_TRY
 * barrier, then drive force (f % x) through the machine itself.  The
 * success/exception wrapping lives in the trampoline (F_TRY return
 * case, pl_run_caught), so suspension, fuel yields, and blocking
 * coordination effects all work beneath a Try.
 */
static pl_val op_try(pl_thread* t, size_t ab) {
  pl_frame* fr = pl_fpush(t);
  fr->kind = PL_F_TRY;
  fr->argbase = (uint32_t)(ab - 1); /* vsp to restore on exn delivery */
  fr->profile_mark = t->profile_next_generation;
  pl_push_nf(t);
  pl_push_apply(t, ARG(1));
  return ARG(0);
}

static pl_val op_try_timed(pl_thread* t, size_t ab) {
  pl_push_try_timed(t, pl_nat_u64_clamp(pl_nat_coerce(ARG(0))),
                    (uint32_t)(ab - 1));
  pl_push_nf(t);
  pl_push_apply(t, ARG(2));
  return ARG(1);
}

/* Manual local-heap Cheney GC (op 83 GCCollect min_alloc_bytes):
 *   min_alloc_bytes == 0: collect unconditionally now.
 *   min_alloc_bytes  > 0: collect only when bytes allocated since the last GC
 *                         (used - live_cells) >= min_alloc_bytes.
 * Returns post-collection live bytes (> 0 when collected, 0 when skipped). */
static pl_val op_gc_collect(pl_thread* t, size_t ab) {
  uint64_t min_bytes = pl_nat_u64_clamp(pl_nat_coerce(ARG(0)));
  pl_heap* h = t->heap;
  size_t used_cells = (size_t)(h->free - h->from);
  size_t alloc_cells =
      used_cells > h->live_cells ? used_cells - h->live_cells : 0;
  bool diag = ax_diag_enabled();
  uint64_t t0 = diag ? ax_diag_now_ns() : 0;
  if (min_bytes > 0 && alloc_cells * sizeof(pl_cell) < min_bytes) {
    if (diag && ax_diag_level() >= 2) {
      uint64_t t1 = ax_diag_now_ns();
      ax_diag_emit_at(t1, AX_DCAT_GC, AX_DK_GC1_MANUAL, AX_DPH_COMPLETE,
                      t1 - t0, min_bytes, 0,
                      (uint64_t)(used_cells * sizeof(pl_cell)));
    }
    return 0;
  }
  pl_gc_collect_now(t);
  uint64_t live_bytes = (uint64_t)pl_gc_live_cells(t->heap) * sizeof(pl_cell);
  if (diag) {
    uint64_t t1 = ax_diag_now_ns();
    ax_diag_emit_at(t1, AX_DCAT_GC, AX_DK_GC1_MANUAL, AX_DPH_COMPLETE, t1 - t0,
                    min_bytes, 1, (uint64_t)(used_cells * sizeof(pl_cell)));
  }
  pl_gc_reserve(t, PL_NAT_CELLS(1));
  return pl_mk_nat_u64(t, live_bytes ? live_bytes : 1u);
}

/*
 * (Memo f x) ≡ (f x), unconditionally — the identity on application
 * (spec: doc/sigoflaw-memo-spec.md).  When both args are canonical
 * hashed pins the runtime may serve the pair from the machine-global
 * nat cache: probe here, and on a miss run the application beneath an
 * F_MEMO barrier — ret_memo records the result only if it is a nat63
 * and the thread's effect epoch never moved (caching may skip work,
 * never effects).  Purity of f is the caller's contract; anything
 * uncacheable — raw laws, unsaved pins, non-nat results — simply
 * evaluates as a plain application.
 */
static pl_val op_memo(pl_thread* t, size_t ab) {
  pl_val f = pl_resolve(ARG(0));
  pl_val x = pl_resolve(ARG(1));
  const uint8_t* fh = pl_as(PL_TAG_PIN, f) != NULL ? pl_pin_hash(f) : NULL;
  const uint8_t* xh = pl_as(PL_TAG_PIN, x) != NULL ? pl_pin_hash(x) : NULL;
  if (fh != NULL && xh != NULL) {
    uint64_t cached;
    if (pl_memo_probe(fh, xh, &cached))
      return (pl_val)cached;
    pl_frame* fr = pl_fpush(t);
    fr->kind = PL_F_MEMO;
    fr->a = f;
    fr->b = x;
    fr->epoch = t->effect_epoch;
  }
  pl_push_apply(t, x);
  return f;
}

/* ── Misc ──────────────────────────────────────────────────────────────── */

static pl_val op_trace(pl_thread* t, size_t ab) {
  t->effect_epoch++; /* observable output: never cached across (F_MEMO) */
  /* arg 0 deep via mask: the reference shows the value deeply */
  char* s = pl_show_val(ax_allocator_system(), ARG(0), NULL);
  fprintf(stderr, "%s\n", s);
  ax_free(ax_allocator_system(), s);
  return ARG(1);
}

/*
 * Structural equality over already-normal values, driven by an
 * explicit worklist instead of C recursion: op-66 Equal runs on
 * arbitrarily deep data (the compiler compares whole IR trees for its
 * fixed point), so graph depth must never translate into C stack
 * depth.  The worklist holds bare pl_vals with no GC protection —
 * legal only because nothing here allocates on the PLAN heap; both roots
 * stay live on the caller's vstack.
 */
typedef struct {
  pl_val a, b;
  bool publish; /* after a successful body comparison: proxy a -> canonical b */
} pl_eq_pair;

typedef struct {
  pl_eq_pair* items;
  size_t n, cap;
  pl_eq_pair inline_buf[64];
} pl_eq_stack;

static void pl_eq_push(pl_eq_stack* s, pl_val a, pl_val b) {
  if (s->n == s->cap) {
    size_t cap2 = s->cap * 2;
    if (s->items == s->inline_buf) {
      pl_eq_pair* grown = malloc(cap2 * sizeof(pl_eq_pair));
      ax_assume(grown != NULL, "oom");
      memcpy(grown, s->items, s->n * sizeof(pl_eq_pair));
      s->items = grown;
    } else {
      s->items = realloc(s->items, cap2 * sizeof(pl_eq_pair));
      ax_assume(s->items != NULL, "oom");
    }
    s->cap = cap2;
  }
  s->items[s->n++] = (pl_eq_pair){.a = a, .b = b};
}

static void pl_eq_publish(pl_store* store, pl_val proxy, pl_val target) {
  target = pl_eq_resolve_pin(target);
  if (store == NULL || !pl_store_owns(store, target))
    return;
  /* Serialize with Save/Ice and other Equal publications.  Another thread
   * may already have resolved a shared store proxy while we compared it. */
  pl_store_save_lock(store);
  pl_cell* p = pl_ptr(proxy);
  if (pl_pin_is_proxy(p) && pl_pin_proxy_target(p) == 0) {
    if (pl_store_owns(store, proxy))
      pl_gc2_satb_keep(store, (pl_val)p[5]);
    pl_pin_set_target(p, target);
  }
  pl_store_save_unlock(store);
}

static bool pl_eq_deep(pl_store* store, pl_val a0, pl_val b0,
                       pl_thread* prof_t) {
  bool prof = prof_t != NULL && ax_unlikely(pl_law_prof_active());
  uint64_t t0 = 0, a_b0 = 0;
  uint64_t pairs = 0, ptr_hits = 0, pin_hits = 0, app_n = 0, nat_c = 0;
  if (prof) {
    t0 = ax_diag_now_ns();
    a_b0 = pl_heap_cum_alloc_bytes(prof_t->heap);
  }
  pl_eq_stack s;
  s.items = s.inline_buf;
  s.n = 0;
  s.cap = sizeof(s.inline_buf) / sizeof(s.inline_buf[0]);
  pl_eq_push(&s, a0, b0);
  bool eq = true;
  while (eq && s.n > 0) {
    pl_eq_pair p = s.items[--s.n];
    if (p.publish) {
      pl_eq_publish(store, p.a, p.b);
      continue;
    }
    if (prof)
      pairs++;
    pl_val a = pl_resolve(p.a);
    pl_val b = pl_resolve(p.b);
    if (a == b) {
      if (prof)
        ptr_hits++;
      continue;
    }
    if (pl_is_nat(a) && pl_is_nat(b)) {
      if (prof)
        nat_c++;
      eq = pl_nat_eq(a, b);
      continue;
    }
    if (pl_is_nat63(a) || pl_is_nat63(b) || pl_tag(a) != pl_tag(b)) {
      eq = false;
      continue;
    }
    switch (pl_tag(a)) {
    case PL_TAG_PIN: {
      a = pl_eq_resolve_pin(a);
      b = pl_eq_resolve_pin(b);
      if (a == b) {
        if (prof)
          ptr_hits++;
        break;
      }
      const uint8_t* ah = pl_pin_hash(a);
      const uint8_t* bh = pl_pin_hash(b);
      if (ah != NULL && bh != NULL) {
        if (prof)
          pin_hits++;
        eq = memcmp(ah, bh, 32) == 0;
      } else {
        if ((ah != NULL) != (bh != NULL)) {
          /* LIFO completion marker: publish only after the entire body has
           * compared equal, including any nested PINs. */
          pl_eq_push(&s, ah == NULL ? a : b, ah != NULL ? a : b);
          s.items[s.n - 1].publish = true;
        }
        pl_eq_push(&s, pl_pin_body(pl_ptr(a)), pl_pin_body(pl_ptr(b)));
      }
      break;
    }
    case PL_TAG_LAW: {
      pl_cell *pa = pl_ptr(a), *pb = pl_ptr(b);
      if (pl_law_arity(pa) != pl_law_arity(pb)) {
        eq = false;
        break;
      }
      pl_eq_push(&s, pl_law_body(pa), pl_law_body(pb));
      pl_eq_push(&s, pl_law_name(pa), pl_law_name(pb));
      break;
    }
    case PL_TAG_APP: {
      if (prof)
        app_n++;
      pl_cell *pa = pl_ptr(a), *pb = pl_ptr(b);
      uint32_t n = pl_app_n(pa);
      if (n != pl_app_n(pb)) {
        eq = false;
        break;
      }
      for (uint32_t i = n; i > 0; i--)
        pl_eq_push(&s, pl_app_args(pa)[i - 1], pl_app_args(pb)[i - 1]);
      pl_eq_push(&s, pl_app_head(pa), pl_app_head(pb));
      break;
    }
    default:
      eq = false;
      break;
    }
  }
  if (s.items != s.inline_buf)
    free(s.items);
  if (prof) {
    uint64_t t1 = ax_diag_now_ns();
    uint64_t a_b1 = pl_heap_cum_alloc_bytes(prof_t->heap);
    pl_law_prof_on_equal(prof_t, t1 >= t0 ? t1 - t0 : 0, pairs, ptr_hits,
                         pin_hits, app_n, nat_c, eq,
                         a_b1 >= a_b0 ? a_b1 - a_b0 : 0);
  }
  return eq;
}

static pl_val op_equal(pl_thread* t, size_t ab) {
  /* both args deep via mask */
  return pl_eq_deep(pl_heap_store(t->heap), ARG(0), ARG(1), t) ? 1 : 0;
}

static pl_val op_install(pl_thread* t, size_t ab) {
  pl_val a = pl_resolve(ARG(0));
  pl_store* s = pl_heap_store(t->heap);
  pl_store_lock(s);
  bool replacing_self = t == s->compiler_t;
  pl_store_unlock(s);
  if (replacing_self)
    pl_raise_msg(t, "Install: compiler cannot replace its own machine");
  if (a == 6 || a == 0) {
    if (a == 6)
      (void)pl_store_use_native_compiler(s);
    else
      (void)pl_store_disable_compiler(s);
    return 1;
  }
  pl_cell* p = pl_as(PL_TAG_PIN, a);
  if (!p) {
    fprintf(stderr, "compiler not pin, ignoring\n");
    return 0;
  }
  const uint8_t* hash = pl_pin_hash(a);
  if (hash == NULL)
    pl_raise_msg(t, "Install: compiler PIN must be saved first");
  (void)pl_store_put_compiler(s, hash);
  return 1;
}

static pl_val op_compile(pl_thread* t, size_t ab) {
  pl_val a = pl_resolve(ARG(0));
  pl_cell* p = pl_as(PL_TAG_PIN, a);
  if (!p) {
    fprintf(stderr, "no pin, failing compile\n");
    return 0;
  }
  const uint8_t* hash = pl_pin_hash(a);
  if (hash == NULL)
    pl_raise_msg(t, "Compile: PIN must be saved first");
  pl_store_put_code(pl_heap_store(t->heap), hash);

  return 1;
}

/*
 * savePinOnly: write snap/<base58>.plan for the pin and (depth-first)
 * its sub-pins, skipping files that already exist; the file content is
 * the canonical text whose SHA-256 is the pin hash, so any PLAN
 * assembler can resume from the snapshot directory.
 */
#ifdef ENKI_WASM
static const pl_wasm_io* save_wasm_io(pl_thread* t) {
  const pl_host* host = pl_host_get();
  const pl_wasm_io* io = host != NULL ? host->ctx : NULL;
  if (io == NULL || io->write_file == NULL)
    pl_raise_msg(t, "Save: browser I/O is not configured");
  return io;
}

static bool save_wasm_exists(pl_thread* t, const char* path) {
  const pl_wasm_io* io = save_wasm_io(t);
  if (io->read_file == NULL)
    return false;
  uint8_t* bytes = NULL;
  size_t len = 0;
  bool ok = io->read_file(io->ctx, "", path, &bytes, &len);
  free(bytes);
  return ok;
}

static bool save_wasm_write(pl_thread* t, const char* path,
                            const uint8_t* bytes, size_t len) {
  const pl_wasm_io* io = save_wasm_io(t);
  return io->write_file(io->ctx, "", path, bytes, len);
}

static bool save_wasm_append(pl_thread* t, const char* path,
                             const uint8_t* bytes, size_t len) {
  const pl_wasm_io* io = save_wasm_io(t);
  uint8_t* old = NULL;
  size_t old_len = 0;
  if (io->read_file != NULL &&
      !io->read_file(io->ctx, "", path, &old, &old_len)) {
    old = NULL;
    old_len = 0;
  }
  if (len > SIZE_MAX - old_len) {
    free(old);
    return false;
  }
  uint8_t* joined = malloc(old_len + len);
  ax_assume(joined != NULL, "oom");
  if (old_len > 0)
    memcpy(joined, old, old_len);
  if (len > 0)
    memcpy(joined + old_len, bytes, len);
  bool ok = io->write_file(io->ctx, "", path, joined, old_len + len);
  free(joined);
  free(old);
  return ok;
}
#endif

static void save_pin_only(pl_thread* t, pl_val pin) {
  pl_cell* p = pl_ptr(pin);
  char b58[AX_BASE58_CAP(32)];
  ax_base58(pl_pin_hash(pin), 32, b58);
  char path[AX_BASE58_CAP(32) + 16];
  (void)snprintf(path, sizeof(path), "snap/%s.plan", b58);
#ifdef ENKI_WASM
  if (save_wasm_exists(t, path))
#else
  if (access(path, F_OK) == 0)
#endif
    return;

  uint32_t np = pl_pin_npins(p);
  for (uint32_t i = 0; i < np; i++)
    save_pin_only(t, pl_pin_subpins(p)[i]);

  size_t n;
  char* text = pl_canonize(ax_allocator_system(), pin, &n);
#ifdef ENKI_WASM
  if (!save_wasm_write(t, path, (const uint8_t*)text, n)) {
    ax_free(ax_allocator_system(), text);
    pl_raise_msg(t, "Save: cannot write snapshot file");
  }
  ax_free(ax_allocator_system(), text);
#else
  FILE* f = fopen(path, "wb");
  if (f == NULL) {
    ax_free(ax_allocator_system(), text);
    pl_raise_msg(t, "Save: cannot write snapshot file");
  }
  size_t wrote = fwrite(text, 1, n, f);
  ax_free(ax_allocator_system(), text);
  if (fclose(f) != 0 || wrote != n)
    pl_raise_msg(t, "Save: short write");
#endif
}

static pl_val op_ice(pl_thread* t, size_t ab) {
  t->effect_epoch++; /* persistence effect: never cached across (F_MEMO) */
  if (pl_as(PL_TAG_PIN, ARG(0)) == NULL)
    pl_raise_msg(t, "Ice: expected a pin");
  char err[192] = {0};
  if (!pl_store_save_pin(pl_heap_store(t->heap), ARG(0), NULL, err,
                         sizeof(err)))
    pl_raise_msgf(t, "Ice: %s", err[0] != '\0' ? err : "store failure");
  return 0;
}

static pl_val op_save(pl_thread* t, size_t ab) {
  t->effect_epoch++; /* persistence effect: never cached across (F_MEMO) */
  pl_cell* pp = pl_as(PL_TAG_PIN, ARG(0));
  if (pp == NULL)
    pl_raise_msg(t, "Save: expected a pin");
  pl_store* store = pl_heap_store(t->heap);
  char err[192] = {0};
  if (!pl_store_save_root(store, ARG(0), NULL, err, sizeof(err)))
    pl_raise_msgf(t, "Save: %s", err[0] != '\0' ? err : "store failure");
  if (pl_store_get_format(store) == PL_STORE_FORMAT_SILO_V1 ||
      pl_store_get_format(store) == PL_STORE_FORMAT_NATIVE_V1 ||
      pl_store_get_format(store) == PL_STORE_FORMAT_BUNDLE_V1) {
    return 0;
  }

#ifndef ENKI_WASM
  (void)mkdir("./snap", 0777); /* EEXIST is fine */
#endif
  save_pin_only(t, ARG(0));

  char b58[AX_BASE58_CAP(32)];
  ax_base58(pl_pin_hash(ARG(0)), 32, b58);
#ifdef ENKI_WASM
  char line[AX_BASE58_CAP(32) + 4];
  int len = snprintf(line, sizeof(line), "@%s\n", b58);
  if (len < 0 || (size_t)len >= sizeof(line) ||
      !save_wasm_append(t, "snap/root.plan", (const uint8_t*)line, (size_t)len))
    pl_raise_msg(t, "Save: cannot append snap/root.plan");
#else
  FILE* f = fopen("snap/root.plan", "a");
  if (f == NULL)
    pl_raise_msg(t, "Save: cannot append snap/root.plan");
  fprintf(f, "@%s\n", b58);
  if (fclose(f) != 0)
    pl_raise_msg(t, "Save: short write");
#endif
  return 0;
}

static pl_val op_load(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  pl_raise_msg(t, "load ./snap/root.plan"); /* loadSnapshot, verbatim */
}

/* ── Native IEEE-754 binary32 (f32) arithmetic ───────────────────────────
 * Values are canonical 32-bit unsigned IEEE-754 bit patterns in a direct
 * nat63 (always unboxed, zero allocation). Every NaN result is canonicalized
 * to quiet NaN 0x7fc00000 for cross-architecture determinism. */

#define PL_F32_QNAN UINT32_C(0x7fc00000)

static inline uint32_t op_f32_arg_bits(pl_val v) {
  if (pl_is_nat63(v))
    return (uint32_t)v;
  if (pl_tag(v) == PL_TAG_NAT)
    return (uint32_t)pl_nat_limb_at(v, 0);
  return 0u;
}

static inline float op_f32_from_bits(uint32_t u) {
  float f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

static inline uint32_t op_f32_to_bits(float f) {
  if (isnan(f))
    return PL_F32_QNAN;
  uint32_t u;
  memcpy(&u, &f, sizeof(u));
  return u;
}

static pl_val op_f32_add(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return op_f32_to_bits(a + b);
}

static pl_val op_f32_sub(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return op_f32_to_bits(a - b);
}

static pl_val op_f32_mul(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return op_f32_to_bits(a * b);
}

static pl_val op_f32_div(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return op_f32_to_bits(a / b);
}

static pl_val op_f32_fma(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  float c = op_f32_from_bits(op_f32_arg_bits(ARG(2)));
  return op_f32_to_bits(fmaf(a, b, c));
}

static pl_val op_f32_neg(pl_thread* t, size_t ab) {
  uint32_t u = op_f32_arg_bits(ARG(0));
  if (isnan(op_f32_from_bits(u)))
    return PL_F32_QNAN;
  return u ^ UINT32_C(0x80000000);
}

static pl_val op_f32_abs(pl_thread* t, size_t ab) {
  uint32_t u = op_f32_arg_bits(ARG(0));
  if (isnan(op_f32_from_bits(u)))
    return PL_F32_QNAN;
  return u & UINT32_C(0x7fffffff);
}

static pl_val op_f32_min(pl_thread* t, size_t ab) {
  uint32_t ua = op_f32_arg_bits(ARG(0));
  uint32_t ub = op_f32_arg_bits(ARG(1));
  float a = op_f32_from_bits(ua);
  float b = op_f32_from_bits(ub);
  if (isnan(a) || isnan(b))
    return PL_F32_QNAN;
  if (a == 0.0f && b == 0.0f)
    return (ua | ub) & UINT32_C(0x80000000);
  return a < b ? ua : ub;
}

static pl_val op_f32_max(pl_thread* t, size_t ab) {
  uint32_t ua = op_f32_arg_bits(ARG(0));
  uint32_t ub = op_f32_arg_bits(ARG(1));
  float a = op_f32_from_bits(ua);
  float b = op_f32_from_bits(ub);
  if (isnan(a) || isnan(b))
    return PL_F32_QNAN;
  if (a == 0.0f && b == 0.0f)
    return (ua & ub) & UINT32_C(0x80000000);
  return a > b ? ua : ub;
}

static pl_val op_f32_sqrt(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  return op_f32_to_bits(sqrtf(a));
}

static pl_val op_f32_floor(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  return op_f32_to_bits(floorf(a));
}

static pl_val op_f32_ceil(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  return op_f32_to_bits(ceilf(a));
}

static pl_val op_f32_trunc(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  return op_f32_to_bits(truncf(a));
}

static pl_val op_f32_round(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  return op_f32_to_bits(nearbyintf(a));
}

static pl_val op_f32_eq(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return (a == b) ? 1u : 0u;
}

static pl_val op_f32_lt(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return (a < b) ? 1u : 0u;
}

static pl_val op_f32_le(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  return (a <= b) ? 1u : 0u;
}

static pl_val op_f32_cmp(pl_thread* t, size_t ab) {
  float a = op_f32_from_bits(op_f32_arg_bits(ARG(0)));
  float b = op_f32_from_bits(op_f32_arg_bits(ARG(1)));
  if (isnan(a) || isnan(b))
    return 3u;
  return a < b ? 0u : (a == b ? 1u : 2u);
}

static uint32_t op_f32_bits_from_nat(pl_val v) {
  v = pl_nat_coerce(v);
  if (pl_is_nat63(v))
    return op_f32_to_bits((float)(uint64_t)v);
  size_t nb = pl_nat_bit_len(v);
  if (nb > 128)
    return UINT32_C(0x7f800000);
  __uint128_t lo = pl_nat_limb_at(v, 0);
  __uint128_t hi = pl_nat_limb_at(v, 1);
  __uint128_t val = (hi << 64) | lo;
  unsigned sh = (unsigned)(nb - 24);
  uint32_t m = (uint32_t)(val >> sh);
  __uint128_t rem = val & (((__uint128_t)1 << sh) - 1);
  __uint128_t half = (__uint128_t)1 << (sh - 1);
  if (rem > half || (rem == half && (m & 1u)))
    m++;
  uint32_t e = (uint32_t)(nb - 1) + 127u;
  if (m == (1u << 24)) {
    m >>= 1;
    e++;
  }
  if (e >= 255u)
    return UINT32_C(0x7f800000);
  return (e << 23) | (m & UINT32_C(0x7fffff));
}

static pl_val op_f32_nat(pl_thread* t, size_t ab) {
  return op_f32_bits_from_nat(ARG(0));
}

static pl_val op_f32_negn(pl_thread* t, size_t ab) {
  pl_val v = pl_nat_coerce(ARG(0));
  if (pl_nat_is_zero(v))
    return 0u;
  return op_f32_bits_from_nat(v) | UINT32_C(0x80000000);
}

static uint64_t f32_shifted_limb(pl_val v, size_t shift, size_t i) {
  size_t words = shift / 64, bits = shift % 64;
  if (i < words)
    return 0;
  uint64_t x = pl_nat_limb_at(v, i - words) << bits;
  if (bits && i > words)
    x |= pl_nat_limb_at(v, i - words - 1) >> (64 - bits);
  return x;
}

static int f32_shifted_cmp(pl_val a, size_t sa, pl_val b, size_t sb) {
  size_t na = pl_nat_bit_len(a) + sa, nb = pl_nat_bit_len(b) + sb;
  if (na != nb)
    return na > nb ? 1 : -1;
  for (size_t i = (na + 63) / 64; i--;) {
    uint64_t x = f32_shifted_limb(a, sa, i), y = f32_shifted_limb(b, sb, i);
    if (x != y)
      return x > y ? 1 : -1;
  }
  return 0;
}

static pl_val op_f32_rat(pl_thread* t, size_t ab) {
  bool neg = !pl_nat_is_zero(pl_nat_coerce(ARG(0)));
  pl_val a = pl_nat_coerce(ARG(1));
  pl_val b = pl_nat_coerce(ARG(2));
  uint32_t sign = neg ? UINT32_C(0x80000000) : 0u;
  if (pl_nat_is_zero(b))
    return pl_nat_is_zero(a) ? PL_F32_QNAN : (sign | UINT32_C(0x7f800000));
  if (pl_nat_is_zero(a))
    return 0u;
  /* Mathematically exact single-rounding fast path: for a, b < 2^24, a/b
   * cannot lie closer than 2^-49 to an f32 midpoint (>> 2^-53 double ULP). */
  if (pl_is_nat63(a) && pl_is_nat63(b) && a < (UINT64_C(1) << 24) &&
      b < (UINT64_C(1) << 24)) {
    uint32_t u = op_f32_to_bits((float)((double)a / (double)b));
    return sign | u;
  }
  size_t na = pl_nat_bit_len(a), nb = pl_nat_bit_len(b);
  if (na > nb && na - nb > 128)
    return sign | UINT32_C(0x7f800000);
  if (nb > na && nb - na > 150)
    return sign;
  int e = na >= nb ? (int)(na - nb) : -(int)(nb - na);
  if (f32_shifted_cmp(a, e < 0 ? (size_t)-e : 0, b, e > 0 ? (size_t)e : 0) < 0)
    --e;
  if (e > 127)
    return sign | UINT32_C(0x7f800000);
  if (e < -150)
    return sign;
  int shift = e < -126 ? 149 : 23 - e;
  size_t sa = shift > 0 ? (size_t)shift : 0,
         sb = shift < 0 ? (size_t)-shift : 0;
  size_t an = (na + sa + 63) / 64, bn = (nb + sb + 63) / 64;
  size_t limbs = (an > bn ? an : bn) + 2;
#ifdef ENKI_WASM
  uint64_t* mem = calloc(limbs * 2, sizeof(uint64_t));
  if (!mem)
    pl_raise_msg(t, "F32Rat: out of memory");
  uint64_t *r = mem, *bp = mem + limbs;
  for (size_t i = 0; i < an; i++)
    r[i] = f32_shifted_limb(a, sa, i);
  for (size_t i = 0; i < bn; i++)
    bp[i] = f32_shifted_limb(b, sb, i);
  uint32_t q0 = 0;
  for (int k = 23; k >= 0; k--) {
    int ge = 1;
    for (size_t i = limbs; i-- > 0;) {
      uint64_t bi = (i < bn ? (bp[i] << k) : 0) |
                    (k && i > 0 && i <= bn ? (bp[i - 1] >> (64 - k)) : 0);
      if (r[i] != bi) {
        ge = r[i] > bi;
        break;
      }
    }
    if (ge) {
      uint64_t borrow = 0;
      for (size_t i = 0; i < limbs; i++) {
        uint64_t bi = (i < bn ? (bp[i] << k) : 0) |
                      (k && i > 0 && i <= bn ? (bp[i - 1] >> (64 - k)) : 0);
        uint64_t sub = bi + borrow;
        borrow = (sub < bi || r[i] < sub) ? 1 : 0;
        r[i] -= sub;
      }
      q0 |= (1u << k);
    }
  }
  uint64_t carry = 0;
  for (size_t i = 0; i < bn; i++) {
    uint64_t next = r[i] >> 63;
    r[i] = (r[i] << 1) | carry;
    carry = next;
  }
  int cmp = carry ? 1 : 0;
  if (!cmp) {
    for (size_t i = bn; i-- > 0;) {
      if (r[i] != bp[i]) {
        cmp = r[i] > bp[i] ? 1 : -1;
        break;
      }
    }
  }
  uint32_t m = q0 + (uint32_t)(cmp > 0 || (cmp == 0 && (q0 & 1)));
  free(mem);
#else
  mp_limb_t* mem = calloc(limbs * 4, sizeof(mp_limb_t));
  if (!mem)
    pl_raise_msg(t, "F32Rat: out of memory");
  mp_limb_t *ap = mem, *bp = mem + limbs, *q = mem + 2 * limbs,
            *r = mem + 3 * limbs;
  for (size_t i = 0; i < an; i++)
    ap[i] = (mp_limb_t)f32_shifted_limb(a, sa, i);
  for (size_t i = 0; i < bn; i++)
    bp[i] = (mp_limb_t)f32_shifted_limb(b, sb, i);
  if (an >= bn)
    mpn_tdiv_qr(q, r, 0, ap, (mp_size_t)an, bp, (mp_size_t)bn);
  else
    memcpy(r, ap, an * sizeof(*r));
  mp_limb_t carry = mpn_lshift(r, r, (mp_size_t)bn, 1);
  int cmp = carry ? 1 : mpn_cmp(r, bp, (mp_size_t)bn);
  uint32_t m = (uint32_t)q[0] + (uint32_t)(cmp > 0 || (cmp == 0 && (q[0] & 1)));
  free(mem);
#endif
  if (e < -126)
    return sign | m;
  if (m == (1u << 24)) {
    m >>= 1;
    ++e;
  }
  if (e > 127)
    return sign | UINT32_C(0x7f800000);
  return sign | ((uint32_t)(e + 127) << 23) | (m - (1u << 23));
}

static pl_val op_f32_ton(pl_thread* t, size_t ab) {
  uint32_t u = op_f32_arg_bits(ARG(0));
  float f = op_f32_from_bits(u);
  if (isnan(f) || f <= 0.0f || isinf(f))
    return 0u;
  if (f < 9223372036854775808.0f)
    return (pl_val)(uint64_t)truncf(f);
  uint32_t exp = (u >> 23) & 0xffu;
  uint32_t sig = (u & UINT32_C(0x7fffff)) | UINT32_C(0x800000);
  uint32_t sh = exp - 150u;
  __uint128_t val = ((__uint128_t)sig) << sh;
  uint8_t bytes[16];
  for (int i = 0; i < 16; i++)
    bytes[i] = (uint8_t)(val >> (8 * i));
  return pl_nat_from_bytes(t, bytes, 16);
}

/* ── Exact rational & 2D affine geometry primops (op 66) ───────────────── */

static uint64_t op_u64_gcd(uint64_t u, uint64_t v) {
  if (u == 0)
    return v;
  if (v == 0)
    return u;
  unsigned sh = (unsigned)__builtin_ctzll(u | v);
  u >>= (unsigned)__builtin_ctzll(u);
  do {
    v >>= (unsigned)__builtin_ctzll(v);
    if (u > v) {
      uint64_t tmp = u;
      u = v;
      v = tmp;
    }
    v -= u;
  } while (v != 0);
  return u << sh;
}

#ifndef ENKI_WASM
static void op_mpz_from_nat(mpz_t out, pl_val v) {
  mpz_init(out);
  if (pl_is_nat63(v)) {
    uint64_t w = (uint64_t)v;
    if (w != 0)
      mpz_import(out, 1, -1, sizeof(w), 0, 0, &w);
    return;
  }
  pl_cell* p = pl_ptr(v);
  uint32_t nlimbs = pl_nat_limbs(p);
  if (nlimbs > 0)
    mpz_import(out, nlimbs, -1, sizeof(uint64_t), 0, 0, pl_nat_limb_ptr(p));
}

static pl_val op_nat_from_mpz_clear(pl_thread* t, mpz_t z) {
  if (mpz_sgn(z) == 0) {
    mpz_clear(z);
    return 0u;
  }
  if (mpz_sizeinbase(z, 2) <= 63) {
    uint64_t w = 0;
    size_t count = 0;
    mpz_export(&w, &count, -1, sizeof(w), 0, 0, z);
    mpz_clear(z);
    return (pl_val)w;
  }
  size_t n = (mpz_sizeinbase(z, 2) + 7u) / 8u;
  uint8_t* buf = malloc(n);
  if (!buf) {
    mpz_clear(z);
    pl_raise_msg(t, "Rat: out of memory");
  }
  size_t count = 0;
  mpz_export(buf, &count, -1, 1, -1, 0, z);
  mpz_clear(z);
  pl_val r = pl_nat_from_bytes(t, buf, count);
  free(buf);
  return r;
}
#else
static pl_val op_nat_gcd_big(pl_thread* t, pl_val a, pl_val b) {
  size_t base = t->vsp;
  pl_vpush(t, a);
  pl_vpush(t, b);
  while (!pl_nat_is_zero(t->vstack[base + 1])) {
    if (pl_is_nat63(t->vstack[base]) && pl_is_nat63(t->vstack[base + 1])) {
      pl_val g = (pl_val)op_u64_gcd((uint64_t)t->vstack[base],
                                    (uint64_t)t->vstack[base + 1]);
      t->vsp = base;
      return g;
    }
    pl_val r = pl_nat_mod(t, &t->vstack[base], &t->vstack[base + 1]);
    t->vstack[base] = t->vstack[base + 1];
    t->vstack[base + 1] = r;
  }
  pl_val out = t->vstack[base];
  t->vsp = base;
  return out;
}
#endif

static pl_val op_gcd(pl_thread* t, size_t ab) {
  pl_val a = pl_nat_coerce(ARG(0));
  pl_val b = pl_nat_coerce(ARG(1));
  if (pl_is_nat63(a) && pl_is_nat63(b))
    return (pl_val)op_u64_gcd((uint64_t)a, (uint64_t)b);
  if (pl_nat_is_zero(a))
    return b;
  if (pl_nat_is_zero(b))
    return a;
#ifdef ENKI_WASM
  return op_nat_gcd_big(t, a, b);
#else
  mpz_t ma, mb, mg;
  op_mpz_from_nat(ma, a);
  op_mpz_from_nat(mb, b);
  mpz_init(mg);
  mpz_gcd(mg, ma, mb);
  mpz_clear(ma);
  mpz_clear(mb);
  return op_nat_from_mpz_clear(t, mg);
#endif
}

typedef struct {
  pl_val brand;
  bool neg;
  pl_val mag;
  pl_val den;
} op_rat;

static op_rat op_rat_unpack(pl_thread* t, pl_val v) {
  v = pl_resolve(v);
  if (pl_tag(v) != PL_TAG_APP)
    pl_raise_msg(t, "Rat: expected scalar record");
  pl_cell* p = pl_ptr(v);
  if (pl_app_n(p) != 3)
    pl_raise_msg(t, "Rat: expected 3-field scalar");
  pl_val* args = pl_app_args(p);
  pl_val n0 = pl_resolve(args[0]);
  pl_val m0 = pl_resolve(args[1]);
  pl_val d0 = pl_resolve(args[2]);
  if (!pl_is_nat(n0) || !pl_is_nat(m0) || !pl_is_nat(d0) || pl_nat_is_zero(d0))
    pl_raise_msg(t, "invalid-scalar");
  op_rat r;
  r.brand = pl_app_head(p);
  r.neg = !pl_nat_is_zero(n0) && !pl_nat_is_zero(m0);
  r.mag = m0;
  r.den = d0;
  return r;
}

static pl_val op_rat_pack(pl_thread* t, pl_val brand, bool neg, pl_val mag,
                          pl_val den) {
  if (pl_nat_is_zero(mag)) {
    neg = false;
    den = 1u;
  }
  size_t base = t->vsp;
  pl_vpush(t, brand);
  pl_vpush(t, neg ? 1u : 0u);
  pl_vpush(t, mag);
  pl_vpush(t, den);
  pl_gc_reserve(t, PL_APP_CELLS(3));
  pl_val out = pl_mk_app_from(t, t->vstack[base], 3, &t->vstack[base + 1]);
  t->vsp = base;
  return out;
}

#ifndef ENKI_WASM
static pl_val op_rat_pack_mpz_clear(pl_thread* t, pl_val brand, bool neg,
                                    mpz_t mag, mpz_t den) {
  if (mpz_sgn(mag) == 0) {
    mpz_clear(mag);
    mpz_clear(den);
    return op_rat_pack(t, brand, false, 0u, 1u);
  }
  mpz_t g;
  mpz_init(g);
  mpz_gcd(g, mag, den);
  if (mpz_cmp_ui(g, 1) > 0) {
    mpz_tdiv_q(mag, mag, g);
    mpz_tdiv_q(den, den, g);
  }
  mpz_clear(g);
  size_t n_mag = (mpz_sizeinbase(mag, 2) + 7u) / 8u;
  size_t n_den = (mpz_sizeinbase(den, 2) + 7u) / 8u;
  bool mag_big = mpz_sizeinbase(mag, 2) > 63;
  bool den_big = mpz_sizeinbase(den, 2) > 63;
  uint64_t mag64 = 0, den64 = 0;
  uint8_t* mag_buf = mag_big ? malloc(n_mag) : NULL;
  uint8_t* den_buf = den_big ? malloc(n_den) : NULL;
  if ((mag_big && !mag_buf) || (den_big && !den_buf)) {
    free(mag_buf);
    free(den_buf);
    mpz_clear(mag);
    mpz_clear(den);
    pl_raise_msg(t, "Rat: out of memory");
  }
  size_t mag_c = 0, den_c = 0;
  if (mag_big)
    mpz_export(mag_buf, &mag_c, -1, 1, -1, 0, mag);
  else
    mpz_export(&mag64, &mag_c, -1, sizeof(mag64), 0, 0, mag);
  if (den_big)
    mpz_export(den_buf, &den_c, -1, 1, -1, 0, den);
  else
    mpz_export(&den64, &den_c, -1, sizeof(den64), 0, 0, den);
  mpz_clear(mag);
  mpz_clear(den);
  size_t base = t->vsp;
  pl_vpush(t, brand);
  pl_vpush(t, mag_big ? pl_nat_from_bytes(t, mag_buf, mag_c) : (pl_val)mag64);
  free(mag_buf);
  pl_vpush(t, den_big ? pl_nat_from_bytes(t, den_buf, den_c) : (pl_val)den64);
  free(den_buf);
  pl_val r = op_rat_pack(t, t->vstack[base], neg, t->vstack[base + 1],
                         t->vstack[base + 2]);
  t->vsp = base;
  return r;
}
#else
static pl_val op_rat_pack_reduced_big(pl_thread* t, pl_val brand, bool neg,
                                      pl_val mag, pl_val den) {
  if (pl_nat_is_zero(mag))
    return op_rat_pack(t, brand, false, 0u, 1u);
  size_t base = t->vsp;
  pl_vpush(t, brand);
  pl_vpush(t, mag);
  pl_vpush(t, den);
  pl_vpush(t, 0u);
  pl_val g = op_nat_gcd_big(t, t->vstack[base + 1], t->vstack[base + 2]);
  t->vstack[base + 3] = g;
  if (pl_nat_cmp(g, 1u) > 0) {
    pl_val qm = pl_nat_div(t, &t->vstack[base + 1], &t->vstack[base + 3]);
    t->vstack[base + 1] = qm;
    pl_val qd = pl_nat_div(t, &t->vstack[base + 2], &t->vstack[base + 3]);
    t->vstack[base + 2] = qd;
  }
  pl_val r = op_rat_pack(t, t->vstack[base], neg, t->vstack[base + 1],
                         t->vstack[base + 2]);
  t->vsp = base;
  return r;
}
#endif

static pl_val op_rat_normalize_single(pl_thread* t, pl_val brand, bool neg,
                                      pl_val mag, pl_val den) {
  if (pl_nat_is_zero(mag))
    return op_rat_pack(t, brand, false, 0u, 1u);
  if (den == 1u)
    return op_rat_pack(t, brand, neg, mag, 1u);
  if (pl_is_nat63(mag) && pl_is_nat63(den)) {
    uint64_t m = (uint64_t)mag, d = (uint64_t)den;
    uint64_t g = op_u64_gcd(m, d);
    return op_rat_pack(t, brand, neg, (pl_val)(m / g), (pl_val)(d / g));
  }
#ifdef ENKI_WASM
  return op_rat_pack_reduced_big(t, brand, neg, mag, den);
#else
  mpz_t mm, md;
  op_mpz_from_nat(mm, mag);
  op_mpz_from_nat(md, den);
  return op_rat_pack_mpz_clear(t, brand, neg, mm, md);
#endif
}

static pl_val op_rat_add_vals(pl_thread* t, pl_val av, pl_val bv, bool sub_b) {
  op_rat a = op_rat_unpack(t, av);
  op_rat b = op_rat_unpack(t, bv);
  bool bneg = sub_b ? (!b.neg && !pl_nat_is_zero(b.mag)) : b.neg;
  if (pl_nat_is_zero(b.mag)) {
    if (pl_nat_is_zero(a.mag))
      return op_rat_pack(t, a.brand, false, 0u, 1u);
    if (a.den == 1u)
      return av;
    return op_rat_normalize_single(t, a.brand, a.neg, a.mag, a.den);
  }
  if (pl_nat_is_zero(a.mag))
    return op_rat_normalize_single(t, a.brand, bneg, b.mag, b.den);

  if (pl_is_nat63(a.mag) && pl_is_nat63(a.den) && pl_is_nat63(b.mag) &&
      pl_is_nat63(b.den)) {
    uint64_t ma = (uint64_t)a.mag, da = (uint64_t)a.den;
    uint64_t mb = (uint64_t)b.mag, db = (uint64_t)b.den;
    if (da == db) {
      __uint128_t om;
      bool on;
      if (a.neg == bneg) {
        om = (__uint128_t)ma + (__uint128_t)mb;
        on = a.neg;
      } else if (ma >= mb) {
        om = (__uint128_t)(ma - mb);
        on = a.neg;
      } else {
        om = (__uint128_t)(mb - ma);
        on = bneg;
      }
      if (om == 0)
        return op_rat_pack(t, a.brand, false, 0u, 1u);
      if (om < (UINT64_C(1) << 63)) {
        uint64_t om64 = (uint64_t)om;
        if (da > 1) {
          uint64_t g = op_u64_gcd(om64, da);
          om64 /= g;
          da /= g;
        }
        return op_rat_pack(t, a.brand, on, (pl_val)om64, (pl_val)da);
      }
    } else {
      uint64_t g = op_u64_gcd(da, db);
      uint64_t da1 = da / g, db1 = db / g;
      __uint128_t x = (__uint128_t)ma * (__uint128_t)db1;
      __uint128_t y = (__uint128_t)mb * (__uint128_t)da1;
      __uint128_t od = (__uint128_t)da1 * (__uint128_t)db;
      __uint128_t om;
      bool on;
      if (a.neg == bneg) {
        om = x + y;
        on = a.neg;
      } else if (x >= y) {
        om = x - y;
        on = a.neg;
      } else {
        om = y - x;
        on = bneg;
      }
      if (om == 0)
        return op_rat_pack(t, a.brand, false, 0u, 1u);
      if (om < (UINT64_C(1) << 63) && od < (UINT64_C(1) << 63)) {
        uint64_t om64 = (uint64_t)om, od64 = (uint64_t)od;
        uint64_t g2 = op_u64_gcd(om64, od64);
        return op_rat_pack(t, a.brand, on, (pl_val)(om64 / g2),
                           (pl_val)(od64 / g2));
      }
    }
  }

#ifdef ENKI_WASM
  size_t base = t->vsp;
  pl_vpush(t, a.brand);
  pl_vpush(t, a.mag);
  pl_vpush(t, a.den);
  pl_vpush(t, b.mag);
  pl_vpush(t, b.den);
  pl_vpush(t, 0u); /* x */
  pl_vpush(t, 0u); /* y */
  pl_vpush(t, 0u); /* od */
  t->vstack[base + 5] =
      pl_nat_mul(t, &t->vstack[base + 1], &t->vstack[base + 4]);
  t->vstack[base + 6] =
      pl_nat_mul(t, &t->vstack[base + 3], &t->vstack[base + 2]);
  t->vstack[base + 7] =
      pl_nat_mul(t, &t->vstack[base + 2], &t->vstack[base + 4]);
  bool on;
  pl_val om;
  if (a.neg == bneg) {
    om = pl_nat_add(t, &t->vstack[base + 5], &t->vstack[base + 6]);
    on = a.neg;
  } else if (pl_nat_cmp(t->vstack[base + 5], t->vstack[base + 6]) >= 0) {
    om = pl_nat_sub(t, &t->vstack[base + 5], &t->vstack[base + 6]);
    on = a.neg;
  } else {
    om = pl_nat_sub(t, &t->vstack[base + 6], &t->vstack[base + 5]);
    on = bneg;
  }
  pl_val res =
      op_rat_pack_reduced_big(t, t->vstack[base], on, om, t->vstack[base + 7]);
  t->vsp = base;
  return res;
#else
  /* Arbitrary-precision GMP fallback. */
  mpz_t ma, da, mb, db, x, y, om, od;
  op_mpz_from_nat(ma, a.mag);
  op_mpz_from_nat(da, a.den);
  op_mpz_from_nat(mb, b.mag);
  op_mpz_from_nat(db, b.den);
  mpz_init(x);
  mpz_init(y);
  mpz_init(om);
  mpz_init(od);
  mpz_mul(x, ma, db);
  mpz_mul(y, mb, da);
  mpz_mul(od, da, db);
  bool on;
  if (a.neg == bneg) {
    mpz_add(om, x, y);
    on = a.neg;
  } else if (mpz_cmp(x, y) >= 0) {
    mpz_sub(om, x, y);
    on = a.neg;
  } else {
    mpz_sub(om, y, x);
    on = bneg;
  }
  mpz_clear(ma);
  mpz_clear(da);
  mpz_clear(mb);
  mpz_clear(db);
  mpz_clear(x);
  mpz_clear(y);
  return op_rat_pack_mpz_clear(t, a.brand, on, om, od);
#endif
}

static pl_val op_rat_mul_vals(pl_thread* t, pl_val av, pl_val bv, bool div_b) {
  op_rat a = op_rat_unpack(t, av);
  op_rat b = op_rat_unpack(t, bv);
  if (div_b && pl_nat_is_zero(b.mag))
    pl_raise_msg(t, "invalid-scalar");
  if (pl_nat_is_zero(a.mag) || (!div_b && pl_nat_is_zero(b.mag)))
    return op_rat_pack(t, a.brand, false, 0u, 1u);
  bool on = a.neg != b.neg;
  pl_val bm = div_b ? b.den : b.mag;
  pl_val bd = div_b ? b.mag : b.den;

  if (pl_is_nat63(a.mag) && pl_is_nat63(a.den) && pl_is_nat63(bm) &&
      pl_is_nat63(bd)) {
    uint64_t ma = (uint64_t)a.mag, da = (uint64_t)a.den;
    uint64_t mb = (uint64_t)bm, db = (uint64_t)bd;
    uint64_t g1 = (da == 1 && db == 1) ? 1u : op_u64_gcd(ma, db);
    uint64_t g2 = (da == 1 && db == 1) ? 1u : op_u64_gcd(mb, da);
    __uint128_t om = (__uint128_t)(ma / g1) * (__uint128_t)(mb / g2);
    __uint128_t od = (__uint128_t)(da / g2) * (__uint128_t)(db / g1);
    if (om < (UINT64_C(1) << 63) && od < (UINT64_C(1) << 63)) {
      uint64_t om64 = (uint64_t)om, od64 = (uint64_t)od;
      if (od64 > 1) {
        uint64_t g = op_u64_gcd(om64, od64);
        om64 /= g;
        od64 /= g;
      }
      return op_rat_pack(t, a.brand, on, (pl_val)om64, (pl_val)od64);
    }
  }

#ifdef ENKI_WASM
  size_t base = t->vsp;
  pl_vpush(t, a.brand);
  pl_vpush(t, a.mag);
  pl_vpush(t, a.den);
  pl_vpush(t, bm);
  pl_vpush(t, bd);
  pl_vpush(t, 0u); /* om */
  t->vstack[base + 5] =
      pl_nat_mul(t, &t->vstack[base + 1], &t->vstack[base + 3]);
  pl_val od = pl_nat_mul(t, &t->vstack[base + 2], &t->vstack[base + 4]);
  pl_val res =
      op_rat_pack_reduced_big(t, t->vstack[base], on, t->vstack[base + 5], od);
  t->vsp = base;
  return res;
#else
  mpz_t ma, da, mb, db, om, od;
  op_mpz_from_nat(ma, a.mag);
  op_mpz_from_nat(da, a.den);
  op_mpz_from_nat(mb, bm);
  op_mpz_from_nat(db, bd);
  mpz_init(om);
  mpz_init(od);
  mpz_mul(om, ma, mb);
  mpz_mul(od, da, db);
  mpz_clear(ma);
  mpz_clear(da);
  mpz_clear(mb);
  mpz_clear(db);
  return op_rat_pack_mpz_clear(t, a.brand, on, om, od);
#endif
}

static pl_val op_rat_add(pl_thread* t, size_t ab) {
  return op_rat_add_vals(t, ARG(0), ARG(1), false);
}

static pl_val op_rat_sub(pl_thread* t, size_t ab) {
  return op_rat_add_vals(t, ARG(0), ARG(1), true);
}

static pl_val op_rat_mul(pl_thread* t, size_t ab) {
  return op_rat_mul_vals(t, ARG(0), ARG(1), false);
}

static pl_val op_rat_div(pl_thread* t, size_t ab) {
  return op_rat_mul_vals(t, ARG(0), ARG(1), true);
}

static pl_val op_rat_cmp(pl_thread* t, size_t ab) {
  op_rat a = op_rat_unpack(t, ARG(0));
  op_rat b = op_rat_unpack(t, ARG(1));
  if (a.neg != b.neg)
    return a.neg ? 0u : 2u;
  int cmp = 0;
  if (pl_is_nat63(a.mag) && pl_is_nat63(a.den) && pl_is_nat63(b.mag) &&
      pl_is_nat63(b.den)) {
    uint64_t ma = (uint64_t)a.mag, da = (uint64_t)a.den;
    uint64_t mb = (uint64_t)b.mag, db = (uint64_t)b.den;
    if (da == db) {
      cmp = (ma < mb) ? -1 : (ma > mb ? 1 : 0);
    } else {
      __uint128_t x = (__uint128_t)ma * (__uint128_t)db;
      __uint128_t y = (__uint128_t)mb * (__uint128_t)da;
      cmp = (x < y) ? -1 : (x > y ? 1 : 0);
    }
  } else {
#ifdef ENKI_WASM
    size_t base = t->vsp;
    pl_vpush(t, a.mag);
    pl_vpush(t, a.den);
    pl_vpush(t, b.mag);
    pl_vpush(t, b.den);
    pl_vpush(t, 0u);
    t->vstack[base + 4] = pl_nat_mul(t, &t->vstack[base], &t->vstack[base + 3]);
    pl_val y = pl_nat_mul(t, &t->vstack[base + 2], &t->vstack[base + 1]);
    cmp = pl_nat_cmp(t->vstack[base + 4], y);
    t->vsp = base;
#else
    mpz_t ma, da, mb, db, x, y;
    op_mpz_from_nat(ma, a.mag);
    op_mpz_from_nat(da, a.den);
    op_mpz_from_nat(mb, b.mag);
    op_mpz_from_nat(db, b.den);
    mpz_init(x);
    mpz_init(y);
    mpz_mul(x, ma, db);
    mpz_mul(y, mb, da);
    cmp = mpz_cmp(x, y);
    mpz_clear(ma);
    mpz_clear(da);
    mpz_clear(mb);
    mpz_clear(db);
    mpz_clear(x);
    mpz_clear(y);
#endif
  }
  if (a.neg)
    cmp = -cmp;
  return cmp < 0 ? 0u : (cmp > 0 ? 2u : 1u);
}

static bool op_rat_valid(pl_val v) {
  v = pl_resolve(v);
  if (pl_tag(v) != PL_TAG_APP)
    return false;
  pl_cell* p = pl_ptr(v);
  if (pl_app_n(p) != 3)
    return false;
  pl_val* a = pl_app_args(p);
  pl_val n0 = pl_resolve(a[0]);
  pl_val m0 = pl_resolve(a[1]);
  pl_val d0 = pl_resolve(a[2]);
  return pl_is_nat(n0) && pl_is_nat(m0) && pl_is_nat(d0) && !pl_nat_is_zero(d0);
}

static bool op_rat_is_zero_val(pl_val v) {
  v = pl_resolve(v);
  if (pl_tag(v) != PL_TAG_APP)
    return false;
  pl_cell* p = pl_ptr(v);
  if (pl_app_n(p) != 3)
    return false;
  pl_val* a = pl_app_args(p);
  pl_val n0 = pl_resolve(a[0]);
  pl_val m0 = pl_resolve(a[1]);
  pl_val d0 = pl_resolve(a[2]);
  return pl_is_nat(n0) && pl_is_nat(m0) && pl_nat_is_zero(m0) &&
         pl_is_nat(d0) && !pl_nat_is_zero(d0);
}

static bool op_rat_is_one_val(pl_val v) {
  v = pl_resolve(v);
  if (pl_tag(v) != PL_TAG_APP)
    return false;
  pl_cell* p = pl_ptr(v);
  if (pl_app_n(p) != 3)
    return false;
  pl_val* a = pl_app_args(p);
  return pl_nat_is_zero(pl_resolve(a[0])) && pl_resolve(a[1]) == 1u &&
         pl_resolve(a[2]) == 1u;
}

static pl_val op_mat_mul(pl_thread* t, size_t ab) {
  pl_val m1v = pl_resolve(ARG(0));
  pl_val m2v = pl_resolve(ARG(1));
  if (pl_tag(m1v) != PL_TAG_APP || pl_tag(m2v) != PL_TAG_APP)
    pl_raise_msg(t, "MatMul: expected matrix");
  pl_cell* p1 = pl_ptr(m1v);
  pl_cell* p2 = pl_ptr(m2v);
  if (pl_app_n(p1) != 6 || pl_app_n(p2) != 6)
    pl_raise_msg(t, "MatMul: expected 6-field matrix");
  pl_val* a = pl_app_args(p1);
  pl_val* b = pl_app_args(p2);
  for (int i = 0; i < 6; i++)
    if (!op_rat_valid(a[i]) || !op_rat_valid(b[i]))
      pl_raise_msg(t, "invalid-scalar");

  bool m1_trans = op_rat_is_one_val(a[0]) && op_rat_is_zero_val(a[1]) &&
                  op_rat_is_zero_val(a[2]) && op_rat_is_one_val(a[3]);
  bool m2_trans = op_rat_is_one_val(b[0]) && op_rat_is_zero_val(b[1]) &&
                  op_rat_is_zero_val(b[2]) && op_rat_is_one_val(b[3]);
  if (m1_trans && op_rat_is_zero_val(a[4]) && op_rat_is_zero_val(a[5]))
    return m2v;
  if (m2_trans && op_rat_is_zero_val(b[4]) && op_rat_is_zero_val(b[5]))
    return m1v;

  size_t base = t->vsp;
  /* Root m1v, m2v, and mbrand across all sub-allocations. */
  pl_vpush(t, m1v);
  pl_vpush(t, m2v);
  pl_vpush(t, pl_app_head(p1));

  if (m1_trans && m2_trans) {
    /* Pure translation composition: 2 adds, 0 multiplies. */
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[0]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[1]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[2]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[3]);
    pl_val tx =
        op_rat_add_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[4],
                        pl_app_args(pl_ptr(t->vstack[base + 1]))[4], false);
    pl_vpush(t, tx);
    pl_val ty =
        op_rat_add_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[5],
                        pl_app_args(pl_ptr(t->vstack[base + 1]))[5], false);
    pl_vpush(t, ty);
  } else if (m2_trans && op_rat_is_zero_val(a[1]) && op_rat_is_zero_val(a[2])) {
    /* Scale+translate * translate (the hot prepare_acc glyph path!):
     * 2 multiplies + 2 adds instead of 12 multiplies + 6 adds. */
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[0]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[1]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[2]);
    pl_vpush(t, pl_app_args(pl_ptr(t->vstack[base]))[3]);
    pl_val sx_tx =
        op_rat_mul_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[0],
                        pl_app_args(pl_ptr(t->vstack[base + 1]))[4], false);
    pl_vpush(t, sx_tx);
    pl_val tx = op_rat_add_vals(t, t->vstack[t->vsp - 1],
                                pl_app_args(pl_ptr(t->vstack[base]))[4], false);
    t->vstack[t->vsp - 1] = tx;
    pl_val sy_ty =
        op_rat_mul_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[3],
                        pl_app_args(pl_ptr(t->vstack[base + 1]))[5], false);
    pl_vpush(t, sy_ty);
    pl_val ty = op_rat_add_vals(t, t->vstack[t->vsp - 1],
                                pl_app_args(pl_ptr(t->vstack[base]))[5], false);
    t->vstack[t->vsp - 1] = ty;
  } else {
    /* General 2D affine composition: compute fields in order a, b, c, d, tx, ty
     */
    static const uint8_t idx_a1[4] = {0, 1, 0, 1};
    static const uint8_t idx_b1[4] = {0, 0, 2, 2};
    static const uint8_t idx_a2[4] = {2, 3, 2, 3};
    static const uint8_t idx_b2[4] = {1, 1, 3, 3};
    for (int k = 0; k < 4; k++) {
      pl_val t1 = op_rat_mul_vals(
          t, pl_app_args(pl_ptr(t->vstack[base]))[idx_a1[k]],
          pl_app_args(pl_ptr(t->vstack[base + 1]))[idx_b1[k]], false);
      pl_vpush(t, t1);
      pl_val t2 = op_rat_mul_vals(
          t, pl_app_args(pl_ptr(t->vstack[base]))[idx_a2[k]],
          pl_app_args(pl_ptr(t->vstack[base + 1]))[idx_b2[k]], false);
      pl_vpush(t, t2);
      pl_val sum = op_rat_add_vals(t, t->vstack[t->vsp - 2],
                                   t->vstack[t->vsp - 1], false);
      t->vsp -= 1;
      t->vstack[t->vsp - 1] = sum;
    }
    /* tx = a1*tx2 + c1*ty2 + tx1; ty = b1*tx2 + d1*ty2 + ty1 */
    for (int k = 0; k < 2; k++) {
      uint8_t ia = (uint8_t)k, ic = (uint8_t)(k + 2), it = (uint8_t)(k + 4);
      pl_val t1 =
          op_rat_mul_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[ia],
                          pl_app_args(pl_ptr(t->vstack[base + 1]))[4], false);
      pl_vpush(t, t1);
      pl_val t2 =
          op_rat_mul_vals(t, pl_app_args(pl_ptr(t->vstack[base]))[ic],
                          pl_app_args(pl_ptr(t->vstack[base + 1]))[5], false);
      pl_vpush(t, t2);
      pl_val s1 = op_rat_add_vals(t, t->vstack[t->vsp - 2],
                                  t->vstack[t->vsp - 1], false);
      t->vsp -= 1;
      t->vstack[t->vsp - 1] = s1;
      pl_val s2 =
          op_rat_add_vals(t, t->vstack[t->vsp - 1],
                          pl_app_args(pl_ptr(t->vstack[base]))[it], false);
      t->vstack[t->vsp - 1] = s2;
    }
  }

  pl_gc_reserve(t, PL_APP_CELLS(6));
  pl_val out = pl_mk_app_from(t, t->vstack[base + 2], 6, &t->vstack[base + 3]);
  t->vsp = base;
  return out;
}

/* ── The table ─────────────────────────────────────────────────────────── */

#define M2(a, b) ax_s2(a, b)
#define OP66(name, argc, mask, deep, body)                                     \
  {66, name, NULL, argc, mask, deep, PL_HOST_OP_NONE, false, false, body}
#define OP74(name, argc, mask, host)                                           \
  {74, 0, name, argc, mask, 0, host, true, false, NULL}
#define OP82(name, argc, mask, host)                                           \
  {82, 0, name, argc, mask, 0, host, true, false, NULL}
/* coordination effects: the machine blocks instead of executing;
 * deep is the initiation-time payload normalization */
#define OP82C(name, argc, mask, deep, body)                                    \
  {82, 0, name, argc, mask, deep, PL_HOST_OP_NONE, true, true, body}
/* Evaluator-local op 83 entries: no host-effect worker affinity. */
#define OP83_LOCAL(name, argc, mask, body)                                     \
  {83, 0, name, argc, mask, 0, PL_HOST_OP_NONE, false, false, body}
#define OP83_LOCAL_DEEP(name, argc, mask, deep, body)                          \
  {83, 0, name, argc, mask, deep, PL_HOST_OP_NONE, false, false, body}
/* Coordination effects are serviced in pkg/enki.
 * OP83C marks blocking/host-bound ops (host_effect = true); OP83C_ASYNC marks
 * non-binding async coordination ops (host_effect = false) that suspend the
 * actor without pinning an MT worker thread. */
#define OP83C(name, argc, mask, deep, body)                                    \
  {83, 0, name, argc, mask, deep, PL_HOST_OP_NONE, true, true, body}
#define OP83C_ASYNC(name, argc, mask, deep, body)                              \
  {83, 0, name, argc, mask, deep, PL_HOST_OP_NONE, false, true, body}

const pl_opdesc pl_ops[] = {
    /* op 0: core PLAN */
    {0, 0, NULL, 1, 0b1, 0, PL_HOST_OP_NONE, false, false, op_pin},
    {0, 1, NULL, 3, 0b111, 0, PL_HOST_OP_NONE, false, false, op_law},
    {0, 2, NULL, 6, 0b100000, 0, PL_HOST_OP_NONE, false, false, op_elim},

    OP66(ax_s3('P', 'i', 'n'), 1, 0b1, 0, op_pin),
    OP66(ax_s3('L', 'a', 'w'), 3, 0b111, 0, op_law),
    OP66(ax_s4('E', 'l', 'i', 'm'), 6, 0b100000, 0, op_elim),

    OP66(ax_s3('I', 'n', 'c'), 1, 0b1, 0, op_inc),
    OP66(ax_s3('D', 'e', 'c'), 1, 0b1, 0, op_dec),
    OP66(ax_s3('A', 'd', 'd'), 2, 0b11, 0, op_add),
    OP66(ax_s3('S', 'u', 'b'), 2, 0b11, 0, op_sub),
    OP66(ax_s3('M', 'u', 'l'), 2, 0b11, 0, op_mul),
    OP66(ax_s3('D', 'i', 'v'), 2, 0b11, 0, op_div),
    OP66(ax_s3('M', 'o', 'd'), 2, 0b11, 0, op_mod),
    OP66(ax_s3('R', 's', 'h'), 2, 0b11, 0, op_rsh),
    OP66(ax_s3('L', 's', 'h'), 2, 0b11, 0, op_lsh),

    OP66(ax_s5('C', 'a', 's', 'e', '2'), 3, 0b1, 0, op_case2),
    OP66(ax_s5('C', 'a', 's', 'e', '3'), 4, 0b1, 0, op_case3),
    OP66(ax_s5('C', 'a', 's', 'e', '4'), 5, 0b1, 0, op_case4),
    OP66(ax_s5('C', 'a', 's', 'e', '5'), 6, 0b1, 0, op_case5),
    OP66(ax_s5('C', 'a', 's', 'e', '6'), 7, 0b1, 0, op_case6),
    OP66(ax_s5('C', 'a', 's', 'e', '7'), 8, 0b1, 0, op_case7),
    OP66(ax_s5('C', 'a', 's', 'e', '8'), 9, 0b1, 0, op_case8),
    OP66(ax_s5('C', 'a', 's', 'e', '9'), 10, 0b1, 0, op_case9),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '0'), 11, 0b1, 0, op_case10),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '1'), 12, 0b1, 0, op_case11),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '2'), 13, 0b1, 0, op_case12),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '3'), 14, 0b1, 0, op_case13),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '4'), 15, 0b1, 0, op_case14),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '5'), 16, 0b1, 0, op_case15),
    OP66(ax_s6('C', 'a', 's', 'e', '1', '6'), 17, 0b1, 0, op_case16),
    OP66(ax_s4('C', 'a', 's', 'e'), 3, 0b11, 0, op_case),

    OP66(ax_s4('T', 'e', 's', 't'), 2, 0b11, 0, op_test),
    OP66(ax_s3('N', 'i', 'b'), 2, 0b11, 0, op_nib),
    OP66(ax_s5('L', 'o', 'a', 'd', '8'), 2, 0b11, 0, op_load8),
    OP66(ax_s7('L', 'o', 'a', 'd', 'V', 'a', 'r'), 3, 0b111, 0, op_loadvar),
    OP66(ax_s6('S', 't', 'o', 'r', 'e', '8'), 3, 0b111, 0, op_store8),
    OP66(ax_s3('S', 'e', 't'), 2, 0b11, 0, op_set),
    OP66(ax_s5('C', 'l', 'e', 'a', 'r'), 2, 0b11, 0, op_clear),
    OP66(ax_s3('B', 'e', 'x'), 1, 0b1, 0, op_bex),
    OP66(ax_s6('T', 'r', 'u', 'n', 'c', '8'), 1, 0b1, 0, op_trunc8),
    OP66(ax_s7('T', 'r', 'u', 'n', 'c', '1', '6'), 1, 0b1, 0, op_trunc16),
    OP66(ax_s7('T', 'r', 'u', 'n', 'c', '3', '2'), 1, 0b1, 0, op_trunc32),
    OP66(ax_s7('T', 'r', 'u', 'n', 'c', '6', '4'), 1, 0b1, 0, op_trunc64),
    OP66(ax_s5('T', 'r', 'u', 'n', 'c'), 2, 0b11, 0, op_trunc),
    OP66(ax_s4('B', 'i', 't', 's'), 1, 0b1, 0, op_bits),
    OP66(ax_s5('B', 'y', 't', 'e', 's'), 1, 0b1, 0, op_bytes),

    OP66(ax_s5('U', 'n', 'p', 'i', 'n'), 1, 0b1, 0, op_unpin),
    OP66(ax_s3('S', 'e', 'q'), 2, 0b01, 0, op_seq),
    OP66(ax_s4('S', 'e', 'q', '2'), 3, 0b011, 0, op_seq2),
    OP66(ax_s4('S', 'e', 'q', '3'), 4, 0b0111, 0, op_seq3),
    OP66(ax_s3('S', 'a', 'p'), 2, 0b10, 0, op_sap),
    OP66(ax_s4('S', 'a', 'p', '2'), 3, 0b110, 0, op_sap2),
    OP66(ax_s4('T', 'y', 'p', 'e'), 1, 0b1, 0, op_type),
    OP66(ax_s5('I', 's', 'P', 'i', 'n'), 1, 0b1, 0, op_is_pin),
    OP66(ax_s5('I', 's', 'L', 'a', 'w'), 1, 0b1, 0, op_is_law),
    OP66(ax_s5('I', 's', 'A', 'p', 'p'), 1, 0b1, 0, op_is_app),
    OP66(ax_s5('I', 's', 'N', 'a', 't'), 1, 0b1, 0, op_is_nat),
    OP66(ax_s3('N', 'a', 't'), 1, 0b1, 0, op_nat),
    OP66(ax_s5('A', 'r', 'i', 't', 'y'), 1, 0b1, 0, op_arity),
    OP66(ax_s4('N', 'a', 'm', 'e'), 1, 0b1, 0, op_name),
    OP66(ax_s4('B', 'o', 'd', 'y'), 1, 0b1, 0, op_body),

    OP66(ax_s3('R', 'o', 'w'), 3, 0b011, 0, op_row),
    OP66(ax_s3('R', 'e', 'p'), 3, 0b101, 0, op_rep),
    OP66(ax_s5('S', 'l', 'i', 'c', 'e'), 3, 0b111, 0, op_slice),
    OP66(ax_s4('W', 'e', 'l', 'd'), 2, 0b11, 0, op_weld),
    OP66(ax_s5('F', 'o', 'r', 'c', 'e'), 1, 0, 0, op_force),
    OP66(ax_s7('D', 'e', 'e', 'p', 'S', 'e', 'q'), 2, 0, 0, op_deepseq),
    OP66(ax_s2('U', 'p'), 3, 0b101, 0, op_up),
    OP66(ax_s6('U', 'p', 'U', 'n', 'i', 'q'), 3, 0b101, 0, op_up),
    OP66(ax_s4('C', 'o', 'u', 'p'), 2, 0b11, 0, op_coup),
    OP66(ax_s3('T', 'r', 'y'), 2, 0, 0, op_try),
    OP66(ax_s5('T', 'h', 'r', 'o', 'w'), 1, 0b1, 0b1, op_throw),
    OP66(ax_s2('H', 'd'), 1, 0b1, 0, op_hd),
    OP66(ax_s2('I', 'x'), 2, 0b11, 0, op_ix),
    OP66(ax_s3('I', 'x', '0'), 1, 0b1, 0, op_ix0),
    OP66(ax_s3('I', 'x', '1'), 1, 0b1, 0, op_ix1),
    OP66(ax_s3('I', 'x', '2'), 1, 0b1, 0, op_ix2),
    OP66(ax_s3('I', 'x', '3'), 1, 0b1, 0, op_ix3),
    OP66(ax_s3('I', 'x', '4'), 1, 0b1, 0, op_ix4),
    OP66(ax_s3('I', 'x', '5'), 1, 0b1, 0, op_ix5),
    OP66(ax_s3('I', 'x', '6'), 1, 0b1, 0, op_ix6),
    OP66(ax_s3('I', 'x', '7'), 1, 0b1, 0, op_ix7),
    OP66(ax_s4('S', 'a', 'v', 'e'), 1, 0b1, 0b1, op_save),
    OP66(ax_s4('L', 'o', 'a', 'd'), 1, 0b1, 0, op_load),
    OP66(ax_s5('T', 'r', 'a', 'c', 'e'), 2, 0, 0b1, op_trace),
    OP66(ax_s3('N', 'i', 'l'), 1, 0b1, 0, op_nil),
    OP66(ax_s5('T', 'r', 'u', 't', 'h'), 1, 0b1, 0, op_truth),
    OP66(ax_s2('O', 'r'), 2, 0b01, 0, op_or),
    OP66(ax_s3('N', 'o', 'r'), 2, 0b01, 0, op_nor),
    OP66(ax_s3('A', 'n', 'd'), 2, 0b01, 0, op_and),
    OP66(ax_s2('I', 'f'), 3, 0b001, 0, op_if),
    OP66(ax_s3('I', 'f', 'z'), 3, 0b001, 0, op_ifz),
    OP66(ax_s2('E', 'q'), 2, 0b11, 0, op_eq),
    OP66(ax_s2('N', 'e'), 2, 0b11, 0, op_ne),
    OP66(ax_s2('L', 't'), 2, 0b11, 0, op_lt),
    OP66(ax_s2('L', 'e'), 2, 0b11, 0, op_le),
    OP66(ax_s2('G', 't'), 2, 0b11, 0, op_gt),
    OP66(ax_s2('G', 'e'), 2, 0b11, 0, op_ge),
    OP66(ax_s3('C', 'm', 'p'), 2, 0b11, 0, op_cmp),
    OP66(ax_s2('S', 'z'), 1, 0b1, 0, op_sz),
    OP66(ax_s4('L', 'a', 's', 't'), 1, 0b1, 0, op_last),
    OP66(ax_s4('I', 'n', 'i', 't'), 1, 0b1, 0, op_init),
    OP66(ax_s5('E', 'q', 'u', 'a', 'l'), 2, 0b11, 0b11, op_equal),
    OP66(ax_s7('I', 'n', 's', 't', 'a', 'l', 'l'), 1, 0b1, 0b1, op_install),
    OP66(ax_s7('C', 'o', 'm', 'p', 'i', 'l', 'e'), 1, 0b1, 0b1, op_compile),

    /* op 82: rplan I/O (mode-gated in eval.c) */
    OP82("Input", 1, 0b1, PL_HOST_OP_INPUT),
    OP82("Output", 1, 0b1, PL_HOST_OP_OUTPUT),
    OP82("Warn", 1, 0b1, PL_HOST_OP_WARN),
    OP82("ReadFile", 1, 0b1, PL_HOST_OP_READ_FILE),
    OP82("WriteFile", 2, 0b11, PL_HOST_OP_WRITE_FILE),
    OP82("Print", 1, 0b1, PL_HOST_OP_PRINT),
    OP82("Stamp", 1, 0b1, PL_HOST_OP_STAMP),
    OP82("Now", 1, 0, PL_HOST_OP_NOW),
    OP82("CloseFd", 1, 0b1, PL_HOST_OP_CLOSE_FD),
    OP82("Listen", 1, 0b1, PL_HOST_OP_LISTEN),
    OP82("Accept", 1, 0b1, PL_HOST_OP_ACCEPT),
    OP82("Read", 2, 0b11, PL_HOST_OP_READ),
    OP82("Write", 2, 0b11, PL_HOST_OP_WRITE),
    /* payloads deep-normalize at initiation: forcing — and any
     * effects within it — runs as the sender's own execution, before
     * the request parks; the service pins already-normal values */
    OP82C("Spawn", 1, 0, 0b1, pl_op82_spawn),
    OP82C("Send", 2, 0b01, 0b10, pl_op82_send),
    OP82C("SendCaps", 3, 0b001, 0b110, pl_op82_send_caps),
    OP82C("Recv", 1, 0b1, 0, pl_op82_recv),
    OP82C("CloseHandle", 1, 0b1, 0, pl_op82_close_handle),
    OP82("Connect", 3, 0b111, PL_HOST_OP_CONNECT),

    /* op 83: provisional primops; their PLAN-level semantics are deliberately
     * not yet committed.  Coordination operations are executor-serviced and
     * mode-gated like op 82; profiling operations stay evaluator-local.
     * ReadFolder returns an arbitrary row, so it cannot use op 82's nat-only
     * direct-effect replay seam.  Fetch args deep-normalize at initiation: the
     * request/config rows are consumed from C at service time, and effects
     * inside them run as the caller's own execution before the request parks.
     */
    OP83C("ReadFolder", 1, 0b1, 0, pl_op83_read_folder),
    OP83C("Fetch", 2, 0b11, 0b11, pl_op83_fetch),
    /* Non-binding timer sleep (seconds). Sleep remains index 126. */
    OP83C_ASYNC("Sleep", 1, 0b1, 0, pl_op83_sleep),
    OP83_LOCAL("ZoneStart", 1, 0b1, pl_op83_zone_start),
    OP83_LOCAL("ZoneEnd", 1, 0b1, pl_op83_zone_end),

    /* op 66 additions are appended to preserve every established index. */
    OP66(ax_s5('s', 'c', 'a', 'n', '8'), 4, 0b1111, 0, op_scan8),
    OP66(ax_s7('S', 't', 'r', 'T', 'r', 'e', 'e'), 1, 0b1, 0b1, op_strtree),

    /* Reaver exposes these provisional string operations through splan. */
    OP83_LOCAL_DEEP("scan8", 4, 0b1111, 0, op_scan8),
    OP83_LOCAL_DEEP("StrTree", 1, 0b1, 0b1, op_strtree),

    /* Memo stays index 133. */
    OP66(ax_s4('M', 'e', 'm', 'o'), 2, 0b11, 0, op_memo),

    /* Deterministic crypto; append to preserve established indices. */
    OP83_LOCAL("Blake3", 1, 0b1, pl_op83_blake3),
    OP83_LOCAL("Sha256", 2, 0b11, pl_op83_sha256),
    OP83_LOCAL("Ed25519PublicKey", 1, 0b1, pl_op83_ed25519_public_key),
    OP83_LOCAL("Ed25519Sign", 2, 0b11, pl_op83_ed25519_sign),
    OP83_LOCAL("Ed25519Verify", 3, 0b111, pl_op83_ed25519_verify),
    OP83_LOCAL("Blake3Keyed", 2, 0b11, pl_op83_blake3_keyed),
    OP83_LOCAL("HmacSha256", 2, 0b11, pl_op83_hmac_sha256),

    OP66(ax_s3('I', 'c', 'e'), 1, 0b1, 0b1, op_ice),
    OP83C("ReadBat", 1, 0b1, 0, pl_op83_read_bat),
    OP83_LOCAL_DEEP("BatEq", 2, 0b11, 0b11, op_bateq),
    OP83_LOCAL_DEEP("BatHash", 1, 0b1, 0b1, op_bathash),
    OP82C("Self", 1, 0b1, 0, pl_op82_self),
    /* Compatibility alias for Seq (handles are now ordinary WHNF values).
     * Kept at index 146 to preserve established indices. */
    OP66(ax_s7('S', 'e', 'q', 'H', 'o', 's', 't'), 2, 0b01, 0, op_seq),
    /* Pins as values: indices 147 to 151, before the Mesa range, which
     * lookup takes as the table's last entries. */
    OP83_LOCAL_DEEP("PinHash", 1, 0b1, 0b1, pl_op83_pin_hash),
    OP83_LOCAL_DEEP("PinBytes", 1, 0b1, 0b1, pl_op83_pin_bytes),
    OP83_LOCAL("PinFrom", 1, 0b1, pl_op83_pin_from),
    OP83_LOCAL("PinNames", 1, 0b1, pl_op83_pin_names),
    OP83_LOCAL_DEEP("PinParts", 1, 0b1, 0b1, pl_op83_pin_parts),
    /* Sockets that answer instead of raising: indices 152 and 153. */
    {83, 0, "ReadAll", 2, 0b11, 0, PL_HOST_OP_NONE, true, false,
     pl_op83_read_all},
    {83, 0, "SendTo", 4, 0b1111, 0, PL_HOST_OP_NONE, true, false,
     pl_op83_send_to},
    /* What two worlds share and seal with: indices 154 to 156. */
    OP83_LOCAL("BoxKey", 2, 0b11, pl_op83_box_key),
    OP83_LOCAL("SecretSeal", 4, 0b1111, pl_op83_secret_seal),
    OP83_LOCAL("SecretOpen", 4, 0b1111, pl_op83_secret_open),
    /* What a foot takes from the operating system: indices 157 and 158.
     * Entropy gives bytes for a seed; Folder makes a folder inside the file
     * root, for a foot's own files. */
    {83, 0, "Entropy", 1, 0b1, 0, PL_HOST_OP_NONE, true, false,
     pl_op83_entropy},
    {83, 0, "Folder", 1, 0b1, 0, PL_HOST_OP_NONE, true, false, pl_op83_folder},
    /* BIP-340 Schnorr (secp256k1): indices 159 to 164, before the Mesa range.
     */
    OP83_LOCAL("Bip340PublicKey", 1, 0b1, pl_op83_bip340_public_key),
    OP83_LOCAL("Bip340Keygen", 1, 0, pl_op83_bip340_keygen),
    OP83_LOCAL("Bip340Sign", 3, 0b111, pl_op83_bip340_sign),
    OP83_LOCAL("Bip340Verify", 3, 0b111, pl_op83_bip340_verify),
    OP83_LOCAL("Bip340TweakSecretKey", 2, 0b11,
               pl_op83_bip340_tweak_secret_key),
    OP83_LOCAL("Bip340TweakPublicKey", 2, 0b11,
               pl_op83_bip340_tweak_public_key),
    /* Ed25519 scalar addition (scap / scas): indices 165 and 166, before the
     * Mesa range. */
    OP83_LOCAL("Ed25519AddScalarPub", 2, 0b11, pl_op83_ed25519_add_scalar_pub),
    OP83_LOCAL("Ed25519AddScalarSec", 2, 0b11, pl_op83_ed25519_add_scalar_sec),
    /* op 74 (JPLAN): index 167, before the appended families. Environment and
     * row entries are direct process-local handles; only row and source force.
     */
    OP74("Eval", 3, 0b110, PL_HOST_OP_JPLAN_EVAL),
/* Mesa: handle row and data are both deeply normalized (handles are NF). */
#define MESA_OP(name)                                                          \
  {83, 0, name, 2, 0, 0b11, PL_HOST_OP_NONE, true, false, pl_op83_mesa},
#include "../../mesa/include/ops.def"
#undef MESA_OP
#define NG_OP(name, coord)                                                     \
  {83, 0, name, 2, 0, 0b11, PL_HOST_OP_NONE, true, coord, pl_op83_nogfx},
#include "../../nogfx/include/ops.def"
#undef NG_OP
    /* Append after every established operation: nonblocking mailbox receive
     * for UI actors which also pump native input. The response has exactly
     * Recv's [message,caps] shape, or the empty row when no mail is queued. */
    OP83C("TryRecv", 1, 0b1, 0, pl_op82_recv),
    OP83_LOCAL("TryTimed", 3, 0b001, op_try_timed),
#define BB_OP(name)                                                            \
  {83, 0, name, 2, 0, 0b11, PL_HOST_OP_NONE, true, false, pl_op83_buffer},
#include "plan/bytebuffer_ops.def"
#undef BB_OP
#define NG_OP(name, coord)                                                     \
  {83, 0, name, 2, 0, 0b11, PL_HOST_OP_NONE, true, coord, pl_op83_nogfx},
#include "../../nogfx/include/buffer_ops.def"
#undef NG_OP
    /* Native IEEE-754 binary32 ops (op 66; appended at the tail so every
     * established pl_ops index stays untouched). */
    OP66(ax_s6('F', '3', '2', 'A', 'd', 'd'), 2, 0b11, 0, op_f32_add),
    OP66(ax_s6('F', '3', '2', 'S', 'u', 'b'), 2, 0b11, 0, op_f32_sub),
    OP66(ax_s6('F', '3', '2', 'M', 'u', 'l'), 2, 0b11, 0, op_f32_mul),
    OP66(ax_s6('F', '3', '2', 'D', 'i', 'v'), 2, 0b11, 0, op_f32_div),
    OP66(ax_s6('F', '3', '2', 'F', 'm', 'a'), 3, 0b111, 0, op_f32_fma),
    OP66(ax_s6('F', '3', '2', 'N', 'e', 'g'), 1, 0b1, 0, op_f32_neg),
    OP66(ax_s6('F', '3', '2', 'A', 'b', 's'), 1, 0b1, 0, op_f32_abs),
    OP66(ax_s6('F', '3', '2', 'M', 'i', 'n'), 2, 0b11, 0, op_f32_min),
    OP66(ax_s6('F', '3', '2', 'M', 'a', 'x'), 2, 0b11, 0, op_f32_max),
    OP66(ax_s7('F', '3', '2', 'S', 'q', 'r', 't'), 1, 0b1, 0, op_f32_sqrt),
    OP66(ax_s7('F', '3', '2', 'F', 'l', 'o', 'r'), 1, 0b1, 0, op_f32_floor),
    OP66(ax_s7('F', '3', '2', 'C', 'e', 'i', 'l'), 1, 0b1, 0, op_f32_ceil),
    OP66(ax_s7('F', '3', '2', 'T', 'r', 'n', 'c'), 1, 0b1, 0, op_f32_trunc),
    OP66(ax_s6('F', '3', '2', 'R', 'n', 'd'), 1, 0b1, 0, op_f32_round),
    OP66(ax_s5('F', '3', '2', 'E', 'q'), 2, 0b11, 0, op_f32_eq),
    OP66(ax_s5('F', '3', '2', 'L', 't'), 2, 0b11, 0, op_f32_lt),
    OP66(ax_s5('F', '3', '2', 'L', 'e'), 2, 0b11, 0, op_f32_le),
    OP66(ax_s6('F', '3', '2', 'C', 'm', 'p'), 2, 0b11, 0, op_f32_cmp),
    OP66(ax_s6('F', '3', '2', 'N', 'a', 't'), 1, 0b1, 0, op_f32_nat),
    OP66(ax_s7('F', '3', '2', 'N', 'e', 'g', 'N'), 1, 0b1, 0, op_f32_negn),
    OP66(ax_s6('F', '3', '2', 'R', 'a', 't'), 3, 0b111, 0, op_f32_rat),
    OP66(ax_s6('F', '3', '2', 'T', 'o', 'N'), 1, 0b1, 0, op_f32_ton),
    /* Exact rational & 2D affine geometry primops (appended at tail). */
    OP66(ax_s3('G', 'c', 'd'), 2, 0b11, 0, op_gcd),
    OP66(ax_s6('R', 'a', 't', 'A', 'd', 'd'), 2, 0b11, 0b11, op_rat_add),
    OP66(ax_s6('R', 'a', 't', 'S', 'u', 'b'), 2, 0b11, 0b11, op_rat_sub),
    OP66(ax_s6('R', 'a', 't', 'M', 'u', 'l'), 2, 0b11, 0b11, op_rat_mul),
    OP66(ax_s6('R', 'a', 't', 'D', 'i', 'v'), 2, 0b11, 0b11, op_rat_div),
    OP66(ax_s6('R', 'a', 't', 'C', 'm', 'p'), 2, 0b11, 0b11, op_rat_cmp),
    OP66(ax_s6('M', 'a', 't', 'M', 'u', 'l'), 2, 0b11, 0b11, op_mat_mul),
    /* Manual local-heap Cheney GC hint (appended at tail; preserves indices).
     */
    OP83_LOCAL("GCCollect", 1, 0b1, op_gc_collect),
    /* Monotonic clock (ns) and non-binding millisecond timer (appended at
     * tail). */
    OP83_LOCAL("MonoNow", 1, 0, pl_op83_mono_now),
    OP83C_ASYNC("SleepMs", 1, 0b1, 0, pl_op83_sleep_ms),
    /* Shrine network I/O device (Phase 1: device info, byte streams, wait
     * cancellation). */
    OP83C_ASYNC("NetInfo", 1, 0b1, 0b1, pl_op83_async1),
    OP83C_ASYNC("NetStreamRead", 3, 0b111, 0b111, pl_op83_async3),
    OP83C_ASYNC("NetStreamWrite", 3, 0b111, 0b111, pl_op83_async3),
    OP83C_ASYNC("NetStreamFinish", 2, 0b11, 0b11, pl_op83_async2),
    OP83C_ASYNC("NetStreamStop", 1, 0b1, 0b1, pl_op83_async1),
    OP83C_ASYNC("NetStreamAbort", 2, 0b11, 0b11, pl_op83_async2),
    OP83C_ASYNC("CancelWait", 1, 0b1, 0b1, pl_op83_async1),
    /* Shrine network I/O device (Phase 2: inbound HTTP/1.1 server). */
    OP83C_ASYNC("NetHttpListen", 2, 0b11, 0b11, pl_op83_async2),
    OP83C_ASYNC("NetHttpAccept", 2, 0b11, 0b11, pl_op83_async2),
    OP83C_ASYNC("NetHttpReply", 2, 0b11, 0b11, pl_op83_async2),
    OP83C_ASYNC("NetHttpAbort", 1, 0b1, 0b1, pl_op83_async1),
    OP83C_ASYNC("NetHttpClose", 3, 0b111, 0b111, pl_op83_async3),
    /* Shrine network I/O device (Phase 3: outbound HTTP/1.1 client). */
    OP83C_ASYNC("NetHttpOpen", 3, 0b111, 0b111, pl_op83_async3),
    OP83C_ASYNC("NetHttpAwait", 2, 0b11, 0b11, pl_op83_async2),
};

/* First index after the fixed core/bucketed table (0..167, ending at
 * OP74("Eval") at index 167). All appended Mesa/NoGfx/Buffer/F32/Rat/GC ops
 * start here so appending more ops never shifts prior indices or breaks lookup.
 */
#define PL_OPS_APPENDED_START 168u

const size_t pl_nops = sizeof(pl_ops) / sizeof(pl_ops[0]);

typedef struct pl_opbucket {
  const uint16_t* ix;
  size_t n;
} pl_opbucket;

#define PL_IX_BUCKET(a) ((pl_opbucket){(a), sizeof(a) / sizeof((a)[0])})

static const uint16_t pl_op0_argc1[] = {0};
static const uint16_t pl_op0_argc3[] = {1};
static const uint16_t pl_op0_argc6[] = {2};

static const uint16_t pl_op66_argc1[] = {
    3,  6,  7,  38, 39, 40, 41, 42, 44,  45,  46,  52,  53,  54,
    55, 56, 57, 58, 59, 60, 65, 71, 72,  74,  75,  76,  77,  78,
    79, 80, 81, 82, 83, 85, 86, 99, 100, 101, 103, 104, 130, 141};
static const uint16_t pl_op66_argc2[] = {
    8,  9,  10, 11, 12, 13, 14, 31, 32, 33, 36, 37, 43, 47, 50,  64,  66,
    69, 70, 73, 84, 87, 88, 89, 92, 93, 94, 95, 96, 97, 98, 102, 133, 146};
static const uint16_t pl_op66_argc3[] = {4,  15, 30, 34, 35, 48, 51,
                                         61, 62, 63, 67, 68, 90, 91};
static const uint16_t pl_op66_argc4[] = {16, 49, 129};
static const uint16_t pl_op66_argc5[] = {17};
static const uint16_t pl_op66_argc6[] = {5, 18};
static const uint16_t pl_op66_argc7[] = {19};
static const uint16_t pl_op66_argc8[] = {20};
static const uint16_t pl_op66_argc9[] = {21};
static const uint16_t pl_op66_argc10[] = {22};
static const uint16_t pl_op66_argc11[] = {23};
static const uint16_t pl_op66_argc12[] = {24};
static const uint16_t pl_op66_argc13[] = {25};
static const uint16_t pl_op66_argc14[] = {26};
static const uint16_t pl_op66_argc15[] = {27};
static const uint16_t pl_op66_argc16[] = {28};
static const uint16_t pl_op66_argc17[] = {29};

static const uint16_t pl_op82_argc1[] = {105, 106, 107, 108, 110, 111, 112,
                                         113, 114, 115, 118, 121, 122, 145};
static const uint16_t pl_op82_argc2[] = {109, 116, 117, 119};
static const uint16_t pl_op82_argc3[] = {120, 123};

static const uint16_t pl_op83_argc1[] = {124, 126, 127, 128, 132, 134,
                                         136, 142, 144, 147, 148, 149,
                                         150, 151, 157, 158, 159, 160};
static const uint16_t pl_op83_argc2[] = {125, 135, 137, 139, 140, 143,
                                         152, 154, 163, 164, 165, 166};
static const uint16_t pl_op83_argc3[] = {138, 161, 162};
static const uint16_t pl_op83_argc4[] = {131, 153, 155, 156};
static const uint16_t pl_op74_argc3[] = {167};

static pl_opbucket pl_op_lookup_bucket(uint64_t opset, uint32_t argc) {
  switch (opset) {
  case 0:
    switch (argc) {
    case 1:
      return PL_IX_BUCKET(pl_op0_argc1);
    case 3:
      return PL_IX_BUCKET(pl_op0_argc3);
    case 6:
      return PL_IX_BUCKET(pl_op0_argc6);
    }
    break;
  case 66:
    switch (argc) {
    case 1:
      return PL_IX_BUCKET(pl_op66_argc1);
    case 2:
      return PL_IX_BUCKET(pl_op66_argc2);
    case 3:
      return PL_IX_BUCKET(pl_op66_argc3);
    case 4:
      return PL_IX_BUCKET(pl_op66_argc4);
    case 5:
      return PL_IX_BUCKET(pl_op66_argc5);
    case 6:
      return PL_IX_BUCKET(pl_op66_argc6);
    case 7:
      return PL_IX_BUCKET(pl_op66_argc7);
    case 8:
      return PL_IX_BUCKET(pl_op66_argc8);
    case 9:
      return PL_IX_BUCKET(pl_op66_argc9);
    case 10:
      return PL_IX_BUCKET(pl_op66_argc10);
    case 11:
      return PL_IX_BUCKET(pl_op66_argc11);
    case 12:
      return PL_IX_BUCKET(pl_op66_argc12);
    case 13:
      return PL_IX_BUCKET(pl_op66_argc13);
    case 14:
      return PL_IX_BUCKET(pl_op66_argc14);
    case 15:
      return PL_IX_BUCKET(pl_op66_argc15);
    case 16:
      return PL_IX_BUCKET(pl_op66_argc16);
    case 17:
      return PL_IX_BUCKET(pl_op66_argc17);
    }
    break;
  case 74:
    if (argc == 3)
      return PL_IX_BUCKET(pl_op74_argc3);
    break;
  case 82:
    switch (argc) {
    case 1:
      return PL_IX_BUCKET(pl_op82_argc1);
    case 2:
      return PL_IX_BUCKET(pl_op82_argc2);
    case 3:
      return PL_IX_BUCKET(pl_op82_argc3);
    }
    break;
  case 83:
    switch (argc) {
    case 1:
      return PL_IX_BUCKET(pl_op83_argc1);
    case 2:
      return PL_IX_BUCKET(pl_op83_argc2);
    case 3:
      return PL_IX_BUCKET(pl_op83_argc3);
    case 4:
      return PL_IX_BUCKET(pl_op83_argc4);
    }
    break;
  }
  return (pl_opbucket){NULL, 0};
}

static bool nat_name_eq(pl_val v, const char* s) {
  if (!pl_is_nat(v))
    return false;
  size_t n = strlen(s);
  if (pl_nat_byte_len(v) != n)
    return false;
  for (size_t i = 0; i < n; i++) {
    if (pl_nat_byte_at(v, i) != (uint8_t)s[i])
      return false;
  }
  return true;
}

int pl_op_lookup(uint64_t opset, pl_val name, uint32_t argc) {
  pl_opbucket b = pl_op_lookup_bucket(opset, argc);
  for (size_t j = 0; j < b.n; j++) {
    size_t i = b.ix[j];
    const pl_opdesc* d = &pl_ops[i];
    // ax_assume(d->opset == opset && d->argc == argc,
    // "primop lookup bucket mismatch");
    if (d->name_c != NULL ? nat_name_eq(name, d->name_c)
                          : (pl_is_nat63(name) && d->name == name))
      return (int)i;
  }
  /* Appended families start at the stable end of the original core table.
   * Match opset and arity as well as name; appending must not move prior ops.
   */
  if (opset == 66 && pl_is_nat63(name)) {
    for (size_t i = PL_OPS_APPENDED_START; i < pl_nops; i++)
      if (pl_ops[i].opset == 66 && pl_ops[i].argc == argc &&
          pl_ops[i].name == name)
        return (int)i;
  }
  if (opset == 83) {
    for (size_t i = PL_OPS_APPENDED_START; i < pl_nops; i++)
      if (pl_ops[i].opset == 83 && pl_ops[i].argc == argc &&
          pl_ops[i].name_c != NULL && nat_name_eq(name, pl_ops[i].name_c))
        return (int)i;
  }
  return -1;
}
