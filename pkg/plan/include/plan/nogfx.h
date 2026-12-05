#ifndef PL_NOGFX_H
#define PL_NOGFX_H
#include "plan/heap.h"
/* Host calls require a mutator scope and normal data, resolved handle rows.
 * Graphics and input calls require the process UI thread. */
pl_val pl_nogfx_call(pl_thread*, const char*, pl_val handles, pl_val data);
bool pl_nogfx_service(pl_thread*, const char*, pl_val handles, pl_val data,
                      pl_val* result);
bool pl_nogfx_name(pl_val name, char out[80]);
bool pl_is_nogfx_handle(pl_val);
void pl_nogfx_poll(void);
void pl_nogfx_shutdown(pl_thread*);
#endif
