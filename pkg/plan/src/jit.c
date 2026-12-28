#include "jit.h"

#ifdef PL_SLJIT
#include "internal.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Native regions with guarded construction and exact-arity law transfers.
 * A non-allocating entry helper commits VM frames before a jump into another
 * region; no native continuations or heap pointers survive a return to C.
 * Every exit spills the operand stack and fuel for the current VM frame.
 * Code and its dispatch overlay are private to one decoded pl_code version.
 * SLJIT memory is released together with that version, never on replacement.
 */

/* This helper never grows a stack, allocates, collects, forces a value, runs
 * a hook, or invokes bytecode. Published code/native entries are acquired via
 * the existing pin accessors and fn publication. All guards precede mutation.
 * Only indirections in the ready strict prefix need writeback. Leave fuel
 * in the native register. emit_law_call checks it and charges on success. */
static sljit_uw SLJIT_FUNC enter_law(pl_thread* t, pl_frame* caller,
                                     sljit_uw count, sljit_uw continuation) {
#if defined(TRACY_ENABLE) || defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)t;
  (void)caller;
  (void)count;
  (void)continuation;
  return 0;
#else
  bool tail = continuation == PL_JIT_RETURN;
  if (count < 2 || count > 33 || t->fsp == 0 ||
      caller != &t->fstack[t->fsp - 1] ||
      (caller->kind != PL_F_EXEC && caller->kind != PL_F_EXECV) ||
      t->vsp < caller->argbase || count > t->vsp - caller->argbase ||
      t->vsp > UINT32_MAX || (!tail && t->fsp == t->fcap) ||
      pl_enter_hook_active())
    return 0;
  size_t group = t->vsp - count;
  size_t dest = !tail                        ? group
                : caller->kind == PL_F_EXECV ? (size_t)caller->b
                                             : caller->argbase;
  if (dest > group ||
      (tail && t->fsp > 1 && t->fstack[t->fsp - 2].kind == PL_F_PROF))
    return 0;
  pl_cell* pin = pl_as(PL_TAG_PIN, t->vstack[group]);
  if (pin == NULL)
    return 0;
  pl_code* code = pl_pin_code(pin);
  unsigned arity = (unsigned)count - 1;
  if (code == NULL || code->arity != arity || code->max_var > arity ||
      code->jit == NULL ||
      atomic_load_explicit(&code->jit->fn, memory_order_acquire) == NULL)
    return 0;
  uint32_t pc = 0;
  uint64_t mask = code->strict_mask, resolved = 0;
  pl_val values[32];
  if (mask != 0 && (mask >> arity) == 0) {
    while (mask) {
      unsigned i = (unsigned)__builtin_ctzll(mask);
      pl_val v = t->vstack[group + 1 + i];
      unsigned links = 0;
      while (pl_tag(v) == PL_TAG_DEFER &&
             pl_hdr_kind(pl_ptr(v)[0]) == PL_K_IND) {
        if (links++ == 8)
          return 0;
        v = pl_ptr(v)[1];
      }
      if (!pl_is_whnf(v))
        break;
      if (links) {
        values[i] = v;
        resolved |= UINT64_C(1) << i;
      }
      mask &= mask - 1;
    }
    if (mask == 0)
      pc = code->strict_entry;
  }
  if (pc >= code->nops || code->jit->entries[pc] == 0)
    return 0;
  sljit_uw entry = code->jit->entries[pc];
  while (resolved) {
    unsigned i = (unsigned)__builtin_ctzll(resolved);
    t->vstack[group + 1 + i] = values[i];
    resolved &= resolved - 1;
  }
  pl_frame* callee;
  if (tail) {
    memmove(&t->vstack[dest], &t->vstack[group], count * sizeof(pl_val));
    t->vsp = dest + count;
    callee = caller;
  } else {
    caller->k = (uint32_t)continuation;
    callee = &t->fstack[t->fsp++];
  }
  *callee = (pl_frame){.kind = PL_F_EXECV,
                       .k = pc,
                       .argbase = (uint32_t)t->vsp,
                       .argc = (uint32_t)count,
                       .b = (pl_val)dest,
                       .code = code};
  return entry;
#endif
}

static pthread_once_t config_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t compile_mu = PTHREAD_MUTEX_INITIALIZER;
static bool enabled, statistics;
static unsigned threshold = 32;
static _Atomic uint64_t compiled, failed, native_entries, compile_ns,
    code_bytes;

static uint64_t now_ns(void) {
  struct timespec ts;
  (void)clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void report(void) {
  fprintf(stderr,
          "SLJIT compiled=%llu failed=%llu entries=%llu compile_ns=%llu "
          "code_bytes=%llu\n",
          (unsigned long long)atomic_load(&compiled),
          (unsigned long long)atomic_load(&failed),
          (unsigned long long)atomic_load(&native_entries),
          (unsigned long long)atomic_load(&compile_ns),
          (unsigned long long)atomic_load(&code_bytes));
}

static void configure(void) {
  const char* v = getenv("PL_JIT");
  enabled = v == NULL || strcmp(v, "1") == 0;
  statistics = getenv("PL_JIT_STATS") != NULL;
  v = getenv("PL_JIT_THRESHOLD");
  if (v != NULL) {
    char* end;
    unsigned long n = strtoul(v, &end, 10);
    if (*v != 0 && *end == 0 && n > 0 && n <= UINT32_MAX)
      threshold = (unsigned)n;
  }
  if (statistics)
    (void)atexit(report);
}

/* Explicit allowlist: set 66 also contains effects and evaluator control.
 * Dispatch is resolved from the descriptor, never from an untrusted hint. */
typedef enum {
  JP_NONE,
  JP_Inc,
  JP_Dec,
  JP_Add,
  JP_Sub,
  JP_Mul,
  JP_Div,
  JP_Mod,
  JP_Rsh,
  JP_Lsh,
  JP_Test,
  JP_Nib,
  JP_Load8,
  JP_LoadVar,
  JP_Store8,
  JP_Set,
  JP_Clear,
  JP_Bex,
  JP_Trunc8,
  JP_Trunc16,
  JP_Trunc32,
  JP_Trunc64,
  JP_Trunc,
  JP_Bits,
  JP_Bytes,
  JP_Nil,
  JP_Truth,
  JP_Eq,
  JP_Ne,
  JP_Lt,
  JP_Le,
  JP_Gt,
  JP_Ge,
  JP_Cmp,
  JP_Nat,
  JP_Type,
  JP_IsPin,
  JP_IsLaw,
  JP_IsApp,
  JP_IsNat,
  JP_Arity,
  JP_Name,
  JP_Body,
  JP_Unpin,
  JP_Hd,
  JP_Sz,
  JP_Last,
  JP_Ix,
  JP_Ix0,
  JP_Ix1,
  JP_Ix2,
  JP_Ix3,
  JP_Ix4,
  JP_Ix5,
  JP_Ix6,
  JP_Ix7,
  JP_Or,
  JP_Nor,
  JP_And,
  JP_If,
  JP_Ifz,
  JP_Seq,
  JP_Seq2,
  JP_Seq3,
  JP_Case,
  JP_Case2,
  JP_Case3,
  JP_Case4,
  JP_Case5,
  JP_Case6,
  JP_Case7,
  JP_Case8,
  JP_Case9,
  JP_Case10,
  JP_Case11,
  JP_Case12,
  JP_Case13,
  JP_Case14,
  JP_Case15,
  JP_Case16,
  JP_Force,
  JP_DeepSeq,
  JP_Equal,
} jit_prim;

static jit_prim primitive(const pl_op_t* o, const pl_opdesc** desc) {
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
      return JP_NONE;
    /* Only speculate where the interpreter already permits eagerness. */
    if (o[0] == OP_MK_THK && o[4] == PL_SPEC_NONE)
      return JP_NONE;
    idx = (uint32_t)o[3];
    break;
  default:
    return JP_NONE;
  }
  const pl_opdesc* d = &pl_ops[idx];
  if (d->opset != 66)
    return JP_NONE;
  *desc = d;
  switch (d->name) {
  case ax_s3('I', 'n', 'c'):
    return JP_Inc;
  case ax_s3('D', 'e', 'c'):
    return JP_Dec;
  case ax_s3('A', 'd', 'd'):
    return JP_Add;
  case ax_s3('S', 'u', 'b'):
    return JP_Sub;
  case ax_s3('M', 'u', 'l'):
    return JP_Mul;
  case ax_s3('D', 'i', 'v'):
    return JP_Div;
  case ax_s3('M', 'o', 'd'):
    return JP_Mod;
  case ax_s3('R', 's', 'h'):
    return JP_Rsh;
  case ax_s3('L', 's', 'h'):
    return JP_Lsh;
  case ax_s4('T', 'e', 's', 't'):
    return JP_Test;
  case ax_s3('N', 'i', 'b'):
    return JP_Nib;
  case ax_s5('L', 'o', 'a', 'd', '8'):
    return JP_Load8;
  case ax_s7('L', 'o', 'a', 'd', 'V', 'a', 'r'):
    return JP_LoadVar;
  case ax_s6('S', 't', 'o', 'r', 'e', '8'):
    return JP_Store8;
  case ax_s3('S', 'e', 't'):
    return JP_Set;
  case ax_s5('C', 'l', 'e', 'a', 'r'):
    return JP_Clear;
  case ax_s3('B', 'e', 'x'):
    return JP_Bex;
  case ax_s6('T', 'r', 'u', 'n', 'c', '8'):
    return JP_Trunc8;
  case ax_s7('T', 'r', 'u', 'n', 'c', '1', '6'):
    return JP_Trunc16;
  case ax_s7('T', 'r', 'u', 'n', 'c', '3', '2'):
    return JP_Trunc32;
  case ax_s7('T', 'r', 'u', 'n', 'c', '6', '4'):
    return JP_Trunc64;
  case ax_s5('T', 'r', 'u', 'n', 'c'):
    return JP_Trunc;
  case ax_s4('B', 'i', 't', 's'):
    return JP_Bits;
  case ax_s5('B', 'y', 't', 'e', 's'):
    return JP_Bytes;
  case ax_s3('N', 'i', 'l'):
    return JP_Nil;
  case ax_s5('T', 'r', 'u', 't', 'h'):
    return JP_Truth;
  case ax_s2('E', 'q'):
    return JP_Eq;
  case ax_s2('N', 'e'):
    return JP_Ne;
  case ax_s2('L', 't'):
    return JP_Lt;
  case ax_s2('L', 'e'):
    return JP_Le;
  case ax_s2('G', 't'):
    return JP_Gt;
  case ax_s2('G', 'e'):
    return JP_Ge;
  case ax_s3('C', 'm', 'p'):
    return JP_Cmp;
  case ax_s3('N', 'a', 't'):
    return JP_Nat;
  case ax_s4('T', 'y', 'p', 'e'):
    return JP_Type;
  case ax_s5('I', 's', 'P', 'i', 'n'):
    return JP_IsPin;
  case ax_s5('I', 's', 'L', 'a', 'w'):
    return JP_IsLaw;
  case ax_s5('I', 's', 'A', 'p', 'p'):
    return JP_IsApp;
  case ax_s5('I', 's', 'N', 'a', 't'):
    return JP_IsNat;
  case ax_s5('A', 'r', 'i', 't', 'y'):
    return JP_Arity;
  case ax_s4('N', 'a', 'm', 'e'):
    return JP_Name;
  case ax_s4('B', 'o', 'd', 'y'):
    return JP_Body;
  case ax_s5('U', 'n', 'p', 'i', 'n'):
    return JP_Unpin;
  case ax_s2('H', 'd'):
    return JP_Hd;
  case ax_s2('S', 'z'):
    return JP_Sz;
  case ax_s4('L', 'a', 's', 't'):
    return JP_Last;
  case ax_s2('I', 'x'):
    return JP_Ix;
  case ax_s3('I', 'x', '0'):
    return JP_Ix0;
  case ax_s3('I', 'x', '1'):
    return JP_Ix1;
  case ax_s3('I', 'x', '2'):
    return JP_Ix2;
  case ax_s3('I', 'x', '3'):
    return JP_Ix3;
  case ax_s3('I', 'x', '4'):
    return JP_Ix4;
  case ax_s3('I', 'x', '5'):
    return JP_Ix5;
  case ax_s3('I', 'x', '6'):
    return JP_Ix6;
  case ax_s3('I', 'x', '7'):
    return JP_Ix7;
  case ax_s2('O', 'r'):
    return JP_Or;
  case ax_s3('N', 'o', 'r'):
    return JP_Nor;
  case ax_s3('A', 'n', 'd'):
    return JP_And;
  case ax_s2('I', 'f'):
    return JP_If;
  case ax_s3('I', 'f', 'z'):
    return JP_Ifz;
  case ax_s3('S', 'e', 'q'):
    return JP_Seq;
  case ax_s4('S', 'e', 'q', '2'):
    return JP_Seq2;
  case ax_s4('S', 'e', 'q', '3'):
    return JP_Seq3;
  case ax_s4('C', 'a', 's', 'e'):
    return JP_Case;
  case ax_s5('C', 'a', 's', 'e', '2'):
    return JP_Case2;
  case ax_s5('C', 'a', 's', 'e', '3'):
    return JP_Case3;
  case ax_s5('C', 'a', 's', 'e', '4'):
    return JP_Case4;
  case ax_s5('C', 'a', 's', 'e', '5'):
    return JP_Case5;
  case ax_s5('C', 'a', 's', 'e', '6'):
    return JP_Case6;
  case ax_s5('C', 'a', 's', 'e', '7'):
    return JP_Case7;
  case ax_s5('C', 'a', 's', 'e', '8'):
    return JP_Case8;
  case ax_s5('C', 'a', 's', 'e', '9'):
    return JP_Case9;
  case ax_s6('C', 'a', 's', 'e', '1', '0'):
    return JP_Case10;
  case ax_s6('C', 'a', 's', 'e', '1', '1'):
    return JP_Case11;
  case ax_s6('C', 'a', 's', 'e', '1', '2'):
    return JP_Case12;
  case ax_s6('C', 'a', 's', 'e', '1', '3'):
    return JP_Case13;
  case ax_s6('C', 'a', 's', 'e', '1', '4'):
    return JP_Case14;
  case ax_s6('C', 'a', 's', 'e', '1', '5'):
    return JP_Case15;
  case ax_s6('C', 'a', 's', 'e', '1', '6'):
    return JP_Case16;
  case ax_s5('F', 'o', 'r', 'c', 'e'):
    return JP_Force;
  case ax_s7('D', 'e', 'e', 'p', 'S', 'e', 'q'):
    return JP_DeepSeq;
  case ax_s5('E', 'q', 'u', 'a', 'l'):
    return JP_Equal;
  default:
    return JP_NONE;
  }
}

