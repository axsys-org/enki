/* Native support for the generated P6 passes. This is not a PLAN evaluator:
 * functions are ordinary compiled C callbacks, records/rows are native objects,
 * and PLAN laws are opaque read-only inputs. No pl_apply/pl_run/Install calls.
 * Lazy local bindings preserve the reference optimizer's demand and sharing. */
#include "plan/plangrm.h"
#include "plan/build.h"
#include "plan/nat.h"
#include "plan/store.h"
#include "plangrm_version.h"

#include <stdlib.h>
#include <string.h>

#include "plangrm_passes.inc"

const uint8_t* pl_plangrm_p6_identity(void) {
  static const uint8_t identity[32] = PLANGRM_P6_IDENTITY;
  return identity;
}

typedef uint64_t nv;
typedef struct nc nc;
typedef struct ne ne;
typedef nv (*n_eval)(nc*, ne*);
typedef nv (*n_call)(nc*, ne*, const nv*);
#define NI(x)       (((nv)(uint64_t)(x) << 1) | 1u)
#define N_IMM(x)    (((x) & 1u) != 0)
#define N_PTR(T, v) ((T*)(uintptr_t)(v))
#define N_BOX(p)    ((nv)(uintptr_t)(p))

enum { N_THUNK, N_FUNCTION, N_ROW, N_NODE, N_PLAN };
typedef struct {
  unsigned kind, state;
} nh;
typedef struct {
  nh h;
  n_eval eval;
  ne* env;
  nv result;
} nt;
struct ne {
  ne* parent;
  nv slots[];
};
typedef struct {
  nh h;
  n_call call;
  ne* env;
  unsigned arity, bound, builtin, tag;
  nv args[];
} nf;
typedef struct {
  nh h;
  size_t n;
  unsigned tag;
  nv head;
  nv args[];
} nr;
typedef struct {
  nh h;
  pl_val val;
  bool owned;
} np;
typedef struct nm {
  struct nm* next;
  nv fn, arg, result;
} nm;
typedef struct na {
  struct na* next;
  size_t used, cap;
  max_align_t data[];
} na;
typedef struct pending {
  struct pending* prev;
  nt* thunk;
} pending;
struct nc {
  na* arena;
  size_t bytes, work;
  unsigned nesting, walking;
  jmp_buf* trap;
  pl_plangrm_status status;
  pending* forcing;
  nm* memo;
  nv pin66;
  nv globals[NGLOBALS];
  nv builtins[128], pickers[16], constructors[32], constants[32];
};

[[noreturn]] static void n_fail(nc* c, pl_plangrm_status status) {
  c->status = status;
  longjmp(*c->trap, 1);
}

static void* n_alloc(nc* c, size_t bytes) {
  const size_t limit = (size_t)512 << 20;
  if (++c->work > 100000000 || bytes > limit)
    n_fail(c, PL_PLANGRM_LIMIT);
  size_t align = _Alignof(max_align_t);
  bytes = (bytes + align - 1) / align * align;
  na* a = c->arena;
  if (!a || bytes > a->cap - a->used) {
    size_t cap = bytes > 65536 ? bytes : 65536;
    if (cap + sizeof(*a) > limit - c->bytes)
      n_fail(c, PL_PLANGRM_LIMIT);
    a = calloc(1, sizeof(*a) + cap);
    if (!a)
      n_fail(c, PL_PLANGRM_OOM);
    a->cap = cap;
    a->next = c->arena;
    c->arena = a;
    c->bytes += sizeof(*a) + cap;
  }
  void* out = (char*)a->data + a->used;
  a->used += bytes;
  return out;
}

static void n_destroy(nc* c) {
  while (c->arena) {
    na* next = c->arena->next;
    free(c->arena);
    c->arena = next;
  }
  free(c);
}

static ne* n_env(nc* c, ne* parent, size_t n) {
  ne* e = n_alloc(c, sizeof(*e) + n * sizeof(nv));
  e->parent = parent;
  return e;
}

static nv n_var(ne* e, unsigned depth, unsigned slot) {
  while (depth--)
    e = e->parent;
  return e->slots[slot];
}

static nv n_delay(nc* c, n_eval eval, ne* env) {
  nt* t = n_alloc(c, sizeof(*t));
  t->h.kind = N_THUNK;
  t->eval = eval;
  t->env = env;
  return N_BOX(t);
}

#ifdef ENKI_WASM
/* Browser/Node V8 call stacks are smaller than native 8 MiB threads; cap
 * recursive forcing/walking early so deep laws fall back to interpreted
 * execution instead of trapping with RangeError. */
#define N_MAX_DEPTH 512u
#else
#define N_MAX_DEPTH 2048u
#endif

static nv n_force(nc* c, nv v) {
  if (++c->nesting > N_MAX_DEPTH)
    n_fail(c, PL_PLANGRM_LIMIT);
  pending* mark = c->forcing;
  while (!N_IMM(v) && N_PTR(nh, v)->kind == N_THUNK) {
    nt* t = N_PTR(nt, v);
    if (t->h.state == 2) {
      v = t->result;
      continue;
    }
    if (t->h.state == 1)
      n_fail(c, PL_PLANGRM_INVALID);
    pending* p = n_alloc(c, sizeof(*p));
    p->prev = c->forcing;
    p->thunk = t;
    c->forcing = p;
    t->h.state = 1;
    v = t->eval(c, t->env);
  }
  while (c->forcing != mark) {
    nt* t = c->forcing->thunk;
    t->result = v;
    t->h.state = 2;
    c->forcing = c->forcing->prev;
  }
  --c->nesting;
  return v;
}

static nv n_plan(nc* c, pl_val v) {
  if (pl_is_nat63(v))
    return NI(v);
  if (pl_tag(v) == PL_TAG_HANDLE || pl_tag(v) >= PL_TAG_ENV)
    n_fail(c, PL_PLANGRM_INVALID);
  np* p = n_alloc(c, sizeof(*p));
  p->h.kind = N_PLAN;
  p->val = v;
  if (pl_tag(v) == PL_TAG_PIN && pl_pin_body(pl_ptr(v)) == 66)
    c->pin66 = N_BOX(p);
  return N_BOX(p);
}

