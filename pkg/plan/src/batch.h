#ifndef PL_BATCH_H
#define PL_BATCH_H
#include "plan/heap.h"

/* Private entries overlay pushes. They are never accepted in input rows. */
enum {
  OP_SLOT_ADD = PL_OP_COUNT,
  OP_SLOT_SUB,
  OP_SLOT_CMP_BR,
  OP_SLOT_CMP_LIT_BR,
  OP_SLOT_SUB_LIT,
  OP_SLOT_ADD_LIT,
  OP_SLOT_ADD_TAIL,
  OP_SLOT_SUB_TAIL,
  OP_SLOT_ADD_LIT_TAIL,
  OP_SLOT_SUB_LIT_TAIL,
  OP_LIT_SLOT_APP,
  PL_DISPATCH_COUNT
};

/* No references to moving values: literals are read from canonical ops. */
typedef struct {
  uint32_t op, arg, aux;
  bool unary_app; /* dispatch a fused literal, argument and APP */
  union {
    uint64_t flags;     /* MK_THK */
    pl_cell app_header; /* PUSH_LIT starting a single-argument application */
  };
} pl_batch_step;
typedef struct pl_batch {
  uint32_t start, end, cells, extra, depth, vars, nsteps;
  bool slot_math;    /* The last two pushes start a fused slot operation. */
  uint8_t slot_rows; /* Count if only slot-based unary rows remain. */
  pl_batch_step* steps;
} pl_batch;

void pl_batch_prepare(pl_code* c, const uint8_t* targets);
void pl_batch_free(pl_code* c);
const pl_batch* pl_batch_at(const pl_code* c, uint32_t pc);
bool pl_batch_reserve(pl_thread* t, pl_frame* fr, const pl_batch* b);
/* OP_BUILD only. On guard failure leave the machine untouched and return
 * start for canonical fallback. Otherwise return the next interpreter PC. */
uint32_t pl_batch_run(pl_thread* t, pl_frame* fr, uint32_t start);
size_t pl_bytecode_width(const pl_op_t* o);
static inline const pl_op_t* pl_batch_ops(const pl_code* c) {
  return c->batch_ops != NULL ? c->batch_ops : c->ops;
}
#endif
