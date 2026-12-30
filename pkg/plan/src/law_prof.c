#include "plan/law_prof.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "plan/bytecode.h"
#include "plan/heap.h"
#include "plan/nat.h"
#include "plan/value.h"
#include "jit.h"

bool pl_law_prof_enabled = false;
pl_thread* pl_law_prof_owner = NULL;

static pthread_once_t lp_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t lp_mu = PTHREAD_MUTEX_INITIALIZER;
static bool lp_finished = false;
static char lp_out_path[512];
static char lp_phase_mode[64];

enum {
  LP_PHASE_ALL = 0,
  LP_PHASE_STEADY = 1,
  LP_PHASE_UPLOAD_PREPARE = 2,
  LP_PHASE_DEFERRED_DRAW = 3,
  LP_PHASE_ENSURE_LAYOUT = 4,
  LP_PHASE_MICRO = 5,
};
static int lp_phase = LP_PHASE_ALL;

static inline uint64_t lp_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static inline uint64_t lp_cur_alloc(pl_thread* t) {
  return (t && t->heap) ? pl_heap_cum_alloc_bytes(t->heap) : 0;
}

static inline uint64_t lp_cur_promo(pl_thread* t) {
  return (t && t->heap) ? pl_heap_cum_promo_bytes(t->heap) : 0;
}

/* ── Per-law aggregation table (open-addressed hash map) ───────────────── */

#define LP_LAW_CAP 16384u
#define LP_OP_CAP  1024u
#define LP_NAT_CAP 512u
#define LP_STK_CAP 4096u

typedef struct {
  bool used;
  uint64_t key_hash;
  char name[96];
  uint32_t arity;
  uint32_t max_var;
  bool is_pinned;
  bool is_hashed;
  bool has_code;
  uint32_t code_nops;
  bool jit_prepared;
  bool jit_compiled;
  uint8_t jit_reject_reason;
  uint64_t interp_entries;
  uint64_t chain_entries;
  uint64_t jit_entries;
  uint64_t jit_runs;
  uint64_t jit_exits;
  uint64_t self_ns;
  uint64_t incl_ns;
  uint64_t self_alloc_b;
  uint64_t incl_alloc_b;
  uint64_t self_promo_b;
  uint64_t incl_promo_b;
  uint64_t thunks_forced;
  uint64_t nf_visits;
  uint64_t equal_calls;
} lp_law_entry;

typedef struct {
  bool used;
  uint64_t key_hash;
  char name[64];
  uint64_t calls;
  uint64_t total_ns;
  uint64_t alloc_b;
  uint64_t promo_b;
} lp_op_entry;

typedef struct {
  uint32_t law_idx;
  uint32_t fsp;
  uint64_t t0_ns;
  uint64_t a0_b;
  uint64_t p0_b;
  uint64_t child_ns;
  uint64_t child_alloc_b;
  uint64_t child_promo_b;
} lp_shadow_frame;

typedef struct {
  lp_law_entry* laws;
  lp_op_entry* primops;
  lp_op_entry* natops;
  lp_shadow_frame stack[LP_STK_CAP];
  uint32_t sp;

  /* Window tracking */
  uint64_t active_windows;
  uint64_t window_t0_ns;
  uint64_t window_a0_b;
  uint64_t window_p0_b;
  uint64_t total_active_ns;
  uint64_t total_alloc_b;
  uint64_t total_promo_b;
  uint64_t minor_gc_count;
  uint64_t present_seen;
  bool waiting_for_acquire_done;

  /* Evaluator counters */
  uint64_t thke_upd_forced;
  uint64_t thke_noupd_forced;
  uint64_t thk_forced;
  uint64_t nf_obj_visits;
  uint64_t deep_mask_forces;
  uint64_t judge_execv_entries;
  uint64_t judge_lawblk_entries;
  uint64_t judge_chain_scans;
  uint64_t jit_run_entries;
  uint64_t jit_run_returns;
  uint64_t jit_run_exits;
  uint64_t jit_exit_ops[64];
  uint64_t enter_law_ok;
  uint64_t enter_law_fail[PL_ELAW_FAIL_COUNT];

  /* Structural equality counters */
  uint64_t eq_calls;
  uint64_t eq_total_ns;
  uint64_t eq_pairs_visited;
  uint64_t eq_ptr_eq_hits;
  uint64_t eq_pin_hash_hits;
  uint64_t eq_app_nodes;
  uint64_t eq_nat_cmps;
  uint64_t eq_mismatches;
  uint64_t eq_alloc_b;
} lp_state;

/* Single primary state (mutated on the profiled render/VM thread). */
static lp_state lp_g;
static bool lp_g_init = false;

static void lp_ensure_alloc(void) {
  if (lp_g_init)
    return;
  lp_g.laws = calloc(LP_LAW_CAP, sizeof(lp_law_entry));
  lp_g.primops = calloc(LP_OP_CAP, sizeof(lp_op_entry));
  lp_g.natops = calloc(LP_NAT_CAP, sizeof(lp_op_entry));
  lp_g_init = true;
}

