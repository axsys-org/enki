#ifndef PL_LAW_PROF_H
#define PL_LAW_PROF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "plan/value.h"

typedef struct pl_thread pl_thread;
typedef struct pl_code pl_code;

/* Zero-overhead opt-in flag: false unless SHRINE_LAW_PROF is set. */
extern bool pl_law_prof_enabled;
extern pl_thread* pl_law_prof_owner;

static inline bool pl_law_prof_active(void) {
  return pl_law_prof_enabled && pl_law_prof_owner != NULL;
}

static inline bool pl_law_prof_active_for(const pl_thread* t) {
  return pl_law_prof_enabled && pl_law_prof_owner == t;
}

typedef enum {
  PL_JIT_REJ_NONE = 0,
  PL_JIT_REJ_DISABLED = 1,
  PL_JIT_REJ_TOO_LARGE = 2,
  PL_JIT_REJ_NO_REGION = 3,
  PL_JIT_REJ_COMPILE_FAIL = 4,
} pl_jit_rej_reason;

typedef enum {
  PL_ELAW_FAIL_MISC = 0,
  PL_ELAW_FAIL_UNPINNED = 1,
  PL_ELAW_FAIL_NO_CODE = 2,
  PL_ELAW_FAIL_ARITY = 3,
  PL_ELAW_FAIL_MAX_VAR = 4,
  PL_ELAW_FAIL_NO_JIT = 5,
  PL_ELAW_FAIL_NOT_COMPILED = 6,
  PL_ELAW_FAIL_STRICT_NON_WHNF = 7,
  PL_ELAW_FAIL_ENTRY_NOT_JIT = 8,
  PL_ELAW_FAIL_COUNT = 9,
} pl_elaw_fail_reason;

void pl_law_prof_init(void);
void pl_law_prof_finish(void);

/* Phase-window control hooked into DiagMark / GfxAcquire. */
void pl_law_prof_on_diag_mark(pl_thread* t, uint16_t cat, uint16_t kind,
                              uint64_t a);
void pl_law_prof_on_gfx_acquire_done(pl_thread* t);

/* Frame-stack anchored law attribution (handles tail calls & unwinds). */
void pl_law_prof_enter_law(pl_thread* t, pl_val head, const pl_code* code,
                           uint32_t frame_fsp, bool via_jit,
                           uint8_t dispatch_kind);
void pl_law_prof_sync_fsp(pl_thread* t);

/* Evaluator / JIT / thunk / NF / equality / primop / native-op hooks. */
void pl_law_prof_on_jit_run(pl_thread* t, const pl_code* code, bool returned,
                            uint32_t exit_op);
void pl_law_prof_on_enter_law_ok(pl_thread* t, pl_val head, const pl_code* code,
                                 uint32_t frame_fsp);
void pl_law_prof_on_enter_law_fail(pl_elaw_fail_reason reason);
void pl_law_prof_on_thunk(pl_thread* t, uint8_t kind);
void pl_law_prof_on_nf_visit(pl_thread* t);
void pl_law_prof_on_deep_force(pl_thread* t);
void pl_law_prof_on_minor_gc(pl_thread* t, uint64_t nursery_used_b,
                             uint64_t promo_b);

void pl_law_prof_on_primop(pl_thread* t, uint32_t op_idx, uint64_t opset,
                           uint64_t name_mote, const char* name_c, uint8_t argc,
                           uint64_t dur_ns, uint64_t alloc_b, uint64_t promo_b);
void pl_law_prof_on_native_op(pl_thread* t, const char* category,
                              const char* op_name, uint64_t dur_ns,
                              uint64_t alloc_b, uint64_t promo_b);
void pl_law_prof_on_equal(pl_thread* t, uint64_t dur_ns, uint64_t pairs_visited,
                          uint64_t ptr_eq_hits, uint64_t pin_hash_hits,
                          uint64_t app_nodes, uint64_t nat_cmps, bool equal_res,
                          uint64_t alloc_b);

#endif
