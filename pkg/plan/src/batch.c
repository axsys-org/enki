#include "batch.h"
#include "plan/build.h"
#include "internal.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { BATCH_STEPS = 64, BATCH_CELLS = 4096 };
#ifndef ENKI_WASM
static pthread_once_t config_once = PTHREAD_ONCE_INIT;
#else
static bool config_done;
#endif
static bool enabled;
static void configure(void) {
  const char* v = getenv("PL_BATCH");
  enabled = v == NULL || strcmp(v, "0") != 0;
}

size_t pl_bytecode_width(const pl_op_t* o) {
  switch (o[0]) {
  case OP_PUSH_VAR:
  case OP_PUSH_LIT:
  case OP_MK_APP:
  case OP_INTERP:
  case OP_PUSH_SLOT:
  case OP_JMP:
  case OP_ENTRY:
  case OP_CALL_SLOW:
    return 2;
  case OP_CALL:
  case OP_CALL_FAST:
  case OP_TAILBLK:
    return 3;
  case OP_CALL_KNOWN:
  case OP_CALL_READY:
  case OP_ADD:
  case OP_SUB:
  case OP_CMP:
    return 4;
  case OP_BR:
    return 2 + (size_t)o[1];
  case OP_MK_THK:
  case OP_TAILCALL:
  case OP_TAIL_READY:
  case OP_TAIL_ADD:
  case OP_TAIL_SUB:
  case OP_TAIL_CMP:
    return (o[2] & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN ? 5 : 3;
  default:
    return 1;
  }
}

static bool overlay(pl_code* c, size_t pc, pl_op_t entry) {
  if (!c->batch_ops) {
    c->batch_ops = malloc(c->nops * sizeof(*c->batch_ops));
    if (!c->batch_ops)
      return false;
    memcpy(c->batch_ops, c->ops, c->nops * sizeof(*c->ops));
  }
  c->batch_ops[pc] = entry;
  return true;
}

/* Preserve interior entries for branches and fallback. Only immediate
 * naturals can be copied into the overlay without a GC root. */
static void prepare_slot_ops(pl_code* c) {
  for (size_t pc = 0; pc + 6 <= c->nops; pc += pl_bytecode_width(c->ops + pc)) {
    const pl_op_t* o = c->ops + pc;
#ifndef PL_CACHE_STATS
    if (o[0] == OP_PUSH_LIT && pl_is_nat63(o[1]) && o[2] == OP_PUSH_SLOT &&
        o[4] == OP_MK_APP && o[5] == 1) {
      if (!overlay(c, pc, OP_LIT_SLOT_APP))
        return;
      continue;
    }
#endif
    if (o[0] != OP_PUSH_SLOT || pc + 8 > c->nops)
      continue;
    bool literal = o[2] == OP_PUSH_LIT && pl_is_nat63(o[3]);
    if (!literal && o[2] != OP_PUSH_SLOT)
      continue;
    pl_op_t entry;
    if (o[4] == OP_ADD || o[4] == OP_SUB) {
      bool tail =
          pc + 8 < c->nops && o[8] == OP_TAILBLK && (o[10] == 1 || o[10] == 2);
      if (o[4] == OP_ADD)
        entry = tail ? (literal ? OP_SLOT_ADD_LIT_TAIL : OP_SLOT_ADD_TAIL)
                     : (literal ? OP_SLOT_ADD_LIT : OP_SLOT_ADD);
      else
        entry = tail ? (literal ? OP_SLOT_SUB_LIT_TAIL : OP_SLOT_SUB_TAIL)
                     : (literal ? OP_SLOT_SUB_LIT : OP_SLOT_SUB);
    } else if (o[4] == OP_CMP && pc + 8 < c->nops && o[8] == OP_BR) {
      /* Branch width and targets have already been validated. */
      size_t branch = pc + 8;
      bool forward =
          o[9] == 3 && o[10] > branch && o[11] > branch && o[12] > branch;
      entry = literal && forward ? OP_SLOT_CMP_LIT_BR : OP_SLOT_CMP_BR;
    } else
      continue;
    if (!overlay(c, pc, entry))
      return;
  }
}

void pl_batch_prepare(pl_code* c, const uint8_t* targets) {
#ifndef ENKI_WASM
  (void)pthread_once(&config_once, configure);
#else
  if (!config_done) {
    configure();
    config_done = true;
  }
#endif
  if (c->nops > 8192)
    return;
  prepare_slot_ops(c);
  if (!enabled)
    return;
  for (size_t pc = 0; pc < c->nops;) {
    pl_batch b = {.start = (uint32_t)pc};
    pl_batch_step steps[BATCH_STEPS];
    pl_val lits[BATCH_STEPS];
    bool literal[BATCH_STEPS] = {0};
    uint32_t depth = 0, allocations = 0;
    size_t end = pc;
    while (end < c->nops && b.nsteps < BATCH_STEPS &&
           (end == pc || (!targets[end] && end != c->strict_entry))) {
      const pl_op_t* o = c->ops + end;
      pl_batch_step s = {.op = (uint32_t)o[0]};
      uint32_t cells = 0;
      if (o[0] == OP_PUSH_LIT) {
        s.arg = (uint32_t)end + 1;
        literal[depth] = true;
        lits[depth++] = o[1];
      } else if (o[0] == OP_PUSH_VAR || o[0] == OP_PUSH_SLOT) {
        if (o[1] >= UINT32_MAX)
          break;
        s.arg = (uint32_t)o[1];
        if (o[0] == OP_PUSH_VAR) {
          if (b.vars <= s.arg)
            b.vars = s.arg + 1;
        } else if (s.arg >= depth && b.depth < s.arg + 1 - depth) {
          b.depth = s.arg + 1 - depth;
        }
        literal[depth++] = false;
      } else if (o[0] == OP_MK_APP) {
        if (o[1] >= depth || !literal[depth - (uint32_t)o[1] - 1])
          break;
        pl_val head = lits[depth - (uint32_t)o[1] - 1];
        if (!pl_is_whnf(head))
          break;
        uint64_t arity = pl_arity(head);
        uint64_t need = arity > o[1] ? arity - o[1] : 0;
        if (need >= (1u << 20))
          break;
        s.arg = (uint32_t)o[1];
        s.aux = (uint32_t)need;
        cells = PL_APP_CELLS(s.arg);
        depth -= s.arg;
        literal[depth - 1] = false;
      } else if (o[0] == OP_MK_THK) {
        /* Empty thunks must still raise in x_mk_thk. */
        if (o[1] == 0 || o[1] > depth)
          break;
        s.arg = (uint32_t)o[1];
        s.flags = o[2];
        bool known = (s.flags & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
        if (known)
          s.flags &= PL_BAN_MASK | PL_BAN_NOUPD;
        /* Preserve all eager field/numeric shortcuts in x_mk_thk. */
        if (known && o[4] != PL_SPEC_NONE)
          break;
        s.aux = known ? (uint32_t)o[3] : 0;
        cells = PL_THKE_CELLS(s.arg + (known ? 1u : 0u));
        depth = depth - s.arg + 1;
        literal[depth - 1] = false;
      } else {
        break;
      }
      if (cells > BATCH_CELLS - b.cells)
        break;
      allocations += cells != 0;
      b.cells += cells;
      if (depth > b.extra)
        b.extra = depth;
      /* Native lowering still needs the individual steps. */
      if (s.op == OP_MK_APP && s.arg == 1 && b.nsteps >= 2) {
        pl_batch_step* head = &steps[b.nsteps - 2];
        uint32_t arg = head[1].op;
        if (head->op == OP_PUSH_LIT &&
            (arg == OP_PUSH_LIT || arg == OP_PUSH_VAR || arg == OP_PUSH_SLOT)) {
          head->unary_app = true;
          head->app_header = pl_hdr_make(PL_K_APP, 0, s.aux, cells);
        }
      }
      steps[b.nsteps++] = s;
      end += pl_bytecode_width(o);
    }
    if (allocations >= 2) {
      b.end = (uint32_t)end;
      b.steps = malloc(b.nsteps * sizeof(*b.steps));
      if (!b.steps)
        return;
      pl_batch* batches = realloc(c->batches, (c->nbatches + 1) * sizeof(b));
      if (!batches) {
        free(b.steps);
        return;
      }
      c->batches = batches;
      if (!overlay(c, pc, OP_BUILD)) {
        free(b.steps);
        return;
      }
      /* Native lowering consumes the full plan. In the interpreter a
       * slot operation can take over the two trailing pushes. */
      b.slot_math = b.nsteps >= 2 && steps[b.nsteps - 2].op == OP_PUSH_SLOT &&
                    (steps[b.nsteps - 1].op == OP_PUSH_LIT ||
                     steps[b.nsteps - 1].op == OP_PUSH_SLOT) &&
                    c->batch_ops[end - 4] != OP_PUSH_SLOT;
      uint32_t count = b.nsteps - (b.slot_math ? 2u : 0u);
      uint32_t i = 0;
      while (i < count && steps[i].unary_app && steps[i + 1].op == OP_PUSH_SLOT)
        i += 3;
      if (i == count)
        b.slot_rows = (uint8_t)(count / 3);
      memcpy(b.steps, steps, b.nsteps * sizeof(*steps));
      c->batches[c->nbatches++] = b;
    }
    pc = end > pc ? end : pc + pl_bytecode_width(c->ops + pc);
  }
}

const pl_batch* pl_batch_at(const pl_code* c, uint32_t pc) {
  uint32_t lo = 0, hi = c->nbatches;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (c->batches[mid].start < pc)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < c->nbatches && c->batches[lo].start == pc ? c->batches + lo
                                                        : NULL;
}

bool pl_batch_reserve(pl_thread* t, pl_frame* fr, const pl_batch* b) {
  if (t->vsp < fr->argbase || t->vsp - fr->argbase < b->depth)
    return false;
  if (b->vars && b->vars > (fr->argc ? fr->argc : pl_env_n(pl_ptr(fr->a))))
    return false;
  while (t->vcap - t->vsp < b->extra)
    pl_vstack_grow(t);
  pl_gc_reserve(t, b->cells);
  return true;
}

uint32_t pl_batch_run(pl_thread* t, pl_frame* fr, uint32_t start) {
  const pl_code* c = fr->code;
  const pl_batch* b = c->nbatches == 1 ? c->batches : pl_batch_at(c, start);
  assert(b != NULL && b->start == start);
  if (!pl_batch_reserve(t, fr, b))
    return start;

  /* Reserve before taking stack or heap pointers. Moving literals must
   * come from canonical ops. No safepoints until the stack is committed. */
  PL_GC_FORBID(t);
  pl_cell* next = pl_bump(t, b->cells);
  pl_val* sp = t->vstack + t->vsp;
  pl_val* base = t->vstack + fr->argbase;
  if (b->slot_rows) {
    const pl_batch_step* s = b->steps;
    for (uint32_t i = 0; i < b->slot_rows; ++i, s += 3) {
      pl_val head = c->ops[s->arg];
      const pl_val* arg = base + s[1].arg;
      pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(1));
      next[0] = s->app_header;
      next[1] = head;
      next[2] = arg == sp ? head : *arg;
      *sp++ = pl_make(PL_TAG_APP, next);
      next += PL_APP_CELLS(1);
    }
    goto done;
  }
  const pl_val* vars = NULL;
  if (b->vars)
    vars = fr->argc ? t->vstack + (size_t)fr->b : pl_env_slots(pl_ptr(fr->a));

  const pl_batch_step* end = b->steps + b->nsteps - (b->slot_math ? 2 : 0);
  for (const pl_batch_step* s = b->steps; s < end; ++s) {
    uint32_t n = s->arg;
    if (s->unary_app) {
      const pl_batch_step* arg = s + 1;
      pl_val head = c->ops[n];
      *sp = head; /* A slot operand can read the head itself. */
      pl_cache_stat_alloc(t, PL_K_APP, PL_APP_CELLS(1));
      next[0] = s->app_header;
      next[1] = head;
      next[2] = arg->op == OP_PUSH_SLOT  ? base[arg->arg]
                : arg->op == OP_PUSH_LIT ? c->ops[arg->arg]
                                         : vars[arg->arg];
      *sp++ = pl_make(PL_TAG_APP, next);
      next += PL_APP_CELLS(1);
      s += 2;
      continue;
    }
    switch (s->op) {
    case OP_PUSH_LIT:
      *sp++ = c->ops[n];
      break;
    case OP_PUSH_VAR:
      *sp++ = vars[n];
      break;
    case OP_PUSH_SLOT:
      *sp++ = base[n];
      break;
    case OP_MK_APP: {
      uint32_t size = PL_APP_CELLS(n);
      pl_cache_stat_alloc(t, PL_K_APP, size);
      next[0] = pl_hdr_make(PL_K_APP, 0, s->aux, size);
      sp -= n + 1;
      /* The decoder requires a head and at least one argument. */
      next[1] = sp[0];
      next[2] = sp[1];
      for (uint32_t i = 2; i <= n; ++i)
        next[1 + i] = sp[i];
      *sp++ = pl_make(PL_TAG_APP, next);
      next += size;
      break;
    }
    case OP_MK_THK: {
      bool known = (s->flags & PL_BAN_MASK) == PL_BAN_PRIM_KNOWN;
      uint32_t size = PL_THKE_CELLS(n + known);
      pl_cache_stat_alloc(t, PL_K_THKE, size);
      next[0] = pl_hdr_make(PL_K_THKE, 0, 0, size);
      next[1] = known ? s->flags : (pl_bane)s->flags;
      if (known)
        next[2] = s->aux;
      sp -= n;
      pl_copy_vals(next + 2 + known, sp, n);
      *sp++ = pl_make(PL_TAG_DEFER, next);
      next += size;
      break;
    }
    default:
      pl_check(false, "unexpected construction step");
    }
  }
done:
  assert(next == t->heap->free);
  t->vsp = (size_t)(sp - t->vstack);
  PL_GC_ALLOW(t);
  return b->slot_math ? b->end - 4 : b->end;
}

void pl_batch_free(pl_code* c) {
  for (uint32_t i = 0; i < c->nbatches; i++)
    free(c->batches[i].steps);
  free(c->batches);
  free(c->batch_ops);
}