static void lp_reset_state(void) {
  lp_ensure_alloc();
  memset(lp_g.laws, 0, LP_LAW_CAP * sizeof(lp_law_entry));
  memset(lp_g.primops, 0, LP_OP_CAP * sizeof(lp_op_entry));
  memset(lp_g.natops, 0, LP_NAT_CAP * sizeof(lp_op_entry));
  lp_g.sp = 0;
  lp_g.active_windows = 0;
  lp_g.total_active_ns = 0;
  lp_g.total_alloc_b = 0;
  lp_g.total_promo_b = 0;
  lp_g.minor_gc_count = 0;
  lp_g.thke_upd_forced = 0;
  lp_g.thke_noupd_forced = 0;
  lp_g.thk_forced = 0;
  lp_g.nf_obj_visits = 0;
  lp_g.deep_mask_forces = 0;
  lp_g.judge_execv_entries = 0;
  lp_g.judge_lawblk_entries = 0;
  lp_g.judge_chain_scans = 0;
  lp_g.jit_run_entries = 0;
  lp_g.jit_run_returns = 0;
  lp_g.jit_run_exits = 0;
  memset(lp_g.jit_exit_ops, 0, sizeof(lp_g.jit_exit_ops));
  lp_g.enter_law_ok = 0;
  memset(lp_g.enter_law_fail, 0, sizeof(lp_g.enter_law_fail));
  lp_g.eq_calls = 0;
  lp_g.eq_total_ns = 0;
  lp_g.eq_pairs_visited = 0;
  lp_g.eq_ptr_eq_hits = 0;
  lp_g.eq_pin_hash_hits = 0;
  lp_g.eq_app_nodes = 0;
  lp_g.eq_nat_cmps = 0;
  lp_g.eq_mismatches = 0;
  lp_g.eq_alloc_b = 0;
}

static uint64_t lp_fnv1a(const char* s, size_t n) {
  uint64_t h = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < n; i++) {
    h ^= (uint8_t)s[i];
    h *= UINT64_C(1099511628211);
  }
  return h ? h : 1;
}

static size_t lp_extract_law_name(pl_val head, char* buf, size_t cap,
                                  uint32_t* out_arity, bool* out_pinned,
                                  bool* out_hashed) {
  *out_arity = 0;
  *out_pinned = false;
  *out_hashed = false;
  pl_val r = pl_resolve(head);
  pl_cell* pin = pl_as(PL_TAG_PIN, r);
  if (pin != NULL) {
    *out_pinned = true;
    pl_cell* rp = pl_pin_resolved(pin);
    *out_hashed = (pl_hdr_flags(rp[0]) & PL_F_PIN_HASHED) != 0;
    r = pl_resolve(pl_pin_body(rp));
  }
  pl_cell* lp = pl_as(PL_TAG_LAW, r);
  if (lp == NULL) {
    snprintf(buf, cap, "<non-law>");
    return strlen(buf);
  }
  *out_arity = (uint32_t)pl_law_arity(lp);
  pl_val nm = pl_resolve(pl_law_name(lp));
  size_t pos = 0;
  if (pl_is_nat(nm)) {
    size_t nbytes = pl_nat_byte_len(nm);
    if (nbytes > 0) {
      size_t take = nbytes < cap - 1 ? nbytes : cap - 1;
      bool printable = true;
      for (size_t i = 0; i < take; i++) {
        uint8_t b = pl_nat_byte_at(nm, i);
        if (b < 0x20 || b > 0x7e) {
          printable = false;
          break;
        }
        buf[i] = (char)b;
      }
      if (printable) {
        pos = take;
        buf[pos] = '\0';
        return pos;
      }
    }
  }
  snprintf(buf, cap, "<anon/%u>", *out_arity);
  return strlen(buf);
}

static uint32_t lp_find_or_insert_law(pl_val head, const pl_code* code) {
  char name[96];
  uint32_t arity = 0;
  bool pinned = false, hashed = false;
  size_t nlen = lp_extract_law_name(head, name, sizeof(name), &arity, &pinned,
                                    &hashed);
  uint64_t h = lp_fnv1a(name, nlen) ^ ((uint64_t)arity * UINT64_C(0x9e3779b9)) ^
               (pinned ? 0x100 : 0);
  uint32_t mask = LP_LAW_CAP - 1;
  uint32_t idx = (uint32_t)(h & mask);
  for (uint32_t step = 0; step < LP_LAW_CAP; step++) {
    uint32_t i = (idx + step) & mask;
    lp_law_entry* e = &lp_g.laws[i];
    if (!e->used) {
      e->used = true;
      e->key_hash = h;
      memcpy(e->name, name, nlen + 1);
      e->arity = arity;
      e->is_pinned = pinned;
      e->is_hashed = hashed;
      if (code != NULL) {
        e->has_code = true;
        e->code_nops = (uint32_t)code->nops;
        e->max_var = code->max_var;
#if defined(PL_SLJIT) || defined(PL_AOT)
        e->jit_prepared = code->jit != NULL;
        e->jit_compiled = pl_jit_compiled(code);
        e->jit_reject_reason = code->jit_reject_reason;
#endif
      }
      return i;
    }
    if (e->key_hash == h && e->arity == arity && e->is_pinned == pinned &&
        strcmp(e->name, name) == 0) {
      if (code != NULL) {
        e->has_code = true;
        e->code_nops = (uint32_t)code->nops;
        e->max_var = code->max_var;
#if defined(PL_SLJIT) || defined(PL_AOT)
        e->jit_prepared = code->jit != NULL;
        if (pl_jit_compiled(code))
          e->jit_compiled = true;
        if (code->jit_reject_reason != 0)
          e->jit_reject_reason = code->jit_reject_reason;
#endif
      }
      if (hashed)
        e->is_hashed = true;
      return i;
    }
  }
  return LP_LAW_CAP - 1;
}

