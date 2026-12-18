#ifndef PLAN_AOT_RT_H
#define PLAN_AOT_RT_H

/* Runtime helpers included by generated PLAN AOT C files.
 * Keeps hot paths (WHNF/nat63 checks, bump-pointer row alloc, direct musttail
 * law calls AND direct musttail native returns) fully inlined in registers,
 * while keeping cold IND chasing / batch / thunk helpers out-of-line. */

#include "plan/aot.h"
#include "plan/bytecode.h"
#include "plan/heap.h"
#include "plan/value.h"
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PL_AOT_RETURN UINT32_MAX

#if defined(__clang__) && defined(__has_attribute)
#if __has_attribute(musttail) && (defined(__aarch64__) || defined(__x86_64__))
#define PL_AOT_MUSTTAIL __attribute__((musttail))
#else
#define PL_AOT_MUSTTAIL
#endif
#else
#define PL_AOT_MUSTTAIL
#endif

#if defined(PL_AOT) && !defined(PL_SLJIT)
struct pl_jit {
  pl_aot_fn fn;
};
#endif

/* Direct native-to-native law entry (implemented in aot.c, exact mirror of
 * jit.c's enter_law). Returns true and sets *out_fn / *out_pc when the callee
 * is an AOT-compiled exact-arity law whose strict args are already WHNF. */
bool pl_aot_enter_law(pl_thread* t, pl_frame* caller, uint32_t count,
                      uint32_t continuation, pl_aot_fn* out_fn,
                      uint32_t* out_pc);

/* Opaque batch metadata accessor (matches src/batch.h layout). */
typedef struct pl_aot_batch_step {
  uint32_t op, arg, aux;
  uint64_t flags;
} pl_aot_batch_step;

typedef struct pl_aot_batch {
  uint32_t start, end, cells, extra, depth, vars, nsteps;
  pl_aot_batch_step* steps;
} pl_aot_batch;

/* Out-of-line cold/allocation helpers (implemented in aot.c).
 * Note: sp is passed by value and returned (NULL on failure) so clang NEVER
 * needs to spill `sp` to the C stack frame! */
uint32_t pl_aot_op_strict_mask(uint32_t op_idx);
bool pl_aot_resolve_whnf_slow(pl_val* vp, uint64_t* fuelp, uint32_t steps,
                              bool charge);
bool pl_aot_force_top_slow(pl_val* sp, pl_val* base, uint64_t* fuelp);
pl_val* pl_aot_run_batch(pl_thread* t, pl_frame* fr, pl_val* sp, pl_val* vs,
                         pl_val* base, const pl_op_t* ops, uint32_t batch_idx);
pl_val* pl_aot_mk_thk(pl_thread* t, pl_val* sp, pl_val* base, const pl_op_t* o);

#define AOT_INLINE static inline __attribute__((always_inline))

/* ── Inline VM Primitives ──────────────────────────────────────────────── */

AOT_INLINE bool aot_resolve_whnf(pl_val* vp, uint64_t* fuelp, uint32_t steps,
                                 bool charge) {
  if (__builtin_expect(pl_tag(*vp) != PL_TAG_DEFER, 1))
    return true;
  return pl_aot_resolve_whnf_slow(vp, fuelp, steps, charge);
}

AOT_INLINE bool aot_small_nat(pl_val* vp) {
  pl_val v = *vp;
  if (__builtin_expect(pl_is_nat63(v), 1))
    return true;
  uint64_t tag = pl_tag(v);
  if (tag == PL_TAG_NAT || tag == PL_TAG_DEFER)
    return false;
  *vp = 0;
  return true;
}

AOT_INLINE bool aot_force_top(pl_val* sp, pl_val* base, uint64_t* fuelp) {
  if (__builtin_expect(
          sp >= base + 1 && *fuelp > 1 && pl_tag(sp[-1]) != PL_TAG_DEFER, 1)) {
    (*fuelp)--;
    return true;
  }
  return pl_aot_force_top_slow(sp, base, fuelp);
}

AOT_INLINE pl_val* aot_mk_row_inline(pl_thread* t, pl_val* sp, pl_val* base,
                                     uint32_t argc) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)t;
  (void)sp;
  (void)base;
  (void)argc;
  return NULL;
#else
  uint32_t count = argc + 1u;
  uint32_t cells = PL_APP_CELLS(argc);
  if (__builtin_expect((size_t)(sp - base) < count, 0))
    return NULL;
  pl_val* src = sp - count;
  if (__builtin_expect(!pl_is_nat63(src[0]), 0))
    return NULL;
  pl_heap* h = t->heap;
  pl_cell* cur = h->free;
  if (__builtin_expect((size_t)(h->limit - cur) < cells, 0))
    return NULL;
  cur[0] = pl_hdr_make(PL_K_APP, 0, 0, cells);
  for (uint32_t k = 0; k < count; k++)
    cur[1 + k] = src[k];
  h->free = cur + cells;
  sp -= argc;
  sp[-1] = pl_make(PL_TAG_APP, cur);
  return sp;