static bool single_thunk(const pl_op_t* o) {
  if (o[0] != OP_MK_THK || o[1] == 0 || o[1] > 32)
    return false;
  unsigned bane = (unsigned)(o[2] & PL_BAN_MASK);
  if (bane == PL_BAN_PRIM_KNOWN)
    return o[4] == PL_SPEC_NONE || o[1] <= 2;
  return bane == PL_BAN_FAST || bane == PL_BAN_SLOW || bane == PL_BAN_PRIM;
}

static bool supported(const pl_op_t* o) {
  const pl_opdesc* d;
  if (primitive(o, &d) != JP_NONE)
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
    return single_thunk(o);
  case OP_CALL_FAST:
    return o[1] > 0 && o[1] <= 32;
  case OP_TAILCALL:
    return (o[2] & PL_BAN_MASK) == PL_BAN_FAST && o[1] > 1 && o[1] <= 33;
  default:
    return false;
  }
}

void pl_jit_prepare(pl_code* c) {
  (void)pthread_once(&config_once, configure);
  if (!enabled || c->jit != NULL || c->nops > 8192 || c->nops == 0)
    return;
  /* Instrument runs of at least three supported instructions, or a complete
   * construction batch. Compilation also traverses shorter internal runs. */
  pl_op_t* overlay = malloc(c->nops * sizeof(*overlay));
  struct pl_jit* j = calloc(1, sizeof(*j));
  if (overlay == NULL || j == NULL) {
    free(overlay);
    free(j);
    return;
  }
  memcpy(overlay, pl_batch_ops(c), c->nops * sizeof(*overlay));
  size_t count = 0, start = 0;
  bool any = false;
  for (size_t pc = 0; pc <= c->nops;) {
    bool batch = pc < c->nops && pl_batch_ops(c)[pc] == OP_BUILD;
    if (pc < c->nops && (batch || supported(c->ops + pc))) {
      if (count == 0)
        start = pc;
      count += batch ? 3 : 1;
    } else {
      if (count >= 3) {
        any = true;
        for (size_t k = start; k < pc;) {
          overlay[k] = OP_JIT;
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
  if (!any) {
    free(overlay);
    free(j);
    return;
  }
  atomic_init(&j->fn, NULL);
  atomic_init(&j->hits, 0);
  atomic_init(&j->attempted, false);
  j->statistics = statistics;
  c->jit = j;
  c->jit_ops = overlay;
}

/* Register convention: S0 thread, S1 frame, S2 vstack base, S3 stack end,
 * S4 fuel, S5 operand base; R3 caches the top operand within a basic block.
 * R0-R2 and R4-R6 are scratch. No heap pointers survive return to the VM.
 */
enum { JIT_SCRATCH_REGS = 7 };
#define T                SLJIT_S0
#define F                SLJIT_S1
#define VS               SLJIT_S2
#define SP               SLJIT_S3
#define FUEL             SLJIT_S4
#define BASE             SLJIT_S5
#define TOP              SLJIT_R3
#define M                SLJIT_MEM1
#define I                SLJIT_IMM
#define OFF(type, field) ((sljit_sw)offsetof(type, field))

typedef struct {
  struct sljit_jump* jump;
  uint32_t pc;
  bool cached;
  bool restore_fuel;
  bool allocate_thunk;
} exit_patch;
typedef struct {
  struct sljit_jump* jump;
  uint32_t target;
} edge_patch;
typedef struct {
  struct sljit_compiler* c;
  exit_patch* exits;
  edge_patch* edges;
  size_t nexits, nedges;
  uint32_t pc;
  bool cached;
  bool restore_fuel;
  bool allocate_thunk;
} emitter;

static void mov(emitter* e, int dst, sljit_sw dw, int src, sljit_sw sw) {
  (void)sljit_emit_op1(e->c, SLJIT_MOV, dst, dw, src, sw);
}
static void binary(emitter* e, int op, int dst, int a, sljit_sw aw, int b,
                   sljit_sw bw) {
  (void)sljit_emit_op2(e->c, op, dst, 0, a, aw, b, bw);
}
static void flush(emitter* e) {
  if (e->cached)
    mov(e, M(SP), -8, TOP, 0);
}
static void leave(emitter* e, uint32_t pc, bool cached) {
  if (cached)
    mov(e, M(SP), -8, TOP, 0);
  binary(e, SLJIT_SUB, SLJIT_R0, SP, 0, VS, 0);
  binary(e, SLJIT_LSHR, SLJIT_R0, SLJIT_R0, 0, I, 3);
  mov(e, M(T), OFF(pl_thread, vsp), SLJIT_R0, 0);
  mov(e, M(T), OFF(pl_thread, fuel), FUEL, 0);
  (void)sljit_emit_return(e->c, SLJIT_MOV, I, (sljit_sw)pc);
}
static void guard(emitter* e, int cond, int a, sljit_sw aw, int b,
                  sljit_sw bw) {
  e->exits[e->nexits++] =
      (exit_patch){sljit_emit_cmp(e->c, cond, a, aw, b, bw), e->pc, e->cached,
                   e->restore_fuel, e->allocate_thunk};
}
static void edge(emitter* e, uint32_t target) {
  e->edges[e->nedges++] =
      (edge_patch){sljit_emit_jump(e->c, SLJIT_JUMP), target};
}
static void need(emitter* e, unsigned n) {
  binary(e, SLJIT_ADD, SLJIT_R0, BASE, 0, I, (sljit_sw)n * 8);
  guard(e, SLJIT_LESS, SP, 0, SLJIT_R0, 0);
}
static void top(emitter* e) {
  if (!e->cached) {
    mov(e, TOP, 0, M(SP), -8);
    e->cached = true;
  }
}
static void push(emitter* e) {
  flush(e);
  mov(e, TOP, 0, SLJIT_R0, 0);
  binary(e, SLJIT_ADD, SP, SP, 0, I, 8);
  e->cached = true;
}
static void room(emitter* e, unsigned n) {
  mov(e, SLJIT_R0, 0, M(T), OFF(pl_thread, vcap));
  binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
  binary(e, SLJIT_ADD, SLJIT_R0, VS, 0, SLJIT_R0, 0);
  if (n == 1) {
    guard(e, SLJIT_GREATER_EQUAL, SP, 0, SLJIT_R0, 0);
  } else {
    binary(e, SLJIT_ADD, SLJIT_R1, SP, 0, I, (sljit_sw)n * 8);
    guard(e, SLJIT_GREATER, SLJIT_R1, 0, SLJIT_R0, 0);
  }
}

/* Primitive emitters flush the top cache before speculation. R0/R1/R4 hold
 * arguments, R2 the result, R5/R6 temporaries. TOP retains the original fuel
 * until commit: a failed guard restores it before resuming the original
 * instruction with untouched stack operands. */
static void whnf(emitter* e, int r) {
  binary(e, SLJIT_LSHR, SLJIT_R5, r, 0, I, 56);
  guard(e, SLJIT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
}

/* Resolve at most eight links, without forcing, allocating or writing back.
 * Eager evaluation charges each link in addition to the instruction's fixed
 * steps; MK_THK speculation matches the evaluator's fuel-free pl_resolve.
 * The value register and R5/R6 are disposable on every failed guard. */
static void resolve_whnf(emitter* e, int r, unsigned steps, bool charge) {
  assert(r != SLJIT_R5 && r != SLJIT_R6);
  binary(e, SLJIT_LSHR, SLJIT_R5, r, 0, I, 56);
  struct sljit_jump* ready =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
  mov(e, SLJIT_R6, 0, I, 8);
  struct sljit_label* chase = sljit_emit_label(e->c);
  binary(e, SLJIT_AND, r, r, 0, I, (sljit_sw)PL_ADDR_MASK);
  mov(e, SLJIT_R5, 0, M(r), 0);
  binary(e, SLJIT_AND, SLJIT_R5, SLJIT_R5, 0, I, 0xff);
  guard(e, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_K_IND);
  mov(e, r, 0, M(r), 8);
  if (charge) {
    guard(e, SLJIT_LESS_EQUAL, FUEL, 0, I, steps + 1);
    binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
  }
  binary(e, SLJIT_LSHR, SLJIT_R5, r, 0, I, 56);
  struct sljit_jump* resolved =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
  binary(e, SLJIT_SUB, SLJIT_R6, SLJIT_R6, 0, I, 1);
  guard(e, SLJIT_EQUAL, SLJIT_R6, 0, I, 0);
  sljit_set_label(sljit_emit_jump(e->c, SLJIT_JUMP), chase);
  struct sljit_label* done = sljit_emit_label(e->c);
  sljit_set_label(ready, done);
  sljit_set_label(resolved, done);
}

/* FORCE charges one eval step per IND and one for the terminal value.
 * Speculate in scratch registers: a thunk, long/cyclic chain, or impending
 * fuel checkpoint must resume the original FORCE with its operand and fuel
 * intact, so the interpreter builds the same resumable continuation. */
static void emit_force(emitter* e) {
  need(e, 1);
  guard(e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
  top(e);
  binary(e, SLJIT_LSHR, SLJIT_R0, TOP, 0, I, 56);
  struct sljit_jump* ready =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, I, PL_TAG_DEFER);
  mov(e, SLJIT_R1, 0, TOP, 0);
  mov(e, SLJIT_R2, 0, I, 1); /* terminal evaluation */
  mov(e, SLJIT_R4, 0, I, 8); /* bounded speculation, including cycles */
  struct sljit_label* chase = sljit_emit_label(e->c);
  binary(e, SLJIT_AND, SLJIT_R5, SLJIT_R1, 0, I, (sljit_sw)PL_ADDR_MASK);
  mov(e, SLJIT_R0, 0, M(SLJIT_R5), 0);
  binary(e, SLJIT_AND, SLJIT_R0, SLJIT_R0, 0, I, 0xff);
  guard(e, SLJIT_NOT_EQUAL, SLJIT_R0, 0, I, PL_K_IND);
  mov(e, SLJIT_R1, 0, M(SLJIT_R5), 8);
  binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R2, 0, I, 1);
  guard(e, SLJIT_LESS_EQUAL, FUEL, 0, SLJIT_R2, 0);
  binary(e, SLJIT_LSHR, SLJIT_R0, SLJIT_R1, 0, I, 56);
  struct sljit_jump* resolved =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, I, PL_TAG_DEFER);
  binary(e, SLJIT_SUB, SLJIT_R4, SLJIT_R4, 0, I, 1);
  guard(e, SLJIT_EQUAL, SLJIT_R4, 0, I, 0);
  sljit_set_label(sljit_emit_jump(e->c, SLJIT_JUMP), chase);
  sljit_set_label(resolved, sljit_emit_label(e->c));
  mov(e, TOP, 0, SLJIT_R1, 0);
  binary(e, SLJIT_SUB, FUEL, FUEL, 0, SLJIT_R2, 0);
  struct sljit_jump* done = sljit_emit_jump(e->c, SLJIT_JUMP);
  sljit_set_label(ready, sljit_emit_label(e->c));
  binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
  sljit_set_label(done, sljit_emit_label(e->c));
}

static void small_nat(emitter* e, int r) {
  /* Direct nats need one check. On the cold path, WHNF non-nats coerce to
   * zero; boxed nats and deferred values resume the original primitive. */
  struct sljit_jump* nat =
      sljit_emit_cmp(e->c, SLJIT_SIG_GREATER_EQUAL, r, 0, I, 0);
  binary(e, SLJIT_LSHR, SLJIT_R5, r, 0, I, 56);
  guard(e, SLJIT_EQUAL, SLJIT_R5, 0, I, PL_TAG_NAT);
  guard(e, SLJIT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
  mov(e, r, 0, I, 0);
  sljit_set_label(nat, sljit_emit_label(e->c));
}

static void boolean(emitter* e, int cond, int a, sljit_sw aw, int b,
                    sljit_sw bw) {
  mov(e, SLJIT_R2, 0, I, 0);
  struct sljit_jump* no = sljit_emit_cmp(e->c, cond ^ 1, a, aw, b, bw);
  mov(e, SLJIT_R2, 0, I, 1);
  sljit_set_label(no, sljit_emit_label(e->c));
}

static void emit_primitive(emitter* e, const pl_op_t* o, jit_prim prim,
                           const pl_opdesc* d) {
  unsigned argc = d->argc;
  bool thunk = o[0] == OP_MK_THK;
  bool ready = o[0] == OP_CALL_READY || o[0] == OP_TAIL_READY;
  bool tail = o[0] == OP_TAILCALL || o[0] == OP_TAIL_READY ||
              o[0] == OP_TAIL_ADD || o[0] == OP_TAIL_SUB || o[0] == OP_TAIL_CMP;
  unsigned steps =
      thunk ? 0
            : 1 + (unsigned)__builtin_popcount(d->strict_mask) + (unsigned)tail;
  if (prim == JP_Equal)
    steps += 2; /* deep-normalize both already-terminal nats */
  if (prim == JP_DeepSeq)
    steps++; /* evaluate the first argument, then the selected result */
  need(e, argc);
  if (steps)
    guard(e, SLJIT_LESS_EQUAL, FUEL, 0, I, steps);
  flush(e);
  e->cached = false;
  if (!thunk) {
    mov(e, TOP, 0, FUEL, 0);
    e->restore_fuel = true;
  }
  mov(e, SLJIT_R0, 0, M(SP), -(sljit_sw)argc * 8);
  if (argc > 1)
    mov(e, SLJIT_R1, 0, M(SP), (1 - (sljit_sw)argc) * 8);
  if (argc > 2)
    mov(e, SLJIT_R4, 0, M(SP), (2 - (sljit_sw)argc) * 8);
  bool numeric = prim <= JP_Bytes || (prim >= JP_Eq && prim <= JP_Cmp);
  if (numeric) {
    const int args[] = {SLJIT_R0, SLJIT_R1, SLJIT_R4};
    for (unsigned k = 0; k < argc; k++) {
      if (!ready)
        resolve_whnf(e, args[k], steps, !thunk);
      if (thunk)
        guard(e, SLJIT_SIG_LESS, args[k], 0, I, 0);
      else
        small_nat(e, args[k]);
    }
  } else {
    const int args[] = {SLJIT_R0, SLJIT_R1, SLJIT_R4};
    assert((d->strict_mask >> 3) == 0);
    for (unsigned k = 0; k < argc; k++) {
      if ((d->strict_mask >> k) & 1u) {
        if (!ready)
          resolve_whnf(e, args[k], steps, !thunk);
        if (thunk && o[4] != PL_SPEC_BODY)
          guard(e, SLJIT_SIG_LESS, args[k], 0, I, 0);
        else if (ready)
          whnf(e, args[k]);
      }
    }
  }
  switch (prim) {
  case JP_Inc:
  case JP_Add:
    binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R0, 0, prim == JP_Inc ? I : SLJIT_R1,
           prim == JP_Inc ? 1 : 0);
    guard(e, SLJIT_SIG_LESS, SLJIT_R2, 0, I, 0);
    break;
  case JP_Dec:
  case JP_Sub:
    binary(e, SLJIT_SUB | SLJIT_SET_LESS, SLJIT_R2, SLJIT_R0, 0,
           prim == JP_Dec ? I : SLJIT_R1, prim == JP_Dec ? 1 : 0);
    (void)sljit_emit_select(e->c, SLJIT_LESS, SLJIT_R2, I, 0, SLJIT_R2);
    break;
  case JP_Mul:
    binary(e, SLJIT_MUL | SLJIT_SET_OVERFLOW, SLJIT_R2, SLJIT_R0, 0, SLJIT_R1,
           0);
    e->exits[e->nexits++] =
        (exit_patch){sljit_emit_jump(e->c, SLJIT_OVERFLOW), e->pc, e->cached,
                     e->restore_fuel, e->allocate_thunk};
    guard(e, SLJIT_SIG_LESS, SLJIT_R2, 0, I, 0);
    break;
  case JP_Div:
  case JP_Mod:
    guard(e, SLJIT_EQUAL, SLJIT_R1, 0, I, 0);
    (void)sljit_emit_op0(e->c, prim == JP_Div ? SLJIT_DIV_UW : SLJIT_DIVMOD_UW);
    mov(e, SLJIT_R2, 0, prim == JP_Div ? SLJIT_R0 : SLJIT_R1, 0);
    break;
  case JP_Lsh:
    guard(e, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, I, 63);
    binary(e, SLJIT_LSHR, SLJIT_R5, I, PL_NAT63_MAX, SLJIT_R1, 0);
    guard(e, SLJIT_GREATER, SLJIT_R0, 0, SLJIT_R5, 0);
    binary(e, SLJIT_SHL, SLJIT_R2, SLJIT_R0, 0, SLJIT_R1, 0);
    break;
  case JP_Rsh: {
    mov(e, SLJIT_R2, 0, I, 0);
    struct sljit_jump* large =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, I, 63);
    binary(e, SLJIT_LSHR, SLJIT_R2, SLJIT_R0, 0, SLJIT_R1, 0);
    sljit_set_label(large, sljit_emit_label(e->c));
    break;
  }
  case JP_Bex:
  case JP_Set:
    guard(e, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, 63);
    binary(e, SLJIT_SHL, SLJIT_R2, I, 1, SLJIT_R0, 0);
    if (prim == JP_Set)
      binary(e, SLJIT_OR, SLJIT_R2, SLJIT_R2, 0, SLJIT_R1, 0);
    break;
  case JP_Clear:
  case JP_Test:
  case JP_Nib:
  case JP_Load8: {
    unsigned unit = prim == JP_Nib ? 4 : prim == JP_Load8 ? 8 : 1;
    mov(e, SLJIT_R2, 0, prim == JP_Clear ? SLJIT_R1 : I, 0);
    struct sljit_jump* large =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, 64 / unit);
    if (unit != 1)
      binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, unit == 4 ? 2 : 3);
    if (prim == JP_Clear) {
      binary(e, SLJIT_SHL, SLJIT_R5, I, 1, SLJIT_R0, 0);
      binary(e, SLJIT_XOR, SLJIT_R5, SLJIT_R5, 0, I, -1);
      binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R1, 0, SLJIT_R5, 0);
    } else {
      binary(e, SLJIT_LSHR, SLJIT_R2, SLJIT_R1, 0, SLJIT_R0, 0);
      binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R2, 0, I, (1 << unit) - 1);
    }
    sljit_set_label(large, sljit_emit_label(e->c));
    break;
  }
  case JP_Trunc8:
  case JP_Trunc16:
  case JP_Trunc32:
  case JP_Trunc64: {
    sljit_sw mask = prim == JP_Trunc8    ? 0xff
                    : prim == JP_Trunc16 ? 0xffff
                    : prim == JP_Trunc32 ? UINT32_MAX
                                         : PL_NAT63_MAX;
    binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R0, 0, I, mask);
    break;
  }
  case JP_Trunc: {
    mov(e, SLJIT_R2, 0, SLJIT_R1, 0);
    struct sljit_jump* large =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, 63);
    binary(e, SLJIT_SHL, SLJIT_R5, I, 1, SLJIT_R0, 0);
    binary(e, SLJIT_SUB, SLJIT_R5, SLJIT_R5, 0, I, 1);
    binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R1, 0, SLJIT_R5, 0);
    sljit_set_label(large, sljit_emit_label(e->c));
    break;
  }
  case JP_LoadVar: {
    mov(e, SLJIT_R2, 0, I, 0);
    struct sljit_jump* large =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, 8);
    binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
    binary(e, SLJIT_LSHR, SLJIT_R2, SLJIT_R4, 0, SLJIT_R0, 0);
    struct sljit_jump* wide =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, I, 8);
    binary(e, SLJIT_SHL, SLJIT_R1, SLJIT_R1, 0, I, 3);
    binary(e, SLJIT_SHL, SLJIT_R5, I, 1, SLJIT_R1, 0);
    binary(e, SLJIT_SUB, SLJIT_R5, SLJIT_R5, 0, I, 1);
    binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R2, 0, SLJIT_R5, 0);
    struct sljit_label* end = sljit_emit_label(e->c);
    sljit_set_label(large, end);
    sljit_set_label(wide, end);
    break;
  }
  case JP_Store8:
    guard(e, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, 8);
    binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
    binary(e, SLJIT_AND, SLJIT_R1, SLJIT_R1, 0, I, 0xff);
    binary(e, SLJIT_SHL, SLJIT_R1, SLJIT_R1, 0, SLJIT_R0, 0);
    binary(e, SLJIT_SHL, SLJIT_R5, I, 0xff, SLJIT_R0, 0);
    binary(e, SLJIT_XOR, SLJIT_R5, SLJIT_R5, 0, I, -1);
    binary(e, SLJIT_AND, SLJIT_R2, SLJIT_R4, 0, SLJIT_R5, 0);
    binary(e, SLJIT_OR, SLJIT_R2, SLJIT_R2, 0, SLJIT_R1, 0);
    guard(e, SLJIT_SIG_LESS, SLJIT_R2, 0, I, 0);
    break;
  case JP_Bits:
  case JP_Bytes:
    (void)sljit_emit_op1(e->c, SLJIT_CLZ, SLJIT_R2, 0, SLJIT_R0, 0);
    binary(e, SLJIT_SUB, SLJIT_R2, I, 64, SLJIT_R2, 0);
    if (prim == JP_Bytes) {
      binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R2, 0, I, 7);
      binary(e, SLJIT_LSHR, SLJIT_R2, SLJIT_R2, 0, I, 3);
    }
    break;
  case JP_Eq:
  case JP_Ne:
  case JP_Lt:
  case JP_Le:
  case JP_Gt:
  case JP_Ge: {
    static const int conditions[] = {SLJIT_EQUAL,   SLJIT_NOT_EQUAL,
                                     SLJIT_LESS,    SLJIT_LESS_EQUAL,
                                     SLJIT_GREATER, SLJIT_GREATER_EQUAL};
    boolean(e, conditions[prim - JP_Eq], SLJIT_R0, 0, SLJIT_R1, 0);
    break;
  }
  case JP_Cmp: {
    mov(e, SLJIT_R2, 0, I, 0);
    struct sljit_jump* less =
        sljit_emit_cmp(e->c, SLJIT_LESS, SLJIT_R0, 0, SLJIT_R1, 0);
    mov(e, SLJIT_R2, 0, I, 1);
    struct sljit_jump* equal =
        sljit_emit_cmp(e->c, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0);
    mov(e, SLJIT_R2, 0, I, 2);
    struct sljit_label* end = sljit_emit_label(e->c);
    sljit_set_label(less, end);
    sljit_set_label(equal, end);
    break;
  }
  case JP_Nil:
  case JP_Truth:
    boolean(e, prim == JP_Nil ? SLJIT_EQUAL : SLJIT_NOT_EQUAL, SLJIT_R0, 0, I,
            0);
    break;
  case JP_Nat:
  case JP_IsNat: {
    mov(e, SLJIT_R2, 0, prim == JP_Nat ? SLJIT_R0 : I, prim == JP_Nat ? 0 : 1);
    struct sljit_jump* direct =
        sljit_emit_cmp(e->c, SLJIT_SIG_GREATER_EQUAL, SLJIT_R0, 0, I, 0);
    binary(e, SLJIT_LSHR, SLJIT_R5, SLJIT_R0, 0, I, 56);
    struct sljit_jump* boxed =
        sljit_emit_cmp(e->c, SLJIT_EQUAL, SLJIT_R5, 0, I, PL_TAG_NAT);
    mov(e, SLJIT_R2, 0, I, 0);
    struct sljit_label* end = sljit_emit_label(e->c);
    sljit_set_label(direct, end);
    sljit_set_label(boxed, end);
    break;
  }
  case JP_Type:
  case JP_IsPin:
  case JP_IsLaw:
  case JP_IsApp:
    binary(e, SLJIT_LSHR, SLJIT_R5, SLJIT_R0, 0, I, 56);
    if (prim != JP_Type) {
      boolean(e, SLJIT_EQUAL, SLJIT_R5, 0, I,
              prim == JP_IsPin   ? PL_TAG_PIN
              : prim == JP_IsLaw ? PL_TAG_LAW
                                 : PL_TAG_APP);
    } else {
      mov(e, SLJIT_R2, 0, I, 0);
      for (unsigned k = 1; k <= 3; k++) {
        unsigned tag = k == 1 ? PL_TAG_PIN : k == 2 ? PL_TAG_LAW : PL_TAG_APP;
        struct sljit_jump* other =
            sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, tag);
        mov(e, SLJIT_R2, 0, I, k);
        sljit_set_label(other, sljit_emit_label(e->c));
      }
    }
    break;
  case JP_Arity:
  case JP_Name:
  case JP_Body:
  case JP_Unpin: {
    mov(e, SLJIT_R2, 0, I, 0);
    binary(e, SLJIT_LSHR, SLJIT_R5, SLJIT_R0, 0, I, 56);
    struct sljit_jump* other =
        sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I,
                       prim == JP_Unpin ? PL_TAG_PIN : PL_TAG_LAW);
    binary(e, SLJIT_AND, SLJIT_R0, SLJIT_R0, 0, I, PL_ADDR_MASK);
    if (prim == JP_Unpin) {
      /* Proxy targets require an acquire load; let the runtime resolve them. */
      binary(e, SLJIT_AND, SLJIT_R5, M(SLJIT_R0), 0, I, PL_F_PIN_PROXY << 8);
      guard(e, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, 0);
    }
    mov(e, SLJIT_R2, 0, M(SLJIT_R0),
        prim == JP_Arity  ? 8
        : prim == JP_Name ? 16
        : prim == JP_Body ? 24
                          : 40);
    sljit_set_label(other, sljit_emit_label(e->c));
    break;
  }
  case JP_Hd:
  case JP_Sz:
  case JP_Last:
  case JP_Ix:
  case JP_Ix0:
  case JP_Ix1:
  case JP_Ix2:
  case JP_Ix3:
  case JP_Ix4:
  case JP_Ix5:
  case JP_Ix6:
  case JP_Ix7:
  case JP_Case: {
    if (prim == JP_Ix)
      small_nat(e, SLJIT_R0);
    bool indexed = prim == JP_Ix || prim == JP_Case;
    int row = indexed ? SLJIT_R1 : SLJIT_R0;
    mov(e, SLJIT_R2, 0,
        prim == JP_Hd     ? SLJIT_R0
        : prim == JP_Case ? SLJIT_R4
                          : I,
        0);
    binary(e, SLJIT_LSHR, SLJIT_R5, row, 0, I, 56);
    struct sljit_jump* other =
        sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_TAG_APP);
    binary(e, SLJIT_AND, SLJIT_R6, row, 0, I, PL_ADDR_MASK);
    if (prim == JP_Hd) {
      mov(e, SLJIT_R2, 0, M(SLJIT_R6), 8);
    } else {
      binary(e, SLJIT_LSHR, SLJIT_R5, M(SLJIT_R6), 0, I, 32);
      binary(e, SLJIT_SUB, SLJIT_R5, SLJIT_R5, 0, I, 2);
      if (prim == JP_Sz) {
        mov(e, SLJIT_R2, 0, SLJIT_R5, 0);
      } else {
        struct sljit_jump* outside = NULL;
        if (prim == JP_Last) {
          binary(e, SLJIT_SUB, SLJIT_R0, SLJIT_R5, 0, I, 1);
        } else {
          if (!indexed)
            mov(e, SLJIT_R0, 0, I, prim - JP_Ix0);
          outside = sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0,
                                   SLJIT_R5, 0);
        }
        binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
        binary(e, SLJIT_ADD, SLJIT_R6, SLJIT_R6, 0, SLJIT_R0, 0);
        mov(e, SLJIT_R2, 0, M(SLJIT_R6), 16);
        if (outside)
          sljit_set_label(outside, sljit_emit_label(e->c));
      }
    }
    sljit_set_label(other, sljit_emit_label(e->c));
    break;
  }
  case JP_Or:
  case JP_And:
  case JP_If:
  case JP_Ifz: {
    mov(e, SLJIT_R2, 0, prim == JP_Or ? SLJIT_R0 : SLJIT_R1, 0);
    struct sljit_jump* first =
        sljit_emit_cmp(e->c, prim == JP_Ifz ? SLJIT_EQUAL : SLJIT_NOT_EQUAL,
                       SLJIT_R0, 0, I, 0);
    mov(e, SLJIT_R2, 0,
        prim == JP_Or    ? SLJIT_R1
        : prim == JP_And ? I
                         : SLJIT_R4,
        0);
    sljit_set_label(first, sljit_emit_label(e->c));
    break;
  }
  case JP_Nor: {
    mov(e, SLJIT_R2, 0, I, 0);
    struct sljit_jump* nonzero =
        sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R0, 0, I, 0);
    resolve_whnf(e, SLJIT_R1, steps, true);
    boolean(e, SLJIT_EQUAL, SLJIT_R1, 0, I, 0);
    sljit_set_label(nonzero, sljit_emit_label(e->c));
    break;
  }
  case JP_Equal:
    guard(e, SLJIT_SIG_LESS, SLJIT_R0, 0, I, 0);
    guard(e, SLJIT_SIG_LESS, SLJIT_R1, 0, I, 0);
    boolean(e, SLJIT_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0);
    break;
  case JP_Force:
  case JP_DeepSeq:
    /* Terminal direct nats need no recursive normalization or writeback. */
    resolve_whnf(e, SLJIT_R0, steps, true);
    guard(e, SLJIT_SIG_LESS, SLJIT_R0, 0, I, 0);
    mov(e, SLJIT_R2, 0, prim == JP_Force ? SLJIT_R0 : SLJIT_R1, 0);
    break;
  case JP_Seq:
  case JP_Seq2:
  case JP_Seq3:
    mov(e, SLJIT_R2, 0, M(SP), -8);
    break;
  default: { /* Case2 .. Case16, with the fallback in the final slot. */
    mov(e, SLJIT_R2, 0, M(SP), -8);
    struct sljit_jump* outside =
        sljit_emit_cmp(e->c, SLJIT_GREATER_EQUAL, SLJIT_R0, 0, I, argc - 2);
    binary(e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
    binary(e, SLJIT_ADD, SLJIT_R0, SP, 0, SLJIT_R0, 0);
    mov(e, SLJIT_R2, 0, M(SLJIT_R0), (1 - (sljit_sw)argc) * 8);
    sljit_set_label(outside, sljit_emit_label(e->c));
    break;
  }
  }
  /* Returning a selected lazy field must evaluate it, unlike MK_THK's
   * existing projection shortcut. Guard before consuming any operands. */
  if (!thunk && !numeric && prim != JP_Nil && prim != JP_Truth)
    resolve_whnf(e, SLJIT_R2, steps, true);
  e->restore_fuel = false;
  mov(e, TOP, 0, SLJIT_R2, 0);
  e->cached = true;
  binary(e, SLJIT_SUB, SP, SP, 0, I, (sljit_sw)(argc - 1) * 8);
  if (steps)
    binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, steps);
  if (tail) {
    leave(e, PL_JIT_RETURN, true);
    e->cached = false;
  }
}