static lp_op_entry* lp_find_or_insert_op(lp_op_entry* tbl, uint32_t cap,
                                         const char* name) {
  size_t nlen = strlen(name);
  if (nlen >= 63)
    nlen = 63;
  uint64_t h = lp_fnv1a(name, nlen);
  uint32_t mask = cap - 1;
  uint32_t idx = (uint32_t)(h & mask);
  for (uint32_t step = 0; step < cap; step++) {
    uint32_t i = (idx + step) & mask;
    lp_op_entry* e = &tbl[i];
    if (!e->used) {
      e->used = true;
      e->key_hash = h;
      memcpy(e->name, name, nlen);
      e->name[nlen] = '\0';
      return e;
    }
    if (e->key_hash == h && strncmp(e->name, name, nlen) == 0 &&
        e->name[nlen] == '\0')
      return e;
  }
  return &tbl[cap - 1];
}

static void lp_pop_frame_to(pl_thread* t, uint32_t target_sp) {
  uint64_t now = lp_now_ns();
  uint64_t alloc = lp_cur_alloc(t);
  uint64_t promo = lp_cur_promo(t);
  while (lp_g.sp > target_sp) {
    lp_shadow_frame* sf = &lp_g.stack[--lp_g.sp];
    uint64_t dt = now >= sf->t0_ns ? (now - sf->t0_ns) : 0;
    uint64_t da = alloc >= sf->a0_b ? (alloc - sf->a0_b) : 0;
    uint64_t dp = promo >= sf->p0_b ? (promo - sf->p0_b) : 0;
    uint64_t self_t = dt >= sf->child_ns ? (dt - sf->child_ns) : 0;
    uint64_t self_a = da >= sf->child_alloc_b ? (da - sf->child_alloc_b) : 0;
    uint64_t self_p = dp >= sf->child_promo_b ? (dp - sf->child_promo_b) : 0;
    lp_law_entry* e = &lp_g.laws[sf->law_idx];
    e->incl_ns += dt;
    e->self_ns += self_t;
    e->incl_alloc_b += da;
    e->self_alloc_b += self_a;
    e->incl_promo_b += dp;
    e->self_promo_b += self_p;
    if (lp_g.sp > 0) {
      lp_shadow_frame* par = &lp_g.stack[lp_g.sp - 1];
      par->child_ns += dt;
      par->child_alloc_b += da;
      par->child_promo_b += dp;
    }
  }
}

static void lp_begin_window(pl_thread* t) {
  if (pl_law_prof_owner != NULL)
    return;
  lp_ensure_alloc();
  lp_g.sp = 0;
  lp_g.window_t0_ns = lp_now_ns();
  lp_g.window_a0_b = lp_cur_alloc(t);
  lp_g.window_p0_b = lp_cur_promo(t);
  lp_g.active_windows++;
  pl_law_prof_owner = t;
}

static void lp_end_window(pl_thread* t) {
  if (pl_law_prof_owner != t)
    return;
  lp_pop_frame_to(t, 0);
  uint64_t now = lp_now_ns();
  uint64_t a1 = lp_cur_alloc(t);
  uint64_t p1 = lp_cur_promo(t);
  if (now >= lp_g.window_t0_ns)
    lp_g.total_active_ns += (now - lp_g.window_t0_ns);
  if (a1 >= lp_g.window_a0_b)
    lp_g.total_alloc_b += (a1 - lp_g.window_a0_b);
  if (p1 >= lp_g.window_p0_b)
    lp_g.total_promo_b += (p1 - lp_g.window_p0_b);
  pl_law_prof_owner = NULL;
}