static nv n_string(nc* c, const char* text, size_t len) {
  uint64_t small = 0;
  if (len <= 8) {
    for (size_t i = 0; i < len; ++i)
      small |= (uint64_t)(uint8_t)text[i] << (i * 8);
    if (small <= PL_NAT63_MAX)
      return NI(small);
  }
  uint32_t limbs = (uint32_t)((len + 7) / 8);
  pl_cell* cells = n_alloc(c, PL_NAT_CELLS(limbs) * sizeof(pl_cell));
  cells[0] = pl_hdr_make(PL_K_NAT, 0, limbs, PL_NAT_CELLS(limbs));
  memcpy(cells + 1, text, len);
  nv out = n_plan(c, pl_make(PL_TAG_NAT, cells));
  N_PTR(np, out)->owned = true;
  return out;
}

static uint64_t n_uint(nc* c, nv v) {
  v = n_force(c, v);
  if (!N_IMM(v))
    n_fail(c, PL_PLANGRM_INVALID);
  return v >> 1;
}

static bool n_truth(nc* c, nv v) {
  return n_force(c, v) != NI(0);
}

static nv n_row_head(nc* c, nv head, size_t n, const nv* args, unsigned tag) {
  if (!n && !tag)
    return head;
  if (n > 1000000)
    n_fail(c, PL_PLANGRM_LIMIT);
  nr* r = n_alloc(c, sizeof(*r) + n * sizeof(nv));
  r->h.kind = tag ? N_NODE : N_ROW;
  r->tag = tag;
  r->head = head;
  r->n = n;
  memcpy(r->args, args, n * sizeof(nv));
  return N_BOX(r);
}

static nv n_row(nc* c, size_t n, const nv* args) {
  return n_row_head(c, NI(0), n, args, 0);
}

static nv n_node(nc* c, unsigned tag, size_t n, const nv* args) {
  return n_row_head(c, NI(tag), n, args, tag);
}

static nv n_constant(nc* c, unsigned tag) {
  if (!c->constants[tag])
    c->constants[tag] = n_node(c, tag, 1, (nv[]){NI(0)});
  return c->constants[tag];
}

static unsigned n_tag(nc* c, nv v) {
  v = n_force(c, v);
  if (N_IMM(v) || N_PTR(nh, v)->kind != N_NODE)
    n_fail(c, PL_PLANGRM_INVALID);
  return N_PTR(nr, v)->tag;
}

static size_t n_size(nc* c, nv v) {
  v = n_force(c, v);
  if (N_IMM(v))
    return 0;
  nh* h = N_PTR(nh, v);
  if (h->kind == N_ROW || h->kind == N_NODE)
    return N_PTR(nr, v)->n;
  if (h->kind == N_PLAN && pl_tag(N_PTR(np, v)->val) == PL_TAG_APP)
    return pl_app_n(pl_ptr(N_PTR(np, v)->val));
  return 0;
}

static nv n_head(nc* c, nv v) {
  v = n_force(c, v);
  if (N_IMM(v))
    return v;
  nh* h = N_PTR(nh, v);
  if (h->kind == N_ROW || h->kind == N_NODE)
    return N_PTR(nr, v)->head;
  if (h->kind == N_PLAN && pl_tag(N_PTR(np, v)->val) == PL_TAG_APP)
    return n_plan(c, pl_app_head(pl_ptr(N_PTR(np, v)->val)));
  return v;
}

static nv n_ix(nc* c, nv v, size_t i) {
  v = n_force(c, v);
  if (i >= n_size(c, v))
    return NI(0);
  if (N_PTR(nh, v)->kind == N_PLAN)
    return n_plan(c, pl_app_args(pl_ptr(N_PTR(np, v)->val))[i]);
  return N_PTR(nr, v)->args[i];
}

static nv n_pick_eval(nc* c, ne* e) {
  return n_ix(c, e->slots[0], (size_t)n_uint(c, e->slots[1]));
}

static nv n_pick(nc* c, nv value, size_t index) {
  ne* e = n_env(c, NULL, 2);
  e->slots[0] = value;
  e->slots[1] = NI(index);
  return n_delay(c, n_pick_eval, e);
}

static nv n_function(nc* c, n_call call, ne* env, unsigned arity) {
  nf* f = n_alloc(c, sizeof(*f));
  f->h.kind = N_FUNCTION;
  f->call = call;
  f->env = env;
  f->arity = arity;
  return N_BOX(f);
}

static nv n_builtin_call(nc*, unsigned, const nv*);
static nv n_builtin_dispatch(nc* c, ne* e, const nv* args) {
  return n_builtin_call(c, (unsigned)n_uint(c, e->slots[0]), args);
}

static nv n_builtin(nc* c, unsigned id, unsigned arity) {
  if (c->builtins[id])
    return c->builtins[id];
  ne* e = n_env(c, NULL, 1);
  e->slots[0] = NI(id);
  return c->builtins[id] = n_function(c, n_builtin_dispatch, e, arity);
}

static nv n_ctor_call(nc* c, ne* e, const nv* args) {
  return n_node(c, (unsigned)n_uint(c, e->slots[0]),
                (size_t)n_uint(c, e->slots[1]), args);
}

static nv n_ctor(nc* c, unsigned tag, unsigned arity) {
  if (c->constructors[tag])
    return c->constructors[tag];
  ne* e = n_env(c, NULL, 2);
  e->slots[0] = NI(tag);
  e->slots[1] = NI(arity);
  return c->constructors[tag] = n_function(c, n_ctor_call, e, arity);
}

static nv n_picker_call(nc* c, ne* e, const nv* args) {
  return n_ix(c, args[0], (size_t)n_uint(c, e->slots[0]));
}

static nv n_picker(nc* c, size_t index) {
  if (index < 16 && c->pickers[index])
    return c->pickers[index];
  ne* e = n_env(c, NULL, 1);
  e->slots[0] = NI(index);
  nv fn = n_function(c, n_picker_call, e, 1);
  if (index < 16)
    c->pickers[index] = fn;
  return fn;
}

static nv n_apply(nc* c, nv value, size_t n, const nv* args) {
  value = n_force(c, value);
  if (N_IMM(value) || N_PTR(nh, value)->kind != N_FUNCTION)
    n_fail(c, PL_PLANGRM_INVALID);
  nf* f = N_PTR(nf, value);
  size_t need = f->arity - f->bound;
  if (n < need) {
    nf* partial = n_alloc(c, sizeof(*f) + (f->bound + n) * sizeof(nv));
    *partial = *f;
    memcpy(partial->args, f->args, f->bound * sizeof(nv));
    memcpy(partial->args + f->bound, args, n * sizeof(nv));
    partial->bound += (unsigned)n;
    return N_BOX(partial);
  }
  nv small[16];
  nv* all = f->arity <= 16 ? small : n_alloc(c, f->arity * sizeof(nv));
  memcpy(all, f->args, f->bound * sizeof(nv));
  memcpy(all + f->bound, args, need * sizeof(nv));
  nv result = f->call(c, f->env, all);
  return n == need ? result : n_apply(c, result, n - need, args + need);
}