/* Direct naturals need no relocation. Moving values stay in rooted code. */
static void load_literal(emitter* e, int reg, const pl_op_t* literal) {
  if (pl_is_nat63(*literal)) {
    mov(e, reg, 0, I, (sljit_sw)*literal);
  } else {
    mov(e, reg, 0, I, (sljit_sw)(uintptr_t)literal);
    mov(e, reg, 0, M(reg), 0);
  }
}

#if !defined(PL_GC_STRESS) && !defined(PL_CACHE_STATS)
static bool batch_push(const pl_batch_step* s) {
  return s->op == OP_PUSH_LIT || s->op == OP_PUSH_SLOT || s->op == OP_PUSH_VAR;
}

static void batch_load(emitter* e, const pl_code* code,
                       const pl_batch_step* s) {
  if (s->op == OP_PUSH_LIT) {
    load_literal(e, SLJIT_R0, &code->ops[s->arg]);
  } else if (s->op == OP_PUSH_VAR) {
    mov(e, SLJIT_R0, 0, M(SLJIT_R4), (sljit_sw)s->arg * 8);
  } else {
    assert(s->op == OP_PUSH_SLOT);
    mov(e, SLJIT_R0, 0, M(BASE), (sljit_sw)s->arg * 8);
  }
}
#endif