static void lp_init_once(void) {
  const char* path = getenv("SHRINE_LAW_PROF");
  if (path == NULL || path[0] == '\0')
    return;
  snprintf(lp_out_path, sizeof(lp_out_path), "%s", path);
  const char* ph = getenv("SHRINE_LAW_PROF_PHASE");
  if (ph == NULL || ph[0] == '\0' || strcmp(ph, "all") == 0) {
    lp_phase = LP_PHASE_ALL;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "all");
  } else if (strcmp(ph, "steady") == 0) {
    lp_phase = LP_PHASE_STEADY;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "steady");
  } else if (strcmp(ph, "upload_prepare") == 0) {
    lp_phase = LP_PHASE_UPLOAD_PREPARE;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "upload_prepare");
  } else if (strcmp(ph, "deferred_draw") == 0) {
    lp_phase = LP_PHASE_DEFERRED_DRAW;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "deferred_draw");
  } else if (strcmp(ph, "ensure_layout") == 0) {
    lp_phase = LP_PHASE_ENSURE_LAYOUT;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "ensure_layout");
  } else if (strcmp(ph, "micro") == 0) {
    lp_phase = LP_PHASE_MICRO;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "micro");
  } else {
    lp_phase = LP_PHASE_ALL;
    snprintf(lp_phase_mode, sizeof(lp_phase_mode), "%s", ph);
  }
  lp_ensure_alloc();
  pl_law_prof_enabled = true;
  lp_reset_state();
  atexit(pl_law_prof_finish);
}

void pl_law_prof_init(void) {
  pthread_once(&lp_once, lp_init_once);
}

void pl_law_prof_on_diag_mark(pl_thread* t, uint16_t cat, uint16_t kind,
                              uint64_t a) {
  if (!pl_law_prof_enabled)
    return;
  if (cat == 10 && kind == 250) {
    /* Explicit microbenchmark reset + start */
    pl_law_prof_owner = NULL;
    lp_reset_state();
    lp_begin_window(t);
    return;
  }
  if (cat == 10 && kind == 251) {
    /* Explicit microbenchmark stop */
    lp_end_window(t);
    return;
  }
  if (kind == 171) {
    /* PresentGpuScopes end: track presented frame count */
    lp_g.present_seen++;
  }
  if (lp_phase == LP_PHASE_STEADY) {
    if (kind == 160 && a == 20 && pl_law_prof_owner == NULL) {
      lp_reset_state();
      lp_begin_window(t);
    } else if (kind == 161 && a >= 29 && pl_law_prof_owner == t) {
      lp_end_window(t);
    }
  } else if (lp_phase == LP_PHASE_UPLOAD_PREPARE) {
    if (kind == 174 && lp_g.present_seen >= 5 && lp_g.present_seen <= 14) {
      lp_begin_window(t);
    } else if (kind == 175 && pl_law_prof_owner == t) {
      lp_end_window(t);
    }
  } else if (lp_phase == LP_PHASE_DEFERRED_DRAW) {
    if (kind == 170 && lp_g.present_seen >= 5 && lp_g.present_seen <= 14) {
      lp_g.waiting_for_acquire_done = true;
    } else if (kind == 174 && pl_law_prof_owner == t) {
      lp_end_window(t);
    } else if (kind == 171 && pl_law_prof_owner == t) {
      lp_end_window(t);
    }
  } else if (lp_phase == LP_PHASE_ENSURE_LAYOUT) {
    if (kind == 166 && lp_g.present_seen >= 5 && lp_g.present_seen <= 14) {
      lp_begin_window(t);
    } else if (kind == 167 && pl_law_prof_owner == t) {
      lp_end_window(t);
    }
  }
}

void pl_law_prof_on_gfx_acquire_done(pl_thread* t) {
  if (!pl_law_prof_enabled)
    return;
  if (lp_phase == LP_PHASE_DEFERRED_DRAW && lp_g.waiting_for_acquire_done) {
    lp_g.waiting_for_acquire_done = false;
    lp_begin_window(t);
  }
}

void pl_law_prof_sync_fsp(pl_thread* t) {
  if (!pl_law_prof_active_for(t))
    return;
  uint32_t cur = (uint32_t)t->fsp;
  uint32_t keep = lp_g.sp;
  while (keep > 0 && lp_g.stack[keep - 1].fsp >= cur)
    keep--;
  if (keep < lp_g.sp)
    lp_pop_frame_to(t, keep);
}

void pl_law_prof_enter_law(pl_thread* t, pl_val head, const pl_code* code,
                           uint32_t frame_fsp, bool via_jit,
                           uint8_t dispatch_kind) {
  if (lp_phase == LP_PHASE_ALL && pl_law_prof_owner == NULL)
    lp_begin_window(t);
  if (!pl_law_prof_active_for(t))
    return;
  if (dispatch_kind == 1)
    lp_g.judge_execv_entries++;
  else if (dispatch_kind == 2)
    lp_g.judge_lawblk_entries++;
  else if (dispatch_kind == 3)
    lp_g.judge_chain_scans++;

  /* Pop any replaced/tail-called shadow frames at >= frame_fsp */
  uint32_t keep = lp_g.sp;
  while (keep > 0 && lp_g.stack[keep - 1].fsp >= frame_fsp)
    keep--;
  if (keep < lp_g.sp)
    lp_pop_frame_to(t, keep);

  uint32_t idx = lp_find_or_insert_law(head, code);
  if (via_jit)
    lp_g.laws[idx].jit_entries++;
  else
    lp_g.laws[idx].interp_entries++;
  if (dispatch_kind == 3)
    lp_g.laws[idx].chain_entries++;

  if (lp_g.sp < LP_STK_CAP) {
    lp_shadow_frame* sf = &lp_g.stack[lp_g.sp++];
    sf->law_idx = idx;
    sf->fsp = frame_fsp;
    sf->t0_ns = lp_now_ns();
    sf->a0_b = lp_cur_alloc(t);
    sf->p0_b = lp_cur_promo(t);
    sf->child_ns = 0;
    sf->child_alloc_b = 0;
    sf->child_promo_b = 0;
  }
}