#endif
}

/* ── Primitive Opcode IDs (matching jit.c) ─────────────────────────────── */

typedef enum pl_aot_prim {
  AP_NONE = 0,
  AP_Inc,
  AP_Dec,
  AP_Add,
  AP_Sub,
  AP_Mul,
  AP_Div,
  AP_Mod,
  AP_Rsh,
  AP_Lsh,
  AP_Test,
  AP_Nib,
  AP_Load8,
  AP_LoadVar,
  AP_Store8,
  AP_Set,
  AP_Clear,
  AP_Bex,
  AP_Trunc8,
  AP_Trunc16,
  AP_Trunc32,
  AP_Trunc64,
  AP_Trunc,
  AP_Bits,
  AP_Bytes,
  AP_Nil,
  AP_Truth,
  AP_Eq,
  AP_Ne,
  AP_Lt,
  AP_Le,
  AP_Gt,
  AP_Ge,
  AP_Cmp,
  AP_Nat,
  AP_Type,
  AP_IsPin,
  AP_IsLaw,
  AP_IsApp,
  AP_IsNat,
  AP_Arity,
  AP_Name,
  AP_Body,
  AP_Unpin,
  AP_Hd,
  AP_Sz,
  AP_Last,
  AP_Ix,
  AP_Ix0,
  AP_Ix1,
  AP_Ix2,
  AP_Ix3,
  AP_Ix4,
  AP_Ix5,
  AP_Ix6,
  AP_Ix7,
  AP_Or,
  AP_Nor,
  AP_And,
  AP_If,
  AP_Ifz,
  AP_Seq,
  AP_Seq2,
  AP_Seq3,
  AP_Case,
  AP_Case2,
  AP_Case3,
  AP_Case4,
  AP_Case5,
  AP_Case6,
  AP_Case7,
  AP_Case8,
  AP_Case9,
  AP_Case10,
  AP_Case11,
  AP_Case12,
  AP_Case13,
  AP_Case14,
  AP_Case15,
  AP_Case16,
  AP_Force,
  AP_DeepSeq,
  AP_Equal,
  AP_F32Add,
  AP_F32Sub,
  AP_F32Mul,
  AP_F32Div,
  AP_F32Fma,
  AP_F32Neg,
  AP_F32Abs,
  AP_F32Min,
  AP_F32Max,
  AP_F32Sqrt,
  AP_F32Flor,
  AP_F32Ceil,
  AP_F32Trnc,
  AP_F32Rnd,
  AP_F32Eq,
  AP_F32Lt,
  AP_F32Le,
  AP_F32Cmp,
  AP_F32Nat,
  AP_F32NegN,
  AP_F32Rat,
  AP_F32ToN,
} pl_aot_prim;

#define AOT_F32_QNAN UINT32_C(0x7fc00000)