/* All guards precede construction: a failure resumes OP_BUILD in C, which
 * reserves/collects with the original stack rooted. No exits, calls or fuel
 * points occur after the first store. R2 is the cursor, TOP the heap, R4 the
 * variable base; the ordinary top cache is flushed for this whole region. */
static struct sljit_jump* emit_batch(emitter* e, pl_code* code,
                                     const pl_batch* b) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  /* Keep forced collections and allocation instrumentation authoritative. */
  (void)code;
  leave(e, b->start, e->cached);
  e->cached = false;
#else
  flush(e);
  e->cached = false;
  need(e, b->depth);
  room(e, b->extra);
  if (b->vars) {
    (void)sljit_emit_op1(e->c, SLJIT_MOV_U32, SLJIT_R1, 0, M(F),
                         OFF(pl_frame, argc));
    struct sljit_jump* heap =
        sljit_emit_cmp(e->c, SLJIT_EQUAL, SLJIT_R1, 0, I, 0);
    guard(e, SLJIT_LESS, SLJIT_R1, 0, I, b->vars);
    mov(e, SLJIT_R4, 0, M(F), OFF(pl_frame, b));
    binary(e, SLJIT_SHL, SLJIT_R4, SLJIT_R4, 0, I, 3);
    binary(e, SLJIT_ADD, SLJIT_R4, VS, 0, SLJIT_R4, 0);
    struct sljit_jump* loaded = sljit_emit_jump(e->c, SLJIT_JUMP);
    sljit_set_label(heap, sljit_emit_label(e->c));
    mov(e, SLJIT_R4, 0, M(F), OFF(pl_frame, a));
    binary(e, SLJIT_AND, SLJIT_R4, SLJIT_R4, 0, I, (sljit_sw)PL_ADDR_MASK);
    mov(e, SLJIT_R1, 0, M(SLJIT_R4), 0);
    binary(e, SLJIT_LSHR, SLJIT_R1, SLJIT_R1, 0, I, 32);
    guard(e, SLJIT_LESS_EQUAL, SLJIT_R1, 0, I, b->vars);
    binary(e, SLJIT_ADD, SLJIT_R4, SLJIT_R4, 0, I, 8);
    sljit_set_label(loaded, sljit_emit_label(e->c));
  }
  mov(e, TOP, 0, M(T), OFF(pl_thread, heap));
  mov(e, SLJIT_R2, 0, M(TOP), OFF(pl_heap, free));
  mov(e, SLJIT_R1, 0, M(TOP), OFF(pl_heap, limit));
  binary(e, SLJIT_SUB, SLJIT_R1, SLJIT_R1, 0, SLJIT_R2, 0);
  guard(e, SLJIT_LESS, SLJIT_R1, 0, I, (sljit_sw)b->cells * 8);
  /* The reservation covers the whole batch, so SP can advance once. */
  const pl_batch_step* end = b->steps + b->nsteps;
  pl_op_t next = b->end < code->nops ? code->ops[b->end] : 0;
  bool forward = (next == OP_ADD || next == OP_SUB || next == OP_CMP) &&
                 b->nsteps >= 2 && batch_push(end - 2) && batch_push(end - 1);
  sljit_sw sp = 0;
  for (uint32_t k = 0; k < b->nsteps; k++) {
    const pl_batch_step* s = b->steps + k;
    uint32_t cells;
    bool app = s->unary_app || s->op == OP_MK_APP;
    if (batch_push(s) && !s->unary_app) {
      batch_load(e, code, s);
      /* Keep the penultimate push in R1 and on the stack. A final slot
       * read may alias it, and guard exits only spill TOP. */
      if (forward && s == end - 2)
        mov(e, SLJIT_R1, 0, SLJIT_R0, 0);
      if (!forward || s != end - 1)
        mov(e, M(SP), sp, SLJIT_R0, 0);
      sp += 8;
      continue;
    }
    if (s->unary_app) {
      batch_load(e, code, s);
      mov(e, M(SLJIT_R2), 0, I, (sljit_sw)s->app_header);
      mov(e, M(SLJIT_R2), 8, SLJIT_R0, 0);
      /* A slot at BASE + arg may be the head at SP + sp. In that case
       * keep the head in R0 and skip the load from the unwritten slot. */
      struct sljit_jump* alias = NULL;
      if (s[1].op == OP_PUSH_SLOT && s[1].arg >= b->depth + sp / 8) {
        binary(e, SLJIT_ADD, SLJIT_R1, BASE, 0, I, (sljit_sw)s[1].arg * 8 - sp);
        alias = sljit_emit_cmp(e->c, SLJIT_EQUAL, SLJIT_R1, 0, SP, 0);
      }
      batch_load(e, code, s + 1);
      if (alias)
        sljit_set_label(alias, sljit_emit_label(e->c));
      mov(e, M(SLJIT_R2), 16, SLJIT_R0, 0);
      k += 2;
      cells = PL_APP_CELLS(1);
    } else {
      bool known = !app && (s->flags & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
      uint32_t count = s->arg + (app ? 1u : 0u);
      cells = app ? PL_APP_CELLS(s->arg)
                  : PL_THKE_CELLS(s->arg + (known ? 1u : 0u));
      pl_cell hdr =
          pl_hdr_make(app ? PL_K_APP : PL_K_THKE, 0, app ? s->aux : 0, cells);
      mov(e, M(SLJIT_R2), 0, I, (sljit_sw)hdr);
      if (!app) {
        mov(e, M(SLJIT_R2), 8, I,
            (sljit_sw)(known ? s->flags : (uint64_t)(pl_bane)s->flags));
        if (known)
          mov(e, M(SLJIT_R2), 16, I, s->aux);
      }
      sp -= (sljit_sw)count * 8;
      for (uint32_t j = 0; j < count; j++) {
        mov(e, SLJIT_R0, 0, M(SP), sp + (sljit_sw)j * 8);
        mov(e, M(SLJIT_R2),
            ((sljit_sw)j + (app     ? 1
                            : known ? 3
                                    : 2)) *
                8,
            SLJIT_R0, 0);
      }
    }
    /* pl_space_alloc checks that the semispace fits in PL_ADDR_MASK. */
    binary(e, SLJIT_OR, SLJIT_R0, SLJIT_R2, 0, I,
           (sljit_sw)((uint64_t)(app ? PL_TAG_APP : PL_TAG_DEFER) << 56));
    binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R2, 0, I, (sljit_sw)cells * 8);
    mov(e, M(SP), sp, SLJIT_R0, 0);
    sp += 8;
  }
  binary(e, SLJIT_ADD, SP, SP, 0, I, sp);
  mov(e, M(TOP), OFF(pl_heap, free), SLJIT_R2, 0);
  if (forward) {
    mov(e, TOP, 0, SLJIT_R0, 0);
    return sljit_emit_jump(e->c, SLJIT_JUMP);
  }