void pl_law_prof_on_enter_law_ok(pl_thread* t, pl_val head, const pl_code* code,
                                 uint32_t frame_fsp) {
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.enter_law_ok++;
  pl_law_prof_enter_law(t, head, code, frame_fsp, true, 0);
}

void pl_law_prof_on_enter_law_fail(pl_elaw_fail_reason reason) {
  if (!pl_law_prof_active())
    return;
  if ((unsigned)reason < PL_ELAW_FAIL_COUNT)
    lp_g.enter_law_fail[reason]++;
}

void pl_law_prof_on_jit_run(pl_thread* t, const pl_code* code, bool returned,
                            uint32_t exit_op) {
  (void)code;
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.jit_run_entries++;
  if (returned) {
    lp_g.jit_run_returns++;
  } else {
    lp_g.jit_run_exits++;
    if (exit_op < 64)
      lp_g.jit_exit_ops[exit_op]++;
    if (lp_g.sp > 0)
      lp_g.laws[lp_g.stack[lp_g.sp - 1].law_idx].jit_exits++;
  }
  if (lp_g.sp > 0)
    lp_g.laws[lp_g.stack[lp_g.sp - 1].law_idx].jit_runs++;
}

void pl_law_prof_on_thunk(pl_thread* t, uint8_t kind) {
  if (!pl_law_prof_active_for(t))
    return;
  if (kind == 0)
    lp_g.thke_upd_forced++;
  else if (kind == 1)
    lp_g.thke_noupd_forced++;
  else
    lp_g.thk_forced++;
  if (lp_g.sp > 0)
    lp_g.laws[lp_g.stack[lp_g.sp - 1].law_idx].thunks_forced++;
}

void pl_law_prof_on_nf_visit(pl_thread* t) {
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.nf_obj_visits++;
  if (lp_g.sp > 0)
    lp_g.laws[lp_g.stack[lp_g.sp - 1].law_idx].nf_visits++;
}

void pl_law_prof_on_deep_force(pl_thread* t) {
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.deep_mask_forces++;
}

void pl_law_prof_on_minor_gc(pl_thread* t, uint64_t nursery_used_b,
                             uint64_t promo_b) {
  (void)nursery_used_b;
  (void)promo_b;
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.minor_gc_count++;
}

void pl_law_prof_on_primop(pl_thread* t, uint32_t op_idx, uint64_t opset,
                           uint64_t name_mote, const char* name_c, uint8_t argc,
                           uint64_t dur_ns, uint64_t alloc_b,
                           uint64_t promo_b) {
  (void)op_idx;
  if (!pl_law_prof_active_for(t))
    return;
  char key[64];
  if (name_c != NULL && name_c[0] != '\0') {
    snprintf(key, sizeof(key), "%llu:%s/%u", (unsigned long long)opset, name_c,
             argc);
  } else if (opset == 0) {
    snprintf(key, sizeof(key), "0:op%llu/%u", (unsigned long long)name_mote,
             argc);
  } else {
    char m[9];
    size_t k = 0;
    uint64_t x = name_mote;
    while (x != 0 && k < 8) {
      uint8_t c = (uint8_t)(x & 0xff);
      m[k++] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
      x >>= 8;
    }
    m[k] = '\0';
    snprintf(key, sizeof(key), "%llu:%s/%u", (unsigned long long)opset,
             k ? m : "?", argc);
  }
  lp_op_entry* e = lp_find_or_insert_op(lp_g.primops, LP_OP_CAP, key);
  e->calls++;
  e->total_ns += dur_ns;
  e->alloc_b += alloc_b;
  e->promo_b += promo_b;
}

void pl_law_prof_on_native_op(pl_thread* t, const char* category,
                              const char* op_name, uint64_t dur_ns,
                              uint64_t alloc_b, uint64_t promo_b) {
  if (!pl_law_prof_active_for(t))
    return;
  char key[64];
  snprintf(key, sizeof(key), "%s:%s", category, op_name);
  lp_op_entry* e = lp_find_or_insert_op(lp_g.natops, LP_NAT_CAP, key);
  e->calls++;
  e->total_ns += dur_ns;
  e->alloc_b += alloc_b;
  e->promo_b += promo_b;
}

