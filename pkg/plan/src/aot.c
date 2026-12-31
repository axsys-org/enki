#include "plan/aot.h"
#include "plan/aot_rt.h"
#include "batch.h"
#include "internal.h"
#include "jit.h"

#include <assert.h>
#include <inttypes.h>
#ifndef ENKI_WASM
#include <pthread.h>
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static_assert(sizeof(pl_aot_batch) == sizeof(pl_batch), "pl_aot_batch size");
static_assert(offsetof(pl_aot_batch, steps) == offsetof(pl_batch, steps),
              "pl_aot_batch layout");
static_assert(sizeof(pl_aot_batch_step) == sizeof(pl_batch_step),
              "pl_aot_batch_step size");
static_assert(PL_SPEC_NONE == 0 && PL_SPEC_BODY == 15, "PL_SPEC constants");
static_assert(PL_AOT_RETURN == UINT32_MAX, "PL_AOT_RETURN");

/* ── Shared Bytecode Classification (exact mirror of jit.c) ────────────── */

static pl_aot_prim aot_primitive(const pl_op_t* o, const pl_opdesc** desc) {
  uint32_t idx;
  switch (o[0]) {
  case OP_CALL_KNOWN:
  case OP_CALL_READY:
  case OP_ADD:
  case OP_SUB:
  case OP_CMP:
    idx = (uint32_t)o[2];
    break;
  case OP_TAILCALL:
  case OP_TAIL_READY:
  case OP_TAIL_ADD:
  case OP_TAIL_SUB:
  case OP_TAIL_CMP:
  case OP_MK_THK:
    if ((o[2] & PL_BAN_MASK) != PL_BAN_PRIM_KNOWN)
      return AP_NONE;
    if (o[0] == OP_MK_THK && o[4] == PL_SPEC_NONE)
      return AP_NONE;
    idx = (uint32_t)o[3];
    break;
  default:
    return AP_NONE;
  }
  const pl_opdesc* d = &pl_ops[idx];
  if (d->opset != 66)
    return AP_NONE;
  *desc = d;
  switch (d->name) {
  case ax_s3('I', 'n', 'c'):
    return AP_Inc;
  case ax_s3('D', 'e', 'c'):
    return AP_Dec;
  case ax_s3('A', 'd', 'd'):
    return AP_Add;
  case ax_s3('S', 'u', 'b'):
    return AP_Sub;
  case ax_s3('M', 'u', 'l'):
    return AP_Mul;
  case ax_s3('D', 'i', 'v'):
    return AP_Div;
  case ax_s3('M', 'o', 'd'):
    return AP_Mod;
  case ax_s3('R', 's', 'h'):
    return AP_Rsh;
  case ax_s3('L', 's', 'h'):
    return AP_Lsh;
  case ax_s4('T', 'e', 's', 't'):
    return AP_Test;
  case ax_s3('N', 'i', 'b'):
    return AP_Nib;
  case ax_s5('L', 'o', 'a', 'd', '8'):
    return AP_Load8;
  case ax_s7('L', 'o', 'a', 'd', 'V', 'a', 'r'):
    return AP_LoadVar;
  case ax_s6('S', 't', 'o', 'r', 'e', '8'):
    return AP_Store8;
  case ax_s3('S', 'e', 't'):
    return AP_Set;
  case ax_s5('C', 'l', 'e', 'a', 'r'):
    return AP_Clear;
  case ax_s3('B', 'e', 'x'):
    return AP_Bex;
  case ax_s6('T', 'r', 'u', 'n', 'c', '8'):
    return AP_Trunc8;
  case ax_s7('T', 'r', 'u', 'n', 'c', '1', '6'):
    return AP_Trunc16;
  case ax_s7('T', 'r', 'u', 'n', 'c', '3', '2'):
    return AP_Trunc32;
  case ax_s7('T', 'r', 'u', 'n', 'c', '6', '4'):
    return AP_Trunc64;
  case ax_s5('T', 'r', 'u', 'n', 'c'):
    return AP_Trunc;
  case ax_s4('B', 'i', 't', 's'):
    return AP_Bits;
  case ax_s5('B', 'y', 't', 'e', 's'):
    return AP_Bytes;
  case ax_s3('N', 'i', 'l'):
    return AP_Nil;
  case ax_s5('T', 'r', 'u', 't', 'h'):
    return AP_Truth;
  case ax_s2('E', 'q'):
    return AP_Eq;
  case ax_s2('N', 'e'):
    return AP_Ne;
  case ax_s2('L', 't'):
    return AP_Lt;
  case ax_s2('L', 'e'):
    return AP_Le;
  case ax_s2('G', 't'):
    return AP_Gt;
  case ax_s2('G', 'e'):
    return AP_Ge;
  case ax_s3('C', 'm', 'p'):
    return AP_Cmp;
  case ax_s3('N', 'a', 't'):
    return AP_Nat;
  case ax_s4('T', 'y', 'p', 'e'):
    return AP_Type;
  case ax_s5('I', 's', 'P', 'i', 'n'):
    return AP_IsPin;
  case ax_s5('I', 's', 'L', 'a', 'w'):
    return AP_IsLaw;
  case ax_s5('I', 's', 'A', 'p', 'p'):
    return AP_IsApp;
  case ax_s5('I', 's', 'N', 'a', 't'):
    return AP_IsNat;
  case ax_s5('A', 'r', 'i', 't', 'y'):
    return AP_Arity;
  case ax_s4('N', 'a', 'm', 'e'):
    return AP_Name;
  case ax_s4('B', 'o', 'd', 'y'):
    return AP_Body;
  case ax_s5('U', 'n', 'p', 'i', 'n'):
    return AP_Unpin;
  case ax_s2('H', 'd'):
    return AP_Hd;
  case ax_s2('S', 'z'):
    return AP_Sz;
  case ax_s4('L', 'a', 's', 't'):
    return AP_Last;
  case ax_s2('I', 'x'):
    return AP_Ix;
  case ax_s3('I', 'x', '0'):
    return AP_Ix0;
  case ax_s3('I', 'x', '1'):
    return AP_Ix1;
  case ax_s3('I', 'x', '2'):
    return AP_Ix2;
  case ax_s3('I', 'x', '3'):
    return AP_Ix3;
  case ax_s3('I', 'x', '4'):
    return AP_Ix4;
  case ax_s3('I', 'x', '5'):
    return AP_Ix5;
  case ax_s3('I', 'x', '6'):
    return AP_Ix6;
  case ax_s3('I', 'x', '7'):
    return AP_Ix7;
  case ax_s2('O', 'r'):
    return AP_Or;
  case ax_s3('N', 'o', 'r'):
    return AP_Nor;
  case ax_s3('A', 'n', 'd'):
    return AP_And;
  case ax_s2('I', 'f'):
    return AP_If;
  case ax_s3('I', 'f', 'z'):
    return AP_Ifz;
  case ax_s3('S', 'e', 'q'):
    return AP_Seq;
  case ax_s4('S', 'e', 'q', '2'):
    return AP_Seq2;
  case ax_s4('S', 'e', 'q', '3'):
    return AP_Seq3;
  case ax_s4('C', 'a', 's', 'e'):
    return AP_Case;
  case ax_s5('C', 'a', 's', 'e', '2'):
    return AP_Case2;
  case ax_s5('C', 'a', 's', 'e', '3'):
    return AP_Case3;
  case ax_s5('C', 'a', 's', 'e', '4'):
    return AP_Case4;
  case ax_s5('C', 'a', 's', 'e', '5'):
    return AP_Case5;
  case ax_s5('C', 'a', 's', 'e', '6'):
    return AP_Case6;
  case ax_s5('C', 'a', 's', 'e', '7'):
    return AP_Case7;
  case ax_s5('C', 'a', 's', 'e', '8'):
    return AP_Case8;
  case ax_s5('C', 'a', 's', 'e', '9'):
    return AP_Case9;
  case ax_s6('C', 'a', 's', 'e', '1', '0'):
    return AP_Case10;
  case ax_s6('C', 'a', 's', 'e', '1', '1'):
    return AP_Case11;
  case ax_s6('C', 'a', 's', 'e', '1', '2'):
    return AP_Case12;
  case ax_s6('C', 'a', 's', 'e', '1', '3'):
    return AP_Case13;
  case ax_s6('C', 'a', 's', 'e', '1', '4'):
    return AP_Case14;
  case ax_s6('C', 'a', 's', 'e', '1', '5'):
    return AP_Case15;
  case ax_s6('C', 'a', 's', 'e', '1', '6'):
    return AP_Case16;
  case ax_s5('F', 'o', 'r', 'c', 'e'):
    return AP_Force;
  case ax_s7('D', 'e', 'e', 'p', 'S', 'e', 'q'):
    return AP_DeepSeq;
  case ax_s5('E', 'q', 'u', 'a', 'l'):
    return AP_Equal;
  case ax_s6('F', '3', '2', 'A', 'd', 'd'):
    return AP_F32Add;
  case ax_s6('F', '3', '2', 'S', 'u', 'b'):
    return AP_F32Sub;
  case ax_s6('F', '3', '2', 'M', 'u', 'l'):
    return AP_F32Mul;
  case ax_s6('F', '3', '2', 'D', 'i', 'v'):
    return AP_F32Div;
  case ax_s6('F', '3', '2', 'F', 'm', 'a'):
    return AP_F32Fma;
  case ax_s6('F', '3', '2', 'N', 'e', 'g'):
    return AP_F32Neg;
  case ax_s6('F', '3', '2', 'A', 'b', 's'):
    return AP_F32Abs;
  case ax_s6('F', '3', '2', 'M', 'i', 'n'):
    return AP_F32Min;
  case ax_s6('F', '3', '2', 'M', 'a', 'x'):
    return AP_F32Max;
  case ax_s7('F', '3', '2', 'S', 'q', 'r', 't'):
    return AP_F32Sqrt;
  case ax_s7('F', '3', '2', 'F', 'l', 'o', 'r'):
    return AP_F32Flor;
  case ax_s7('F', '3', '2', 'C', 'e', 'i', 'l'):
    return AP_F32Ceil;
  case ax_s7('F', '3', '2', 'T', 'r', 'n', 'c'):
    return AP_F32Trnc;
  case ax_s6('F', '3', '2', 'R', 'n', 'd'):
    return AP_F32Rnd;
  case ax_s5('F', '3', '2', 'E', 'q'):
    return AP_F32Eq;
  case ax_s5('F', '3', '2', 'L', 't'):
    return AP_F32Lt;
  case ax_s5('F', '3', '2', 'L', 'e'):
    return AP_F32Le;
  case ax_s6('F', '3', '2', 'C', 'm', 'p'):
    return AP_F32Cmp;
  case ax_s6('F', '3', '2', 'N', 'a', 't'):
    return AP_F32Nat;
  case ax_s7('F', '3', '2', 'N', 'e', 'g', 'N'):
    return AP_F32NegN;
  case ax_s6('F', '3', '2', 'R', 'a', 't'):
    return AP_F32Rat;
  case ax_s6('F', '3', '2', 'T', 'o', 'N'):
    return AP_F32ToN;
  default:
    return AP_NONE;
  }
}