#endif
  return NULL;
}

/* A single data row needs no batch or literal-head proof. Guard the dynamic
 * head and space before writing anything; arbitrary application heads and
 * larger rows retain the evaluator's arity/metadata path. Fields stay lazy.
 * As with batches, no GC or exit can occur between the first store and commit.
 */
static void emit_row(emitter* e, unsigned argc) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)argc;
  leave(e, e->pc, e->cached);
  e->cached = false;
#else
  unsigned count = argc + 1;
  unsigned cells = PL_APP_CELLS(argc);
  need(e, count);
  flush(e);
  e->cached = false;
  mov(e, SLJIT_R0, 0, M(SP), -(sljit_sw)count * 8);
  guard(e, SLJIT_SIG_LESS, SLJIT_R0, 0, I, 0); /* direct-nat head: need = 0 */
  mov(e, TOP, 0, M(T), OFF(pl_thread, heap));
  mov(e, SLJIT_R2, 0, M(TOP), OFF(pl_heap, free));
  mov(e, SLJIT_R1, 0, M(TOP), OFF(pl_heap, limit));
  binary(e, SLJIT_SUB, SLJIT_R1, SLJIT_R1, 0, SLJIT_R2, 0);
  guard(e, SLJIT_LESS, SLJIT_R1, 0, I, (sljit_sw)cells * 8);
  mov(e, M(SLJIT_R2), 0, I, (sljit_sw)pl_hdr_make(PL_K_APP, 0, 0, cells));
  for (unsigned k = 0; k < count; k++) {
    mov(e, SLJIT_R0, 0, M(SP), ((sljit_sw)k - count) * 8);
    mov(e, M(SLJIT_R2), ((sljit_sw)k + 1) * 8, SLJIT_R0, 0);
  }
  binary(e, SLJIT_AND, SLJIT_R0, SLJIT_R2, 0, I, (sljit_sw)PL_ADDR_MASK);
  binary(e, SLJIT_OR, SLJIT_R0, SLJIT_R0, 0, I, (sljit_sw)(PL_TAG_APP << 56));
  binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R2, 0, I, (sljit_sw)cells * 8);
  mov(e, M(TOP), OFF(pl_heap, free), SLJIT_R2, 0);
  binary(e, SLJIT_SUB, SP, SP, 0, I, (sljit_sw)argc * 8);
  mov(e, TOP, 0, SLJIT_R0, 0);
  e->cached = true;
#endif
}

/* Allocation fallback may inspect a pending thunk, but must never force it.
 * Like pl_resolve, stop at any non-IND; long/cyclic chains stay in C. R5/R6
 * are scratch and the caller keeps the original operands rooted on stack. */