void pl_law_prof_on_equal(pl_thread* t, uint64_t dur_ns, uint64_t pairs_visited,
                          uint64_t ptr_eq_hits, uint64_t pin_hash_hits,
                          uint64_t app_nodes, uint64_t nat_cmps, bool equal_res,
                          uint64_t alloc_b) {
  if (!pl_law_prof_active_for(t))
    return;
  lp_g.eq_calls++;
  lp_g.eq_total_ns += dur_ns;
  lp_g.eq_pairs_visited += pairs_visited;
  lp_g.eq_ptr_eq_hits += ptr_eq_hits;
  lp_g.eq_pin_hash_hits += pin_hash_hits;
  lp_g.eq_app_nodes += app_nodes;
  lp_g.eq_nat_cmps += nat_cmps;
  if (!equal_res)
    lp_g.eq_mismatches++;
  lp_g.eq_alloc_b += alloc_b;
  if (lp_g.sp > 0)
    lp_g.laws[lp_g.stack[lp_g.sp - 1].law_idx].equal_calls++;
}

static void lp_json_esc(FILE* f, const char* s) {
  fputc('"', f);
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') {
      fputc('\\', f);
      fputc(c, f);
    } else if (c >= 0x20 && c <= 0x7e) {
      fputc(c, f);
    } else {
      fprintf(f, "\\u%04x", c);
    }
  }
  fputc('"', f);
}

static int cmp_law_self(const void* a, const void* b) {
  const lp_law_entry* la = *(const lp_law_entry* const*)a;
  const lp_law_entry* lb = *(const lp_law_entry* const*)b;
  if (lb->self_ns != la->self_ns)
    return lb->self_ns > la->self_ns ? 1 : -1;
  return lb->self_alloc_b > la->self_alloc_b ? 1 : -1;
}

static int cmp_op_ns(const void* a, const void* b) {
  const lp_op_entry* oa = *(const lp_op_entry* const*)a;
  const lp_op_entry* ob = *(const lp_op_entry* const*)b;
  if (ob->total_ns != oa->total_ns)
    return ob->total_ns > oa->total_ns ? 1 : -1;
  return ob->calls > oa->calls ? 1 : -1;
}

