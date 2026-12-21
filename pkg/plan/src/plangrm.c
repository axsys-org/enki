#include "plan/plangrm.h"
#include "plan/build.h"
#include "plangrm_ir.h"

#include <stdlib.h>
#include <string.h>

/* No PLAN allocation/evaluation during ingestion or emission. All temporary
 * nodes live in this arena; the final bytecode is rooted before reserving its
 * row. This also gives every native failure a single cleanup path. */
enum { PG_MAX_NEST = 512, PG_MAX_WORK = 1000000, PG_MAX_BYTES = 64 << 20 };
typedef struct pg_chunk {
  struct pg_chunk* next;
  size_t used, size;
  max_align_t data[];
} pg_chunk;

typedef struct {
  jmp_buf fail;
  pl_plangrm_status status;
  pg_chunk* chunks;
  size_t bytes, work;
  uint32_t depth, unique;
  pl_val* words;
  size_t nwords, capacity;
} pg_context;

[[noreturn]] static void pg_fail(pg_context* c, pl_plangrm_status status) {
  c->status = status;
  longjmp(c->fail, 1);
}

static void pg_step(pg_context* c, unsigned nest) {
  if (++c->work > PG_MAX_WORK || nest > PG_MAX_NEST)
    pg_fail(c, PL_PLANGRM_LIMIT);
}

static void* pg_new(pg_context* c, size_t n, size_t width) {
  if (n > PG_MAX_BYTES / width)
    pg_fail(c, PL_PLANGRM_LIMIT);
  size_t bytes = n * width;
  size_t align = _Alignof(max_align_t);
  bytes = (bytes + align - 1) / align * align;
  if (!bytes)
    return NULL;
  pg_chunk* ch = c->chunks;
  if (!ch || bytes > ch->size - ch->used) {
    size_t size = bytes > 4096 ? bytes : 4096;
    if (size + sizeof(*ch) > PG_MAX_BYTES - c->bytes)
      pg_fail(c, PL_PLANGRM_LIMIT);
    ch = calloc(1, sizeof(*ch) + size);
    if (!ch)
      pg_fail(c, PL_PLANGRM_OOM);
    ch->next = c->chunks;
    ch->size = size;
    c->chunks = ch;
    c->bytes += sizeof(*ch) + size;
  }
  void* p = (char*)ch->data + ch->used;
  ch->used += bytes;
  return p;
}

static void pg_free(pg_context* c) {
  while (c->chunks) {
    pg_chunk* next = c->chunks->next;
    free(c->chunks);
    c->chunks = next;
  }
  free(c->words);
  free(c);
}

static pl_val pg_value(pg_context* c, pl_val v) {
  if (pl_tag(v) == PL_TAG_HANDLE || pl_tag(v) >= PL_TAG_ENV)
    pg_fail(c, PL_PLANGRM_INVALID);
  return v;
}

static bool pg_nat(pl_val v) {
  return pl_is_nat63(v) || pl_tag(v) == PL_TAG_NAT;
}

static bool pg_shape(pg_context* c, pl_val v, pl_val head, uint32_t n) {
  pg_value(c, v);
  pl_cell* p = pl_as(PL_TAG_APP, v);
  return p && pl_app_n(p) == n && pl_app_head(p) == head;
}

static pl_val pg_constant(pg_context* c, pl_val v) {
  return pg_shape(c, v, 0, 1) ? pg_value(c, pl_app_args(pl_ptr(v))[0]) : v;
}

static bool pg_var(pg_context* c, pl_val v) {
  return pl_is_nat63(v) && v <= c->depth;
}

static pg_atom pg_atom_of(pg_context* c, pl_val v) {
  if (pg_var(c, v))
    return (pg_atom){.kind = PG_REF, .key = (uint32_t)v};
  return (pg_atom){.kind = PG_CNS, .val = pg_constant(c, v)};
}

static bool pg_prim(pg_context* c, pg_atom fn) {
  return fn.kind == PG_CNS && pl_tag(fn.val) == PL_TAG_PIN &&
         pg_nat(pg_value(c, pl_pin_body(pl_ptr(fn.val))));
}

static uint32_t pg_key(pg_context* c) {
  if (c->unique == UINT32_MAX)
    pg_fail(c, PL_PLANGRM_LIMIT);
  return ++c->unique;
}

static void pg_append(pg_proc* p, pg_stmt* s) {
  if (p->last)
    p->last->next = s;
  else
    p->first = s;
  p->last = s;
}

static void pg_return(pg_context* c, pg_proc* p, pg_atom atom) {
  pg_stmt* s = pg_new(c, 1, sizeof(*s));
  s->kind = PG_RET;
  s->ret = atom;
  pg_append(p, s);
}