static const char* aot_prim_name(pl_aot_prim p) {
  switch (p) {
  case AP_Inc:
    return "AP_Inc";
  case AP_Dec:
    return "AP_Dec";
  case AP_Add:
    return "AP_Add";
  case AP_Sub:
    return "AP_Sub";
  case AP_Mul:
    return "AP_Mul";
  case AP_Div:
    return "AP_Div";
  case AP_Mod:
    return "AP_Mod";
  case AP_Rsh:
    return "AP_Rsh";
  case AP_Lsh:
    return "AP_Lsh";
  case AP_Test:
    return "AP_Test";
  case AP_Nib:
    return "AP_Nib";
  case AP_Load8:
    return "AP_Load8";
  case AP_LoadVar:
    return "AP_LoadVar";
  case AP_Store8:
    return "AP_Store8";
  case AP_Set:
    return "AP_Set";
  case AP_Clear:
    return "AP_Clear";
  case AP_Bex:
    return "AP_Bex";
  case AP_Trunc8:
    return "AP_Trunc8";
  case AP_Trunc16:
    return "AP_Trunc16";
  case AP_Trunc32:
    return "AP_Trunc32";
  case AP_Trunc64:
    return "AP_Trunc64";
  case AP_Trunc:
    return "AP_Trunc";
  case AP_Bits:
    return "AP_Bits";
  case AP_Bytes:
    return "AP_Bytes";
  case AP_Nil:
    return "AP_Nil";
  case AP_Truth:
    return "AP_Truth";
  case AP_Eq:
    return "AP_Eq";
  case AP_Ne:
    return "AP_Ne";
  case AP_Lt:
    return "AP_Lt";
  case AP_Le:
    return "AP_Le";
  case AP_Gt:
    return "AP_Gt";
  case AP_Ge:
    return "AP_Ge";
  case AP_Cmp:
    return "AP_Cmp";
  case AP_Nat:
    return "AP_Nat";
  case AP_Type:
    return "AP_Type";
  case AP_IsPin:
    return "AP_IsPin";
  case AP_IsLaw:
    return "AP_IsLaw";
  case AP_IsApp:
    return "AP_IsApp";
  case AP_IsNat:
    return "AP_IsNat";
  case AP_Arity:
    return "AP_Arity";
  case AP_Name:
    return "AP_Name";
  case AP_Body:
    return "AP_Body";
  case AP_Unpin:
    return "AP_Unpin";
  case AP_Hd:
    return "AP_Hd";
  case AP_Sz:
    return "AP_Sz";
  case AP_Last:
    return "AP_Last";
  case AP_Ix:
    return "AP_Ix";
  case AP_Ix0:
    return "AP_Ix0";
  case AP_Ix1:
    return "AP_Ix1";
  case AP_Ix2:
    return "AP_Ix2";
  case AP_Ix3:
    return "AP_Ix3";
  case AP_Ix4:
    return "AP_Ix4";
  case AP_Ix5:
    return "AP_Ix5";
  case AP_Ix6:
    return "AP_Ix6";
  case AP_Ix7:
    return "AP_Ix7";
  case AP_Or:
    return "AP_Or";
  case AP_Nor:
    return "AP_Nor";
  case AP_And:
    return "AP_And";
  case AP_If:
    return "AP_If";
  case AP_Ifz:
    return "AP_Ifz";
  case AP_Seq:
    return "AP_Seq";
  case AP_Seq2:
    return "AP_Seq2";
  case AP_Seq3:
    return "AP_Seq3";
  case AP_Case:
    return "AP_Case";
  case AP_Case2:
    return "AP_Case2";
  case AP_Case3:
    return "AP_Case3";
  case AP_Case4:
    return "AP_Case4";
  case AP_Case5:
    return "AP_Case5";
  case AP_Case6:
    return "AP_Case6";
  case AP_Case7:
    return "AP_Case7";
  case AP_Case8:
    return "AP_Case8";
  case AP_Case9:
    return "AP_Case9";
  case AP_Case10:
    return "AP_Case10";
  case AP_Case11:
    return "AP_Case11";
  case AP_Case12:
    return "AP_Case12";
  case AP_Case13:
    return "AP_Case13";
  case AP_Case14:
    return "AP_Case14";
  case AP_Case15:
    return "AP_Case15";
  case AP_Case16:
    return "AP_Case16";
  case AP_Force:
    return "AP_Force";
  case AP_DeepSeq:
    return "AP_DeepSeq";
  case AP_Equal:
    return "AP_Equal";
  case AP_F32Add:
    return "AP_F32Add";
  case AP_F32Sub:
    return "AP_F32Sub";
  case AP_F32Mul:
    return "AP_F32Mul";
  case AP_F32Div:
    return "AP_F32Div";
  case AP_F32Fma:
    return "AP_F32Fma";
  case AP_F32Neg:
    return "AP_F32Neg";
  case AP_F32Abs:
    return "AP_F32Abs";
  case AP_F32Min:
    return "AP_F32Min";
  case AP_F32Max:
    return "AP_F32Max";
  case AP_F32Sqrt:
    return "AP_F32Sqrt";
  case AP_F32Flor:
    return "AP_F32Flor";
  case AP_F32Ceil:
    return "AP_F32Ceil";
  case AP_F32Trnc:
    return "AP_F32Trnc";
  case AP_F32Rnd:
    return "AP_F32Rnd";
  case AP_F32Eq:
    return "AP_F32Eq";
  case AP_F32Lt:
    return "AP_F32Lt";
  case AP_F32Le:
    return "AP_F32Le";
  case AP_F32Cmp:
    return "AP_F32Cmp";
  case AP_F32Nat:
    return "AP_F32Nat";
  case AP_F32NegN:
    return "AP_F32NegN";
  case AP_F32Rat:
    return "AP_F32Rat";
  case AP_F32ToN:
    return "AP_F32ToN";
  default:
    return "AP_NONE";
  }
}

