#ifndef PL_PLANGRM_H
#define PL_PLANGRM_H

#include "plan/heap.h"

typedef enum {
  PL_PLANGRM_OK,
  PL_PLANGRM_INVALID,
  PL_PLANGRM_LIMIT,
  PL_PLANGRM_OOM,
} pl_plangrm_status;

/* Native ingestLaw + codegenProc (the unoptimized PlanGrm pipeline).
 * Input must be a deeply normal law or pin of a law. Never evaluates input.
 * Produces the canonical bytecode row, before decoder fusion; does not install
 * code or replace the store's optimizing compiler. Recursive let preludes
 * retain their interpreter-managed environment slots.
 *
 * May collect on success. Root any caller values needed afterwards; *out must
 * be a C-local slot, not a pointer into the moving heap or value stack. Failure
 * leaves *out and the PLAN machine unchanged. Compilation has bounded native
 * memory/work/nesting and reports LIMIT rather than overflowing the C stack.
 */
pl_plangrm_status pl_plangrm_compile(pl_thread* t, pl_val law, pl_val* out);

/* Native optimizing P6 pipeline; same input/rooting contract as above. */
pl_plangrm_status pl_plangrm_compile_p6(pl_thread* t, pl_val law, pl_val* out);

/* Build-derived cache identity for the native P6 implementation and row ABI. */
const uint8_t* pl_plangrm_p6_identity(void);

#endif