/* Unwind only syntax calls (0 f x), not literal or quoted applications. */
static pl_val pg_unwind(pg_context* c, pl_val e, pl_val** args, size_t* n) {
  pl_val head = e;
  *n = 0;
  while (pg_shape(c, head, 0, 2)) {
    pg_step(c, 0);
    ++*n;
    head = pl_app_args(pl_ptr(head))[0];
  }
  *args = pg_new(c, *n, sizeof(**args));
  for (size_t i = *n; i; --i) {
    (*args)[i - 1] = pl_app_args(pl_ptr(e))[1];
    e = pl_app_args(pl_ptr(e))[0];
  }
  return head;
}

static pg_atom pg_ingest_expr(pg_context*, pg_proc*, pl_val, unsigned);

static pg_atoms pg_ingest_args(pg_context* c, pg_proc* p, const pl_val* args,
                               size_t n, unsigned nest) {
  pg_atoms out = {.n = n, .items = pg_new(c, n, sizeof(pg_atom))};
  for (size_t i = 0; i < n; ++i)
    out.items[i] = pg_ingest_expr(c, p, args[i], nest + 1);
  return out;
}

static pg_atom pg_ingest_expr(pg_context* c, pg_proc* p, pl_val e,
                              unsigned nest) {
  pg_step(c, nest);
  if (!pg_shape(c, e, 0, 2))
    return pg_atom_of(c, e);
  pl_val* args;
  size_t n;
  pg_atom fn = pg_atom_of(c, pg_unwind(c, e, &args, &n));
  bool prim = pg_prim(c, fn);
  pg_call call = {.kind = PG_SLOW, .fn = fn};
  if (prim && n == 1) {
    call.kind = PG_FAST;
    bool row = false;
    if (pg_shape(c, args[0], 0, 2)) {
      pl_val* elems;
      size_t count;
      pg_atom head = pg_atom_of(c, pg_unwind(c, args[0], &elems, &count));
      if (head.kind == PG_CNS && pl_arity(head.val) == 0) {
        pg_atoms atoms = pg_ingest_args(c, p, elems, count, nest);
        pg_stmt* s = pg_new(c, 1, sizeof(*s));
        s->kind = PG_LET;
        s->let = (pg_binding){
            .key = pg_key(c),
            .rhs = {.kind = PG_CLOSE, .close = {.fn = head, .args = atoms}}};
        pg_append(p, s);
        call.args = (pg_atoms){.n = 1, .items = pg_new(c, 1, sizeof(pg_atom))};
        call.args.items[0] = (pg_atom){.kind = PG_REF, .key = s->let.key};
        row = true;
      }
    }
    if (!row)
      call.args = pg_ingest_args(c, p, args, n, nest);
  } else {
    if (!prim && fn.kind == PG_CNS && pl_tag(fn.val) != PL_TAG_APP &&
        pl_arity(fn.val) == n)
      call.kind = PG_FAST;
    call.args = pg_ingest_args(c, p, args, n, nest);
  }
  pg_stmt* s = pg_new(c, 1, sizeof(*s));
  s->kind = PG_LET;
  s->let.key = pg_key(c);
  s->let.rhs.kind = PG_DELAY;
  pg_proc* body = pg_new(c, 1, sizeof(*body));
  s->let.rhs.delay = body;
  pg_stmt* invoke = pg_new(c, 1, sizeof(*invoke));
  invoke->kind = PG_CALL;
  invoke->call.key = pg_key(c);
  invoke->call.op = call;
  pg_append(body, invoke);
  pg_return(c, body, (pg_atom){.kind = PG_REF, .key = invoke->call.key});
  pg_append(p, s);
  return (pg_atom){.kind = PG_REF, .key = s->let.key};
}

static pg_proc* pg_ingest(pg_context* c, pl_val law) {
  pg_value(c, law);
  if (pl_tag(law) == PL_TAG_PIN)
    law = pg_value(c, pl_pin_body(pl_ptr(law)));
  if (pl_tag(law) != PL_TAG_LAW)
    pg_fail(c, PL_PLANGRM_INVALID);
  uint64_t arity = pl_law_arity(pl_ptr(law));
  if (arity >= PG_MAX_WORK)
    pg_fail(c, PL_PLANGRM_LIMIT);
  c->depth = (uint32_t)arity;
  pl_val body = pl_law_body(pl_ptr(law));
  pl_val rest = body;
  while (pg_shape(c, rest, 1, 2)) {
    pg_step(c, 0);
    ++c->depth;
    rest = pl_app_args(pl_ptr(rest))[1];
  }
  c->unique = c->depth;
  pg_proc* p = pg_new(c, 1, sizeof(*p));
  p->nargs = (size_t)arity + 1;
  p->args = pg_new(c, p->nargs, sizeof(*p->args));
  for (size_t i = 0; i < p->nargs; ++i)
    p->args[i] = (uint32_t)i;
  if (c->depth > arity) {
    pg_stmt* s = pg_new(c, 1, sizeof(*s));
    s->kind = PG_REC;
    s->rec.n = c->depth - (size_t)arity;
    s->rec.items = pg_new(c, s->rec.n, sizeof(pg_binding));
    for (size_t i = 0; i < s->rec.n; ++i) {
      pg_proc* delay = pg_new(c, 1, sizeof(*delay));
      pg_atom atom = pg_ingest_expr(c, delay, pl_app_args(pl_ptr(body))[0], 0);
      pg_return(c, delay, atom);
      s->rec.items[i] = (pg_binding){.key = (uint32_t)(arity + 1 + i),
                                     .rhs = {.kind = PG_DELAY, .delay = delay}};
      body = pl_app_args(pl_ptr(body))[1];
    }
    pg_append(p, s);
  }
  pg_atom result = pg_ingest_expr(c, p, rest, 0);
  pg_return(c, p, result);
  return p;
}