static bool aot_single_thunk(const pl_op_t* o) {
  if (o[0] != OP_MK_THK || o[1] == 0 || o[1] > 32)
    return false;
  unsigned bane = (unsigned)(o[2] & PL_BAN_MASK);
  if (bane == PL_BAN_PRIM_KNOWN)
    return o[4] == PL_SPEC_NONE || o[1] <= 2;
  return bane == PL_BAN_FAST || bane == PL_BAN_SLOW || bane == PL_BAN_PRIM;
}

static bool aot_supported(const pl_op_t* o) {
  if (o[0] == OP_MK_THK)
    return aot_single_thunk(o);
  const pl_opdesc* d;
  if (aot_primitive(o, &d) != AP_NONE)
    return true;
  switch (o[0]) {
  case OP_PUSH_VAR:
  case OP_PUSH_SLOT:
    return o[1] <= UINT32_MAX;
  case OP_PUSH_LIT:
  case OP_ADD:
  case OP_SUB:
  case OP_CMP:
  case OP_FORCE:
  case OP_FORCE_READY:
  case OP_RET:
  case OP_RET_READY:
  case OP_ENTRY:
  case OP_NOP:
  case OP_JMP:
    return true;
  case OP_BR:
    return o[1] <= 32;
  case OP_TAILBLK:
    return o[2] <= 32;
  case OP_MK_APP:
    return o[1] > 0 && o[1] <= 32;
  case OP_MK_THK:
    return aot_single_thunk(o);
  case OP_CALL:
    return o[2] <= UINT32_MAX;
  case OP_CALL_FAST:
    return o[1] > 0 && o[1] <= 32;
  case OP_TAILCALL:
    return (o[2] & PL_BAN_MASK) == PL_BAN_FAST && o[1] > 1 && o[1] <= 33;
  default:
    return false;
  }
}