static nv n_call1(nc* c, nv f, nv a) {
  return n_apply(c, f, 1, &a);
}

static nv n_call2(nc* c, nv f, nv a, nv b) {
  return n_apply(c, f, 2, (nv[]){a, b});
}

static bool n_is_nat(nv v) {
  return N_IMM(v) || (N_PTR(nh, v)->kind == N_PLAN &&
                      pl_tag(N_PTR(np, v)->val) == PL_TAG_NAT);
}

static int n_compare(nc*, nv, nv);
static int n_compare_inner(nc* c, nv a, nv b) {
  a = n_force(c, a);
  b = n_force(c, b);
  if (a == b)
    return 0;
  if (n_is_nat(a) && n_is_nat(b)) {
    pl_val av = N_IMM(a) ? a >> 1 : N_PTR(np, a)->val;
    pl_val bv = N_IMM(b) ? b >> 1 : N_PTR(np, b)->val;
    return pl_nat_cmp(av, bv);
  }
  if (n_is_nat(a) || n_is_nat(b))
    return n_is_nat(a) ? -1 : 1;
  if (N_PTR(nh, a)->kind == N_PLAN && N_PTR(nh, b)->kind == N_PLAN) {
    pl_val av = N_PTR(np, a)->val, bv = N_PTR(np, b)->val;
    if (av == bv)
      return 0;
    if (pl_tag(av) != pl_tag(bv))
      return pl_tag(av) < pl_tag(bv) ? -1 : 1;
    if (pl_tag(av) == PL_TAG_PIN) {
      const uint8_t* ah = pl_pin_hash(av);
      const uint8_t* bh = pl_pin_hash(bv);
      if (ah && bh)
        return memcmp(ah, bh, 32);
      return n_compare(c, n_plan(c, pl_pin_body(pl_ptr(av))),
                       n_plan(c, pl_pin_body(pl_ptr(bv))));
    }
    if (pl_tag(av) == PL_TAG_LAW) {
      uint64_t aa = pl_law_arity(pl_ptr(av)), ba = pl_law_arity(pl_ptr(bv));
      if (aa != ba)
        return aa < ba ? -1 : 1;
      int d = n_compare(c, n_plan(c, pl_law_name(pl_ptr(av))),
                        n_plan(c, pl_law_name(pl_ptr(bv))));
      return d ? d
               : n_compare(c, n_plan(c, pl_law_body(pl_ptr(av))),
                           n_plan(c, pl_law_body(pl_ptr(bv))));
    }
  }
  if (N_PTR(nh, a)->kind == N_NODE || N_PTR(nh, b)->kind == N_NODE) {
    if (N_PTR(nh, a)->kind != N_PTR(nh, b)->kind)
      return N_PTR(nh, a)->kind < N_PTR(nh, b)->kind ? -1 : 1;
    if (N_PTR(nr, a)->tag != N_PTR(nr, b)->tag)
      return N_PTR(nr, a)->tag < N_PTR(nr, b)->tag ? -1 : 1;
  }
  size_t an = n_size(c, a), bn = n_size(c, b);
  if (!an || !bn)
    return a < b ? -1 : 1;
  int d = n_compare(c, n_head(c, a), n_head(c, b));
  if (d)
    return d;
  for (size_t i = 0; i < an && i < bn; ++i) {
    d = n_compare(c, n_ix(c, a, i), n_ix(c, b, i));
    if (d)
      return d;
  }
  return an < bn ? -1 : an != bn;
}

static int n_compare(nc* c, nv a, nv b) {
  if (++c->walking > N_MAX_DEPTH)
    n_fail(c, PL_PLANGRM_LIMIT);
  int out = n_compare_inner(c, a, b);
  --c->walking;
  return out;
}

static void n_deep(nc* c, nv v) {
  v = n_force(c, v);
  if (N_IMM(v) || N_PTR(nh, v)->kind == N_PLAN ||
      N_PTR(nh, v)->kind == N_FUNCTION)
    return;
  nr* r = N_PTR(nr, v);
  if (r->h.state == 2)
    return;
  if (++c->walking > N_MAX_DEPTH)
    n_fail(c, PL_PLANGRM_LIMIT);
  n_deep(c, r->head);
  for (size_t i = 0; i < r->n; ++i)
    n_deep(c, r->args[i]);
  r->h.state = 2;
  --c->walking;
}

static nv n_slice(nc* c, nv row, size_t from, size_t n) {
  size_t size = n_size(c, row);
  if (from > size)
    from = size;
  if (n > size - from)
    n = size - from;
  nv* items = n_alloc(c, (n + 1) * sizeof(nv));
  for (size_t i = 0; i < n; ++i)
    items[i] = n_ix(c, row, from + i);
  return n_row(c, n, items);
}

static nv n_weld(nc* c, nv a, nv b) {
  size_t an = n_size(c, a), bn = n_size(c, b);
  nv* items = n_alloc(c, (an + bn + 1) * sizeof(nv));
  for (size_t i = 0; i < an; ++i)
    items[i] = n_ix(c, a, i);
  for (size_t i = 0; i < bn; ++i)
    items[an + i] = n_ix(c, b, i);
  return n_row(c, an + bn, items);
}

static nv n_stream(nc* c, nv row) {
  nv out = NI(0);
  for (size_t n = n_size(c, row); n; --n)
    out = n_row(c, 2, (nv[]){n_ix(c, row, n - 1), out});
  return out;
}

static nv n_list_row(nc* c, nv list) {
  size_t n = 0;
  for (nv at = list; n_truth(c, at); at = n_ix(c, at, 1)) {
    if (++n > 1000000)
      n_fail(c, PL_PLANGRM_LIMIT);
  }
  nv* items = n_alloc(c, (n + 1) * sizeof(nv));
  for (size_t i = 0; i < n; ++i) {
    items[i] = n_ix(c, list, 0);
    list = n_ix(c, list, 1);
  }
  return n_row(c, n, items);
}