static void resolve_for_allocation(emitter* e, int r) {
  mov(e, SLJIT_R6, 0, I, 8);
  struct sljit_label* chase = sljit_emit_label(e->c);
  binary(e, SLJIT_LSHR, SLJIT_R5, r, 0, I, 56);
  struct sljit_jump* value =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
  binary(e, SLJIT_AND, SLJIT_R5, r, 0, I, (sljit_sw)PL_ADDR_MASK);
  mov(e, SLJIT_R5, 0, M(SLJIT_R5), 0);
  binary(e, SLJIT_AND, SLJIT_R5, SLJIT_R5, 0, I, 0xff);
  struct sljit_jump* pending =
      sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_K_IND);
  guard(e, SLJIT_EQUAL, SLJIT_R6, 0, I, 0);
  binary(e, SLJIT_AND, SLJIT_R5, r, 0, I, (sljit_sw)PL_ADDR_MASK);
  mov(e, r, 0, M(SLJIT_R5), 8);
  binary(e, SLJIT_SUB, SLJIT_R6, SLJIT_R6, 0, I, 1);
  sljit_set_label(sljit_emit_jump(e->c, SLJIT_JUMP), chase);
  struct sljit_label* done = sljit_emit_label(e->c);
  sljit_set_label(value, done);
  sljit_set_label(pending, done);
}

/* One THKE, including the cold allocation arm of primitive speculation.
 * Prove that C would also allocate before committing anything. BODY's
 * successful strict-operand prefix is resolved in the new thunk exactly as
 * x_mk_thk would resolve it on stack; numeric speculation copies raw operands.
 * No calls, guards, GC or fuel changes occur after the first heap store. */
static void emit_thunk(emitter* e, const pl_op_t* o) {
#if defined(PL_GC_STRESS) || defined(PL_CACHE_STATS)
  (void)o;
  leave(e, e->pc, e->cached);
  e->cached = false;
#else
  unsigned argc = (unsigned)o[1];
  bool known = (o[2] & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
  bool spec = known && o[4] != PL_SPEC_NONE;
  bool body = spec && o[4] == PL_SPEC_BODY;
  const int args[] = {SLJIT_R0, SLJIT_R1};
  unsigned cells = PL_THKE_CELLS(argc + (known ? 1u : 0u));
  need(e, argc);
  flush(e);
  e->cached = false;
  if (spec) {
    assert(argc <= 2);
    /* C also probes these operands after a failed BODY readiness check.
     * Check bounded termination without changing the eventual captured values.
     */
    for (unsigned k = 0; k < argc; k++) {
      mov(e, args[k], 0, M(SP), ((sljit_sw)k - argc) * 8);
      resolve_for_allocation(e, args[k]);
    }
    if (body) {
      struct sljit_jump* misses[2];
      unsigned nmisses = 0;
      for (unsigned k = 0; k < argc; k++) {
        if (((pl_ops[o[3]].strict_mask >> k) & 1u) == 0) {
          mov(e, args[k], 0, M(SP), ((sljit_sw)k - argc) * 8);
          continue;
        }
        binary(e, SLJIT_LSHR, SLJIT_R5, args[k], 0, I, 56);
        struct sljit_jump* ready =
            sljit_emit_cmp(e->c, SLJIT_NOT_EQUAL, SLJIT_R5, 0, I, PL_TAG_DEFER);
        /* C only writes back the strict prefix preceding the first miss. */
        for (unsigned j = k; j < argc; j++)
          mov(e, args[j], 0, M(SP), ((sljit_sw)j - argc) * 8);
        misses[nmisses++] = sljit_emit_jump(e->c, SLJIT_JUMP);
        sljit_set_label(ready, sljit_emit_label(e->c));
      }
      leave(e, e->pc, false); /* C can still perform the field read. */
      struct sljit_label* allocate = sljit_emit_label(e->c);
      for (unsigned k = 0; k < nmisses; k++)
        sljit_set_label(misses[k], allocate);
    } else {
      struct sljit_jump* nonnat =
          sljit_emit_cmp(e->c, SLJIT_SIG_LESS, args[0], 0, I, 0);
      if (argc == 2)
        guard(e, SLJIT_SIG_GREATER_EQUAL, args[1], 0, I, 0);
      else
        leave(e, e->pc, false);
      sljit_set_label(nonnat, sljit_emit_label(e->c));
      /* Direct-nat failures (e.g. overflow) retain the C decision path. */
    }
  }
  mov(e, TOP, 0, M(T), OFF(pl_thread, heap));
  mov(e, SLJIT_R2, 0, M(TOP), OFF(pl_heap, free));
  mov(e, SLJIT_R5, 0, M(TOP), OFF(pl_heap, limit));
  binary(e, SLJIT_SUB, SLJIT_R5, SLJIT_R5, 0, SLJIT_R2, 0);
  guard(e, SLJIT_LESS, SLJIT_R5, 0, I, (sljit_sw)cells * 8);
  mov(e, M(SLJIT_R2), 0, I, (sljit_sw)pl_hdr_make(PL_K_THKE, 0, 0, cells));
  mov(e, M(SLJIT_R2), 8, I,
      (sljit_sw)(known ? PL_BAN_PRIM_KNOWN | (o[2] & PL_BAN_NOUPD)
                       : (uint64_t)(pl_bane)o[2]));
  if (known)
    mov(e, M(SLJIT_R2), 16, I, (sljit_sw)o[3]);
  for (unsigned k = 0; k < argc; k++) {
    if (!body)
      mov(e, SLJIT_R0, 0, M(SP), ((sljit_sw)k - argc) * 8);
    mov(e, M(SLJIT_R2), ((sljit_sw)k + (known ? 3 : 2)) * 8,
        body ? args[k] : SLJIT_R0, 0);
  }
  binary(e, SLJIT_AND, SLJIT_R0, SLJIT_R2, 0, I, (sljit_sw)PL_ADDR_MASK);
  binary(e, SLJIT_OR, SLJIT_R0, SLJIT_R0, 0, I, (sljit_sw)(PL_TAG_DEFER << 56));
  binary(e, SLJIT_ADD, SLJIT_R2, SLJIT_R2, 0, I, (sljit_sw)cells * 8);
  mov(e, M(TOP), OFF(pl_heap, free), SLJIT_R2, 0);
  binary(e, SLJIT_SUB, SP, SP, 0, I, (sljit_sw)(argc - 1) * 8);
  mov(e, TOP, 0, SLJIT_R0, 0);
  e->cached = true;
#endif
}

static void emit_law_call(emitter* e, const pl_op_t* o) {
  bool tail = o[0] == OP_TAILCALL;
  unsigned count = (unsigned)o[1] + (tail ? 0u : 1u);
  need(e, count);
  guard(e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
  flush(e);
  e->cached = false;
  binary(e, SLJIT_SUB, SLJIT_R0, SP, 0, VS, 0);
  binary(e, SLJIT_LSHR, SLJIT_R0, SLJIT_R0, 0, I, 3);
  mov(e, M(T), OFF(pl_thread, vsp), SLJIT_R0, 0);
  mov(e, SLJIT_R0, 0, T, 0);
  mov(e, SLJIT_R1, 0, F, 0);
  mov(e, SLJIT_R2, 0, I, count);
  mov(e, SLJIT_R3, 0, I, tail ? PL_JIT_RETURN : e->pc + pl_bytecode_width(o));
  (void)sljit_emit_icall(e->c, SLJIT_CALL, SLJIT_ARGS4(W, P, P, W, W), I,
                         SLJIT_FUNC_ADDR(enter_law));
  guard(e, SLJIT_EQUAL, SLJIT_R0, 0, I, 0);
  /* enter_law cannot grow either stack. A tail call reuses F and may
   * move its operands. A normal call pushes one frame and keeps SP.
   * Both start with an empty operand stack and charge one fuel step. */
  if (tail) {
    mov(e, SP, 0, M(T), OFF(pl_thread, vsp));
    binary(e, SLJIT_SHL, SP, SP, 0, I, 3);
    binary(e, SLJIT_ADD, SP, VS, 0, SP, 0);
  } else {
    binary(e, SLJIT_ADD, F, F, 0, I, sizeof(pl_frame));
  }
  mov(e, BASE, 0, SP, 0);
  binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
  (void)sljit_emit_ijump(e->c, SLJIT_JUMP, SLJIT_R0, 0);
}

/* Both pushes must fit and read existing slots before committing.
 * Reload moving literals from the decoded stream. */
static size_t emit_slot_math(emitter* e, const pl_code* code,
                             const bool* targets) {
  size_t pc = e->pc;
  const pl_op_t* o = code->ops + pc;
  if (pc + 8 > code->nops || o[1] >= UINT32_MAX ||
      (o[2] != OP_PUSH_LIT && o[2] != OP_PUSH_SLOT) ||
      (o[2] == OP_PUSH_SLOT && o[3] >= UINT32_MAX) ||
      (o[4] != OP_ADD && o[4] != OP_SUB && o[4] != OP_CMP) || targets[pc + 2] ||
      targets[pc + 4])
    return 0;

  /* A forward three-way branch needs only the comparison flags. Keep
   * backward arms on the general path for their individual fuel steps. */
  if (o[4] == OP_CMP &&
      (pc + 13 > code->nops || o[8] != OP_BR || o[9] != 3 || targets[pc + 8] ||
       o[10] <= pc + 8 || o[11] <= pc + 8 || o[12] <= pc + 8))
    return 0;

  flush(e);
  e->cached = false;
  guard(e, SLJIT_LESS_EQUAL, FUEL, 0, I, 3);
  unsigned last = (unsigned)o[1];
  if (o[2] == OP_PUSH_SLOT && o[3] > last)
    last = (unsigned)o[3];
  need(e, last + 1);
  room(e, 2);

  mov(e, SLJIT_R0, 0, M(BASE), (sljit_sw)o[1] * 8);
  if (o[2] == OP_PUSH_SLOT) {
    mov(e, SLJIT_R1, 0, M(BASE), (sljit_sw)o[3] * 8);
  } else {
    load_literal(e, SLJIT_R1, o + 3);
  }
  binary(e, SLJIT_OR, SLJIT_R2, SLJIT_R0, 0, SLJIT_R1, 0);
  guard(e, SLJIT_SIG_LESS, SLJIT_R2, 0, I, 0);
  if (o[4] == OP_CMP) {
    binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, 3);
    if (o[10] != o[11]) {
      e->edges[e->nedges++] = (edge_patch){
          sljit_emit_cmp(e->c, SLJIT_LESS, SLJIT_R0, 0, SLJIT_R1, 0),
          (uint32_t)o[10]};
    }
    e->edges[e->nedges++] = (edge_patch){
        sljit_emit_cmp(e->c, SLJIT_LESS_EQUAL, SLJIT_R0, 0, SLJIT_R1, 0),
        (uint32_t)o[11]};
    edge(e, (uint32_t)o[12]);
    return 13;
  }
  if (o[4] == OP_ADD) {
    binary(e, SLJIT_ADD, TOP, SLJIT_R0, 0, SLJIT_R1, 0);
    guard(e, SLJIT_SIG_LESS, TOP, 0, I, 0);
  } else {
    binary(e, SLJIT_SUB | SLJIT_SET_LESS, TOP, SLJIT_R0, 0, SLJIT_R1, 0);
    (void)sljit_emit_select(e->c, SLJIT_LESS, TOP, I, 0, TOP);
  }
  binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, 3);
  binary(e, SLJIT_ADD, SP, SP, 0, I, 8);
  e->cached = true;
  return 8;
}

/* A local tail transfer establishes an exact operand depth. On a backedge
 * look for a comparison whose forward arm builds the next arguments using
 * only small-nat arithmetic. R0..R(n-1) retain the last committed arguments,
 * and the remaining scratch registers simulate the operand stack. */