static bool aot_mark_entries(const pl_code* c, uint8_t* entries) {
  size_t count = 0, start = 0;
  bool any = false;
  const pl_op_t* bops = pl_batch_ops(c);
  for (size_t pc = 0; pc <= c->nops;) {
    bool batch = pc < c->nops && bops[pc] == OP_BUILD;
    if (pc < c->nops && (batch || aot_supported(c->ops + pc))) {
      if (count == 0)
        start = pc;
      count += batch ? 3 : 1;
    } else {
      if (count >= 3) {
        any = true;
        for (size_t k = start; k < pc;) {
          entries[k] = 1;
          const pl_batch* b = pl_batch_at(c, (uint32_t)k);
          k = b ? b->end : k + pl_bytecode_width(c->ops + k);
        }
      }
      count = 0;
    }
    if (pc == c->nops)
      break;
    pc = batch ? pl_batch_at(c, (uint32_t)pc)->end
               : pc + pl_bytecode_width(c->ops + pc);
  }
  return any;
}

/* ── Structural Fingerprint ────────────────────────────────────────────── */

static inline uint64_t fnv_u64(uint64_t h, uint64_t v) {
  for (int i = 0; i < 8; i++) {
    h ^= (v >> (i * 8)) & 0xffu;
    h *= UINT64_C(0x100000001b3);
  }
  return h;
}

static inline uint64_t fnv_opdesc(uint64_t h, uint32_t idx) {
  if (idx < pl_nops) {
    const pl_opdesc* d = &pl_ops[idx];
    h = fnv_u64(h, d->opset);
    h = fnv_u64(h, d->name);
    h = fnv_u64(h, d->argc);
    h = fnv_u64(h, d->strict_mask);
  } else {
    h = fnv_u64(h, UINT64_MAX);
  }
  return h;
}