static nv n_try(nc* c, nv fn, nv arg) {
  jmp_buf trap;
  jmp_buf* previous = c->trap;
  pending* mark = c->forcing;
  unsigned nesting = c->nesting;
  unsigned walking = c->walking;
  c->trap = &trap;
  if (setjmp(trap)) {
    while (c->forcing != mark) {
      c->forcing->thunk->h.state = 0;
      c->forcing = c->forcing->prev;
    }
    c->nesting = nesting;
    c->walking = walking;
    c->trap = previous;
    if (c->status != PL_PLANGRM_INVALID)
      n_fail(c, c->status);
    return n_row_head(c, NI(1), 1, (nv[]){NI(0)}, 0);
  }
  nv result = n_call1(c, fn, arg);
  n_deep(c, result);
  c->trap = previous;
  return n_row(c, 1, &result);
}

static nv n_builtin_call(nc* c, unsigned id, const nv* a) {
  switch (id) {
  case NB_error:
    n_fail(c, PL_PLANGRM_INVALID);
  case NB_Try:
    return n_try(c, a[0], a[1]);
  case NB_Memo: {
    nv fn = n_force(c, a[0]), arg = n_force(c, a[1]);
    for (nm* m = c->memo; m; m = m->next)
      if (m->fn == fn && n_compare(c, m->arg, arg) == 0)
        return m->result;
    nv result = n_call1(c, fn, arg);
    n_deep(c, result);
    nm* m = n_alloc(c, sizeof(*m));
    *m = (nm){.next = c->memo, .fn = fn, .arg = arg, .result = result};
    c->memo = m;
    return result;
  }
  case NB_Eq:
  case NB_Equal:
    return NI(n_compare(c, a[0], a[1]) == 0);
  case NB_Ne:
    return NI(n_compare(c, a[0], a[1]) != 0);
  case NB_Lt:
    return NI(n_compare(c, a[0], a[1]) < 0);
  case NB_Le:
    return NI(n_compare(c, a[0], a[1]) <= 0);
  case NB_Gt:
    return NI(n_compare(c, a[0], a[1]) > 0);
  case NB_Ge:
    return NI(n_compare(c, a[0], a[1]) >= 0);
  case NB_max:
    return n_compare(c, a[0], a[1]) >= 0 ? a[0] : a[1];
  case NB_Cmp:
  case NB_cmp_total: {
    int cmp = n_compare(c, a[0], a[1]);
    return NI(cmp < 0 ? 0 : cmp == 0 ? 1 : 2);
  }
  case NB_Inc: {
    uint64_t x = n_uint(c, a[0]);
    if (x == PL_NAT63_MAX)
      n_fail(c, PL_PLANGRM_LIMIT);
    return NI(x + 1);
  }
  case NB_Dec: {
    uint64_t v = n_uint(c, a[0]);
    return NI(v ? v - 1 : 0);
  }
  case NB_Add: {
    uint64_t x = n_uint(c, a[0]), y = n_uint(c, a[1]);
    if (x > PL_NAT63_MAX - y)
      n_fail(c, PL_PLANGRM_LIMIT);
    return NI(x + y);
  }
  case NB_Mul: {
    uint64_t x = n_uint(c, a[0]), y = n_uint(c, a[1]);
    if (y && x > PL_NAT63_MAX / y)
      n_fail(c, PL_PLANGRM_LIMIT);
    return NI(x * y);
  }
  case NB_Sub: {
    uint64_t x = n_uint(c, a[0]), y = n_uint(c, a[1]);
    return NI(x > y ? x - y : 0);
  }
  case NB_Div:
  case NB_Mod: {
    uint64_t x = n_uint(c, a[0]), y = n_uint(c, a[1]);
    if (!y)
      n_fail(c, PL_PLANGRM_INVALID);
    return NI(id == NB_Div ? x / y : x % y);
  }
  case NB_Truth:
    return NI(n_truth(c, a[0]));
  case NB_Nil:
    return NI(!n_truth(c, a[0]));
  case NB_Sz:
    return NI(n_size(c, a[0]));
  case NB_Hd:
    return n_head(c, a[0]);
  case NB_Ix:
    return n_ix(c, a[1], (size_t)n_uint(c, a[0]));
  case NB_Last: {
    size_t n = n_size(c, a[0]);
    return n ? n_ix(c, a[0], n - 1) : NI(0);
  }
  case NB_Init: {
    size_t n = n_size(c, a[0]);
    if (!n)
      return a[0];
    nv* vals = n_alloc(c, n * sizeof(nv));
    for (size_t i = 0; i + 1 < n; ++i)
      vals[i] = n_ix(c, a[0], i);
    return n_row_head(c, n_head(c, a[0]), n - 1, vals, 0);
  }
  case NB_IsNat:
    return NI(n_is_nat(n_force(c, a[0])));
  case NB_IsApp:
    return NI(n_size(c, a[0]) != 0);
  case NB_IsPin:
  case NB_IsLaw: {
    nv v = n_force(c, a[0]);
    return NI(!N_IMM(v) && N_PTR(nh, v)->kind == N_PLAN &&
              pl_tag(N_PTR(np, v)->val) ==
                  (id == NB_IsPin ? PL_TAG_PIN : PL_TAG_LAW));
  }
  case NB_Unpin:
  case NB_Arity:
  case NB_Body: {
    nv v = n_force(c, a[0]);
    if (N_IMM(v) || N_PTR(nh, v)->kind != N_PLAN)
      return NI(0);
    pl_val p = N_PTR(np, v)->val;
    if (id == NB_Unpin)
      return pl_tag(p) == PL_TAG_PIN ? n_plan(c, pl_pin_body(pl_ptr(p))) : v;
    if (pl_tag(p) != PL_TAG_LAW)
      return NI(0);
    if (id == NB_Arity && pl_law_arity(pl_ptr(p)) > PL_NAT63_MAX)
      n_fail(c, PL_PLANGRM_LIMIT);
    return id == NB_Arity ? NI(pl_law_arity(pl_ptr(p)))
                          : n_plan(c, pl_law_body(pl_ptr(p)));
  }
  case NB_Pin:
    if (n_uint(c, a[0]) != 66)
      n_fail(c, PL_PLANGRM_INVALID);
    return c->pin66;
  case NB_fall:
    return n_truth(c, a[1]) ? n_ix(c, a[1], 0) : a[0];
  case NB_weld:
    return n_weld(c, a[0], a[1]);
  case NB_snoc:
    return n_weld(c, a[1], n_row(c, 1, a));
  case NB_cons:
    return n_weld(c, n_row(c, 1, a), a[1]);
  case NB_take:
    return n_slice(c, a[1], 0, (size_t)n_uint(c, a[0]));
  case NB_drop:
    return n_slice(c, a[1], (size_t)n_uint(c, a[0]), n_size(c, a[1]));
  case NB_rev: {
    size_t n = n_size(c, a[0]);
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    for (size_t i = 0; i < n; ++i)
      vals[i] = n_ix(c, a[0], n - 1 - i);
    return n_row(c, n, vals);
  }
  case NB_stream:
    return n_stream(c, a[0]);
  case NB_lcons:
    return n_row(c, 2, a);
  case NB_llen:
    return NI(n_size(c, n_list_row(c, a[0])));
  case NB_lhas: {
    for (nv at = a[1]; n_truth(c, at); at = n_ix(c, at, 1))
      if (n_compare(c, a[0], n_ix(c, at, 0)) == 0)
        return NI(1);
    return NI(0);
  }
  case NB_lweld:
    return n_stream(c, n_weld(c, n_list_row(c, a[0]), n_list_row(c, a[1])));
  case NB_lzip: {
    nv x = a[0], y = a[1], rev = NI(0);
    while (n_truth(c, x) && n_truth(c, y)) {
      nv pair = n_row(c, 2, (nv[]){n_ix(c, x, 0), n_ix(c, y, 0)});
      rev = n_row(c, 2, (nv[]){pair, rev});
      x = n_ix(c, x, 1);
      y = n_ix(c, y, 1);
    }
    nv out = NI(0);
    while (n_truth(c, rev)) {
      out = n_row(c, 2, (nv[]){n_ix(c, rev, 0), out});
      rev = n_ix(c, rev, 1);
    }
    return out;
  }
  case NB_RowJet: {
    size_t n = (size_t)n_uint(c, a[1]);
    if (n > 1000000)
      n_fail(c, PL_PLANGRM_LIMIT);
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    nv list = a[2];
    for (size_t i = 0; i < n; ++i) {
      vals[i] = n_ix(c, list, 0);
      list = n_ix(c, list, 1);
    }
    return n_row_head(c, a[0], n, vals, 0);
  }
  case NB_gen: {
    size_t n = (size_t)n_uint(c, a[0]);
    if (n > 1000000)
      n_fail(c, PL_PLANGRM_LIMIT);
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    for (size_t i = 0; i < n; ++i)
      vals[i] = n_call1(c, a[1], NI(i));
    return n_row(c, n, vals);
  }
  case NB_map:
  case NB_lmap:
  case NB_lcatmap:
  case NB_filter:
  case NB_lfilter:
  case NB_all:
  case NB_any:
  case NB_find_idx: {
    bool list = id == NB_lmap || id == NB_lcatmap || id == NB_lfilter;
    nv input = list ? n_list_row(c, a[1]) : a[1];
    size_t n = n_size(c, input), used = 0;
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    for (size_t i = 0; i < n; ++i) {
      nv v = n_ix(c, input, i), r = n_call1(c, a[0], v);
      if (id == NB_filter || id == NB_lfilter) {
        if (n_truth(c, r))
          vals[used++] = v;
      } else if (id == NB_all) {
        if (!n_truth(c, r))
          return NI(0);
      } else if (id == NB_any) {
        if (n_truth(c, r))
          return NI(1);
      } else if (id == NB_find_idx) {
        if (n_truth(c, r))
          return n_row(c, 1, (nv[]){NI(i)});
      } else
        vals[used++] = r;
    }
    if (id == NB_all)
      return NI(1);
    if (id == NB_any || id == NB_find_idx)
      return NI(0);
    nv out = n_row(c, used, vals);
    if (id == NB_lcatmap) {
      nv flat = NI(0);
      for (size_t i = 0; i < used; ++i)
        flat = n_weld(c, flat, n_list_row(c, vals[i]));
      return n_stream(c, flat);
    }
    return list ? n_stream(c, out) : out;
  }
  case NB_foldl:
  case NB_lfoldl:
  case NB_lfoldr: {
    nv row = id == NB_foldl ? a[2] : n_list_row(c, a[2]);
    size_t n = n_size(c, row);
    nv out = a[1];
    for (size_t i = 0; i < n; ++i) {
      if (id == NB_lfoldr)
        out = n_call2(c, a[0], n_ix(c, row, n - 1 - i), out);
      else
        out = n_force(c, n_call2(c, a[0], out, n_ix(c, row, i)));
    }
    return out;
  }
  case NB_cat: {
    nv out = NI(0);
    for (size_t i = 0; i < n_size(c, a[0]); ++i)
      out = n_weld(c, out, n_ix(c, a[0], i));
    return out;
  }
  case NB_sort: {
    size_t n = n_size(c, a[1]);
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    for (size_t i = 0; i < n; ++i) {
      nv v = n_ix(c, a[1], i);
      size_t j = i;
      while (j && n_uint(c, n_call2(c, a[0], vals[j - 1], v)) == 2) {
        vals[j] = vals[j - 1];
        --j;
      }
      vals[j] = v;
    }
    return n_row(c, n, vals);
  }
  case NB_uniq: {
    size_t n = n_size(c, a[0]), used = 0;
    nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
    for (size_t i = 0; i < n; ++i) {
      nv v = n_ix(c, a[0], i);
      if (!used || n_compare(c, vals[used - 1], v))
        vals[used++] = v;
    }
    return n_row(c, used, vals);
  }
  default:
    n_fail(c, PL_PLANGRM_INVALID);
  }
}

