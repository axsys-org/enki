#ifndef PLAN_AOT_H
#define PLAN_AOT_H

#include "plan/bytecode.h"
#include "plan/heap.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AOT-compiled PLAN law entry point.
 * Exact same contract as SLJIT regions: executes supported bytecode ops in
 * native C/arm64, shares t->vstack / t->fstack, never holds GC pointers across
 * returns, and returns either PL_JIT_RETURN or the next bytecode PC to resume
 * in eval.c on any guard failure / unsupported op. */
typedef uint32_t (*pl_aot_fn)(pl_thread* t, pl_frame* fr, uint32_t pc);

typedef struct pl_aot_entry {
  uint8_t hash[32];  /* canonical 32-byte BLAKE3 pin hash */
  uint32_t nops;     /* expected decoded pl_code->nops */
  uint64_t code_fp;  /* structural fingerprint of ops + batches */
  pl_aot_fn fn;      /* native AOT function */
} pl_aot_entry;

/* Register a hash-sorted static table of AOT-compiled laws before execution.
 * Safe to call multiple times (last table wins; table memory must stay static). */
void pl_aot_register(const pl_aot_entry* table, size_t count);

/* Structural fingerprint of a decoded pl_code (independent of runtime addresses
 * and pl_ops table indices). Used to verify AOT entries match decoded bytecode. */
uint64_t pl_aot_code_fingerprint(const pl_code* c);

/* Attach a registered AOT function (if present and fingerprint matches) to a
 * freshly decoded pl_code for pin `hash`. No-op when PL_AOT is not enabled. */
void pl_aot_attach(pl_code* c, const uint8_t hash[32]);

/* Emit a standalone C function for a decoded pl_code into `out`.
 * Returns true if the law had at least one AOT-compilable region and was emitted.
 * `fn_name` is the C identifier (e.g. "aot_0123456789abcdef"). */
bool pl_aot_emit_code(FILE* out, const pl_code* c, const char* fn_name,
                      const char* comment);

/* Runtime AOT diagnostics (when PL_AOT is enabled). */
typedef struct pl_aot_stats {
  uint64_t attached;
  uint64_t mismatched;
  uint64_t entries;
  uint64_t direct_calls;
} pl_aot_stats;

pl_aot_stats pl_aot_get_stats(void);

#ifdef __cplusplus
}
#endif

#endif