uint64_t pl_aot_code_fingerprint(const pl_code* c) {
  uint64_t h = UINT64_C(0xcbf29ce484222325);
  h = fnv_u64(h, c->nops);
  h = fnv_u64(h, c->strict_mask);
  h = fnv_u64(h, c->strict_entry);
  h = fnv_u64(h, c->nbatches);
  for (size_t pc = 0; pc < c->nops;) {
    const pl_op_t* o = c->ops + pc;
    size_t w = pl_bytecode_width(o);
    h = fnv_u64(h, o[0]);
    h = fnv_u64(h, w);
    switch (o[0]) {
    case OP_PUSH_LIT:
    case OP_INTERP:
      /* Literal / expr pointers vary across runs; AOT reads ops[pc+1] live. */
      break;
    case OP_CALL_KNOWN:
    case OP_CALL_READY:
    case OP_ADD:
    case OP_SUB:
    case OP_CMP:
      h = fnv_u64(h, o[1]);
      h = fnv_opdesc(h, (uint32_t)o[2]);
      break;
    case OP_TAILCALL:
    case OP_TAIL_READY:
    case OP_TAIL_ADD:
    case OP_TAIL_SUB:
    case OP_TAIL_CMP:
    case OP_MK_THK:
      h = fnv_u64(h, o[1]);
      h = fnv_u64(h, o[2]);
      if ((o[2] & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN) {
        h = fnv_opdesc(h, (uint32_t)o[3]);
        if (w > 4)
          h = fnv_u64(h, o[4]);
      }
      break;
    default:
      for (size_t k = 1; k < w; k++)
        h = fnv_u64(h, o[k]);
      break;
    }
    pc += w;
  }
  for (uint32_t k = 0; k < c->nbatches; k++) {
    const pl_batch* b = &c->batches[k];
    h = fnv_u64(h, b->start);
    h = fnv_u64(h, b->end);
    h = fnv_u64(h, b->cells);
    h = fnv_u64(h, b->extra);
    h = fnv_u64(h, b->depth);
    h = fnv_u64(h, b->vars);
    h = fnv_u64(h, b->nsteps);
    for (uint32_t j = 0; j < b->nsteps; j++) {
      const pl_batch_step* s = &b->steps[j];
      h = fnv_u64(h, s->op);
      h = fnv_u64(h, s->arg);
      h = fnv_u64(h, s->flags);
      if (s->op == OP_MK_APP)
        h = fnv_u64(h, s->aux);
    }
  }
  return h;
}

/* ── Bytecode-to-C Emitter ─────────────────────────────────────────────── */

bool pl_aot_emit_code(FILE* out, const pl_code* c, const char* fn_name,
                      const char* comment) {
  if (out == NULL || c == NULL || c->nops == 0 || c->nops > 8192)
    return false;
  size_t n = c->nops;
  uint8_t* entries = calloc(n, 1);
  uint8_t* targets = calloc(n, 1);
  if (entries == NULL || targets == NULL) {
    free(entries);
    free(targets);
    return false;
  }
  if (!aot_mark_entries(c, entries)) {
    free(entries);
    free(targets);
    return false;
  }
  for (size_t pc = 0; pc < n; pc += pl_bytecode_width(c->ops + pc)) {
    const pl_op_t* o = c->ops + pc;
    if (o[0] == OP_JMP || o[0] == OP_CALL || o[0] == OP_TAILBLK) {
      if (o[1] >= n) {
        free(entries);
        free(targets);
        return false;
      }
      targets[o[1]] = 1;
    } else if (o[0] == OP_BR) {
      for (size_t k = 0; k < o[1]; k++) {
        if (o[2 + k] >= n) {
          free(entries);
          free(targets);
          return false;
        }
        targets[o[2 + k]] = 1;
      }
    }
  }
  /* Defensive check: no branch target should ever land inside a batch. */
  for (uint32_t k = 0; k < c->nbatches; k++) {
    const pl_batch* b = &c->batches[k];
    for (uint32_t pc = b->start + 1; pc < b->end; pc++) {
      if (targets[pc] || entries[pc]) {
        free(entries);
        free(targets);
        return false;
      }
    }
  }

  if (comment != NULL && comment[0] != '\0')
    fprintf(out, "/* %s (nops=%zu, batches=%u) */\n", comment, n, c->nbatches);
  fprintf(out,
          "uint32_t %s(pl_thread* t, pl_frame* fr, uint32_t pc) {\n"
          "  AOT_PROLOGUE();\n"
          "_aot_dispatch:\n"
          "  switch (pc) {\n",
          fn_name);
  for (size_t pc = 0; pc < n; pc++) {
    if (entries[pc])
      fprintf(out, "  case %zuu: goto L_%zu;\n", pc, pc);
  }
  fprintf(out, "  default: return pc;\n  }\n");

  for (size_t pc = 0, next_pc = 0; pc < n; pc = next_pc) {
    const pl_batch* b = pl_batch_at(c, (uint32_t)pc);
    next_pc = b ? b->end : pc + pl_bytecode_width(c->ops + pc);
    const pl_op_t* o = c->ops + pc;
    if (entries[pc] || targets[pc])
      fprintf(out, "L_%zu:\n", pc);
    if (b != NULL) {
      uint32_t bidx = (uint32_t)(b - c->batches);
      if (b->nsteps <= 32u) {
        fprintf(out, "  {\n    AOT_UBATCH_GUARD(%zuu, %uu, %uu, %uu, %uu);\n",
                pc, b->depth, b->extra, b->vars, b->cells);
        for (uint32_t k = 0; k < b->nsteps; k++) {
          const pl_batch_step* s = b->steps + k;
          if (s->op == OP_PUSH_LIT) {
            fprintf(out, "    *sp++ = ops[%uu];\n", s->arg);
          } else if (s->op == OP_PUSH_VAR) {
            fprintf(out, "    *sp++ = _vb[%uu];\n", s->arg);
          } else if (s->op == OP_PUSH_SLOT) {
            fprintf(out, "    *sp++ = base[%uu];\n", s->arg);
          } else {
            bool app = s->op == OP_MK_APP;
            bool known = !app && (s->flags & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
            uint32_t count = s->arg + (app ? 1u : 0u);
            uint32_t cells = app ? PL_APP_CELLS(s->arg)
                                 : PL_THKE_CELLS(s->arg + (known ? 1u : 0u));
            uint64_t hdr = pl_hdr_make(app ? PL_K_APP : PL_K_THKE, 0,
                                       app ? s->aux : 0u, cells);
            fprintf(out, "    _bc[0] = UINT64_C(0x%" PRIx64 ");\n", hdr);
            if (!app) {
              uint64_t fword = known ? s->flags : (uint64_t)(pl_bane)s->flags;
              fprintf(out, "    _bc[1] = UINT64_C(0x%" PRIx64 ");\n", fword);
              if (known)
                fprintf(out, "    _bc[2] = AOT_BATCH_STEP_AUX(%uu, %uu);\n",
                        bidx, k);
            }
            uint32_t dst_off = app ? 1u : (known ? 3u : 2u);
            for (uint32_t j = 0; j < count; j++) {
              fprintf(out, "    _bc[%uu] = sp[-%u];\n", dst_off + j, count - j);
            }
            if (count == 0u) {
              fprintf(out, "    *sp++ = pl_make(%s, _bc); _bc += %uu;\n",
                      app ? "PL_TAG_APP" : "PL_TAG_DEFER", cells);
            } else {
              if (count > 1u)
                fprintf(out, "    sp -= %uu;\n", count - 1u);
              fprintf(out, "    sp[-1] = pl_make(%s, _bc); _bc += %uu;\n",
                      app ? "PL_TAG_APP" : "PL_TAG_DEFER", cells);
            }
          }
        }
        fprintf(out, "    _bh->free = _bc;\n  }\n");
      } else {
        fprintf(out, "  AOT_BATCH(%zuu, %uu);\n", pc, bidx);
      }
      continue;
    }
    if (!aot_supported(o)) {
      fprintf(out, "  AOT_LEAVE(%zuu);\n", pc);
      continue;
    }
    const pl_opdesc* d = NULL;
    pl_aot_prim prim = aot_primitive(o, &d);
    if (prim != AP_NONE) {
      if (o[0] == OP_MK_THK) {
        fprintf(out, "  AOT_SPEC_THK(%zuu, %s, %uu, %uu, %s);\n", pc,
                aot_prim_name(prim), d->argc, d->strict_mask,
                o[4] == PL_SPEC_BODY ? "true" : "false");
      } else {
        bool ready = o[0] == OP_CALL_READY || o[0] == OP_TAIL_READY;
        bool tail = o[0] == OP_TAILCALL || o[0] == OP_TAIL_READY ||
                    o[0] == OP_TAIL_ADD || o[0] == OP_TAIL_SUB ||
                    o[0] == OP_TAIL_CMP;
        fprintf(out, "  AOT_PRIM(%zuu, %s, %uu, %uu, %s, %s);\n", pc,
                aot_prim_name(prim), d->argc, d->strict_mask,
                ready ? "true" : "false", tail ? "true" : "false");
      }
      continue;
    }
    switch (o[0]) {
    case OP_CALL:
      fprintf(out,
              "  AOT_CALL_LOCAL(%zuu, L_%" PRIu64 ", %" PRIu64 "u, %" PRIu64
              "u, %zuu);\n",
              pc, o[1], o[1], o[2], next_pc);
      break;
    case OP_CALL_FAST:
    case OP_TAILCALL: {
      bool tail = o[0] == OP_TAILCALL;
      uint32_t count = (uint32_t)o[1] + (tail ? 0u : 1u);
      if (tail)
        fprintf(out, "  AOT_CALL_LAW(%zuu, %uu, PL_AOT_RETURN);\n", pc, count);
      else
        fprintf(out, "  AOT_CALL_LAW(%zuu, %uu, %zuu);\n", pc, count, next_pc);
      break;
    }
    case OP_PUSH_LIT:
      fprintf(out, "  AOT_PUSH_LIT(%zuu);\n", pc);
      break;
    case OP_PUSH_SLOT:
      fprintf(out, "  AOT_PUSH_SLOT(%zuu, %" PRIu64 "u);\n", pc, o[1]);
      break;
    case OP_PUSH_VAR:
      fprintf(out, "  AOT_PUSH_VAR(%zuu, %" PRIu64 "u);\n", pc, o[1]);
      break;
    case OP_FORCE:
    case OP_FORCE_READY:
      fprintf(out, "  AOT_FORCE(%zuu);\n", pc);
      break;
    case OP_MK_APP:
      fprintf(out, "  AOT_MK_ROW(%zuu, %" PRIu64 "u);\n", pc, o[1]);
      break;
    case OP_MK_THK:
      fprintf(out, "  AOT_MK_THK(%zuu);\n", pc);
      break;
    case OP_RET:
      fprintf(out, "  AOT_RET(%zuu);\n", pc);
      break;
    case OP_RET_READY:
      fprintf(out, "  AOT_RET_READY(%zuu);\n", pc);
      break;
    case OP_JMP:
      if (o[1] <= pc)
        fprintf(out, "  if (fuel <= 1) AOT_LEAVE(%zuu); fuel--;\n", pc);
      fprintf(out, "  goto L_%" PRIu64 ";\n", o[1]);
      break;
    case OP_BR:
      fprintf(out,
              "  {\n"
              "    if (sp < base + 1) AOT_LEAVE(%zuu);\n"
              "    pl_val _scr = sp[-1];\n"
              "    if (_scr >= %" PRIu64 "u) AOT_LEAVE(%zuu);\n"
              "    switch (_scr) {\n",
              pc, o[1], pc);
      for (size_t k = 0; k < o[1]; k++) {
        uint64_t tgt = o[2 + k];
        if (tgt <= pc) {
          fprintf(out,
                  "    case %zuu: if (fuel <= 1) AOT_LEAVE(%zuu); fuel--; "
                  "sp--; goto L_%" PRIu64 ";\n",
                  k, pc, tgt);
        } else {
          fprintf(out, "    case %zuu: sp--; goto L_%" PRIu64 ";\n", k, tgt);
        }
      }
      fprintf(out, "    default: AOT_LEAVE(%zuu);\n    }\n  }\n", pc);
      break;
    case OP_TAILBLK: {
      uint64_t tgt = o[1], argc = o[2];
      fprintf(out,
              "  if ((size_t)(sp - base) < %" PRIu64 "u) AOT_LEAVE(%zuu);\n",
              argc, pc);
      if (tgt <= pc)
        fprintf(out, "  if (fuel <= 1) AOT_LEAVE(%zuu);\n", pc);
      if (argc > 0) {
        fprintf(out,
                "  { pl_val* _s = sp - %" PRIu64 "u; "
                "for (uint32_t _k = 0; _k < %" PRIu64
                "u; _k++) base[_k] = _s[_k]; }\n",
                argc, argc);
      }
      fprintf(out, "  sp = base + %" PRIu64 "u;\n", argc);
      if (tgt <= pc)
        fprintf(out, "  fuel--;\n");
      fprintf(out, "  goto L_%" PRIu64 ";\n", tgt);
      break;
    }
    default: /* OP_ENTRY, OP_NOP */
      break;
    }
  }
  fprintf(out, "  AOT_LEAVE(%zuu);\n}\n\n", n);

  free(entries);
  free(targets);
  return true;
}

/* ── Out-of-Line Cold/Allocation Helpers (shared by all AOT shards) ────── */

bool pl_aot_resolve_whnf_slow(pl_val* vp, uint64_t* fuelp, uint32_t steps,
                              bool charge) {
  pl_val v = *vp;
  uint64_t fuel = *fuelp;
  for (unsigned links = 0; links < 8; links++) {
    pl_cell* p = pl_ptr(v);
    if (pl_hdr_kind(p[0]) != PL_K_IND)
      return false;
    v = p[1];
    if (charge) {
      if (fuel <= (uint64_t)steps + 1u)
        return false;
      fuel--;
    }
    if (pl_tag(v) != PL_TAG_DEFER) {
      *vp = v;
      *fuelp = fuel;
      return true;
    }
  }
  return false;
}

static bool aot_resolve_for_alloc(pl_val* vp) {
  pl_val v = *vp;
  for (unsigned links = 0; links < 8; links++) {
    if (pl_tag(v) != PL_TAG_DEFER) {
      *vp = v;
      return true;
    }
    pl_cell* p = pl_ptr(v);
    if (pl_hdr_kind(p[0]) != PL_K_IND) {
      *vp = v;
      return true;
    }
    v = p[1];
  }
  if (pl_tag(v) != PL_TAG_DEFER) {
    *vp = v;
    return true;
  }
  pl_cell* p = pl_ptr(v);
  if (pl_hdr_kind(p[0]) != PL_K_IND) {
    *vp = v;
    return true;
  }
  return false;
}

bool pl_aot_force_top_slow(pl_val* sp, pl_val* base, uint64_t* fuelp) {
  if (sp < base + 1 || *fuelp <= 1)
    return false;
  pl_val v = sp[-1];
  if (pl_tag(v) != PL_TAG_DEFER) {
    (*fuelp)--;
    return true;
  }
  uint64_t need_fuel = 1;
  for (unsigned links = 0; links < 8; links++) {
    pl_cell* p = pl_ptr(v);
    if (pl_hdr_kind(p[0]) != PL_K_IND)
      return false;
    v = p[1];
    need_fuel++;
    if (*fuelp <= need_fuel)
      return false;
    if (pl_tag(v) != PL_TAG_DEFER) {
      sp[-1] = v;
      *fuelp -= need_fuel;
      return true;
    }
  }
  return false;
}

pl_val* pl_aot_run_batch(pl_thread* t, pl_frame* fr, pl_val* sp, pl_val* vs,
                         pl_val* base, const pl_op_t* ops, uint32_t batch_idx) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)t;
  (void)fr;
  (void)sp;
  (void)vs;
  (void)base;
  (void)ops;
  (void)batch_idx;
  return NULL;
#else
  const pl_batch* b = fr->code->batches + batch_idx;
  if ((size_t)(sp - base) < b->depth)
    return NULL;
  if (sp + b->extra > vs + t->vcap)
    return NULL;
  pl_val* vbase = NULL;
  if (b->vars) {
    if (fr->argc != 0) {
      if (fr->argc < b->vars)
        return NULL;
      vbase = vs + (size_t)fr->b;
    } else {
      pl_cell* env = pl_ptr(fr->a);
      if (pl_hdr_cells(env[0]) <= b->vars)
        return NULL;
      vbase = env + 1;
    }
  }
  pl_heap* h = t->heap;
  pl_cell* cur = h->free;
  if ((size_t)(h->limit - cur) < b->cells)
    return NULL;
  for (uint32_t k = 0; k < b->nsteps; k++) {
    const pl_batch_step* s = b->steps + k;
    pl_val out;
    if (s->op == OP_PUSH_LIT) {
      out = ops[s->arg];
    } else if (s->op == OP_PUSH_VAR) {
      out = vbase[s->arg];
    } else if (s->op == OP_PUSH_SLOT) {
      out = base[s->arg];
    } else {
      bool app = s->op == OP_MK_APP;
      bool known = !app && (s->flags & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
      uint32_t count = s->arg + (app ? 1u : 0u);
      uint32_t cells = app ? PL_APP_CELLS(s->arg)
                           : PL_THKE_CELLS(s->arg + (known ? 1u : 0u));
      cur[0] =
          pl_hdr_make(app ? PL_K_APP : PL_K_THKE, 0, app ? s->aux : 0, cells);
      if (!app) {
        cur[1] = known ? s->flags : (uint64_t)(pl_bane)s->flags;
        if (known)
          cur[2] = s->aux;
      }
      pl_val* src = sp - count;
      pl_cell* dst = cur + (app ? 1 : (known ? 3 : 2));
      for (uint32_t j = 0; j < count; j++)
        dst[j] = src[j];
      sp -= count;
      out = pl_make(app ? PL_TAG_APP : PL_TAG_DEFER, cur);
      cur += cells;
    }
    *sp++ = out;
  }
  h->free = cur;
  return sp;
#endif
}

pl_val* pl_aot_mk_thk(pl_thread* t, pl_val* sp, pl_val* base,
                      const pl_op_t* o) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)t;
  (void)sp;
  (void)base;
  (void)o;
  return NULL;