#define PLANGRM_PASS_BODIES
#include "plangrm_passes.inc"

/* Native set/tree operations avoid constructing intermediate closure graphs
 * in the hottest analysis walks. Preserve the reference weight-balanced tree
 * shape: bst-ltap traverses pre-order, so rotations can affect pass order. */
static size_t n_tree_size(nc* c, nv t) {
  return (size_t)n_uint(c, n_ix(c, t, 0));
}

static nv n_tree_node(nc* c, nv k, nv v, nv l, nv r) {
  return n_row(
      c, 5, (nv[]){NI(1 + n_tree_size(c, l) + n_tree_size(c, r)), k, v, l, r});
}

static nv n_balance(nc* c, nv k, nv v, nv l, nv r) {
  size_t ls = n_tree_size(c, l), rs = n_tree_size(c, r);
  if (ls + rs > 1 && rs >= 4 * ls) {
    nv rk = n_ix(c, r, 1), rv = n_ix(c, r, 2), rl = n_ix(c, r, 3),
       rr = n_ix(c, r, 4);
    if (n_tree_size(c, rl) < 2 * n_tree_size(c, rr))
      return n_tree_node(c, rk, rv, n_tree_node(c, k, v, l, rl), rr);
    return n_tree_node(c, n_ix(c, rl, 1), n_ix(c, rl, 2),
                       n_tree_node(c, k, v, l, n_ix(c, rl, 3)),
                       n_tree_node(c, rk, rv, n_ix(c, rl, 4), rr));
  }
  if (ls + rs > 1 && ls >= 4 * rs) {
    nv lk = n_ix(c, l, 1), lv = n_ix(c, l, 2), ll = n_ix(c, l, 3),
       lr = n_ix(c, l, 4);
    if (n_tree_size(c, lr) < 2 * n_tree_size(c, ll))
      return n_tree_node(c, lk, lv, ll, n_tree_node(c, k, v, lr, r));
    return n_tree_node(c, n_ix(c, lr, 1), n_ix(c, lr, 2),
                       n_tree_node(c, lk, lv, ll, n_ix(c, lr, 3)),
                       n_tree_node(c, k, v, n_ix(c, lr, 4), r));
  }
  return n_tree_node(c, k, v, l, r);
}

