#ifndef PL_BYTEBUFFER_H
#define PL_BYTEBUFFER_H
#include "plan/heap.h"

/* CPU resources are independent of graphics. Calls require normalized data
 * and a host-observed handle row. Borrow locks storage until release; do not
 * allocate PLAN values or park the evaluator while holding a borrow. */
pl_val pl_buffer_call(pl_thread*, const char* name, pl_val handles,
                      pl_val data);
const char* pl_buffer_borrow(pl_thread*, pl_val, size_t offset, size_t count,
                             const uint8_t** bytes);
const char* pl_buffer_borrow_all(pl_thread*, pl_val, const uint8_t** bytes,
                                 size_t* length);
void pl_buffer_release(void);
pl_val pl_buffer_failure(pl_thread*, const char* code);
bool pl_buffer_set_limits(pl_thread*, size_t per_buffer, size_t per_session);
void pl_buffer_shutdown(pl_thread*);
#endif