static bool loop_input(const pl_op_t* o, unsigned n) {
  return (o[0] == OP_PUSH_SLOT && o[1] < n) ||
         (o[0] == OP_PUSH_LIT && pl_is_nat63(o[1]));
}

static bool loop_body(const pl_op_t* body, const pl_op_t* tail, unsigned n,
                      unsigned* room_needed, unsigned* cost) {
  unsigned depth = 0, peak = 2, fuel = 4; /* Cmp and backward TAILBLK */
  for (const pl_op_t* o = body; o < tail; o += pl_bytecode_width(o)) {
    if (loop_input(o, n)) {
      if (++depth > JIT_SCRATCH_REGS - n)
        return false;
      if (peak < depth)
        peak = depth;
    } else if ((o[0] == OP_ADD || o[0] == OP_SUB) && depth >= 2) {
      depth--;
      fuel += 3;
    } else {
      return false;
    }
  }
  *room_needed = peak;
  *cost = fuel;
  return depth == n;
}

/* Slot permutations must preserve all arguments until commit. */
typedef struct {
  int reg;
  sljit_sw imm;
} loop_value;

static loop_value loop_operand(const pl_op_t* o) {
  if (o[0] == OP_PUSH_SLOT)
    return (loop_value){SLJIT_R((int)o[1]), 0};
  return (loop_value){I, (sljit_sw)o[1]};
}

/* Resumes and branches into the body bypass this loop. */
static bool emit_nat_loop(emitter* e, const pl_code* code,
                          const pl_op_t* tail) {
  unsigned n = (unsigned)tail[2];
  const pl_op_t* head = code->ops + tail[1];
  if (!n || n > JIT_SCRATCH_REGS / 2 || tail - head < 13 ||
      !loop_input(head, n) || !loop_input(head + 2, n) || head[4] != OP_CMP ||
      head[8] != OP_BR || head[9] != 3)
    return false;

  const pl_op_t* body = NULL;
  unsigned peak = 0, cost = 0, arms = 0;
  for (unsigned k = 0; k < 3; k++) {
    const pl_op_t* arm = code->ops + head[10 + k];
    if (!body && arm >= head + 13 && arm < tail &&
        loop_body(arm, tail, n, &peak, &cost))
      body = arm;
    if (body == arm)
      arms |= 1u << k;
  }
  if (!body || arms == 7)
    return false;

  e->pc = (uint32_t)tail[1];
  room(e, peak);
  for (unsigned k = 0; k < n; k++) {
    mov(e, SLJIT_R((int)k), 0, M(BASE), (sljit_sw)k * 8);
    guard(e, SLJIT_SIG_LESS, SLJIT_R((int)k), 0, I, 0);
  }
  /* On any exit, replay the uncommitted iteration at the normal header.
   * This preserves precise yields, overflow promotion and all branch arms. */
  struct sljit_jump* start = sljit_emit_jump(e->c, SLJIT_JUMP);
  struct sljit_label* spill = sljit_emit_label(e->c);
  for (unsigned k = 0; k < n; k++)
    mov(e, M(BASE), (sljit_sw)k * 8, SLJIT_R((int)k), 0);
  edge(e, (uint32_t)tail[1]);

  struct sljit_label* loop = sljit_emit_label(e->c);
  sljit_set_label(start, loop);
  sljit_set_label(sljit_emit_cmp(e->c, SLJIT_LESS_EQUAL, FUEL, 0, I, cost),
                  spill);
  /* Mask bits correspond to less, equal and greater, in branch order. */
  static const int stop[] = {0,
                             SLJIT_GREATER_EQUAL,
                             SLJIT_NOT_EQUAL,
                             SLJIT_GREATER,
                             SLJIT_LESS_EQUAL,
                             SLJIT_EQUAL,
                             SLJIT_LESS};
  loop_value x = loop_operand(head), y = loop_operand(head + 2);
  sljit_set_label(sljit_emit_cmp(e->c, stop[arms], x.reg, x.imm, y.reg, y.imm),
                  spill);

  /* On a strict comparison arm the larger operand is nonzero. Only
   * original slot registers can match this proof, never temporaries. */
  int positive = arms == 4 ? x.reg : arms == 1 ? y.reg : I;
  loop_value stack[JIT_SCRATCH_REGS];
  unsigned depth = 0;
  for (const pl_op_t* o = body; o < tail; o += pl_bytecode_width(o)) {
    if (o[0] == OP_PUSH_SLOT || o[0] == OP_PUSH_LIT) {
      stack[depth++] = loop_operand(o);
      continue;
    }
    y = stack[--depth];
    x = stack[--depth];
    int dst = SLJIT_R((int)(n + depth));
    if (o[0] == OP_ADD) {
      binary(e, SLJIT_ADD | SLJIT_SET_OVERFLOW, dst, x.reg, x.imm, y.reg,
             y.imm);
      sljit_set_label(sljit_emit_jump(e->c, SLJIT_OVERFLOW), spill);
    } else if (positive != I && x.reg == positive && y.reg == I && y.imm == 1) {
      binary(e, SLJIT_SUB, dst, x.reg, 0, I, 1);
    } else {
      binary(e, SLJIT_SUB | SLJIT_SET_LESS, dst, x.reg, x.imm, y.reg, y.imm);
      (void)sljit_emit_select(e->c, SLJIT_LESS, dst, I, 0, dst);
    }
    stack[depth++] = (loop_value){dst, 0};
  }
  /* Materialize pending slot copies before overwriting any source. */
  for (unsigned k = 0; k < n; k++) {
    int tmp = SLJIT_R((int)(n + k));
    if (stack[k].reg != tmp)
      mov(e, tmp, 0, stack[k].reg, stack[k].imm);
  }
  for (unsigned k = 0; k < n; k++)
    mov(e, SLJIT_R((int)k), 0, SLJIT_R((int)(n + k)), 0);
  binary(e, SLJIT_SUB, FUEL, FUEL, 0, I, cost);
  sljit_set_label(sljit_emit_jump(e->c, SLJIT_JUMP), loop);
  return true;
}