static nv n_tree_insert(nc* c, nv key, nv val, nv tree) {
  if (!n_truth(c, tree))
    return n_tree_node(c, key, val, NI(0), NI(0));
  nv k = n_ix(c, tree, 1), v = n_ix(c, tree, 2), l = n_ix(c, tree, 3),
     r = n_ix(c, tree, 4);
  int cmp = n_compare(c, key, k);
  if (!cmp)
    return n_tree_node(c, key, val, l, r);
  if (cmp < 0)
    return n_balance(c, k, v, n_tree_insert(c, key, val, l), r);
  return n_balance(c, k, v, l, n_tree_insert(c, key, val, r));
}

static bool n_tree_find(nc* c, nv key, nv tree, nv* value) {
  while (n_truth(c, tree)) {
    int cmp = n_compare(c, key, n_ix(c, tree, 1));
    if (!cmp) {
      *value = n_ix(c, tree, 2);
      return true;
    }
    tree = n_ix(c, tree, cmp < 0 ? 3 : 4);
  }
  return false;
}

static nv n_bst_insert(nc* c, ne* e, const nv* a) {
  (void)e;
  return n_tree_insert(c, a[0], a[1], a[2]);
}
static nv n_bst_search(nc* c, ne* e, const nv* a) {
  (void)e;
  nv val;
  return n_tree_find(c, a[0], a[1], &val) ? n_row(c, 1, &val) : NI(0);
}
static nv n_bst_has(nc* c, ne* e, const nv* a) {
  (void)e;
  nv val;
  return NI(n_tree_find(c, a[0], a[1], &val));
}
static nv n_bst_gut(nc* c, ne* e, const nv* a) {
  (void)e;
  nv val;
  return n_tree_find(c, a[0], a[2], &val) ? val : a[1];
}
static nv n_bst_ups(nc* c, ne* e, const nv* a) {
  (void)e;
  nv val;
  if (!n_tree_find(c, a[0], a[3], &val))
    val = a[1];
  return n_tree_insert(c, a[0], n_force(c, n_call1(c, a[2], val)), a[3]);
}
static nv n_member(nc* c, ne* e, const nv* a) {
  (void)e;
  size_t n = n_size(c, a[1]);
  for (size_t i = 0; i < n; ++i)
    if (!n_compare(c, a[0], n_ix(c, a[1], i)))
      return NI(1);
  return NI(0);
}
static nv n_intersect(nc* c, ne* e, const nv* a) {
  (void)e;
  size_t n = n_size(c, a[0]), used = 0;
  nv* vals = n_alloc(c, (n + 1) * sizeof(nv));
  for (size_t i = 0; i < n; ++i) {
    nv v = n_ix(c, a[0], i);
    if (n_truth(c, n_member(c, NULL, (nv[]){v, a[1]})))
      vals[used++] = v;
  }
  return n_row(c, used, vals);
}
static nv n_set_null(nc* c, ne* e, const nv* a) {
  (void)e;
  return NI(n_size(c, a[0]) == 0);
}

