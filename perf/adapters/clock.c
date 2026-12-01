#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <stdint.h>
#include <caml/mlvalues.h>
CAMLprim value perf_now(value unit) {
  (void)unit;
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t))
    return Val_long(0);
  return Val_long((int64_t)t.tv_sec * INT64_C(1000000000) + t.tv_nsec);
}
