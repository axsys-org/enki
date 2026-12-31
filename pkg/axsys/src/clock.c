#include "axsys/clock.h"

#include <time.h>

uint64_t ax_monotonic_ns(void) {
  struct timespec ts = {0};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0)
    return 0;
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

uint64_t ax_monotonic_ms(void) {
  return ax_monotonic_ns() / UINT64_C(1000000);
}

#ifndef ENKI_WASM
int ax_cond_timedwait_ms(pthread_cond_t* cv, pthread_mutex_t* mu,
                         uint64_t wait_ms) {
  if (wait_ms > UINT64_C(3600) * 1000u)
    wait_ms = UINT64_C(3600) * 1000u;
#ifdef __APPLE__
  struct timespec rel = {
      .tv_sec = (time_t)(wait_ms / 1000u),
      .tv_nsec = (long)((wait_ms % 1000u) * UINT64_C(1000000)),
  };
  return pthread_cond_timedwait_relative_np(cv, mu, &rel);
#else
  struct timespec abs_ts = {0};
  clock_gettime(CLOCK_REALTIME, &abs_ts);
  uint64_t nsec =
      (uint64_t)abs_ts.tv_nsec + (wait_ms % 1000u) * UINT64_C(1000000);
  abs_ts.tv_sec += (time_t)(wait_ms / 1000u) + (time_t)(nsec / 1000000000u);
  abs_ts.tv_nsec = (long)(nsec % 1000000000u);
  return pthread_cond_timedwait(cv, mu, &abs_ts);
#endif
}
#endif