static bool compile_code(pl_code* code) {
  size_t n = code->nops;
  struct sljit_label** labels = calloc(n, sizeof(*labels));
  bool* targets = calloc(n, sizeof(*targets));
  bool* cached = calloc(n, sizeof(*cached));
  sljit_uw* entries = calloc(n, sizeof(*entries));
  emitter e = {.c = sljit_create_compiler(NULL),
               .exits = calloc(n * 12, sizeof(exit_patch)),
               .edges = calloc(n * 2, sizeof(edge_patch))};
  bool ok = false;
  if (!labels || !targets || !cached || !entries || !e.c || !e.exits ||
      !e.edges)
    goto done;
  for (size_t pc = 0; pc < n; pc += pl_bytecode_width(code->ops + pc)) {
    const pl_op_t* o = code->ops + pc;
    if (o[0] == OP_JMP || o[0] == OP_CALL || o[0] == OP_TAILBLK)
      targets[o[1]] = true;
    if (o[0] == OP_BR)
      for (size_t k = 0; k < o[1]; k++)
        targets[o[2 + k]] = true;
  }
  (void)sljit_emit_enter(e.c, 0, SLJIT_ARGS3(W, P, P, W), JIT_SCRATCH_REGS, 6,
                         0);
  mov(&e, SLJIT_R2, 0, VS, 0); /* third argument is the entry address */
  mov(&e, VS, 0, M(T), OFF(pl_thread, vstack));
  mov(&e, SP, 0, M(T), OFF(pl_thread, vsp));
  binary(&e, SLJIT_SHL, SP, SP, 0, I, 3);
  binary(&e, SLJIT_ADD, SP, VS, 0, SP, 0);
  mov(&e, FUEL, 0, M(T), OFF(pl_thread, fuel));
  (void)sljit_emit_op1(e.c, SLJIT_MOV_U32, BASE, 0, M(F),
                       OFF(pl_frame, argbase));
  binary(&e, SLJIT_SHL, BASE, BASE, 0, I, 3);
  binary(&e, SLJIT_ADD, BASE, VS, 0, BASE, 0);
  (void)sljit_emit_ijump(e.c, SLJIT_JUMP, SLJIT_R2, 0);

  struct sljit_jump* batch_pair = NULL;
  for (size_t pc = 0, next_pc = 0; pc < n; pc = next_pc) {
    const pl_batch* b = pl_batch_at(code, (uint32_t)pc);
    next_pc = b ? b->end : pc + pl_bytecode_width(code->ops + pc);
    const pl_op_t* o = code->ops + pc;
    e.pc = (uint32_t)pc;
    if (targets[pc]) {
      flush(&e);
      e.cached = false;
    }
    cached[pc] = e.cached;
    labels[pc] = sljit_emit_label(e.c);
    if (b) {
      batch_pair = emit_batch(&e, code, b);
      continue;
    }
    if (o[0] == OP_PUSH_SLOT) {
      size_t width = emit_slot_math(&e, code, targets);
      if (width) {
        next_pc = pc + width;
        continue;
      }
    }
    if (!supported(o)) {
      leave(&e, (uint32_t)pc, e.cached);
      e.cached = false;
      continue;
    }
    const pl_opdesc* d;
    jit_prim prim = primitive(o, &d);
    /* Retain the compact top-cache path for direct-nat arithmetic; its
     * pointer cases join the general primitive emitter below. */
    if (prim != JP_NONE && o[0] != OP_ADD && o[0] != OP_SUB && o[0] != OP_CMP) {
      if (single_thunk(o)) {
        flush(&e);
        e.cached = false;
        e.allocate_thunk = true;
      }
      emit_primitive(&e, o, prim, d);
      e.allocate_thunk = false;
      continue;
    }
    switch (o[0]) {
    case OP_CALL_FAST:
    case OP_TAILCALL:
      emit_law_call(&e, o);
      break;
    case OP_PUSH_LIT:
      room(&e, 1);
      load_literal(&e, SLJIT_R0, o + 1);
      push(&e);
      break;
    case OP_PUSH_SLOT:
      room(&e, 1);
      binary(&e, SLJIT_ADD, SLJIT_R1, BASE, 0, I, (sljit_sw)o[1] * 8);
      guard(&e, SLJIT_GREATER_EQUAL, SLJIT_R1, 0, SP, 0);
      flush(&e); /* slot can alias a dirty cached top */
      mov(&e, SLJIT_R0, 0, M(SLJIT_R1), 0);
      push(&e);
      break;
    case OP_PUSH_VAR: {
      room(&e, 1);
      (void)sljit_emit_op1(e.c, SLJIT_MOV_U32, SLJIT_R1, 0, M(F),
                           OFF(pl_frame, argc));
      struct sljit_jump* heap =
          sljit_emit_cmp(e.c, SLJIT_EQUAL, SLJIT_R1, 0, I, 0);
      guard(&e, SLJIT_LESS_EQUAL, SLJIT_R1, 0, I, (sljit_sw)o[1]);
      mov(&e, SLJIT_R0, 0, M(F), OFF(pl_frame, b));
      binary(&e, SLJIT_SHL, SLJIT_R0, SLJIT_R0, 0, I, 3);
      binary(&e, SLJIT_ADD, SLJIT_R0, VS, 0, SLJIT_R0, 0);
      flush(&e);
      mov(&e, SLJIT_R0, 0, M(SLJIT_R0), (sljit_sw)o[1] * 8);
      struct sljit_jump* loaded = sljit_emit_jump(e.c, SLJIT_JUMP);
      sljit_set_label(heap, sljit_emit_label(e.c));
      mov(&e, SLJIT_R0, 0, M(F), OFF(pl_frame, a));
      binary(&e, SLJIT_AND, SLJIT_R0, SLJIT_R0, 0, I, (sljit_sw)PL_ADDR_MASK);
      mov(&e, SLJIT_R1, 0, M(SLJIT_R0), 0);
      binary(&e, SLJIT_LSHR, SLJIT_R1, SLJIT_R1, 0, I, 32);
      guard(&e, SLJIT_LESS_EQUAL, SLJIT_R1, 0, I, (sljit_sw)o[1] + 1);
      mov(&e, SLJIT_R0, 0, M(SLJIT_R0), ((sljit_sw)o[1] + 1) * 8);
      sljit_set_label(loaded, sljit_emit_label(e.c));
      push(&e);
      break;
    }
    case OP_ADD:
    case OP_SUB:
    case OP_CMP: {
      need(&e, 2);
      top(&e);
      mov(&e, SLJIT_R1, 0, M(SP), -16);
      /* Batch fallthrough already has both operands. Branch and resume
       * entries still check depth and reload from the materialized stack. */
      if (batch_pair) {
        sljit_set_label(batch_pair, sljit_emit_label(e.c));
        batch_pair = NULL;
      }
      guard(&e, SLJIT_LESS_EQUAL, FUEL, 0, I, 3);
      struct sljit_jump* left =
          sljit_emit_cmp(e.c, SLJIT_SIG_LESS, SLJIT_R1, 0, I, 0);
      struct sljit_jump* right =
          sljit_emit_cmp(e.c, SLJIT_SIG_LESS, TOP, 0, I, 0);
      if (o[0] == OP_ADD) {
        binary(&e, SLJIT_ADD, SLJIT_R2, SLJIT_R1, 0, TOP, 0);
        guard(&e, SLJIT_SIG_LESS, SLJIT_R2, 0, I, 0);
      } else if (o[0] == OP_SUB) {
        binary(&e, SLJIT_SUB | SLJIT_SET_LESS, SLJIT_R2, SLJIT_R1, 0, TOP, 0);
        (void)sljit_emit_select(e.c, SLJIT_LESS, SLJIT_R2, I, 0, SLJIT_R2);
      } else {
        mov(&e, SLJIT_R2, 0, I, 0);
        struct sljit_jump* less =
            sljit_emit_cmp(e.c, SLJIT_LESS, SLJIT_R1, 0, TOP, 0);
        mov(&e, SLJIT_R2, 0, I, 1);
        struct sljit_jump* equal =
            sljit_emit_cmp(e.c, SLJIT_EQUAL, SLJIT_R1, 0, TOP, 0);
        mov(&e, SLJIT_R2, 0, I, 2);
        struct sljit_label* end = sljit_emit_label(e.c);
        sljit_set_label(less, end);
        sljit_set_label(equal, end);
      }
      mov(&e, TOP, 0, SLJIT_R2, 0);
      binary(&e, SLJIT_SUB, SP, SP, 0, I, 8);
      binary(&e, SLJIT_SUB, FUEL, FUEL, 0, I, 3);
      struct sljit_jump* done = sljit_emit_jump(e.c, SLJIT_JUMP);
      struct sljit_label* indirect = sljit_emit_label(e.c);
      sljit_set_label(left, indirect);
      sljit_set_label(right, indirect);
      emit_primitive(&e, o, prim, d);
      sljit_set_label(done, sljit_emit_label(e.c));
      break;
    }
    case OP_FORCE:
    case OP_FORCE_READY:
      emit_force(&e);
      break;
    case OP_MK_APP:
      emit_row(&e, (unsigned)o[1]);
      break;
    case OP_MK_THK:
      emit_thunk(&e, o);
      break;
    case OP_RET:
    case OP_RET_READY:
      if (o[0] == OP_RET) {
        emit_force(&e);
      } else {
        need(&e, 1);
        guard(&e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
        top(&e);
        binary(&e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
      }
      leave(&e, PL_JIT_RETURN, true);
      e.cached = false;
      break;
    case OP_BR: {
      need(&e, 1);
      top(&e);
      guard(&e, SLJIT_GREATER_EQUAL, TOP, 0, I, (sljit_sw)o[1]);
      /* Each arm retains its own backward-edge fuel step. */
      for (size_t k = 0; k < o[1]; k++) {
        struct sljit_jump* next =
            sljit_emit_cmp(e.c, SLJIT_NOT_EQUAL, TOP, 0, I, (sljit_sw)k);
        if (o[k + 2] <= pc) {
          guard(&e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
          binary(&e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
        }
        binary(&e, SLJIT_SUB, SP, SP, 0, I, 8);
        edge(&e, (uint32_t)o[k + 2]);
        sljit_set_label(next, sljit_emit_label(e.c));
      }
      /* Unreachable after range guard; keep malformed state in C. */
      leave(&e, (uint32_t)pc, true);
      e.cached = false;
      break;
    }
    case OP_TAILBLK:
      need(&e, (unsigned)o[2]);
      if (o[1] <= pc)
        guard(&e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
      /* Destination <= source: forward copies have memmove semantics.
       * The last argument may already be in TOP. */
      for (size_t k = 0; k < o[2]; k++) {
        if (e.cached && k + 1 == o[2]) {
          mov(&e, M(BASE), (sljit_sw)k * 8, TOP, 0);
        } else {
          mov(&e, SLJIT_R0, 0, M(SP), ((sljit_sw)k - (sljit_sw)o[2]) * 8);
          mov(&e, M(BASE), (sljit_sw)k * 8, SLJIT_R0, 0);
        }
      }
      binary(&e, SLJIT_ADD, SP, BASE, 0, I, (sljit_sw)o[2] * 8);
      e.cached = false;
      if (o[1] <= pc) {
        binary(&e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
        if (emit_nat_loop(&e, code, o))
          break;
      }
      edge(&e, (uint32_t)o[1]);
      break;
    case OP_JMP:
      if (o[1] <= pc) {
        guard(&e, SLJIT_LESS_EQUAL, FUEL, 0, I, 1);
        binary(&e, SLJIT_SUB, FUEL, FUEL, 0, I, 1);
      }
      flush(&e);
      edge(&e, (uint32_t)o[1]);
      e.cached = false;
      break;
    default: /* ENTRY and NOP */
      break;
    }
  }
  /* Out-of-line guard exits retain the top-cache state at that instruction. */
  for (size_t k = 0; k < e.nexits; k++) {
    struct sljit_label* slow = sljit_emit_label(e.c);
    sljit_set_label(e.exits[k].jump, slow);
    if (e.exits[k].allocate_thunk) {
      uint32_t pc = e.exits[k].pc;
      assert(!e.exits[k].cached && !e.exits[k].restore_fuel);
      while (k + 1 < e.nexits && e.exits[k + 1].allocate_thunk &&
             e.exits[k + 1].pc == pc)
        sljit_set_label(e.exits[++k].jump, slow);
      e.pc = pc;
      e.cached = e.restore_fuel = e.allocate_thunk = false;
      emit_thunk(&e, code->ops + pc);
      /* A jump target may expect an uncached top. Materialize it without
       * invalidating TOP, so either successor cache convention is satisfied. */
      flush(&e);
      sljit_set_label(sljit_emit_jump(e.c, SLJIT_JUMP),
                      labels[pc + pl_bytecode_width(code->ops + pc)]);
      continue;
    }
    if (e.exits[k].restore_fuel)
      mov(&e, FUEL, 0, TOP, 0);
    leave(&e, e.exits[k].pc, e.exits[k].cached);
  }
  for (size_t k = 0; k < e.nedges; k++)
    sljit_set_label(e.edges[k].jump, labels[e.edges[k].target]);
  /* A VM resume can enter inside a linear region. Restore its expected
   * register cache from the materialized VM stack before joining the body. */
  for (size_t pc = 0; pc < n; pc += pl_bytecode_width(code->ops + pc)) {
    if (code->jit_ops[pc] != OP_JIT || !labels[pc])
      continue;
    struct sljit_label* body = labels[pc];
    labels[pc] = sljit_emit_label(e.c);
    if (cached[pc]) {
      struct sljit_jump* present =
          sljit_emit_cmp(e.c, SLJIT_GREATER, SP, 0, BASE, 0);
      leave(&e, (uint32_t)pc, false);
      sljit_set_label(present, sljit_emit_label(e.c));
      mov(&e, TOP, 0, M(SP), -8);
    }
    sljit_set_label(sljit_emit_jump(e.c, SLJIT_JUMP), body);
  }
  if (sljit_get_compiler_error(e.c) != SLJIT_SUCCESS)
    goto done;
  void* memory = sljit_generate_code(e.c, 0, NULL);
  if (memory == NULL)
    goto done;
  for (size_t pc = 0; pc < n; pc += pl_bytecode_width(code->ops + pc))
    if (code->jit_ops[pc] == OP_JIT && labels[pc])
      entries[pc] = sljit_get_label_addr(labels[pc]);
  code->jit->memory = memory;
  code->jit->entries = entries;
  entries = NULL;
  pl_jit_fn fn;
  static_assert(sizeof(fn) == sizeof(memory), "function pointer size");
  memcpy(&fn, &memory, sizeof(fn));
  atomic_fetch_add(&code_bytes, sljit_get_generated_code_size(e.c));
  atomic_store_explicit(&code->jit->fn, fn, memory_order_release);
  ok = true;
done:
  if (e.c)
    sljit_free_compiler(e.c);
  free(labels);
  free(targets);
  free(cached);
  free(entries);
  free(e.exits);
  free(e.edges);
  return ok;
}

uint32_t pl_jit_run(pl_thread* t, pl_frame* fr, uint32_t pc) {
  struct pl_jit* j = fr->code->jit;
  pl_jit_fn fn = atomic_load_explicit(&j->fn, memory_order_acquire);
  if (fn == NULL &&
      !atomic_load_explicit(&j->attempted, memory_order_acquire)) {
    if (atomic_fetch_add_explicit(&j->hits, 1, memory_order_relaxed) + 1 >=
            threshold &&
        pthread_mutex_trylock(&compile_mu) == 0) {
      if (!atomic_load_explicit(&j->attempted, memory_order_relaxed)) {
        uint64_t start = now_ns();
        bool ok = compile_code(fr->code);
        atomic_fetch_add(&compile_ns, now_ns() - start);
        atomic_fetch_add(ok ? &compiled : &failed, 1);
        atomic_store_explicit(&j->attempted, true, memory_order_release);
      }
      (void)pthread_mutex_unlock(&compile_mu);
      fn = atomic_load_explicit(&j->fn, memory_order_acquire);
    }
  }
  /* Interior PCs of fused arithmetic resume in the interpreter. */
  if (fn == NULL || j->entries[pc] == 0)
    return pc;
  if (statistics)
    atomic_fetch_add_explicit(&native_entries, 1, memory_order_relaxed);
  return (uint32_t)fn(t, fr, j->entries[pc]);
}

void pl_jit_free(pl_code* c) {
  if (c->jit != NULL) {
    if (c->jit->memory != NULL)
      sljit_free_code(c->jit->memory, NULL);
    free(c->jit->entries);
    free(c->jit);
    free(c->jit_ops);
    c->jit = NULL;
    c->jit_ops = NULL;
  }
}

bool pl_jit_compiled(const pl_code* c) {
  return c->jit != NULL &&
         atomic_load_explicit(&c->jit->fn, memory_order_acquire) != NULL;
}
#endif