typedef struct {
  size_t n, cap;
  uint64_t* keys;
} nkeys;
static bool n_key_has(const nkeys* set, uint64_t key) {
  for (size_t i = 0; i < set->n; ++i)
    if (set->keys[i] == key)
      return true;
  return false;
}
static void n_key_add(nc* c, nkeys* set, uint64_t key) {
  if (n_key_has(set, key))
    return;
  if (set->n == set->cap) {
    size_t cap = set->cap ? set->cap * 2 : 16;
    uint64_t* next = n_alloc(c, cap * sizeof(*next));
    if (set->n)
      memcpy(next, set->keys, set->n * sizeof(*next));
    set->keys = next;
    set->cap = cap;
  }
  set->keys[set->n++] = key;
}
static int n_key_cmp(const void* a, const void* b) {
  uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
  return x < y ? -1 : x != y;
}
static nv n_key_row(nc* c, nkeys* set) {
  if (set->n)
    qsort(set->keys, set->n, sizeof(*set->keys), n_key_cmp);
  nv* vals = n_alloc(c, (set->n + 1) * sizeof(nv));
  for (size_t i = 0; i < set->n; ++i)
    vals[i] = NI(set->keys[i]);
  return n_row(c, set->n, vals);
}
static void n_fv_key(nc* c, nv key, const nkeys* bound, nkeys* free_keys) {
  uint64_t k = n_uint(c, key);
  if (!n_key_has(bound, k))
    n_key_add(c, free_keys, k);
}
static void n_fv_atom(nc* c, nv atom, const nkeys* bound, nkeys* free_keys) {
  if (n_tag(c, atom) == NT_REF)
    n_fv_key(c, n_ix(c, atom, 0), bound, free_keys);
}
static void n_fv_proc(nc* c, nv proc, const nkeys* bound, nkeys* free_keys) {
  nv keys = n_ix(c, proc, 1);
  for (size_t i = 0; i < n_size(c, keys); ++i)
    n_fv_key(c, n_ix(c, keys, i), bound, free_keys);
}
static void n_fv_alloc(nc* c, nv alloc, const nkeys* bound, nkeys* free_keys) {
  if (n_tag(c, alloc) == NT_DELAY) {
    n_fv_proc(c, n_ix(c, alloc, 0), bound, free_keys);
    return;
  }
  n_fv_atom(c, n_ix(c, alloc, 0), bound, free_keys);
  nv args = n_ix(c, alloc, 1);
  for (size_t i = 0; i < n_size(c, args); ++i)
    n_fv_atom(c, n_ix(c, args, i), bound, free_keys);
}
static nv n_free_vars(nc* c, ne* e, const nv* a) {
  (void)e;
  nkeys bound = {0}, free_keys = {0};
  for (size_t i = 0; i < n_size(c, a[0]); ++i)
    n_key_add(c, &bound, n_uint(c, n_ix(c, a[0], i)));
  for (size_t i = 0; i < n_size(c, a[1]); ++i) {
    nv s = n_ix(c, a[1], i);
    unsigned tag = n_tag(c, s);
    if (tag == NT_CALL || tag == NT_FORCE || tag == NT_PROC || tag == NT_LET)
      n_key_add(c, &bound, n_uint(c, n_ix(c, s, 0)));
    switch (tag) {
    case NT_RET:
      n_fv_atom(c, n_ix(c, s, 0), &bound, &free_keys);
      break;
    case NT_FORCE:
      n_fv_atom(c, n_ix(c, s, 1), &bound, &free_keys);
      break;
    case NT_PROC:
      n_fv_proc(c, n_ix(c, s, 1), &bound, &free_keys);
      break;
    case NT_LET:
      n_fv_alloc(c, n_ix(c, s, 1), &bound, &free_keys);
      break;
    case NT_REC: {
      nv binds = n_ix(c, s, 0);
      for (size_t j = 0; j < n_size(c, binds); ++j)
        n_key_add(c, &bound, n_uint(c, n_ix(c, n_ix(c, binds, j), 0)));
      for (size_t j = 0; j < n_size(c, binds); ++j)
        n_fv_alloc(c, n_ix(c, n_ix(c, binds, j), 1), &bound, &free_keys);
      break;
    }
    case NT_BR: {
      n_fv_atom(c, n_ix(c, s, 0), &bound, &free_keys);
      nv arms = n_ix(c, s, 1);
      for (size_t j = 0; j < n_size(c, arms); ++j)
        n_fv_proc(c, n_ix(c, n_ix(c, arms, j), 1), &bound, &free_keys);
      break;
    }
    case NT_CALL: {
      nv op = n_ix(c, s, 1), args = n_ix(c, s, 2);
      unsigned ot = n_tag(c, op);
      if (ot == NT_SLOW)
        n_fv_atom(c, n_ix(c, op, 0), &bound, &free_keys);
      if (ot == NT_LOCAL)
        n_fv_key(c, n_ix(c, op, 0), &bound, &free_keys);
      for (size_t j = 0; j < n_size(c, args); ++j)
        n_fv_atom(c, n_ix(c, args, j), &bound, &free_keys);
      break;
    }
    default:
      n_fail(c, PL_PLANGRM_INVALID);
    }
  }
  return n_key_row(c, &free_keys);
}
static nv n_mkproc(nc* c, ne* e, const nv* a) {
  (void)e;
  size_t n = n_size(c, a[0]);
  nv* keys = n_alloc(c, (n + 1) * sizeof(nv));
  for (size_t i = 0; i < n; ++i)
    keys[i] = n_ix(c, n_ix(c, a[0], i), 0);
  nv free_keys = n_free_vars(c, NULL, (nv[]){n_row(c, n, keys), a[1]});
  return n_node(c, NT_MK_PROC, 3, (nv[]){a[0], free_keys, a[1]});
}
static nv n_stmt_keys(nc* c, ne* e, const nv* a) {
  (void)e;
  unsigned tag = n_tag(c, a[0]);
  if (tag == NT_RET || tag == NT_BR)
    return NI(0);
  if (tag != NT_REC)
    return n_row(c, 1, (nv[]){n_ix(c, a[0], 0)});
  nv binds = n_ix(c, a[0], 0);
  size_t n = n_size(c, binds);
  nv* keys = n_alloc(c, (n + 1) * sizeof(nv));
  for (size_t i = 0; i < n; ++i)
    keys[i] = n_ix(c, n_ix(c, binds, i), 0);
  return n_row(c, n, keys);
}
static nv n_nat_set(nc* c, ne* e, const nv* a) {
  (void)e;
  nkeys keys = {0};
  for (size_t i = 0; i < n_size(c, a[0]); ++i)
    n_key_add(c, &keys, n_uint(c, n_ix(c, a[0], i)));
  return n_key_row(c, &keys);
}

