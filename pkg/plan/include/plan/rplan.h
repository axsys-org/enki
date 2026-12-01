#ifndef PL_RPLAN_H
#define PL_RPLAN_H

/*
 * Helpers shared by rplan operation bodies and the actor executor.
 * ReadFolder currently lives in op 83, the staging area for provisional
 * primops whose PLAN-level semantics are not yet settled.  Its filesystem
 * work is performed by the executor because its result is a structured row.
 */

#include "plan/heap.h"
#include "plan/value.h"

/* A mount prefix must be canonical, absolute, and disjoint from every entry. */
bool pl_rplan_mount_allowed(pl_file_mounts mounts, const char* prefix);

/* Set once before starting workers in a bundled Unix tool. */
void pl_rplan_unix_tool(void);

/*
 * List a folder visible to `t`.  `path` must be a nat path.  Return false if
 * the listing fails. On success, store the row in out (zero for an empty
 * folder):
 *
 *   (0 (0 is-folder folder-name) ...)
 *
 * `is-folder` is 1 for directories and 0 for every other entry.  Path
 * resolution observes the same mounts or single root as ReadFile.
 */
bool pl_rplan_read_folder(pl_thread* t, pl_val path, pl_val* out);

/* Read a binary file as a balanced BAT, zero on failure. Same jail. */
/* Native adapters share the ReadFile/WriteFile path policy. Caller frees out.
 */
bool pl_rplan_resolve_path(pl_thread* t, const char* path, bool writing,
                           char** out);

pl_val pl_rplan_read_bat(pl_thread* t, pl_val path);

#endif
