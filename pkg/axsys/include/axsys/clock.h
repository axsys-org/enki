#ifndef AX_CLOCK_H
#define AX_CLOCK_H

#include <stdint.h>
#ifndef ENKI_WASM
#include <pthread.h>
#endif

/* Boot-local monotonic clock (never moves backward on wall-clock adjustments).
 */
uint64_t ax_monotonic_ns(void);
uint64_t ax_monotonic_ms(void);

#ifndef ENKI_WASM
/* Wait on cv while holding mu for at most wait_ms milliseconds (bounded
 * internally against timespec overflow). Returns the pthread_cond_*wait code.
 */
int ax_cond_timedwait_ms(pthread_cond_t* cv, pthread_mutex_t* mu,
                         uint64_t wait_ms);
#endif

#endif