static void pg_word(pg_context* c, pl_val v) {
  pg_step(c, 0);
  if (c->nwords == c->capacity) {
    size_t cap = c->capacity ? c->capacity * 2 : 64;
    if (cap > PG_MAX_WORK)
      pg_fail(c, PL_PLANGRM_LIMIT);
    pl_val* words = realloc(c->words, cap * sizeof(*words));
    if (!words)
      pg_fail(c, PL_PLANGRM_OOM);
    c->words = words;
    c->capacity = cap;
  }
  c->words[c->nwords++] = v;
}

static void pg_push(pg_context* c, pg_atom a) {
  pg_word(c, a.kind == PG_REF ? OP_PUSH_VAR : OP_PUSH_LIT);
  pg_word(c, a.kind == PG_REF ? a.key : a.val);
}

static void pg_emit_atom(pg_context*, pg_alloc* const*, pg_atom, unsigned);

static void pg_emit_args(pg_context* c, pg_alloc* const* defs, pg_atoms args,
                         unsigned nest) {
  for (size_t i = 0; i < args.n; ++i)
    pg_emit_atom(c, defs, args.items[i], nest + 1);
}

static void pg_emit_atom(pg_context* c, pg_alloc* const* defs, pg_atom a,
                         unsigned nest) {
  pg_step(c, nest);
  if (a.kind == PG_CNS || a.key <= c->depth) {
    pg_push(c, a);
    return;
  }
  pg_alloc* al = defs[a.key];
  pl_check(al != NULL, "PlanGrm missing local definition");
  if (al->kind == PG_CLOSE) {
    pg_push(c, al->close.fn);
    pg_emit_args(c, defs, al->close.args, nest);
    pg_word(c, OP_MK_APP);
    pg_word(c, al->close.args.n);
    return;
  }
  pg_call call = al->delay->first->call.op;
  if (call.kind == PG_FAST && pg_prim(c, call.fn) && call.args.n == 1) {
    pg_atom arg = call.args.items[0];
    pg_alloc* row =
        arg.kind == PG_REF && arg.key > c->depth ? defs[arg.key] : NULL;
    if (row && row->kind == PG_CLOSE && pg_nat(row->close.fn.val)) {
      pg_emit_args(c, defs, row->close.args, nest);
      pg_word(c, OP_MK_THK);
      pg_word(c, row->close.args.n);
      pg_word(c, PL_BAN_PRIM_KNOWN);
      pg_word(c, call.fn.val);
      pg_word(c, row->close.fn.val);
      return;
    }
    pg_push(c, call.fn);
    pg_emit_atom(c, defs, arg, nest + 1);
    pg_word(c, OP_MK_THK);
    pg_word(c, 2);
    pg_word(c, PL_BAN_PRIM);
    return;
  }
  pg_emit_atom(c, defs, call.fn, nest + 1);
  pg_emit_args(c, defs, call.args, nest);
  pg_word(c, OP_MK_THK);
  pg_word(c, call.args.n + 1);
  pg_word(c, call.kind == PG_FAST ? PL_BAN_FAST : PL_BAN_SLOW);
}

pl_plangrm_status pl_plangrm_compile(pl_thread* t, pl_val law, pl_val* out) {
  pg_context* c = calloc(1, sizeof(*c));
  if (!c)
    return PL_PLANGRM_OOM;
  if (setjmp(c->fail)) {
    pl_plangrm_status status = c->status;
    pg_free(c);
    return status;
  }
  pg_proc* p = pg_ingest(c, law);
  pg_alloc** defs = pg_new(c, (size_t)c->unique + 1, sizeof(*defs));
  for (pg_stmt* s = p->first; s; s = s->next)
    if (s->kind == PG_LET)
      defs[s->let.key] = &s->let.rhs;
  pg_emit_atom(c, defs, p->last->ret, 0);
  pg_word(c, OP_RET);
  size_t base = t->vsp;
  uint32_t n = (uint32_t)c->nwords;
  for (size_t i = 0; i < n; ++i)
    pl_vpush(t, c->words[i]);
  pg_free(c);
  pl_gc_reserve(t, PL_APP_CELLS(n));
  pl_val row = pl_mk_app_from(t, 0, n, &t->vstack[base]);
  t->vsp = base;
  *out = row;
  return PL_PLANGRM_OK;
}