#else
  uint32_t argc = (uint32_t)o[1];
  bool known = (o[2] & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
  bool spec = known && o[4] != PL_SPEC_NONE;
  bool body = spec && o[4] == PL_SPEC_BODY;
  uint32_t cells = PL_THKE_CELLS(argc + (known ? 1u : 0u));
  if ((size_t)(sp - base) < argc)
    return NULL;
  pl_val* src = sp - argc;
  pl_val args[2] = {0, 0};
  if (spec) {
    if (argc > 2)
      return NULL;
    for (uint32_t k = 0; k < argc; k++) {
      args[k] = src[k];
      if (!aot_resolve_for_alloc(&args[k]))
        return NULL;
    }
    if (body) {
      uint32_t smask = pl_aot_op_strict_mask((uint32_t)o[3]);
      bool missed = false;
      for (uint32_t k = 0; k < argc; k++) {
        if (((smask >> k) & 1u) == 0) {
          args[k] = src[k];
          continue;
        }
        if (pl_tag(args[k]) == PL_TAG_DEFER) {
          for (uint32_t j = k; j < argc; j++)
            args[j] = src[j];
          missed = true;
          break;
        }
      }
      if (!missed)
        return NULL;
    } else {
      bool all_nat =
          pl_is_nat63(args[0]) && (argc == 1 || pl_is_nat63(args[1]));
      if (all_nat)
        return NULL;
    }
  }
  pl_heap* h = t->heap;
  pl_cell* cur = h->free;
  if ((size_t)(h->limit - cur) < cells)
    return NULL;
  cur[0] = pl_hdr_make(PL_K_THKE, 0, 0, cells);
  cur[1] = known ? (PL_BAN_PRIM_KNOWN | (o[2] & PL_BAN_NOUPD))
                 : (uint64_t)(pl_bane)o[2];
  if (known)
    cur[2] = o[3];
  pl_cell* dst = cur + (known ? 3 : 2);
  for (uint32_t k = 0; k < argc; k++)
    dst[k] = body ? args[k] : src[k];
  h->free = cur + cells;
  sp -= (argc - 1u);
  sp[-1] = pl_make(PL_TAG_DEFER, cur);
  return sp;
#endif
}