typedef struct {
  size_t n, cap;
  nv* vals;
} nvec;
static void n_vec_push(nc* c, nvec* v, nv x) {
  if (v->n == v->cap) {
    size_t cap = v->cap ? v->cap * 2 : 16;
    nv* vals = n_alloc(c, cap * sizeof(nv));
    if (v->n)
      memcpy(vals, v->vals, v->n * sizeof(nv));
    v->vals = vals;
    v->cap = cap;
  }
  v->vals[v->n++] = x;
}
static bool n_overlap(nc* c, nv a, nv b) {
  for (size_t i = 0; i < n_size(c, a); ++i)
    for (size_t j = 0; j < n_size(c, b); ++j)
      if (!n_compare(c, n_ix(c, a, i), n_ix(c, b, j)))
        return true;
  return false;
}
static nv n_pure_moves(nc* c, ne* e, const nv* a) {
  (void)e;
  nv block = n_ix(c, a[0], 2);
  nvec children = {0}, pure = {0}, rec_free = {0}, moves = {0};
  nkeys used = {0}, empty = {0};
  for (size_t i = 0; i < n_size(c, block); ++i) {
    nv s = n_ix(c, block, i), x = n_ix(c, s, 0), y = n_ix(c, s, 1);
    unsigned tag = n_tag(c, s);
    if (tag == NT_PROC || tag == NT_LET || tag == NT_REC ||
        (tag == NT_CALL && n_tag(c, y) == NT_ADD)) {
      nv keys = n_stmt_keys(c, NULL, &s);
      if (n_size(c, keys))
        n_vec_push(c, &pure, n_row(c, 2, (nv[]){n_ix(c, keys, 0), s}));
    }
    switch (tag) {
    case NT_PROC:
      n_vec_push(c, &children, n_row(c, 2, (nv[]){x, y}));
      break;
    case NT_LET:
      if (n_tag(c, y) == NT_DELAY)
        n_vec_push(c, &children, n_row(c, 2, (nv[]){x, n_ix(c, y, 0)}));
      else
        n_fv_alloc(c, y, &empty, &used);
      break;
    case NT_CALL: {
      unsigned ot = n_tag(c, y);
      if (ot == NT_LOCAL)
        n_key_add(c, &used, n_uint(c, n_ix(c, y, 0)));
      if (ot == NT_SLOW)
        n_fv_atom(c, n_ix(c, y, 0), &empty, &used);
      nv args = n_ix(c, s, 2);
      for (size_t j = 0; j < n_size(c, args); ++j)
        n_fv_atom(c, n_ix(c, args, j), &empty, &used);
      break;
    }
    case NT_FORCE:
      n_fv_atom(c, y, &empty, &used);
      break;
    case NT_RET:
      n_fv_atom(c, x, &empty, &used);
      break;
    case NT_BR:
      n_fv_atom(c, x, &empty, &used);
      for (size_t j = 0; j < n_size(c, y); ++j)
        n_vec_push(c, &children, n_ix(c, y, j));
      break;
    case NT_REC: {
      nkeys own = {0};
      for (size_t j = 0; j < n_size(c, x); ++j)
        n_key_add(c, &own, n_uint(c, n_ix(c, n_ix(c, x, j), 0)));
      for (size_t j = 0; j < n_size(c, x); ++j) {
        nv alloc = n_ix(c, n_ix(c, x, j), 1);
        if (n_tag(c, alloc) == NT_DELAY)
          n_vec_push(c, &rec_free,
                     n_row(c, 2,
                           (nv[]){n_ix(c, n_ix(c, x, 0), 0),
                                  n_ix(c, n_ix(c, alloc, 0), 1)}));
        else
          n_fv_alloc(c, alloc, &own, &used);
      }
      break;
    }
    default:
      n_fail(c, PL_PLANGRM_INVALID);
    }
  }
  for (size_t i = 0; i < pure.n; ++i) {
    nv owner = n_ix(c, pure.vals[i], 0), stmt = n_ix(c, pure.vals[i], 1);
    nv keys = n_stmt_keys(c, NULL, &stmt);
    bool blocked = false;
    for (size_t j = 0; j < n_size(c, keys); ++j)
      if (n_key_has(&used, n_uint(c, n_ix(c, keys, j)))) {
        blocked = true;
        break;
      }
    for (size_t j = 0; !blocked && j < rec_free.n; ++j)
      if (n_compare(c, owner, n_ix(c, rec_free.vals[j], 0)) &&
          n_overlap(c, keys, n_ix(c, rec_free.vals[j], 1)))
        blocked = true;
    if (blocked)
      continue;
    size_t hits = 0;
    nv dest = NI(0);
    for (size_t j = 0; j < children.n; ++j) {
      if (n_overlap(c, keys, n_ix(c, n_ix(c, children.vals[j], 1), 1))) {
        dest = n_ix(c, children.vals[j], 0);
        if (++hits > 1)
          break;
      }
    }
    if (hits == 1)
      n_vec_push(c, &moves, n_row(c, 3, (nv[]){owner, stmt, dest}));
  }
  nv out = NI(0);
  for (size_t i = moves.n; i; --i)
    out = n_row(c, 2, (nv[]){moves.vals[i - 1], out});
  return out;
}

static void n_native_helpers(nc* c) {
#define PG6_NATIVE(index, fn, arity)                                           \
  c->globals[index] = n_function(c, fn, NULL, arity);
  PG6_NATIVE_GLOBALS(PG6_NATIVE)
#undef PG6_NATIVE
}

pl_plangrm_status pl_plangrm_compile_p6(pl_thread* t, pl_val law, pl_val* out) {
  pl_val body = pl_tag(law) == PL_TAG_PIN ? pl_pin_body(pl_ptr(law)) : law;
  if (pl_tag(body) != PL_TAG_LAW)
    return PL_PLANGRM_INVALID;
  if (pl_law_arity(pl_ptr(body)) >= 1000000)
    return PL_PLANGRM_LIMIT;
  size_t base = t->vsp;
  pl_vpush(t, law);
  /* Pin's public API enters the evaluator even for a literal nat. Build this
   * known-normal scratch pin directly so compilation cannot change machine
   * state. Prefer an existing input pin when the passes encounter one. */
  pl_gc_reserve(t, PL_PIN_CELLS(0));
  pl_cell* primitive = pl_bump(t, PL_PIN_CELLS(0));
  pl_cache_stat_alloc(t, PL_K_PIN, PL_PIN_CELLS(0));
  memset(primitive, 0, PL_PIN_CELLS(0) * sizeof(pl_cell));
  primitive[0] = pl_hdr_make(PL_K_PIN, PL_F_PIN_PROXY, 0, PL_PIN_CELLS(0));
  primitive[5] = 66;
  pl_vpush(t, pl_make(PL_TAG_PIN, primitive));
  nc* c = calloc(1, sizeof(*c));
  if (!c) {
    t->vsp = base;
    return PL_PLANGRM_OOM;
  }
  jmp_buf trap;
  c->trap = &trap;
  if (setjmp(trap)) {
    pl_plangrm_status status = c->status;
    n_destroy(c);
    t->vsp = base;
    return status;
  }
  c->pin66 = n_plan(c, t->vstack[base + 1]);
  n_globals(c);
  n_native_helpers(c);
  nv input = n_plan(c, t->vstack[base]);
  nv code = n_force(c, n_call1(c, c->globals[NG_compileP6], input));
  size_t n = n_size(c, code);
  if (!n || n > UINT32_MAX - 2)
    n_fail(c, PL_PLANGRM_LIMIT);
  size_t extra = 0;
  nv* vals = n_alloc(c, n * sizeof(nv));
  for (size_t i = 0; i < n; ++i) {
    nv v = n_force(c, n_ix(c, code, i));
    vals[i] = v;
    if (N_IMM(v))
      pl_vpush(t, v >> 1);
    else if (N_PTR(nh, v)->kind == N_PLAN) {
      np* p = N_PTR(np, v);
      if (p->owned) {
        extra += pl_hdr_cells(*pl_ptr(p->val));
        pl_vpush(t, 0);
      } else
        pl_vpush(t, p->val);
    } else
      n_fail(c, PL_PLANGRM_INVALID);
  }
  pl_gc_reserve(t, PL_APP_CELLS((uint32_t)n) + extra);
  for (size_t i = 0; i < n; ++i) {
    nv v = vals[i];
    if (!N_IMM(v) && N_PTR(np, v)->owned) {
      pl_val old = N_PTR(np, v)->val;
      uint32_t cells = pl_hdr_cells(*pl_ptr(old));
      pl_cell* copy = pl_bump(t, cells);
      memcpy(copy, pl_ptr(old), cells * sizeof(pl_cell));
      t->vstack[base + 2 + i] = pl_make(pl_tag(old), copy);
    }
  }
  pl_val row = pl_mk_app_from(t, 0, (uint32_t)n, t->vstack + base + 2);
  n_destroy(c);
  t->vsp = base;
  *out = row;
  return PL_PLANGRM_OK;
}