void pl_law_prof_finish(void) {
  pthread_mutex_lock(&lp_mu);
  if (!pl_law_prof_enabled || lp_finished || lp_out_path[0] == '\0') {
    pthread_mutex_unlock(&lp_mu);
    return;
  }
  lp_finished = true;
  if (pl_law_prof_owner != NULL) {
    uint64_t now = lp_now_ns();
    if (now >= lp_g.window_t0_ns)
      lp_g.total_active_ns += (now - lp_g.window_t0_ns);
    pl_law_prof_owner = NULL;
  }
  FILE* f = fopen(lp_out_path, "w");
  if (!f) {
    pthread_mutex_unlock(&lp_mu);
    return;
  }

  /* Gather and sort active laws */
  const lp_law_entry** laws = calloc(LP_LAW_CAP, sizeof(*laws));
  size_t nlaws = 0;
  uint64_t sum_law_self_ns = 0, sum_law_self_alloc = 0, sum_law_self_promo = 0;
  uint64_t sum_interp_entries = 0, sum_jit_entries = 0;
  uint64_t laws_pinned = 0, laws_unpinned = 0, laws_jit_compiled = 0,
           laws_no_code = 0;
  for (uint32_t i = 0; i < LP_LAW_CAP; i++) {
    if (!lp_g.laws[i].used)
      continue;
    const lp_law_entry* e = &lp_g.laws[i];
    laws[nlaws++] = e;
    sum_law_self_ns += e->self_ns;
    sum_law_self_alloc += e->self_alloc_b;
    sum_law_self_promo += e->self_promo_b;
    sum_interp_entries += e->interp_entries;
    sum_jit_entries += e->jit_entries;
    if (e->is_pinned)
      laws_pinned++;
    else
      laws_unpinned++;
    if (e->jit_compiled)
      laws_jit_compiled++;
    if (!e->has_code)
      laws_no_code++;
  }
  qsort(laws, nlaws, sizeof(*laws), cmp_law_self);

  const lp_op_entry** pops = calloc(LP_OP_CAP, sizeof(*pops));
  size_t npops = 0;
  for (uint32_t i = 0; i < LP_OP_CAP; i++)
    if (lp_g.primops[i].used)
      pops[npops++] = &lp_g.primops[i];
  qsort(pops, npops, sizeof(*pops), cmp_op_ns);

  const lp_op_entry** nops = calloc(LP_NAT_CAP, sizeof(*nops));
  size_t nnops = 0;
  for (uint32_t i = 0; i < LP_NAT_CAP; i++)
    if (lp_g.natops[i].used)
      nops[nnops++] = &lp_g.natops[i];
  qsort(nops, nnops, sizeof(*nops), cmp_op_ns);

  fprintf(f, "{\n");
  fprintf(f, "  \"phase\": ");
  lp_json_esc(f, lp_phase_mode);
  fprintf(f, ",\n");
  fprintf(f, "  \"active_windows\": %llu,\n",
          (unsigned long long)lp_g.active_windows);
  fprintf(f, "  \"total_active_ns\": %llu,\n",
          (unsigned long long)lp_g.total_active_ns);
  fprintf(f, "  \"total_alloc_bytes\": %llu,\n",
          (unsigned long long)lp_g.total_alloc_b);
  fprintf(f, "  \"total_promo_bytes\": %llu,\n",
          (unsigned long long)lp_g.total_promo_b);
  fprintf(f, "  \"minor_gc_count\": %llu,\n",
          (unsigned long long)lp_g.minor_gc_count);
  fprintf(f, "  \"summary\": {\n");
  fprintf(f, "    \"unique_laws\": %zu,\n", nlaws);
  fprintf(f, "    \"laws_pinned\": %llu,\n", (unsigned long long)laws_pinned);
  fprintf(f, "    \"laws_unpinned\": %llu,\n",
          (unsigned long long)laws_unpinned);
  fprintf(f, "    \"laws_jit_compiled\": %llu,\n",
          (unsigned long long)laws_jit_compiled);
  fprintf(f, "    \"laws_no_code\": %llu,\n", (unsigned long long)laws_no_code);
  fprintf(f, "    \"sum_interp_entries\": %llu,\n",
          (unsigned long long)sum_interp_entries);
  fprintf(f, "    \"sum_jit_entries\": %llu,\n",
          (unsigned long long)sum_jit_entries);
  fprintf(f, "    \"sum_law_self_ns\": %llu,\n",
          (unsigned long long)sum_law_self_ns);
  fprintf(f, "    \"sum_law_self_alloc_bytes\": %llu,\n",
          (unsigned long long)sum_law_self_alloc);
  fprintf(f, "    \"sum_law_self_promo_bytes\": %llu\n",
          (unsigned long long)sum_law_self_promo);
  fprintf(f, "  },\n");

  fprintf(f, "  \"evaluator\": {\n");
  fprintf(f, "    \"thke_upd_forced\": %llu,\n",
          (unsigned long long)lp_g.thke_upd_forced);
  fprintf(f, "    \"thke_noupd_forced\": %llu,\n",
          (unsigned long long)lp_g.thke_noupd_forced);
  fprintf(f, "    \"thk_forced\": %llu,\n",
          (unsigned long long)lp_g.thk_forced);
  fprintf(f, "    \"nf_obj_visits\": %llu,\n",
          (unsigned long long)lp_g.nf_obj_visits);
  fprintf(f, "    \"deep_mask_forces\": %llu,\n",
          (unsigned long long)lp_g.deep_mask_forces);
  fprintf(f, "    \"judge_execv_entries\": %llu,\n",
          (unsigned long long)lp_g.judge_execv_entries);
  fprintf(f, "    \"judge_lawblk_entries\": %llu,\n",
          (unsigned long long)lp_g.judge_lawblk_entries);
  fprintf(f, "    \"judge_chain_scans\": %llu,\n",
          (unsigned long long)lp_g.judge_chain_scans);
  fprintf(f, "    \"jit_run_entries\": %llu,\n",
          (unsigned long long)lp_g.jit_run_entries);
  fprintf(f, "    \"jit_run_returns\": %llu,\n",
          (unsigned long long)lp_g.jit_run_returns);
  fprintf(f, "    \"jit_run_exits\": %llu,\n",
          (unsigned long long)lp_g.jit_run_exits);
  fprintf(f, "    \"enter_law_ok\": %llu,\n",
          (unsigned long long)lp_g.enter_law_ok);
  static const char* const fail_names[PL_ELAW_FAIL_COUNT] = {
      "misc_guard",     "unpinned",        "no_code",
      "arity_mismatch", "max_var_gt_arity", "no_jit_struct",
      "not_compiled",   "strict_non_whnf", "entry_not_jit"};
  fprintf(f, "    \"enter_law_fail\": {");
  for (int i = 0; i < PL_ELAW_FAIL_COUNT; i++) {
    fprintf(f, "%s\"%s\": %llu", i ? ", " : "", fail_names[i],
            (unsigned long long)lp_g.enter_law_fail[i]);
  }
  fprintf(f, "},\n");
  fprintf(f, "    \"jit_exit_opcodes\": {");
  bool first_op = true;
  for (int i = 0; i < 64; i++) {
    if (lp_g.jit_exit_ops[i] == 0)
      continue;
    fprintf(f, "%s\"op_%d\": %llu", first_op ? "" : ", ", i,
            (unsigned long long)lp_g.jit_exit_ops[i]);
    first_op = false;
  }
  fprintf(f, "}\n  },\n");

  fprintf(f, "  \"equal\": {\n");
  fprintf(f, "    \"calls\": %llu,\n", (unsigned long long)lp_g.eq_calls);
  fprintf(f, "    \"total_ns\": %llu,\n", (unsigned long long)lp_g.eq_total_ns);
  fprintf(f, "    \"pairs_visited\": %llu,\n",
          (unsigned long long)lp_g.eq_pairs_visited);
  fprintf(f, "    \"ptr_eq_hits\": %llu,\n",
          (unsigned long long)lp_g.eq_ptr_eq_hits);
  fprintf(f, "    \"pin_hash_hits\": %llu,\n",
          (unsigned long long)lp_g.eq_pin_hash_hits);
  fprintf(f, "    \"app_nodes\": %llu,\n",
          (unsigned long long)lp_g.eq_app_nodes);
  fprintf(f, "    \"nat_cmps\": %llu,\n", (unsigned long long)lp_g.eq_nat_cmps);
  fprintf(f, "    \"mismatches\": %llu,\n",
          (unsigned long long)lp_g.eq_mismatches);
  fprintf(f, "    \"alloc_bytes\": %llu\n",
          (unsigned long long)lp_g.eq_alloc_b);
  fprintf(f, "  },\n");

  static const char* const rej_names[] = {"eligible", "disabled", "nops_gt_8192",
                                          "no_region_ge_3", "compile_failed"};
  fprintf(f, "  \"laws\": [\n");
  size_t emit_laws = nlaws < 200 ? nlaws : 200;
  for (size_t i = 0; i < emit_laws; i++) {
    const lp_law_entry* e = laws[i];
    const char* rej = e->jit_reject_reason < 5 ? rej_names[e->jit_reject_reason]
                                               : "unknown";
    fprintf(f, "    {\"name\": ");
    lp_json_esc(f, e->name);
    fprintf(
        f,
        ", \"arity\": %u, \"max_var\": %u, \"pinned\": %s, \"hashed\": %s, "
        "\"has_code\": %s, \"nops\": %u, \"jit_prep\": %s, \"jit_comp\": %s, "
        "\"jit_rej\": \"%s\", \"interp_n\": %llu, \"chain_n\": %llu, "
        "\"jit_n\": %llu, \"jit_runs\": %llu, \"jit_exits\": %llu, "
        "\"self_ns\": %llu, \"incl_ns\": %llu, "
        "\"self_alloc_b\": %llu, \"incl_alloc_b\": %llu, "
        "\"self_promo_b\": %llu, \"incl_promo_b\": %llu, "
        "\"thunks\": %llu, \"nf_visits\": %llu, \"eq_calls\": %llu}%s\n",
        e->arity, e->max_var, e->is_pinned ? "true" : "false",
        e->is_hashed ? "true" : "false", e->has_code ? "true" : "false",
        e->code_nops, e->jit_prepared ? "true" : "false",
        e->jit_compiled ? "true" : "false", rej,
        (unsigned long long)e->interp_entries,
        (unsigned long long)e->chain_entries,
        (unsigned long long)e->jit_entries, (unsigned long long)e->jit_runs,
        (unsigned long long)e->jit_exits, (unsigned long long)e->self_ns,
        (unsigned long long)e->incl_ns, (unsigned long long)e->self_alloc_b,
        (unsigned long long)e->incl_alloc_b,
        (unsigned long long)e->self_promo_b,
        (unsigned long long)e->incl_promo_b,
        (unsigned long long)e->thunks_forced, (unsigned long long)e->nf_visits,
        (unsigned long long)e->equal_calls, (i + 1 < emit_laws) ? "," : "");
  }
  fprintf(f, "  ],\n");

  fprintf(f, "  \"primops\": [\n");
  for (size_t i = 0; i < npops; i++) {
    const lp_op_entry* e = pops[i];
    fprintf(f, "    {\"name\": ");
    lp_json_esc(f, e->name);
    fprintf(f,
            ", \"calls\": %llu, \"total_ns\": %llu, \"alloc_b\": %llu, "
            "\"promo_b\": %llu}%s\n",
            (unsigned long long)e->calls, (unsigned long long)e->total_ns,
            (unsigned long long)e->alloc_b, (unsigned long long)e->promo_b,
            (i + 1 < npops) ? "," : "");
  }
  fprintf(f, "  ],\n");

  fprintf(f, "  \"native_ops\": [\n");
  for (size_t i = 0; i < nnops; i++) {
    const lp_op_entry* e = nops[i];
    fprintf(f, "    {\"name\": ");
    lp_json_esc(f, e->name);
    fprintf(f,
            ", \"calls\": %llu, \"total_ns\": %llu, \"alloc_b\": %llu, "
            "\"promo_b\": %llu}%s\n",
            (unsigned long long)e->calls, (unsigned long long)e->total_ns,
            (unsigned long long)e->alloc_b, (unsigned long long)e->promo_b,
            (i + 1 < nnops) ? "," : "");
  }
  fprintf(f, "  ]\n}\n");
  fclose(f);
  free(laws);
  free(pops);
  free(nops);
  pthread_mutex_unlock(&lp_mu);
}