/* ── Runtime Attachment & Execution (when PL_AOT && !PL_SLJIT) ─────────── */

#if defined(PL_AOT) && !defined(PL_SLJIT)

static const pl_aot_entry* aot_table = NULL;
static size_t aot_count = 0;
#ifndef ENKI_WASM
static pthread_once_t aot_cfg_once = PTHREAD_ONCE_INIT;
#else
static bool aot_cfg_done = false;
#endif
static bool aot_enabled = true;
static bool aot_stats_on = false;

static _Atomic uint64_t aot_stat_attached = 0;
static _Atomic uint64_t aot_stat_mismatched = 0;
static _Atomic uint64_t aot_stat_entries = 0;
static _Atomic uint64_t aot_stat_direct_calls = 0;

static void aot_configure(void) {
  const char* v = getenv("PL_AOT");
  aot_enabled = v == NULL || strcmp(v, "0") != 0;
  aot_stats_on = getenv("PL_AOT_STATS") != NULL;
}

void pl_aot_register(const pl_aot_entry* table, size_t count) {
  aot_table = table;
  aot_count = count;
}

uint32_t pl_aot_op_strict_mask(uint32_t op_idx) {
  return op_idx < pl_nops ? pl_ops[op_idx].strict_mask : 0u;
}

static const pl_aot_entry* aot_lookup(const uint8_t hash[32]) {
  size_t lo = 0, hi = aot_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    int cmp = memcmp(aot_table[mid].hash, hash, 32);
    if (cmp == 0)
      return &aot_table[mid];
    if (cmp < 0)
      lo = mid + 1;
    else
      hi = mid;
  }
  return NULL;
}

void pl_aot_attach(pl_code* c, const uint8_t hash[32]) {
#ifndef ENKI_WASM
  (void)pthread_once(&aot_cfg_once, aot_configure);
#else
  if (!aot_cfg_done) {
    aot_configure();
    aot_cfg_done = true;
  }
#endif
  if (!aot_enabled || aot_table == NULL || aot_count == 0 || c == NULL ||
      c->jit != NULL || c->nops == 0 || c->nops > 8192)
    return;
  const pl_aot_entry* e = aot_lookup(hash);
  if (e == NULL)
    return;
  if (e->nops != c->nops || e->code_fp != pl_aot_code_fingerprint(c)) {
    atomic_fetch_add_explicit(&aot_stat_mismatched, 1, memory_order_relaxed);
    return;
  }
  uint8_t* entries = calloc(c->nops, 1);
  pl_op_t* overlay = malloc(c->nops * sizeof(*overlay));
  struct pl_jit* j = malloc(sizeof(*j));
  if (entries == NULL || overlay == NULL || j == NULL) {
    free(entries);
    free(overlay);
    free(j);
    return;
  }
  if (!aot_mark_entries(c, entries)) {
    free(entries);
    free(overlay);
    free(j);
    return;
  }
  memcpy(overlay, pl_batch_ops(c), c->nops * sizeof(*overlay));
  for (size_t pc = 0; pc < c->nops; pc++) {
    if (entries[pc])
      overlay[pc] = OP_JIT;
  }
  free(entries);
  j->fn = e->fn;
  c->jit = j;
  c->jit_ops = overlay;
  atomic_fetch_add_explicit(&aot_stat_attached, 1, memory_order_relaxed);
}