AOT_INLINE float aot_f32_from_bits(uint32_t u) {
  float f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

AOT_INLINE uint32_t aot_f32_to_bits(float f) {
  if (__builtin_expect(isnan(f), 0))
    return AOT_F32_QNAN;
  uint32_t u;
  memcpy(&u, &f, sizeof(u));
  return u;
}

/* Generic inlined primop executor: because prim, argc, smask, flags are
 * compile-time constants at every call site, clang -O2 constant-folds the
 * entire switch away to ~5–15 arm64 instructions! */
AOT_INLINE pl_val* aot_exec_prim(pl_val* sp, pl_val* base, uint64_t* fuelp,
                                 pl_aot_prim prim, uint32_t argc,
                                 uint32_t smask, bool thunk, bool ready,
                                 bool tail, bool spec_body) {
  uint32_t steps = thunk ? 0u
                         : 1u + (uint32_t)__builtin_popcount(smask) +
                               (uint32_t)tail + (prim == AP_Equal ? 2u : 0u) +
                               (prim == AP_DeepSeq ? 1u : 0u);
  if (__builtin_expect((size_t)(sp - base) < argc, 0))
    return NULL;
  if (steps && __builtin_expect(*fuelp <= steps, 0))
    return NULL;
  uint64_t fuel = *fuelp;
  pl_val* src = sp - argc;
  pl_val r0 = src[0];
  pl_val r1 = argc > 1 ? src[1] : 0;
  pl_val r4 = argc > 2 ? src[2] : 0;
  bool numeric = (prim <= AP_Bytes) || (prim >= AP_Eq && prim <= AP_Cmp) ||
                 (prim >= AP_F32Add && prim <= AP_F32ToN);
  if (numeric) {
    if (!ready && !aot_resolve_whnf(&r0, &fuel, steps, !thunk))
      return NULL;
    if (thunk ? !pl_is_nat63(r0) : !aot_small_nat(&r0))
      return NULL;
    if (argc > 1) {
      if (!ready && !aot_resolve_whnf(&r1, &fuel, steps, !thunk))
        return NULL;
      if (thunk ? !pl_is_nat63(r1) : !aot_small_nat(&r1))
        return NULL;
    }
    if (argc > 2) {
      if (!ready && !aot_resolve_whnf(&r4, &fuel, steps, !thunk))
        return NULL;
      if (thunk ? !pl_is_nat63(r4) : !aot_small_nat(&r4))
        return NULL;
    }
  } else {
    if (smask & 1u) {
      if (!ready && !aot_resolve_whnf(&r0, &fuel, steps, !thunk))
        return NULL;
      if (thunk && !spec_body) {
        if (!pl_is_nat63(r0))
          return NULL;
      } else if (ready && pl_tag(r0) == PL_TAG_DEFER)
        return NULL;
    }
    if (argc > 1 && (smask & 2u)) {
      if (!ready && !aot_resolve_whnf(&r1, &fuel, steps, !thunk))
        return NULL;
      if (thunk && !spec_body) {
        if (!pl_is_nat63(r1))
          return NULL;
      } else if (ready && pl_tag(r1) == PL_TAG_DEFER)
        return NULL;
    }
    if (argc > 2 && (smask & 4u)) {
      if (!ready && !aot_resolve_whnf(&r4, &fuel, steps, !thunk))
        return NULL;
      if (thunk && !spec_body) {
        if (!pl_is_nat63(r4))
          return NULL;
      } else if (ready && pl_tag(r4) == PL_TAG_DEFER)
        return NULL;
    }
  }
  pl_val r2 = 0;
  switch (prim) {
  case AP_Inc:
    r2 = r0 + 1;
    if (!pl_is_nat63(r2))
      return NULL;
    break;
  case AP_Add:
    r2 = r0 + r1;
    if (!pl_is_nat63(r2))
      return NULL;
    break;
  case AP_Dec:
    r2 = r0 > 0 ? r0 - 1 : 0;
    break;
  case AP_Sub:
    r2 = r0 > r1 ? r0 - r1 : 0;
    break;
  case AP_Mul: {
    uint64_t prod;
    if (__builtin_mul_overflow(r0, r1, &prod) || !pl_is_nat63(prod))
      return NULL;
    r2 = prod;
    break;
  }
  case AP_Div:
    if (r1 == 0)
      return NULL;
    r2 = r0 / r1;
    break;
  case AP_Mod:
    if (r1 == 0)
      return NULL;
    r2 = r0 % r1;
    break;
  case AP_Lsh:
    if (r1 >= 63 || r0 > (PL_NAT63_MAX >> r1))
      return NULL;
    r2 = r0 << r1;
    break;
  case AP_Rsh:
    r2 = r1 >= 63 ? 0 : (r0 >> r1);
    break;
  case AP_Bex:
    if (r0 >= 63)
      return NULL;
    r2 = UINT64_C(1) << r0;
    break;
  case AP_Set:
    if (r0 >= 63)
      return NULL;
    r2 = (UINT64_C(1) << r0) | r1;
    break;
  case AP_Clear:
    r2 = r0 >= 64 ? r1 : (r1 & ~(UINT64_C(1) << r0));
    break;
  case AP_Test:
    r2 = r0 >= 64 ? 0 : ((r1 >> r0) & 1u);
    break;
  case AP_Nib:
    r2 = r0 >= 16 ? 0 : ((r1 >> (r0 << 2)) & 0xfu);
    break;
  case AP_Load8:
    r2 = r0 >= 8 ? 0 : ((r1 >> (r0 << 3)) & 0xffu);
    break;
  case AP_Trunc8:
    r2 = r0 & 0xffu;
    break;
  case AP_Trunc16:
    r2 = r0 & 0xffffu;
    break;
  case AP_Trunc32:
    r2 = r0 & UINT32_MAX;
    break;
  case AP_Trunc64:
    r2 = r0 & PL_NAT63_MAX;
    break;
  case AP_Trunc:
    r2 = r0 >= 63 ? r1 : (r1 & ((UINT64_C(1) << r0) - 1u));
    break;
  case AP_LoadVar:
    if (r0 >= 8) {
      r2 = 0;
    } else {
      r2 = r4 >> (r0 << 3);
      if (r1 < 8)
        r2 &= (UINT64_C(1) << (r1 << 3)) - 1u;
    }
    break;
  case AP_Store8: {
    if (r0 >= 8)
      return NULL;
    uint64_t sh = r0 << 3;
    r2 = (r4 & ~(UINT64_C(0xff) << sh)) | ((r1 & 0xffu) << sh);
    if (!pl_is_nat63(r2))
      return NULL;
    break;
  }
  case AP_Bits:
    r2 = r0 == 0 ? 0 : (uint64_t)(64 - __builtin_clzll(r0));
    break;
  case AP_Bytes:
    r2 = r0 == 0 ? 0 : ((uint64_t)(64 - __builtin_clzll(r0)) + 7u) >> 3;
    break;
  case AP_Eq:
    r2 = (r0 == r1) ? 1u : 0u;
    break;
  case AP_Ne:
    r2 = (r0 != r1) ? 1u : 0u;
    break;
  case AP_Lt:
    r2 = (r0 < r1) ? 1u : 0u;
    break;
  case AP_Le:
    r2 = (r0 <= r1) ? 1u : 0u;
    break;
  case AP_Gt:
    r2 = (r0 > r1) ? 1u : 0u;
    break;
  case AP_Ge:
    r2 = (r0 >= r1) ? 1u : 0u;
    break;
  case AP_Cmp:
    r2 = (r0 < r1) ? 0u : ((r0 == r1) ? 1u : 2u);
    break;
  case AP_Nil:
    r2 = (r0 == 0) ? 1u : 0u;
    break;
  case AP_Truth:
    r2 = (r0 != 0) ? 1u : 0u;
    break;
  case AP_Nat:
    r2 = (pl_is_nat63(r0) || pl_tag(r0) == PL_TAG_NAT) ? r0 : 0;
    break;
  case AP_IsNat:
    r2 = (pl_is_nat63(r0) || pl_tag(r0) == PL_TAG_NAT) ? 1u : 0u;
    break;
  case AP_IsPin:
    r2 = (pl_tag(r0) == PL_TAG_PIN) ? 1u : 0u;
    break;
  case AP_IsLaw:
    r2 = (pl_tag(r0) == PL_TAG_LAW) ? 1u : 0u;
    break;
  case AP_IsApp:
    r2 = (pl_tag(r0) == PL_TAG_APP) ? 1u : 0u;
    break;
  case AP_Type: {
    uint64_t tg = pl_tag(r0);
    r2 = tg == PL_TAG_PIN   ? 1u
         : tg == PL_TAG_LAW ? 2u
         : tg == PL_TAG_APP ? 3u
                            : 0u;
    break;
  }
  case AP_Arity:
    r2 = pl_tag(r0) == PL_TAG_LAW ? pl_ptr(r0)[1] : 0;
    break;
  case AP_Name:
    r2 = pl_tag(r0) == PL_TAG_LAW ? pl_ptr(r0)[2] : 0;
    break;
  case AP_Body:
    r2 = pl_tag(r0) == PL_TAG_LAW ? pl_ptr(r0)[3] : 0;
    break;
  case AP_Unpin:
    if (pl_tag(r0) != PL_TAG_PIN) {
      r2 = 0;
    } else {
      pl_cell* p = pl_ptr(r0);
      if (pl_hdr_flags(p[0]) & PL_F_PIN_PROXY)
        return NULL;
      r2 = p[5];
    }
    break;
  case AP_Hd:
    r2 = pl_tag(r0) == PL_TAG_APP ? pl_ptr(r0)[1] : r0;
    break;
  case AP_Sz:
    r2 = pl_tag(r0) == PL_TAG_APP ? (pl_hdr_cells(pl_ptr(r0)[0]) - 2u) : 0;
    break;
  case AP_Last:
    if (pl_tag(r0) == PL_TAG_APP) {
      pl_cell* p = pl_ptr(r0);
      uint32_t sz = pl_hdr_cells(p[0]) - 2u;
      r2 = p[2 + sz - 1];
    } else {
      r2 = 0;
    }
    break;
  case AP_Ix:
    if (!aot_small_nat(&r0))
      return NULL;
    if (pl_tag(r1) == PL_TAG_APP) {
      pl_cell* p = pl_ptr(r1);
      uint32_t sz = pl_hdr_cells(p[0]) - 2u;
      r2 = r0 < sz ? p[2 + r0] : 0;
    } else {
      r2 = 0;
    }
    break;
  case AP_Ix0:
  case AP_Ix1:
  case AP_Ix2:
  case AP_Ix3:
  case AP_Ix4:
  case AP_Ix5:
  case AP_Ix6:
  case AP_Ix7: {
    uint32_t idx = (uint32_t)(prim - AP_Ix0);
    if (pl_tag(r0) == PL_TAG_APP) {
      pl_cell* p = pl_ptr(r0);
      uint32_t sz = pl_hdr_cells(p[0]) - 2u;
      r2 = idx < sz ? p[2 + idx] : 0;
    } else {
      r2 = 0;
    }
    break;
  }
  case AP_Case:
    if (pl_tag(r1) == PL_TAG_APP) {
      pl_cell* p = pl_ptr(r1);
      uint32_t sz = pl_hdr_cells(p[0]) - 2u;
      r2 = r0 < sz ? p[2 + r0] : r4;
    } else {
      r2 = r4;
    }
    break;
  case AP_Or:
    r2 = r0 != 0 ? r0 : r1;
    break;
  case AP_And:
    r2 = r0 != 0 ? r1 : 0;
    break;
  case AP_If:
    r2 = r0 != 0 ? r1 : r4;
    break;
  case AP_Ifz:
    r2 = r0 == 0 ? r1 : r4;
    break;
  case AP_Nor:
    if (r0 != 0) {
      r2 = 0;
    } else {
      if (!aot_resolve_whnf(&r1, &fuel, steps, true))
        return NULL;
      r2 = (r1 == 0) ? 1u : 0u;
    }
    break;
  case AP_Equal:
    if (!pl_is_nat63(r0) || !pl_is_nat63(r1))
      return NULL;
    r2 = (r0 == r1) ? 1u : 0u;
    break;
  case AP_Force:
  case AP_DeepSeq:
    if (!aot_resolve_whnf(&r0, &fuel, steps, true))
      return NULL;
    if (!pl_is_nat63(r0))
      return NULL;
    r2 = prim == AP_Force ? r0 : r1;
    break;
  case AP_Seq:
  case AP_Seq2:
  case AP_Seq3:
    r2 = sp[-1];
    break;
  case AP_F32Add:
    r2 = aot_f32_to_bits(aot_f32_from_bits((uint32_t)r0) +
                         aot_f32_from_bits((uint32_t)r1));
    break;
  case AP_F32Sub:
    r2 = aot_f32_to_bits(aot_f32_from_bits((uint32_t)r0) -
                         aot_f32_from_bits((uint32_t)r1));
    break;
  case AP_F32Mul:
    r2 = aot_f32_to_bits(aot_f32_from_bits((uint32_t)r0) *
                         aot_f32_from_bits((uint32_t)r1));
    break;
  case AP_F32Div:
    r2 = aot_f32_to_bits(aot_f32_from_bits((uint32_t)r0) /
                         aot_f32_from_bits((uint32_t)r1));
    break;
  case AP_F32Fma:
    r2 = aot_f32_to_bits(fmaf(aot_f32_from_bits((uint32_t)r0),
                              aot_f32_from_bits((uint32_t)r1),
                              aot_f32_from_bits((uint32_t)r4)));
    break;
  case AP_F32Neg: {
    uint32_t u = (uint32_t)r0;
    r2 =
        isnan(aot_f32_from_bits(u)) ? AOT_F32_QNAN : (u ^ UINT32_C(0x80000000));
    break;
  }
  case AP_F32Abs: {
    uint32_t u = (uint32_t)r0;
    r2 =
        isnan(aot_f32_from_bits(u)) ? AOT_F32_QNAN : (u & UINT32_C(0x7fffffff));
    break;
  }
  case AP_F32Min: {
    uint32_t ua = (uint32_t)r0, ub = (uint32_t)r1;
    float fa = aot_f32_from_bits(ua), fb = aot_f32_from_bits(ub);
    if (__builtin_expect(isnan(fa) || isnan(fb), 0))
      r2 = AOT_F32_QNAN;
    else if (fa == 0.0f && fb == 0.0f)
      r2 = (ua | ub) & UINT32_C(0x80000000);
    else
      r2 = fa < fb ? ua : ub;
    break;
  }
  case AP_F32Max: {
    uint32_t ua = (uint32_t)r0, ub = (uint32_t)r1;
    float fa = aot_f32_from_bits(ua), fb = aot_f32_from_bits(ub);
    if (__builtin_expect(isnan(fa) || isnan(fb), 0))
      r2 = AOT_F32_QNAN;
    else if (fa == 0.0f && fb == 0.0f)
      r2 = (ua & ub) & UINT32_C(0x80000000);
    else
      r2 = fa > fb ? ua : ub;
    break;
  }
  case AP_F32Sqrt:
    r2 = aot_f32_to_bits(sqrtf(aot_f32_from_bits((uint32_t)r0)));
    break;
  case AP_F32Flor:
    r2 = aot_f32_to_bits(floorf(aot_f32_from_bits((uint32_t)r0)));
    break;
  case AP_F32Ceil:
    r2 = aot_f32_to_bits(ceilf(aot_f32_from_bits((uint32_t)r0)));
    break;
  case AP_F32Trnc:
    r2 = aot_f32_to_bits(truncf(aot_f32_from_bits((uint32_t)r0)));
    break;
  case AP_F32Rnd:
    r2 = aot_f32_to_bits(nearbyintf(aot_f32_from_bits((uint32_t)r0)));
    break;
  case AP_F32Eq:
    r2 = (aot_f32_from_bits((uint32_t)r0) == aot_f32_from_bits((uint32_t)r1))
             ? 1u
             : 0u;
    break;
  case AP_F32Lt:
    r2 = (aot_f32_from_bits((uint32_t)r0) < aot_f32_from_bits((uint32_t)r1))
             ? 1u
             : 0u;
    break;
  case AP_F32Le:
    r2 = (aot_f32_from_bits((uint32_t)r0) <= aot_f32_from_bits((uint32_t)r1))
             ? 1u
             : 0u;
    break;
  case AP_F32Cmp: {
    float fa = aot_f32_from_bits((uint32_t)r0);
    float fb = aot_f32_from_bits((uint32_t)r1);
    r2 = (isnan(fa) || isnan(fb)) ? 3u : (fa < fb ? 0u : (fa == fb ? 1u : 2u));
    break;
  }
  case AP_F32Nat:
    r2 = aot_f32_to_bits((float)(uint64_t)r0);
    break;
  case AP_F32NegN:
    r2 = r0 == 0
             ? 0u
             : (aot_f32_to_bits((float)(uint64_t)r0) | UINT32_C(0x80000000));
    break;
  case AP_F32Rat: {
    uint32_t sign = r0 != 0 ? UINT32_C(0x80000000) : 0u;
    if (r4 == 0) {
      r2 = r1 == 0 ? AOT_F32_QNAN : (sign | UINT32_C(0x7f800000));
    } else if (r1 == 0) {
      r2 = 0u;
    } else if (r1 < (UINT64_C(1) << 24) && r4 < (UINT64_C(1) << 24)) {
      r2 = sign | aot_f32_to_bits((float)((double)r1 / (double)r4));
    } else {
      return NULL; /* exact GMP path in op.c */
    }
    break;
  }
  case AP_F32ToN: {
    float fa = aot_f32_from_bits((uint32_t)r0);
    if (isnan(fa) || fa <= 0.0f || isinf(fa))
      r2 = 0u;
    else if (fa < 9223372036854775808.0f)
      r2 = (pl_val)(uint64_t)truncf(fa);
    else
      return NULL; /* big nat >= 2^63 in op.c */
    break;
  }
  default: /* AP_Case2 .. AP_Case16 */
    r2 = r0 < (argc - 2u) ? src[1 + r0] : sp[-1];
    break;
  }
  if (!thunk && !numeric && prim != AP_Nil && prim != AP_Truth) {
    if (!aot_resolve_whnf(&r2, &fuel, steps, true))
      return NULL;
  }
  sp -= (argc - 1u);
  sp[-1] = r2;
  *fuelp = fuel - steps;
  return sp;
}

/* ── Function Body Macros ──────────────────────────────────────────────── */

#define AOT_PROLOGUE()                                                         \
  pl_val* vs = t->vstack;                                                      \
  pl_val* vlim = vs + t->vcap;                                                 \
  pl_val* sp = vs + t->vsp;                                                    \
  pl_val* base = vs + fr->argbase;                                             \
  uint64_t fuel = t->fuel;                                                     \
  const pl_op_t* ops = fr->code->ops;                                          \
  (void)ops;                                                                   \
  (void)vlim;

#define AOT_LEAVE(ret_pc)                                                      \
  do {                                                                         \
    t->vsp = (size_t)(sp - vs);                                                \
    t->fuel = fuel;                                                            \
    return (uint32_t)(ret_pc);                                                 \
  } while (0)

#if defined(PL_AOT) && !defined(PL_SLJIT)
#define AOT_RETURN_VAL()                                                       \
  do {                                                                         \
    if (__builtin_expect(t->centry_depth == 0 && t->fsp >= 2 &&                \
                             fr == &t->fstack[t->fsp - 1],                     \
                         1)) {                                                 \
      pl_frame* _cf = &t->fstack[t->fsp - 2];                                  \
      if (__builtin_expect(_cf->kind == PL_F_EXEC || _cf->kind == PL_F_EXECV,  \
                           1)) {                                               \
        pl_code* _cc = _cf->code;                                              \
        uint32_t _cpc = _cf->k;                                                \
        size_t _nvsp =                                                         \
            fr->kind == PL_F_EXECV ? (size_t)fr->b : (size_t)fr->argbase;      \
        if (__builtin_expect(_cc != NULL && _cc->jit != NULL &&                \
                                 _cc->jit_ops != NULL && _cpc < _cc->nops &&   \
                                 _cc->jit_ops[_cpc] == OP_JIT &&               \
                                 vs + _nvsp < vlim,                            \
                             1)) {                                             \
          vs[_nvsp] = sp[-1];                                                  \
          t->fsp--;                                                            \
          if (_cc == fr->code) {                                               \
            sp = vs + _nvsp + 1;                                               \
            fr = _cf;                                                          \
            base = vs + fr->argbase;                                           \
            pc = _cpc;                                                         \
            goto _aot_dispatch;                                                \
          }                                                                    \
          t->vsp = _nvsp + 1;                                                  \
          t->fuel = fuel;                                                      \
          PL_AOT_MUSTTAIL return _cc->jit->fn(t, _cf, _cpc);                   \
        }                                                                      \
      }                                                                        \
    }                                                                          \
    AOT_LEAVE(PL_AOT_RETURN);                                                  \
  } while (0)
#else
#define AOT_RETURN_VAL() AOT_LEAVE(PL_AOT_RETURN)
#endif

#ifdef TRACY_ENABLE
#define AOT_INIT_FRAME_PROFILE(f)                                              \
  do {                                                                         \
    (f)->profile_ctx = (ax_profile_zone_ctx){0};                               \
    (f)->profile_live = false;                                                 \
  } while (0)
#else
#define AOT_INIT_FRAME_PROFILE(f) ((void)0)
#endif

#define AOT_CALL_LOCAL(call_pc, tgt_label, tgt_pc, nargs, cont_pc)             \
  do {                                                                         \
    if (__builtin_expect((size_t)(sp - base) < (nargs) || fuel <= 1 ||         \
                             t->fsp >= t->fcap,                                \
                         0))                                                   \
      AOT_LEAVE(call_pc);                                                      \
    fr->k = (uint32_t)(cont_pc);                                               \
    pl_frame* _cfr = &t->fstack[t->fsp++];                                     \
    _cfr->kind = PL_F_EXEC;                                                    \
    _cfr->a = fr->a;                                                           \
    _cfr->b = fr->b;                                                           \
    _cfr->argc = fr->argc;                                                     \
    _cfr->code = fr->code;                                                     \
    _cfr->k = (uint32_t)(tgt_pc);                                              \
    _cfr->argbase = (uint32_t)((size_t)(sp - vs) - (nargs));                   \
    AOT_INIT_FRAME_PROFILE(_cfr);                                              \
    fuel--;                                                                    \
    fr = _cfr;                                                                 \
    base = vs + fr->argbase;                                                   \
    goto tgt_label;                                                            \
  } while (0)

#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
#define AOT_UBATCH_GUARD(pc, depth, extra, vars, cells)                        \
  pl_val* _vb = NULL;                                                          \
  pl_heap* _bh = NULL;                                                         \
  pl_cell* _bc = NULL;                                                         \
  (void)_vb;                                                                   \
  (void)_bh;                                                                   \
  (void)_bc;                                                                   \
  AOT_LEAVE(pc)
#else
#define AOT_UBATCH_GUARD(pc, depth, extra, vars, cells)                        \
  if (__builtin_expect((size_t)(sp - base) < (depth) || sp + (extra) > vlim,   \
                       0))                                                     \
    AOT_LEAVE(pc);                                                             \
  pl_val* _vb = NULL;                                                          \
  (void)_vb;                                                                   \
  if (vars) {                                                                  \
    if (__builtin_expect(fr->argc != 0, 1)) {                                  \
      if (__builtin_expect(fr->argc < (vars), 0))                              \
        AOT_LEAVE(pc);                                                         \
      _vb = vs + (size_t)fr->b;                                                \
    } else {                                                                   \
      pl_cell* _env = pl_ptr(fr->a);                                           \
      if (__builtin_expect(pl_hdr_cells(_env[0]) <= (vars), 0))                \
        AOT_LEAVE(pc);                                                         \
      _vb = _env + 1;                                                          \
    }                                                                          \
  }                                                                            \
  pl_heap* _bh = t->heap;                                                      \
  pl_cell* _bc = _bh->free;                                                    \
  if (__builtin_expect((size_t)(_bh->limit - _bc) < (cells), 0))               \
  AOT_LEAVE(pc)
#endif

#define AOT_BATCH_STEP_AUX(bidx, k)                                            \
  (((const pl_aot_batch*)fr->code->batches)[(bidx)].steps[(k)].aux)

#define AOT_PUSH_LIT(pc)                                                       \
  do {                                                                         \
    if (__builtin_expect(sp >= vlim, 0))                                       \
      AOT_LEAVE(pc);                                                           \
    *sp++ = ops[(pc) + 1];                                                     \
  } while (0)

#define AOT_PUSH_SLOT(pc, slot)                                                \
  do {                                                                         \
    if (__builtin_expect(sp >= vlim || base + (slot) >= sp, 0))                \
      AOT_LEAVE(pc);                                                           \
    *sp++ = base[(slot)];                                                      \
  } while (0)

#define AOT_PUSH_VAR(pc, slot)                                                 \
  do {                                                                         \
    if (__builtin_expect(sp >= vlim, 0))                                       \
      AOT_LEAVE(pc);                                                           \
    if (__builtin_expect(fr->argc != 0, 1)) {                                  \
      if (__builtin_expect((slot) >= fr->argc, 0))                             \
        AOT_LEAVE(pc);                                                         \
      *sp++ = vs[(size_t)fr->b + (slot)];                                      \
    } else {                                                                   \
      pl_cell* _env = pl_ptr(fr->a);                                           \
      if (__builtin_expect((slot) + 1u >= pl_hdr_cells(_env[0]), 0))           \
        AOT_LEAVE(pc);                                                         \
      *sp++ = _env[(slot) + 1u];                                               \
    }                                                                          \
  } while (0)

#define AOT_FORCE(pc)                                                          \
  do {                                                                         \
    if (__builtin_expect(!aot_force_top(sp, base, &fuel), 0))                  \
      AOT_LEAVE(pc);                                                           \
  } while (0)

#define AOT_RET(pc)                                                            \
  do {                                                                         \
    if (__builtin_expect(!aot_force_top(sp, base, &fuel), 0))                  \
      AOT_LEAVE(pc);                                                           \
    AOT_RETURN_VAL();                                                          \
  } while (0)

#define AOT_RET_READY(pc)                                                      \
  do {                                                                         \
    if (__builtin_expect(sp < base + 1 || fuel <= 1, 0))                       \
      AOT_LEAVE(pc);                                                           \
    fuel--;                                                                    \
    AOT_RETURN_VAL();                                                          \
  } while (0)

#define AOT_BATCH(pc, bidx)                                                    \
  do {                                                                         \
    pl_val* _nsp = pl_aot_run_batch(t, fr, sp, vs, base, ops, (bidx));         \
    if (__builtin_expect(_nsp == NULL, 0))                                     \
      AOT_LEAVE(pc);                                                           \
    sp = _nsp;                                                                 \
  } while (0)

#define AOT_MK_ROW(pc, argc)                                                   \
  do {                                                                         \
    pl_val* _nsp = aot_mk_row_inline(t, sp, base, (argc));                     \
    if (__builtin_expect(_nsp == NULL, 0))                                     \
      AOT_LEAVE(pc);                                                           \
    sp = _nsp;                                                                 \
  } while (0)

#define AOT_MK_THK(pc)                                                         \
  do {                                                                         \
    pl_val* _nsp = pl_aot_mk_thk(t, sp, base, ops + (pc));                     \
    if (__builtin_expect(_nsp == NULL, 0))                                     \
      AOT_LEAVE(pc);                                                           \
    sp = _nsp;                                                                 \
  } while (0)

#define AOT_PRIM(pc, prim, argc, smask, ready, tail)                           \
  do {                                                                         \
    pl_val* _nsp = aot_exec_prim(sp, base, &fuel, (prim), (argc), (smask),     \
                                 false, (ready), (tail), false);               \
    if (__builtin_expect(_nsp == NULL, 0))                                     \
      AOT_LEAVE(pc);                                                           \
    sp = _nsp;                                                                 \
    if (tail)                                                                  \
      AOT_RETURN_VAL();                                                        \
  } while (0)

#define AOT_SPEC_THK(pc, prim, argc, smask, spec_body)                         \
  do {                                                                         \
    pl_val* _nsp = aot_exec_prim(sp, base, &fuel, (prim), (argc), (smask),     \
                                 true, false, false, (spec_body));             \
    if (__builtin_expect(_nsp != NULL, 1)) {                                   \
      sp = _nsp;                                                               \
    } else {                                                                   \
      _nsp = pl_aot_mk_thk(t, sp, base, ops + (pc));                           \
      if (__builtin_expect(_nsp == NULL, 0))                                   \
        AOT_LEAVE(pc);                                                         \
      sp = _nsp;                                                               \
    }                                                                          \
  } while (0)

#define AOT_CALL_LAW(pc, count, cont)                                          \
  do {                                                                         \
    if (__builtin_expect((size_t)(sp - base) < (count) || fuel <= 1, 0))       \
      AOT_LEAVE(pc);                                                           \
    t->vsp = (size_t)(sp - vs);                                                \
    t->fuel = fuel;                                                            \
    pl_aot_fn _cfn = NULL;                                                     \
    uint32_t _cpc = 0;                                                         \
    if (__builtin_expect(                                                      \
            !pl_aot_enter_law(t, fr, (count), (cont), &_cfn, &_cpc), 0))       \
      return (uint32_t)(pc);                                                   \
    PL_AOT_MUSTTAIL return _cfn(t, &t->fstack[t->fsp - 1], _cpc);              \
  } while (0)

#endif