bool pl_aot_enter_law(pl_thread* t, pl_frame* caller, uint32_t count,
                      uint32_t continuation, pl_aot_fn* out_fn,
                      uint32_t* out_pc) {
#if defined(TRACY_ENABLE) || defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)t;
  (void)caller;
  (void)count;
  (void)continuation;
  (void)out_fn;
  (void)out_pc;
  return false;
#else
  bool tail = continuation == PL_AOT_RETURN;
  if (count < 2 || count > 33 || t->fuel <= 1 || t->fsp == 0 ||
      caller != &t->fstack[t->fsp - 1] ||
      (caller->kind != PL_F_EXEC && caller->kind != PL_F_EXECV) ||
      t->vsp < caller->argbase || count > t->vsp - caller->argbase ||
      t->vsp > UINT32_MAX || (!tail && t->fsp == t->fcap) ||
      pl_enter_hook_active())
    return false;
  size_t group = t->vsp - count;
  size_t dest = !tail                        ? group
                : caller->kind == PL_F_EXECV ? (size_t)caller->b
                                             : caller->argbase;
  if (dest > group ||
      (tail && t->fsp > 1 && t->fstack[t->fsp - 2].kind == PL_F_PROF))
    return false;
  pl_cell* pin = pl_as(PL_TAG_PIN, t->vstack[group]);
  if (pin == NULL)
    return false;
  pl_code* code = pl_pin_code(pin);
  unsigned arity = (unsigned)count - 1;
  if (code == NULL || code->arity != arity || code->max_var > arity ||
      code->jit == NULL || code->jit->fn == NULL || code->jit_ops == NULL)
    return false;
  uint32_t pc = 0;
  uint64_t mask = code->strict_mask, prefix = 0;
  pl_val values[32];
  if (mask != 0 && (mask >> arity) == 0) {
    while (mask) {
      unsigned i = (unsigned)__builtin_ctzll(mask);
      pl_val v = t->vstack[group + 1 + i];
      unsigned links = 0;
      while (pl_tag(v) == PL_TAG_DEFER &&
             pl_hdr_kind(pl_ptr(v)[0]) == PL_K_IND) {
        if (links++ == 8)
          return false;
        v = pl_ptr(v)[1];
      }
      if (!pl_is_whnf(v))
        break;
      values[i] = v;
      prefix |= UINT64_C(1) << i;
      mask &= mask - 1;
    }
    if (mask == 0)
      pc = code->strict_entry;
  }
  if (pc >= code->nops || code->jit_ops[pc] != OP_JIT)
    return false;
  while (prefix) {
    unsigned i = (unsigned)__builtin_ctzll(prefix);
    t->vstack[group + 1 + i] = values[i];
    prefix &= prefix - 1;
  }
  pl_frame* callee;
  if (tail) {
    if (dest != group) {
      pl_val* d = &t->vstack[dest];
      const pl_val* s = &t->vstack[group];
      for (uint32_t i = 0; i < count; i++)
        d[i] = s[i];
    }
    t->vsp = dest + count;
    callee = caller;
  } else {
    caller->k = continuation;
    callee = &t->fstack[t->fsp++];
  }
  *callee = (pl_frame){.kind = PL_F_EXECV,
                       .k = pc,
                       .argbase = (uint32_t)t->vsp,
                       .argc = count,
                       .b = (pl_val)dest,
                       .code = code};
  t->fuel--;
  if (__builtin_expect(aot_stats_on, 0))
    atomic_fetch_add_explicit(&aot_stat_direct_calls, 1, memory_order_relaxed);
  *out_fn = code->jit->fn;
  *out_pc = pc;
  return true;
#endif
}

void pl_jit_prepare(pl_code* c) {
  (void)c;
}

uint32_t pl_jit_run(pl_thread* t, pl_frame* fr, uint32_t pc) {
  if (__builtin_expect(aot_stats_on, 0))
    atomic_fetch_add_explicit(&aot_stat_entries, 1, memory_order_relaxed);
  return fr->code->jit->fn(t, fr, pc);
}

void pl_jit_free(pl_code* c) {
  if (c->jit != NULL) {
    free(c->jit);
    free(c->jit_ops);
    c->jit = NULL;
    c->jit_ops = NULL;
  }
}

bool pl_jit_compiled(const pl_code* c) {
  return c->jit != NULL && c->jit->fn != NULL;
}

pl_aot_stats pl_aot_get_stats(void) {
  pl_aot_stats s;
  s.attached = atomic_load_explicit(&aot_stat_attached, memory_order_relaxed);
  s.mismatched =
      atomic_load_explicit(&aot_stat_mismatched, memory_order_relaxed);
  s.entries = atomic_load_explicit(&aot_stat_entries, memory_order_relaxed);
  s.direct_calls =
      atomic_load_explicit(&aot_stat_direct_calls, memory_order_relaxed);
  return s;
}

#else

void pl_aot_register(const pl_aot_entry* table, size_t count) {
  (void)table;
  (void)count;
}

void pl_aot_attach(pl_code* c, const uint8_t hash[32]) {
  (void)c;
  (void)hash;
}

uint32_t pl_aot_op_strict_mask(uint32_t op_idx) {
  return op_idx < pl_nops ? pl_ops[op_idx].strict_mask : 0u;
}

bool pl_aot_enter_law(pl_thread* t, pl_frame* caller, uint32_t count,
                      uint32_t continuation, pl_aot_fn* out_fn,
                      uint32_t* out_pc) {
  (void)t;
  (void)caller;
  (void)count;
  (void)continuation;
  (void)out_fn;
  (void)out_pc;
  return false;
}

pl_aot_stats pl_aot_get_stats(void) {
  pl_aot_stats s = {0, 0, 0, 0};
  return s;
}

#endif
