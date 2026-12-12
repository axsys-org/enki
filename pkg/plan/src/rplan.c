#include "plan/bat.h"
#include <blake3.h>
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>
#include <sodium.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <inttypes.h>
#include <dirent.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <poll.h>
#include <sys/inotify.h>
#endif

#include "axsys/allocator.h"
#include "axsys/ds.h"
#include "axsys/fd.h"
#include "axsys/util.h"
#include "internal.h"
#include "plan/canon.h"
#include "plan/nat.h"
#include "plan/store.h"
#include "silo_internal.h"
#include "store_internal.h"
#include "plan/rplan.h"
#include "plan/store.h"
#include "plan/xtract.h"

/*
 * op 82: rplan I/O, gated on RPLAN mode (checked in eval.c before
 * dispatch).  Sockets live in a process-global fd handle table; the
 * byte conventions follow the Haskell reference, which the reaver
 * sources rely on:
 *
 *   - Input / ReadFile / Read return "bars": the data bytes followed by
 *     a 0x01 terminator byte (bytesBar), so the consumer can recover
 *     the length (reaver: bytes-size = Dec (Bytes b)).
 *   - Output / Warn / Write take bars and strip the top byte (natBytes).
 *   - Print takes a plain string nat and writes every byte (natStr).
 *
 * Actor ops (Spawn/Send/SendCaps/Recv/CloseHandle) are coordination
 * effects: their bodies below only validate the forced args and rebuild
 * the request spine [OpName, args…]; the machine parks it in
 * t->blocked_on and suspends with PL_RUN_BLOCKED (eval.c op_body).
 * Servicing — mailboxes, handle tables, spawning — belongs to the
 * executor, which deposits the response with pl_thread_deposit.
 */

#define ARG(i) (t->vstack[ab + (i)])

static bool unix_tool;

void pl_rplan_unix_tool(void) {
  unix_tool = true;
}

static int rp_write_all(pl_thread* t, int fd, const uint8_t* bytes,
                        size_t len) {
  pl_store* s = pl_heap_store(t->heap);
  size_t off = 0;
  while (off < len) {
    pl_store_mutator_park(s); /* bytes belong to a rooted argument */
    ssize_t r = write(fd, bytes + off, len - off);
    pl_store_mutator_unpark(s);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EPIPE && unix_tool)
        _exit(0);
      return -1;
    }
    if (r == 0) {
      errno = EIO;
      return -1;
    }
    off += (size_t)r;
  }
  return 0;
}

static int rp_read_all(int fd, uint8_t* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t r = read(fd, buf + off, len - off);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (r == 0)
      break;
    off += (size_t)r;
  }
  return 0;
}

/* Materialize a nat's bytes (malloc'd; caller frees).  drop_top drops
 * the highest byte — the reference natBytes, inverse of bytesBar. */
static uint8_t* rp_nat_bytes(pl_val v, bool drop_top, size_t* out_n) {
  size_t n = pl_nat_byte_len(v);
  if (drop_top && n > 0)
    n -= 1;
  uint8_t* b = malloc(n ? n : 1);
  ax_assume(b != NULL, "oom");
  for (size_t i = 0; i < n; i++)
    b[i] = pl_nat_byte_at(v, i);
  *out_n = n;
  return b;
}

/* NUL-terminated path string from a nat (malloc'd). */
static char* rp_nat_path(pl_val v) {
  size_t n = pl_nat_byte_len(v);
  char* p = malloc(n + 1);
  ax_assume(p != NULL, "oom");
  for (size_t i = 0; i < n; i++)
    p[i] = (char)pl_nat_byte_at(v, i);
  p[n] = '\0';
  return p;
}

static char* rp_strdup(const char* s) {
  size_t n = strlen(s);
  char* out = malloc(n + 1);
  ax_assume(out != NULL, "oom");
  memcpy(out, s, n + 1);
  return out;
}

static char* rp_join_path(const char* root, const char* path) {
  size_t rn = strlen(root);
  size_t pn = strlen(path);
  bool slash = rn > 0 && root[rn - 1] == '/';
  char* out = malloc(rn + (slash ? 0 : 1) + pn + 1);
  ax_assume(out != NULL, "oom");
  memcpy(out, root, rn);
  size_t off = rn;
  if (!slash)
    out[off++] = '/';
  memcpy(out + off, path, pn + 1);
  return out;
}

static bool rp_path_under_root(const char* root, const char* path) {
  if (strcmp(root, "/") == 0)
    return true;
  size_t rn = strlen(root);
  return strncmp(path, root, rn) == 0 && (path[rn] == '\0' || path[rn] == '/');
}

/* Canonical virtual names have one leading slash. Never walk through ".."
 * when selecting a mount, even if the resulting path would be inside it. */
static char* rp_virtual_path(const char* path) {
  char* name = malloc(strlen(path) + 2);
  ax_assume(name != NULL, "oom");
  size_t n = 0;
  while (*path) {
    if (*path == '/') {
      path++;
      continue;
    }
    size_t len = strcspn(path, "/");
    if (len == 2 && memcmp(path, "..", 2) == 0) {
      free(name);
      return NULL;
    }
    if (len != 1 || *path != '.') {
      name[n++] = '/';
      memcpy(name + n, path, len);
      n += len;
    }
    path += len;
  }
  if (!n)
    name[n++] = '/';
  name[n] = 0;
  return name;
}

bool pl_rplan_mount_allowed(pl_file_mounts mounts, const char* prefix) {
  char* name = rp_virtual_path(prefix);
  bool valid = name && strcmp(prefix, name) == 0;
  free(name);
  for (size_t i = 0; valid && i < mounts.count; i++) {
    const char* other = mounts.entries[i].prefix;
    valid = !rp_path_under_root(other, prefix) &&
            !rp_path_under_root(prefix, other);
  }
  return valid;
}

/* name is canonical. The suffix is relative to the selected physical root. */
static const pl_file_mount*
rp_find_mount(pl_file_mounts mounts, const char* name, const char** suffix) {
  for (size_t i = mounts.count; i > 0; i--) {
    const pl_file_mount* m = &mounts.entries[i - 1];
    if (rp_path_under_root(m->prefix, name)) {
      const char* rest = name + strlen(m->prefix);
      *suffix = *rest == '/' ? rest + 1 : rest;
      return m;
    }
  }
  return NULL;
}

static bool rp_resolve_read_path(const char* root, const char* arg_path,
                                 char** out_path) {
  if (!root) {
    *out_path = rp_strdup(arg_path);
    return true;
  }
  char* joined = rp_join_path(root, arg_path);
  char* resolved = realpath(joined, NULL);
  free(joined);
  if (!resolved || !rp_path_under_root(root, resolved)) {
    free(resolved);
    return false;
  }
  *out_path = resolved;
  return true;
}

static bool rp_split_write_path(const char* arg_path, char** out_dir,
                                char** out_base) {
  char* dir_buf = rp_strdup(arg_path);
  char* base_buf = rp_strdup(arg_path);
  const char* dir_part = dirname(dir_buf);
  const char* base_part = basename(base_buf);
  bool ok = base_part[0] != '\0' && strcmp(base_part, ".") != 0 &&
            strcmp(base_part, "..") != 0;
  if (ok) {
    *out_dir = rp_strdup(dir_part);
    *out_base = rp_strdup(base_part);
  }
  free(dir_buf);
  free(base_buf);
  return ok;
}

static bool rp_resolve_write_path(const char* root, const char* arg_path,
                                  char** out_path) {
  char* dir_path = NULL;
  char* base_path = NULL;
  char* resolved_dir = NULL;
  char* candidate = NULL;
  char* resolved_target = NULL;
  bool res = false;

  if (!rp_split_write_path(arg_path, &dir_path, &base_path))
    goto cleanup;

  if (!rp_resolve_read_path(root, dir_path, &resolved_dir))
    goto cleanup;

  candidate = rp_join_path(resolved_dir, base_path);
  if (!root) {
    *out_path = candidate;
    candidate = NULL;
    res = true;
    goto cleanup;
  }

  errno = 0;
  resolved_target = realpath(candidate, NULL);
  if (resolved_target != NULL) {
    if (!rp_path_under_root(root, resolved_target))
      goto cleanup;
    *out_path = resolved_target;
    resolved_target = NULL;
    res = true;
    goto cleanup;
  }

  if (errno == ENOENT) {
    struct stat st;
    if (lstat(candidate, &st) < 0 && errno == ENOENT) {
      *out_path = candidate;
      candidate = NULL;
      res = true;
    }
  }

cleanup:
  free(dir_path);
  free(base_path);
  free(resolved_dir);
  free(candidate);
  free(resolved_target);
  return res;
}

bool pl_rplan_resolve_path(pl_thread* t, const char* path, bool writing,
                           char** out) {
  char* owned = NULL;
  const char* root = NULL;
  if (t->rplan_file_mounts.count) {
    owned = rp_virtual_path(path);
    const pl_file_mount* m =
        owned ? rp_find_mount(t->rplan_file_mounts, owned, &path) : NULL;
    if (!m || (writing && !*path)) {
      free(owned);
      return false;
    }
    root = m->root;
  } else if (t->rplan_file_root_c && *t->rplan_file_root_c) {
    owned = realpath(t->rplan_file_root_c, NULL);
    if (!owned)
      return false;
    root = owned;
  }
  bool ok = writing ? rp_resolve_write_path(root, path, out)
                    : rp_resolve_read_path(root, path, out);
  free(owned);
  return ok;
}

/* bytesBar: the data bytes followed by a 0x01 terminator. */
static pl_val rp_bar(pl_thread* t, const uint8_t* b, size_t n) {
  uint8_t* bar = malloc(n + 1);
  ax_assume(bar != NULL, "oom");
  memcpy(bar, b, n);
  bar[n] = 0x01;
  pl_val out = pl_nat_from_bytes(t, bar, n + 1);
  free(bar);
  return out;
}

/* Pattern `N x`: the reference rplan errors on non-nat where it
 * pattern-matches a nat constructor. */
static pl_val rp_want_nat(pl_thread* t, pl_val v) {
  if (!pl_is_nat(v))
    pl_raise_msg(t, "unknown actor/net op");
  return v;
}

/* ── Console ───────────────────────────────────────────────────────────── */

pl_val pl_op82_input(pl_thread* t, size_t ab) {
  uint64_t n = pl_nat_u64_clamp(pl_nat_coerce(ARG(0)));
  if (n > (1u << 26))
    n = 1u << 26;
  uint8_t* buf = malloc(n ? n : 1);
  ax_assume(buf != NULL, "oom");
  int fd;
  if (ax_fd_acquire(STDIN_FILENO, &fd) < 0) {
    free(buf);
    pl_raise_msg(t, "Input: closed");
  }
  ssize_t r;
  do {
    r = read(fd, buf, n);
  } while (r < 0 && errno == EINTR);
  int read_errno = errno;
  (void)ax_fd_release(STDIN_FILENO);
  errno = read_errno;
  if (r < 0) {
    free(buf);
    pl_raise_msg(t, "Input: read failed");
  }
  pl_val out = rp_bar(t, buf, (size_t)r);
  free(buf);
  return out;
}

static pl_val rp_output_fd(pl_thread* t, size_t ab, size_t handle) {
  size_t n;
  uint8_t* b = rp_nat_bytes(pl_nat_coerce(ARG(0)), true, &n);
  int fd;
  if (ax_fd_acquire(handle, &fd) < 0) {
    free(b);
    pl_raise_msg(t, "Output: closed");
  }
  int rc = rp_write_all(t, fd, b, n);
  int write_errno = errno;
  (void)ax_fd_release(handle);
  errno = write_errno;
  free(b);
  if (rc < 0)
    pl_raise_msg(t, "Output: write failed");
  return 0;
}

pl_val pl_op82_output(pl_thread* t, size_t ab) {
  return rp_output_fd(t, ab, (size_t)STDOUT_FILENO);
}

pl_val pl_op82_warn(pl_thread* t, size_t ab) {
  return rp_output_fd(t, ab, (size_t)STDERR_FILENO);
}

pl_val pl_op82_print(pl_thread* t, size_t ab) {
  size_t n;
  uint8_t* b = rp_nat_bytes(rp_want_nat(t, ARG(0)), false, &n);
  int fd;
  if (ax_fd_acquire(STDOUT_FILENO, &fd) < 0) {
    free(b);
    pl_raise_msg(t, "Print: closed");
  }
  int rc = rp_write_all(t, fd, b, n);
  int write_errno = errno;
  (void)ax_fd_release(STDOUT_FILENO);
  errno = write_errno;
  free(b);
  if (rc < 0)
    pl_raise_msg(t, "Print: write failed");
  return 0;
}

/* ── Files ─────────────────────────────────────────────────────────────── */

pl_val pl_op82_read_file(pl_thread* t, size_t ab) {
  char* arg_path = rp_nat_path(rp_want_nat(t, ARG(0)));
  char* path = NULL;
  if (!pl_rplan_resolve_path(t, arg_path, false, &path)) {
    free(arg_path);
    return 0;
  }
  free(arg_path);
  int fd = open(path, O_RDONLY);
  free(path);
  if (fd < 0)
    return 0;
  struct stat st;
  if (fstat(fd, &st) < 0 || st.st_size < 0) {
    close(fd);
    return 0;
  }
  size_t size = (size_t)st.st_size;
  uint8_t* buf = malloc(size ? size : 1);
  ax_assume(buf != NULL, "oom");
  if (rp_read_all(fd, buf, size) < 0) {
    close(fd);
    free(buf);
    return 0;
  }
  close(fd);
  pl_val out = rp_bar(t, buf, size);
  free(buf);
  return out;
}

/* Read bounded chunks, preserving binary lengths and the ReadFile jail.
 * Pairwise joins keep the produced BAT balanced. No full-file C buffer. */
pl_val pl_rplan_read_bat(pl_thread* t, pl_val path_v) {
  char* arg = rp_nat_path(rp_want_nat(t, path_v));
  char* path = NULL;
  bool resolved = pl_rplan_resolve_path(t, arg, false, &path);
  free(arg);
  if (!resolved)
    return 0;
  int fd = open(path, O_RDONLY);
  free(path);
  if (fd < 0)
    return 0;
  uint8_t* buf = malloc(PL_BAT_CHUNK_BYTES);
  ax_assume(buf != NULL, "oom");
  size_t base = t->vsp;
  bool failed = false, eof = false;
  while (!eof && !failed) {
    size_t n = 0;
    while (n < PL_BAT_CHUNK_BYTES) {
      ssize_t r = read(fd, buf + n, PL_BAT_CHUNK_BYTES - n);
      if (r < 0) {
        if (errno == EINTR)
          continue;
        failed = true;
        break;
      }
      if (r == 0) {
        eof = true;
        break;
      }
      n += (size_t)r;
    }
    if (!failed && (n || t->vsp == base))
      pl_vpush(t, pl_bat_chunk(t, buf, n));
  }
  close(fd);
  free(buf);
  if (failed) {
    t->vsp = base;
    return 0;
  }
  while (t->vsp - base > 1) {
    size_t end = t->vsp, dst = base;
    for (size_t i = base; i < end; i += 2) {
      pl_val v = t->vstack[i];
      if (i + 1 < end)
        v = pl_bat_join(t, v, t->vstack[i + 1]);
      t->vstack[dst++] = v;
    }
    t->vsp = dst;
  }
  pl_val out = t->vstack[base];
  t->vsp = base;
  return out;
}

typedef struct rp_folder_item {
  char* name;
  bool is_folder;
} rp_folder_item;

static void rp_folder_items_free(rp_folder_item* items, size_t n) {
  for (size_t i = 0; i < n; i++)
    free(items[i].name);
  free(items);
}

/* List names first, keeping the directory stream out of the PLAN allocation
 * window.  fstatat follows symlinks, matching doesDirectoryExist in the
 * reference implementation. */
static bool rp_folder_items_read(const char* path, rp_folder_item** out_items,
                                 size_t* out_n) {
  DIR* dir = opendir(path);
  if (dir == NULL)
    return false;

  rp_folder_item* items = NULL;
  size_t n = 0, cap = 0;
  int fd = dirfd(dir);
  bool ok = true;
  for (;;) {
    errno = 0;
    struct dirent* ent = readdir(dir);
    if (ent == NULL) {
      if (errno != 0)
        ok = false;
      break;
    }
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    if (n >= UINT32_MAX - 2) {
      ok = false; /* the enclosing PLAN row would not fit */
      break;
    }
    if (n == cap) {
      size_t next = cap == 0 ? 16 : cap * 2;
      if (next < cap || next > SIZE_MAX / sizeof(*items)) {
        ok = false;
        break;
      }
      rp_folder_item* grown = realloc(items, next * sizeof(*items));
      ax_assume(grown != NULL, "oom");
      items = grown;
      cap = next;
    }
    struct stat st;
    items[n].is_folder =
        fd >= 0 && fstatat(fd, ent->d_name, &st, 0) == 0 && S_ISDIR(st.st_mode);
    items[n].name = rp_strdup(ent->d_name);
    n++;
  }
  if (closedir(dir) != 0)
    ok = false;
  if (!ok) {
    rp_folder_items_free(items, n);
    return false;
  }
  *out_items = items;
  *out_n = n;
  return true;
}

/* Build the row with every intermediate rooted on the value stack: both
 * pl_nat_from_bytes and the APP constructors may collect. */
static pl_val rp_folder_row(pl_thread* t, const rp_folder_item* items,
                            uint32_t n) {
  if (n == 0)
    return 0;
  size_t base = t->vsp;
  for (uint32_t i = 0; i < n; i++) {
    pl_vpush(t, items[i].is_folder ? 1 : 0);
    pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)items[i].name,
                                  strlen(items[i].name)));
    pl_gc_reserve(t, PL_APP_CELLS(2));
    PL_GC_FORBID(t);
    pl_val item = pl_mk_app_from(t, 0, 2, &t->vstack[t->vsp - 2]);
    PL_GC_ALLOW(t);
    t->vsp -= 2;
    pl_vpush(t, item);
  }
  pl_gc_reserve(t, PL_APP_CELLS(n));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, n, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

/* List the next component of each descendant mount. Sibling mounts such as
 * /src/app and /src/lib contribute a single "src" entry to /. */
static bool rp_virtual_folder(pl_thread* t, const char* path, pl_val* out) {
  pl_file_mounts mounts = t->rplan_file_mounts;
  char* name = rp_virtual_path(path);
  if (!name)
    return false;
  rp_folder_item* items = calloc(mounts.count, sizeof(*items));
  ax_assume(items != NULL, "oom");
  size_t n = 0;
  for (size_t i = mounts.count; i > 0; i--) {
    const char* prefix = mounts.entries[i - 1].prefix;
    if (!rp_path_under_root(name, prefix) || strcmp(name, prefix) == 0)
      continue;
    const char* child = prefix + strlen(name);
    if (*child == '/')
      child++;
    size_t len = strcspn(child, "/");
    size_t j = 0;
    while (j < n && (strlen(items[j].name) != len ||
                     memcmp(items[j].name, child, len) != 0))
      j++;
    if (j == n) {
      items[n].name = strndup(child, len);
      ax_assume(items[n].name != NULL, "oom");
      items[n++].is_folder = true;
    }
  }
  free(name);
  if (n > 0)
    *out = rp_folder_row(t, items, (uint32_t)n);
  rp_folder_items_free(items, n);
  return n > 0;
}

bool pl_rplan_read_folder(pl_thread* t, pl_val path_v, pl_val* out) {
  char* arg_path = rp_nat_path(rp_want_nat(t, path_v));
  char* path = NULL;
  if (!pl_rplan_resolve_path(t, arg_path, false, &path)) {
    bool ok = t->rplan_file_mounts.count && rp_virtual_folder(t, arg_path, out);
    free(arg_path);
    return ok;
  }
  free(arg_path);

  rp_folder_item* items = NULL;
  size_t n = 0;
  bool ok = rp_folder_items_read(path, &items, &n);
  free(path);
  if (!ok)
    return false;
  *out = rp_folder_row(t, items, (uint32_t)n);
  rp_folder_items_free(items, n);
  return true;
}

pl_val pl_op82_write_file(pl_thread* t, size_t ab) {
  char* arg_path = rp_nat_path(rp_want_nat(t, ARG(0)));
  char* path = NULL;
  bool res = pl_rplan_resolve_path(t, arg_path, true, &path);
  if (!res) {
    fprintf(stderr, "Failed to canonise %s\n", arg_path);
    free(arg_path);
    return 0;
  }
  free(arg_path);
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    perror("WriteFile: open");
    free(path);
    return 0;
  }
  free(path);
  size_t n;
  uint8_t* b = rp_nat_bytes(rp_want_nat(t, ARG(1)), true, &n);
  int rc = rp_write_all(t, fd, b, n);
  free(b);
  if (rc < 0) {
    perror("failed to write file");
    pl_raise_msg(t, "WriteFile: failed to write file");
  }
  ax_assume(0 == close(fd), "failed to close file");
  return 1;
}

pl_val pl_op82_stamp(pl_thread* t, size_t ab) {
  char* arg_path = rp_nat_path(rp_want_nat(t, ARG(0)));
  char* path;
  bool resolved = pl_rplan_resolve_path(t, arg_path, false, &path);
  free(arg_path);
  if (!resolved) {
    return 0;
  }
  struct stat st;
  int rc = stat(path, &st);

  free(path);
  if (rc < 0) {
    perror("stamp");
    return 0;
  }
  return (pl_val)(uint64_t)st.st_mtime;
}

pl_val pl_op82_now(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  struct timespec now;
  if (clock_gettime(CLOCK_REALTIME, &now) != 0)
    pl_raise_msg(t, "Now: clock failed");

  uint64_t sec = (uint64_t)now.tv_sec;
  uint64_t nsec = (uint64_t)now.tv_nsec;
  if (sec > (UINT64_MAX - nsec) / UINT64_C(1000000000))
    pl_raise_msg(t, "Now: timestamp overflow");

  uint64_t instant = sec * UINT64_C(1000000000) + nsec;
  pl_gc_reserve(t, PL_NAT_CELLS(1));
  return pl_mk_nat_u64(t, instant);
}

/* ── Sockets / descriptors (handles via the global fd table) ───────────── */

pl_val pl_op82_closefd(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  int rc = ax_fd_close((size_t)h);
  if (rc < 0) {
    perror("bad handle");
    pl_raise_msg(t, "CloseFd: bad handle");
  }
  return 0;
}

static void* get_in_addr(struct sockaddr* sa) {
  if (sa->sa_family == AF_INET) {
    return &(((struct sockaddr_in*)sa)->sin_addr);
  }

  return &(((struct sockaddr_in6*)sa)->sin6_addr);
}

pl_val pl_op82_connect(pl_thread* t, size_t ab) {
  int fd = -1;
  const char* err_reason = NULL;
  char s[INET6_ADDRSTRLEN];
  struct addrinfo hints, *servinfo, *cur;

  bool is_dns = rp_want_nat(t, ARG(0)) == 1 ? true : false;
  uint64_t port = pl_nat_u64_clamp(rp_want_nat(t, ARG(2)));
  char* host = pl_nat_to_cstr(ax_allocator_system(), rp_want_nat(t, ARG(1)));

  servinfo = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (!is_dns)
    hints.ai_flags = AI_NUMERICHOST;
  char port_c[20];
  snprintf(port_c, sizeof(port_c), "%" PRIu64, port);
  int rc = getaddrinfo(host, port_c, &hints, &servinfo);
  if (rc != 0) {
    err_reason = gai_strerror(rc);
    goto cleanup;
  }
  for (cur = servinfo; cur != NULL; cur = cur->ai_next) {
    if ((fd = socket(cur->ai_family, cur->ai_socktype, cur->ai_protocol)) ==
        -1) {
      perror("connect: socket");
      continue;
    }

    inet_ntop(cur->ai_family, get_in_addr((struct sockaddr*)cur->ai_addr), s,
              sizeof(s));

    if (connect(fd, cur->ai_addr, cur->ai_addrlen) == -1) {
      perror("connect: syscall");
      close(fd);
      continue;
    }

    break;
  }
  if (cur == NULL) {
    err_reason = "connect: failed";
    goto cleanup;
  }

cleanup:
  freeaddrinfo(servinfo);
  ax_free(ax_allocator_system(), host);
  if (err_reason) {
    if (fd >= 0)
      close(fd);
    pl_raise_msg(t, err_reason);
  } else if (fd >= 0) {
    size_t h = ax_fd_add(fd);
    if (h == AX_FD_INVALID) {
      close(fd);
      pl_raise_msg(t, "Connect: fd table full");
    }
    return (pl_val)h;
  } else {
    pl_raise_msg(t, "Connect: bad fd");
  }
}

pl_val pl_op82_listen(pl_thread* t, size_t ab) {
  uint64_t port = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    perror("socket failed");
    pl_raise_msg(t, "Listen: socket failed");
  }
  int yes = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
    close(fd);
    perror("setsockopt failed");
    pl_raise_msg(t, "Listen: setsockopt failed");
  }
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons((uint16_t)port);
  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
      listen(fd, 128) < 0) {
    close(fd);
    perror("bind/listen failed");
    pl_raise_msg(t, "Listen: bind/listen failed");
  }
  size_t h = ax_fd_add(fd);
  if (h == AX_FD_INVALID) {
    close(fd);
    pl_raise_msg(t, "Listen: fd table full");
  }
  return (pl_val)h;
}

pl_val pl_op82_accept(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  int listen_fd;
  if (ax_fd_acquire((size_t)h, &listen_fd) < 0)
    pl_raise_msg(t, "Accept: bad handle");
  pl_store_mutator_park(pl_heap_store(t->heap));
  int client_fd = accept(listen_fd, NULL, NULL);
  pl_store_mutator_unpark(pl_heap_store(t->heap));
  int accept_errno = errno;
  (void)ax_fd_release((size_t)h);
  errno = accept_errno;
  if (client_fd < 0)
    pl_raise_msg(t, "Accept: accept failed");
  size_t ch = ax_fd_add(client_fd);
  if (ch == AX_FD_INVALID) {
    close(client_fd);
    pl_raise_msg(t, "Accept: fd table full");
  }
  return (pl_val)ch;
}

pl_val pl_op82_read(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  uint64_t n = pl_nat_u64_clamp(rp_want_nat(t, ARG(1)));
  if (n > (1u << 26))
    n = 1u << 26;
  int fd;
  if (ax_fd_acquire((size_t)h, &fd) < 0)
    pl_raise_msg(t, "Read: bad handle");
  uint8_t* buf = malloc(n ? n : 1);
  ax_assume(buf != NULL, "oom");
  ssize_t r;
  pl_store_mutator_park(pl_heap_store(t->heap));
  do {
    r = read(fd, buf, n);
  } while (r < 0 && errno == EINTR);
  int read_errno = errno;
  pl_store_mutator_unpark(pl_heap_store(t->heap));
  (void)ax_fd_release((size_t)h);
  errno = read_errno;
  if (r < 0) {
    free(buf);
    pl_raise_msg(t, "Read: read failed");
  }
  if (r == 0) {
    free(buf);
    return 0; /* reference: empty read is N 0, not an empty bar */
  }
  pl_val out = rp_bar(t, buf, (size_t)r);
  free(buf);
  return out;
}

pl_val pl_op82_write(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  rp_want_nat(t, ARG(1));
  int fd;
  if (ax_fd_acquire((size_t)h, &fd) < 0)
    pl_raise_msg(t, "Write: bad handle");
  size_t n;
  uint8_t* b = rp_nat_bytes(ARG(1), true, &n);
  int rc = rp_write_all(t, fd, b, n);
  int write_errno = errno;
  (void)ax_fd_release((size_t)h);
  errno = write_errno;
  free(b);
  if (rc < 0)
    pl_raise_msg(t, "Write: write failed");
  return 0;
}

/* ── Folder changes ────────────────────────────────────────────────────── */

/* A watcher says when a folder it watches may have changed.  The caller makes
 * the watcher, adds its folders, looks at them, and then waits: a change
 * between the look and the wait is kept for the wait.  A report is a reason to
 * look, not a statement of what changed.
 *
 * Linux reports changes through inotify.  A host with no such source reports
 * a possible change after a short wait, so the caller looks at a fixed rate. */

#define RP_WATCH_FALLBACK_MS 50

/* Watch 0 -> watcher handle.  CloseFd ends the watcher. */
pl_val pl_op82_watch(pl_thread* t, size_t ab) {
  if (rp_want_nat(t, ARG(0)) != 0)
    pl_raise_msg(t, "Watch: the argument must be 0");
#ifdef __linux__
  int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
#else
  int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
#endif
  if (fd < 0)
    pl_raise_msg(t, "Watch: no watcher");
  size_t h = ax_fd_add(fd);
  if (h == AX_FD_INVALID) {
    close(fd);
    pl_raise_msg(t, "Watch: fd table full");
  }
  return (pl_val)h;
}

/* WatchAdd watcher path -> 1 when the folder at path is watched, else 0.
 * The path is resolved like a file that is read.  Folders below it are not
 * watched.  A handle that is no watcher gives 0: an actor may add a folder to
 * the watcher that another actor waits on, and that actor may have ended the
 * watcher. */
pl_val pl_op82_watch_add(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  char* arg_path = rp_nat_path(rp_want_nat(t, ARG(1)));
  char* path;
  bool resolved = pl_rplan_resolve_path(t, arg_path, false, &path);
  free(arg_path);
  if (!resolved)
    return 0;
  int fd;
  if (ax_fd_acquire((size_t)h, &fd) < 0) {
    free(path);
    return 0;
  }
#ifdef __linux__
  bool ok =
      inotify_add_watch(fd, path,
                        IN_ONLYDIR | IN_CLOSE_WRITE | IN_MODIFY | IN_ATTRIB |
                            IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                            IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF) >= 0;
#else
  struct stat st;
  bool ok = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
  (void)ax_fd_release((size_t)h);
  free(path);
  return ok ? 1 : 0;
}

/* WatchWait watcher milliseconds -> 1 when a watched folder may have changed,
 * 0 when the time passed first.  A count above one minute waits one minute.
 * It waits on the calling actor's own thread, like Accept. */
pl_val pl_op82_watch_wait(pl_thread* t, size_t ab) {
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  uint64_t ms = pl_nat_u64_clamp(rp_want_nat(t, ARG(1)));
  if (ms > 60000)
    ms = 60000;
  int fd;
  if (ax_fd_acquire((size_t)h, &fd) < 0)
    pl_raise_msg(t, "WatchWait: bad handle");
  bool changed = false;
  pl_store_mutator_park(pl_heap_store(t->heap));
#ifdef __linux__
  struct pollfd waited = {.fd = fd, .events = POLLIN};
  int rc;
  do {
    rc = poll(&waited, 1, (int)ms);
  } while (rc < 0 && errno == EINTR);
  if (rc != 0) {
    /* Every event that waits is one report. */
    changed = true;
    char events[4096];
    while (read(fd, events, sizeof(events)) > 0) {
    }
  }
#else
  if (ms > RP_WATCH_FALLBACK_MS)
    ms = RP_WATCH_FALLBACK_MS;
  struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)ms * 1000000L};
  struct timespec rem;
  while (nanosleep(&ts, &rem) == -1 && errno == EINTR)
    ts = rem;
  changed = true;
#endif
  pl_store_mutator_unpark(pl_heap_store(t->heap));
  (void)ax_fd_release((size_t)h);
  return changed ? 1 : 0;
}

/* ── Actors: coordination effects (see header comment) ─────────────────── */

/* Rebuild the request spine [OpName, args…] from the unapp'd op row on
 * the value stack (name at ab-1, argc args from ab).  Strict args are
 * already forced; the rest stay lazy until the executor services them. */
static pl_val rp_request(pl_thread* t, size_t ab, uint32_t argc) {
  pl_gc_reserve(t, PL_APP_CELLS(argc));
  PL_GC_FORBID(t);
  pl_val r = pl_mk_app_from(t, t->vstack[ab - 1], argc, &t->vstack[ab]);
  PL_GC_ALLOW(t);
  return r;
}

pl_val pl_op82_spawn(pl_thread* t, size_t ab) {
  return rp_request(t, ab, 1); /* fn is taken unevaluated */
}

pl_val pl_op82_send(pl_thread* t, size_t ab) {
  return rp_request(t, ab, 2);
}

pl_val pl_op82_send_caps(pl_thread* t, size_t ab) {
  return rp_request(t, ab, 3);
}

pl_val pl_op82_recv(pl_thread* t, size_t ab) {
  if (ARG(0) != 0) /* the reference accepts only the literal nat 0 */
    pl_raise_msg(t, "unknown actor/net op");
  return rp_request(t, ab, 1);
}

pl_val pl_op82_close_handle(pl_thread* t, size_t ab) {
  return rp_request(t, ab, 1);
}

/* ── op 83: structured drivers ─────────────────────────────────────────── */

pl_val pl_op83_read_bat(pl_thread* t, size_t ab) {
  rp_want_nat(t, ARG(0));
  return rp_request(t, ab, 1);
}

pl_val pl_op83_read_folder(pl_thread* t, size_t ab) {
  rp_want_nat(t, ARG(0));
  return rp_request(t, ab, 1);
}

pl_val pl_op83_fetch(pl_thread* t, size_t ab) {
  /* req and cfg are deep-normalized by the machine before the body runs;
   * all shape/URL validation happens at service time in pkg/enki (libcurl
   * stays out of the plan layer). */
  return rp_request(t, ab, 2);
}

pl_val pl_op83_sleep(pl_thread* t, size_t ab) {
  /* Seconds in arg 0; the wait happens at service time in pkg/enki.  Here we
   * only validate the (forced) arg and park as a coordination request. */
  rp_want_nat(t, ARG(0));
  return rp_request(t, ab, 1);
}

/* ── op 83: deterministic cryptography ────────────────────────────────── */

/* Validation and backend failures are PLAN exceptions, so Try can recover.
 * The payload is a plain string nat (as with Throw), not a byte bar. */
[[noreturn]] static void rp_crypto_raise(pl_thread* t, const char* message) {
  pl_raise(t, pl_nat_from_bytes(t, (const uint8_t*)message, strlen(message)));
}

/* All byte strings are canonical bars (payload followed by 0x01).  Unlike
 * the permissive I/O decoder, crypto rejects missing/incorrect terminators.
 * In particular, 1 is the empty message and 0 is not a valid bar. */
static bool rp_crypto_bar_size(pl_val v, size_t* len) {
  if (!pl_is_nat(v))
    return false;
  size_t n = pl_nat_byte_len(v);
  if (n == 0 || pl_nat_byte_at(v, n - 1) != 1)
    return false;
  *len = n - 1;
  return true;
}

static void rp_crypto_copy(pl_val v, uint8_t* out, size_t n) {
  for (size_t i = 0; i < n; i++)
    out[i] = pl_nat_byte_at(v, i);
}

/* Stack-allocated fixed-size byte bar (<= 64 payload bytes), zeroed after
 * copying into the PLAN heap so secret keys never touch malloc'd memory. */
static pl_val rp_crypto_bar(pl_thread* t, const uint8_t* b, size_t n) {
  uint8_t bar[65];
  ax_assume(n <= 64, "fixed crypto bar too large");
  memcpy(bar, b, n);
  bar[n] = 0x01;
  pl_val out = pl_nat_from_bytes(t, bar, n + 1);
  sodium_memzero(bar, n + 1);
  return out;
}

static pthread_once_t rp_sodium_once = PTHREAD_ONCE_INIT;
static int rp_sodium_status = -1;

static void rp_sodium_init(void) {
  rp_sodium_status = sodium_init();
}

static void rp_crypto_init(pl_thread* t) {
  if (pthread_once(&rp_sodium_once, rp_sodium_init) != 0 ||
      rp_sodium_status < 0)
    rp_crypto_raise(t, "crypto: sodium initialization failed");
}

pl_val pl_op83_blake3(pl_thread* t, size_t ab) {
  size_t n;
  if (!rp_crypto_bar_size(ARG(0), &n))
    rp_crypto_raise(t, "Blake3: expected a byte bar");
  uint8_t* message = rp_nat_bytes(ARG(0), true, &n);
  uint8_t digest[BLAKE3_OUT_LEN];
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, message, n);
  blake3_hasher_finalize(&hasher, digest, sizeof(digest));
  free(message);
  return rp_bar(t, digest, sizeof(digest));
}

/* Sha256 nat len -> 32-byte digest bar.  Hashes the low `len` little-endian
 * bytes of `nat` (zero-padded if `nat` has fewer than `len` bytes, truncated
 * if it has more). */
pl_val pl_op83_sha256(pl_thread* t, size_t ab) {
  if (!pl_is_nat(ARG(0)) || !pl_is_nat(ARG(1)))
    rp_crypto_raise(t, "Sha256: expected a nat buffer and byte length");
  if (!pl_is_nat63(ARG(1)) || ARG(1) > (uint64_t)PL_HDR_META_MAX * 8)
    rp_crypto_raise(t, "Sha256: length too large");
  rp_crypto_init(t);
  size_t len = (size_t)ARG(1);
  size_t nat_len = pl_nat_byte_len(ARG(0));
  size_t present = len < nat_len ? len : nat_len;

  crypto_hash_sha256_state state;
  crypto_hash_sha256_init(&state);
  if (present > 0) {
    uint64_t direct = ARG(0);
    const uint8_t* src = pl_is_nat63(ARG(0))
                             ? (const uint8_t*)&direct
                             : (const uint8_t*)pl_nat_limb_ptr(pl_ptr(ARG(0)));
    crypto_hash_sha256_update(&state, src, (unsigned long long)present);
  }
  if (len > present) {
    static const uint8_t zeros[1024] = {0};
    size_t rem = len - present;
    while (rem > 0) {
      size_t chunk = rem < sizeof(zeros) ? rem : sizeof(zeros);
      crypto_hash_sha256_update(&state, zeros, (unsigned long long)chunk);
      rem -= chunk;
    }
  }
  uint8_t digest[crypto_hash_sha256_BYTES];
  crypto_hash_sha256_final(&state, digest);
  return rp_crypto_bar(t, digest, sizeof(digest));
}

/* ------------------------------------------------------------------ */
/* Pins as values: a pin's content hash, its canonical stream, and a pin
 * rebuilt from a stream.  Together they let a value leave one store and
 * arrive in another as the same pin, named by the same hash. */

/* These observations finalize lazy PINs just like Ice, without publishing a
 * root or committing the store. Non-PIN values get exactly one PIN wrapper. */
static void pin_observe(pl_thread* t, size_t ab, const char* name) {
  if (pl_as(PL_TAG_PIN, ARG(0)) == NULL) {
    pl_val pin = pl_pin(t, ARG(0));
    ARG(0) = pin;
  }
  if (pl_pin_is_hashed(ARG(0)))
    return;
  t->effect_epoch++;
  char err[192] = {0};
  if (!pl_store_save_pin(pl_heap_store(t->heap), ARG(0), NULL, err,
                         sizeof(err)))
    pl_raise_msgf(t, "%s: %s", name, err[0] != '\0' ? err : "store failure");
}

pl_val pl_op83_pin_hash(pl_thread* t, size_t ab) {
  pin_observe(t, ab, "PinHash");
  uint8_t digest[33];
  memcpy(digest, pl_pin_hash(ARG(0)), 32);
  digest[32] = 1;
  return pl_nat_from_bytes(t, digest, sizeof(digest));
}

pl_val pl_op83_pin_bytes(pl_thread* t, size_t ab) {
  pin_observe(t, ab, "PinBytes");
  pl_store* s = pl_heap_store(t->heap);
  pl_cell* p = pl_pin_resolved(pl_ptr(ARG(0)));
  uint8_t* bytes = NULL;
  size_t n = 0;
  if (s->format == PL_STORE_FORMAT_NATIVE_V1 ||
      s->format == PL_STORE_FORMAT_SILO_V1 ||
      s->format == PL_STORE_FORMAT_BUNDLE_V1) {
    uint8_t hash[32];
    char err[192] = {0};
    if (!pl_silo_encode_buffer(pl_pin_body(p), pl_pin_subpins(p),
                               pl_pin_npins(p), NULL, NULL, &bytes, &n, hash,
                               err, sizeof(err))) {
      ax_arrfree(bytes);
      pl_raise_msgf(t, "PinBytes: %s", err);
    }
    if (memcmp(hash, pl_pin_hash(ARG(0)), sizeof(hash)) != 0) {
      ax_arrfree(bytes);
      pl_raise_msg(t, "PinBytes: stream does not hash to the pin");
    }
  } else {
    char* text = pl_canonize(ax_allocator_system(), pl_pin_body(p), &n);
    ax_arrsetlen(bytes, n);
    memcpy(bytes, text, n);
    ax_free(ax_allocator_system(), text);
  }
  /* A bar is a nat with a high 0x01 sentinel, preserving trailing zeros. */
  if (n >= (uint64_t)PL_HDR_META_MAX * 8) {
    ax_arrfree(bytes);
    pl_raise_msg(t, "PinBytes: output too large");
  }
  ax_arrpush(bytes, 1);
  pl_val out = pl_nat_from_bytes(t, bytes, n + 1);
  ax_arrfree(bytes);
  return out;
}

typedef struct rp_stream_reader {
  const uint8_t* b;
  size_t n;
  size_t pos;
} rp_stream_reader;

static bool rp_stream_read(void* ctx, uint8_t* bytes, size_t len) {
  rp_stream_reader* r = ctx;
  if (len > r->n - r->pos)
    return false;
  memcpy(bytes, r->b + r->pos, len);
  r->pos += len;
  return true;
}

static bool rp_stream_rewind(void* ctx) {
  rp_stream_reader* r = ctx;
  r->pos = 0;
  return true;
}

/* PinFrom stream -> the pin a canonical stream describes, or 0.  Every
 * sub-pin the stream names must already be in this store, so a value arrives
 * leaves first.  A stream that is not canonical, names an unknown sub-pin, or
 * holds a law answers 0: what arrives from outside is data, and a refusal is
 * an answer, not a fault.  The caller compares PinHash of the result with the
 * hash it expected. */
pl_val pl_op83_pin_from(pl_thread* t, size_t ab) {
  t->effect_epoch++; /* stages the pin, as Ice does */
  size_t n;
  if (!rp_crypto_bar_size(ARG(0), &n))
    return 0;
  uint8_t* bytes = rp_nat_bytes(ARG(0), true, &n);
  char err[192] = {0};
  rp_stream_reader mem = {.b = bytes, .n = n, .pos = 0};
  pl_silo_reader reader = {.ctx = &mem,
                           .read = rp_stream_read,
                           .rewind = rp_stream_rewind,
                           .len = n,
                           .pos = 0};
  pl_silo_scan scan = {0};
  bool ok = pl_silo_scan_stream(&reader, true, &scan, err, sizeof(err));
  if (ok && scan.has_law)
    ok = false;
  pl_silo_scan_free(&scan);
  pl_val out = 0;
  if (ok)
    ok = pl_store_load_silo_stream(t, pl_heap_store(t->heap), bytes, n, &out,
                                   err, sizeof(err));
  free(bytes);
  return ok ? out : 0;
}

/* PinNames stream -> the hashes of the pins a canonical stream names, as a
 * row of 32-byte bars in the stream's own order; 0 when it names none or is
 * not a canonical stream.  Nothing is loaded and the store is not asked, so
 * the answer depends on the bytes alone. */
pl_val pl_op83_pin_names(pl_thread* t, size_t ab) {
  size_t n;
  if (!rp_crypto_bar_size(ARG(0), &n))
    return 0;
  uint8_t* bytes = rp_nat_bytes(ARG(0), true, &n);
  char err[192] = {0};
  rp_stream_reader mem = {.b = bytes, .n = n, .pos = 0};
  pl_silo_reader reader = {.ctx = &mem,
                           .read = rp_stream_read,
                           .rewind = rp_stream_rewind,
                           .len = n,
                           .pos = 0};
  pl_silo_scan scan = {0};
  bool ok = pl_silo_scan_stream(&reader, true, &scan, err, sizeof(err));
  free(bytes);
  if (!ok || scan.used_count == 0 || scan.used_count > UINT32_MAX) {
    pl_silo_scan_free(&scan);
    return 0;
  }
  uint32_t count = (uint32_t)scan.used_count;
  size_t base = t->vsp;
  for (uint32_t i = 0; i < count; i++)
    pl_vpush(t, rp_bar(t, scan.pins[scan.used[i]].b, 32));
  pl_silo_scan_free(&scan);
  pl_gc_reserve(t, PL_APP_CELLS(count));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, count, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

/* PinParts pin -> the pins a pin holds directly, as a row in the order its
 * stream names them; 0 when it holds none. */
pl_val pl_op83_pin_parts(pl_thread* t, size_t ab) {
  t->effect_epoch++; /* stages the closure, as Ice does */
  if (pl_as(PL_TAG_PIN, ARG(0)) == NULL)
    pl_raise_msg(t, "PinParts: expected a pin");
  uint8_t hash[32];
  char err[192] = {0};
  if (!pl_store_save_pin(pl_heap_store(t->heap), ARG(0), hash, err,
                         sizeof(err)))
    pl_raise_msgf(t, "PinParts: %s", err[0] != '\0' ? err : "store failure");
  pl_cell* p = pl_pin_resolved(pl_ptr(ARG(0)));
  uint32_t count = (uint32_t)pl_pin_npins(p);
  if (count == 0)
    return 0;
  size_t base = t->vsp;
  for (uint32_t i = 0; i < count; i++) {
    p = pl_pin_resolved(pl_ptr(ARG(0)));
    pl_vpush(t, pl_pin_subpins(p)[i]);
  }
  pl_gc_reserve(t, PL_APP_CELLS(count));
  PL_GC_FORBID(t);
  pl_val row = pl_mk_app_from(t, 0, count, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return row;
}

/* SendTo dns host port bytes -> 1 when one connection carried all the bytes
 * and was closed, 0 when it could not be made or broke.  Never raises and
 * never signals: a peer that is down is an answer, not a fault. */
pl_val pl_op83_send_to(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  bool is_dns = rp_want_nat(t, ARG(0)) == 1;
  uint64_t port = pl_nat_u64_clamp(rp_want_nat(t, ARG(2)));
  char* host = pl_nat_to_cstr(ax_allocator_system(), rp_want_nat(t, ARG(1)));
  size_t n;
  uint8_t* b = rp_nat_bytes(rp_want_nat(t, ARG(3)), true, &n);
  struct addrinfo hints;
  struct addrinfo* servinfo = NULL;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (!is_dns)
    hints.ai_flags = AI_NUMERICHOST;
  char port_c[20];
  (void)snprintf(port_c, sizeof(port_c), "%" PRIu64, port);
  bool sent = false;
  if (getaddrinfo(host, port_c, &hints, &servinfo) == 0) {
    for (struct addrinfo* cur = servinfo; cur != NULL && !sent;
         cur = cur->ai_next) {
      int fd = socket(cur->ai_family, cur->ai_socktype, cur->ai_protocol);
      if (fd == -1)
        continue;
#ifdef SO_NOSIGPIPE
      int one = 1;
      (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
      struct timeval limit = {.tv_sec = 10, .tv_usec = 0};
      (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
      if (connect(fd, cur->ai_addr, cur->ai_addrlen) == 0) {
        size_t off = 0;
        sent = true;
        while (off < n) {
#ifdef MSG_NOSIGNAL
          ssize_t r = send(fd, b + off, n - off, MSG_NOSIGNAL);
#else
          ssize_t r = send(fd, b + off, n - off, 0);
#endif
          if (r < 0 && errno == EINTR)
            continue;
          if (r <= 0) {
            sent = false;
            break;
          }
          off += (size_t)r;
        }
      }
      (void)close(fd);
    }
  }
  if (servinfo != NULL)
    freeaddrinfo(servinfo);
  ax_free(ax_allocator_system(), host);
  free(b);
  return sent ? 1 : 0;
}

/* ReadAll fd max -> everything a connection sends before it closes, as a
 * bar; 0 when the handle is bad, a read fails or stalls for ten seconds, or
 * more than max bytes arrive.  Never raises. */
pl_val pl_op83_read_all(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  uint64_t h = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  uint64_t max = pl_nat_u64_clamp(rp_want_nat(t, ARG(1)));
  if (max > (1u << 26))
    max = 1u << 26;
  if (max == 0)
    return 0;
  int fd;
  if (ax_fd_acquire((size_t)h, &fd) < 0)
    return 0;
  struct timeval limit = {.tv_sec = 10, .tv_usec = 0};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
  size_t cap = max < 65536 ? (size_t)max : 65536;
  size_t len = 0;
  uint8_t* buf = malloc(cap);
  ax_assume(buf != NULL, "oom");
  bool ok = true;
  for (;;) {
    if (len == cap) {
      if (cap >= max) {
        ok = false;
        break;
      }
      cap = cap * 2 > max ? (size_t)max : cap * 2;
      uint8_t* grown = realloc(buf, cap);
      ax_assume(grown != NULL, "oom");
      buf = grown;
    }
    ssize_t r = read(fd, buf + len, cap - len);
    if (r < 0 && errno == EINTR)
      continue;
    if (r < 0) {
      ok = false;
      break;
    }
    if (r == 0)
      break;
    len += (size_t)r;
  }
  (void)ax_fd_release((size_t)h);
  pl_val out = ok ? rp_bar(t, buf, len) : 0;
  free(buf);
  return out;
}

/* Blake3Keyed key message -> 32-byte MAC bar, using BLAKE3's native
 * keyed mode.  This is not the HMAC construction. */
pl_val pl_op83_blake3_keyed(pl_thread* t, size_t ab) {
  size_t key_n, n;
  if (!rp_crypto_bar_size(ARG(0), &key_n) || key_n != BLAKE3_KEY_LEN ||
      !rp_crypto_bar_size(ARG(1), &n))
    rp_crypto_raise(t,
                    "Blake3Keyed: expected a 32-byte key bar and message bar");
  uint8_t* message = rp_nat_bytes(ARG(1), true, &n);
  uint8_t key[BLAKE3_KEY_LEN];
  uint8_t digest[BLAKE3_OUT_LEN];
  blake3_hasher hasher;
  rp_crypto_copy(ARG(0), key, sizeof(key));
  blake3_hasher_init_keyed(&hasher, key);
  sodium_memzero(key, sizeof(key));
  blake3_hasher_update(&hasher, message, n);
  blake3_hasher_finalize(&hasher, digest, sizeof(digest));
  sodium_memzero(&hasher, sizeof(hasher));
  free(message);
  return rp_bar(t, digest, sizeof(digest));
}

/* HmacSha256 key message -> 32-byte MAC bar.  The incremental API accepts
 * arbitrary key lengths (including empty and longer than one hash block). */
pl_val pl_op83_hmac_sha256(pl_thread* t, size_t ab) {
  size_t key_n, n;
  if (!rp_crypto_bar_size(ARG(0), &key_n) || !rp_crypto_bar_size(ARG(1), &n))
    rp_crypto_raise(t, "HmacSha256: expected key and message byte bars");
  rp_crypto_init(t);
  uint8_t* message = rp_nat_bytes(ARG(1), true, &n);
  uint8_t* key = rp_nat_bytes(ARG(0), true, &key_n);
  uint8_t digest[crypto_auth_hmacsha256_BYTES];
  crypto_auth_hmacsha256_state state;
  crypto_auth_hmacsha256_init(&state, key, key_n);
  sodium_memzero(key, key_n);
  free(key);
  crypto_auth_hmacsha256_update(&state, message, (unsigned long long)n);
  crypto_auth_hmacsha256_final(&state, digest);
  sodium_memzero(&state, sizeof(state));
  free(message);
  return rp_bar(t, digest, sizeof(digest));
}

/* Derive from a 32-byte seed instead of accepting libsodium's expanded
 * secret key, which includes a public key that must agree with the seed. */
static void rp_ed25519_keypair(pl_val seed_bar, uint8_t* pk, uint8_t* sk) {
  uint8_t seed[crypto_sign_ed25519_SEEDBYTES];
  rp_crypto_copy(seed_bar, seed, sizeof(seed));
  crypto_sign_ed25519_seed_keypair(pk, sk, seed);
  sodium_memzero(seed, sizeof(seed));
}

pl_val pl_op83_ed25519_public_key(pl_thread* t, size_t ab) {
  size_t n;
  if (!rp_crypto_bar_size(ARG(0), &n) || n != crypto_sign_ed25519_SEEDBYTES)
    rp_crypto_raise(t, "Ed25519PublicKey: expected a 32-byte seed bar");
  rp_crypto_init(t);
  uint8_t pk[crypto_sign_ed25519_PUBLICKEYBYTES];
  uint8_t sk[crypto_sign_ed25519_SECRETKEYBYTES];
  rp_ed25519_keypair(ARG(0), pk, sk);
  sodium_memzero(sk, sizeof(sk));
  return rp_bar(t, pk, sizeof(pk));
}

/* Ed25519Sign seed message -> detached signature bar. */
pl_val pl_op83_ed25519_sign(pl_thread* t, size_t ab) {
  size_t seed_n, n;
  if (!rp_crypto_bar_size(ARG(0), &seed_n) ||
      seed_n != crypto_sign_ed25519_SEEDBYTES ||
      !rp_crypto_bar_size(ARG(1), &n))
    rp_crypto_raise(t,
                    "Ed25519Sign: expected a 32-byte seed bar and message bar");
  rp_crypto_init(t);
  uint8_t* message = rp_nat_bytes(ARG(1), true, &n);
  uint8_t pk[crypto_sign_ed25519_PUBLICKEYBYTES];
  uint8_t sk[crypto_sign_ed25519_SECRETKEYBYTES];
  uint8_t signature[crypto_sign_ed25519_BYTES];
  rp_ed25519_keypair(ARG(0), pk, sk);
  int rc = crypto_sign_ed25519_detached(signature, NULL, message,
                                        (unsigned long long)n, sk);
  sodium_memzero(sk, sizeof(sk));
  free(message);
  if (rc != 0)
    rp_crypto_raise(t, "Ed25519Sign: signing failed");
  return rp_bar(t, signature, sizeof(signature));
}

/* Ed25519Verify public-key message signature -> 1 or 0.  Malformed input
 * is a verification failure too.  Validate all arguments before allocating. */
pl_val pl_op83_ed25519_verify(pl_thread* t, size_t ab) {
  size_t pk_n, n, sig_n;
  if (!rp_crypto_bar_size(ARG(0), &pk_n) ||
      pk_n != crypto_sign_ed25519_PUBLICKEYBYTES ||
      !rp_crypto_bar_size(ARG(1), &n) || !rp_crypto_bar_size(ARG(2), &sig_n) ||
      sig_n != crypto_sign_ed25519_BYTES)
    return 0;
  rp_crypto_init(t);
  uint8_t pk[crypto_sign_ed25519_PUBLICKEYBYTES];
  uint8_t signature[crypto_sign_ed25519_BYTES];
  rp_crypto_copy(ARG(0), pk, sizeof(pk));
  rp_crypto_copy(ARG(2), signature, sizeof(signature));
  uint8_t* message = rp_nat_bytes(ARG(1), true, &n);
  int rc = crypto_sign_ed25519_verify_detached(signature, message,
                                               (unsigned long long)n, pk);
  free(message);
  return rc == 0 ? 1 : 0;
}

/* RFC 8032 section 5.1.3 canonical compressed point check: reject y >= p
 * (p = 2^255 - 19) and reject x == 0 with negative sign bit (y == 1 or
 * y == p - 1 with bit 255 set). */
static bool rp_ed25519_point_is_canonical(const uint8_t pk[32]) {
  uint8_t top = pk[31] & 0x7f;
  bool mid_all_ff = true;
  bool mid_all_00 = true;
  for (size_t i = 1; i < 31; i++) {
    if (pk[i] != 0xff)
      mid_all_ff = false;
    if (pk[i] != 0x00)
      mid_all_00 = false;
  }
  if (top == 0x7f && mid_all_ff && pk[0] >= 0xed)
    return false;
  if ((pk[31] & 0x80) != 0) {
    if (top == 0x00 && mid_all_00 && pk[0] == 0x01)
      return false;
    if (top == 0x7f && mid_all_ff && pk[0] == 0xec)
      return false;
  }
  return true;
}

/* Ed25519AddScalarPub pubkey scalar -> 32-byte tweaked public key bar.
 * Clears bit 255 of scalar (matching zuse.hoon ++scap / orlp/ed25519) and
 * computes pubkey + (n mod L) * B on Ed25519. */
pl_val pl_op83_ed25519_add_scalar_pub(pl_thread* t, size_t ab) {
  size_t pk_n, sca_n;
  if (!rp_crypto_bar_size(ARG(0), &pk_n) || pk_n != crypto_core_ed25519_BYTES ||
      !rp_crypto_bar_size(ARG(1), &sca_n) ||
      sca_n != crypto_core_ed25519_SCALARBYTES)
    rp_crypto_raise(t, "Ed25519AddScalarPub: expected a 32-byte public key bar "
                       "and 32-byte scalar bar");
  rp_crypto_init(t);
  uint8_t pk[crypto_core_ed25519_BYTES];
  uint8_t n64[crypto_core_ed25519_NONREDUCEDSCALARBYTES] = {0};
  rp_crypto_copy(ARG(0), pk, sizeof(pk));
  if (!rp_ed25519_point_is_canonical(pk))
    rp_crypto_raise(t, "Ed25519AddScalarPub: invalid public key");
  rp_crypto_copy(ARG(1), n64, crypto_core_ed25519_SCALARBYTES);
  n64[31] &= 0x7f;

  uint8_t n[crypto_core_ed25519_SCALARBYTES];
  crypto_core_ed25519_scalar_reduce(n, n64);
  sodium_memzero(n64, sizeof(n64));

  uint8_t out_pk[crypto_core_ed25519_BYTES];
  if (sodium_is_zero(n, sizeof(n))) {
    static const uint8_t id[crypto_core_ed25519_BYTES] = {1};
    int rc = crypto_core_ed25519_add(out_pk, pk, id);
    sodium_memzero(n, sizeof(n));
    if (rc != 0)
      rp_crypto_raise(t, "Ed25519AddScalarPub: invalid public key");
    return rp_crypto_bar(t, out_pk, sizeof(out_pk));
  }

  uint8_t nB[crypto_core_ed25519_BYTES];
  int mul_rc = crypto_scalarmult_ed25519_base_noclamp(nB, n);
  sodium_memzero(n, sizeof(n));
  if (mul_rc != 0)
    rp_crypto_raise(t, "Ed25519AddScalarPub: scalar multiplication failed");

  int add_rc = crypto_core_ed25519_add(out_pk, pk, nB);
  if (add_rc != 0)
    rp_crypto_raise(t, "Ed25519AddScalarPub: invalid public key");
  return rp_crypto_bar(t, out_pk, sizeof(out_pk));
}

/* Ed25519AddScalarSec seckey scalar -> 64-byte tweaked expanded secret key bar.
 * Matches zuse.hoon ++scas / orlp/ed25519: clears bit 255 of scalar, computes
 * ns0 = (s0 + n) mod L and ns1 = SHA-512(s1 || scalar)[0..31], returning
 * ns0 || ns1. */
pl_val pl_op83_ed25519_add_scalar_sec(pl_thread* t, size_t ab) {
  size_t sek_n, sca_n;
  if (!rp_crypto_bar_size(ARG(0), &sek_n) || sek_n != 64 ||
      !rp_crypto_bar_size(ARG(1), &sca_n) ||
      sca_n != crypto_core_ed25519_SCALARBYTES)
    rp_crypto_raise(t, "Ed25519AddScalarSec: expected a 64-byte secret key bar "
                       "and 32-byte scalar bar");
  rp_crypto_init(t);
  uint8_t sek[64];
  uint8_t sca[crypto_core_ed25519_SCALARBYTES];
  rp_crypto_copy(ARG(0), sek, sizeof(sek));
  rp_crypto_copy(ARG(1), sca, sizeof(sca));

  uint8_t s0_64[crypto_core_ed25519_NONREDUCEDSCALARBYTES] = {0};
  memcpy(s0_64, sek, crypto_core_ed25519_SCALARBYTES);
  uint8_t s0_red[crypto_core_ed25519_SCALARBYTES];
  crypto_core_ed25519_scalar_reduce(s0_red, s0_64);

  uint8_t n_64[crypto_core_ed25519_NONREDUCEDSCALARBYTES] = {0};
  memcpy(n_64, sca, crypto_core_ed25519_SCALARBYTES);
  n_64[31] &= 0x7f;
  uint8_t n_red[crypto_core_ed25519_SCALARBYTES];
  crypto_core_ed25519_scalar_reduce(n_red, n_64);

  uint8_t out_sek[64];
  crypto_core_ed25519_scalar_add(out_sek, s0_red, n_red);

  uint8_t hash_in[64];
  memcpy(hash_in, sek + 32, 32);
  memcpy(hash_in + 32, sca, 32);
  uint8_t hash_out[crypto_hash_sha512_BYTES];
  (void)crypto_hash_sha512(hash_out, hash_in, sizeof(hash_in));
  memcpy(out_sek + 32, hash_out, 32);

  pl_val out = rp_crypto_bar(t, out_sek, sizeof(out_sek));
  sodium_memzero(sek, sizeof(sek));
  sodium_memzero(sca, sizeof(sca));
  sodium_memzero(s0_64, sizeof(s0_64));
  sodium_memzero(s0_red, sizeof(s0_red));
  sodium_memzero(n_64, sizeof(n_64));
  sodium_memzero(n_red, sizeof(n_red));
  sodium_memzero(hash_in, sizeof(hash_in));
  sodium_memzero(hash_out, sizeof(hash_out));
  sodium_memzero(out_sek, sizeof(out_sek));
  return out;
}

/* BoxKey seed peer -> the 32-byte key two worlds share: X25519 between this
 * world's Ed25519 seed and a peer's Ed25519 public key, each in its
 * Curve25519 form, hashed as crypto_box does.  Both sides derive the same
 * key.  0 when the seed or the peer's key is not one.  Never raises on its
 * arguments. */
pl_val pl_op83_box_key(pl_thread* t, size_t ab) {
  size_t sn, pn;
  if (!rp_crypto_bar_size(ARG(0), &sn) || sn != crypto_sign_ed25519_SEEDBYTES ||
      !rp_crypto_bar_size(ARG(1), &pn) ||
      pn != crypto_sign_ed25519_PUBLICKEYBYTES)
    return 0;
  rp_crypto_init(t);
  uint8_t pk[crypto_sign_ed25519_PUBLICKEYBYTES];
  uint8_t sk[crypto_sign_ed25519_SECRETKEYBYTES];
  uint8_t peer[crypto_sign_ed25519_PUBLICKEYBYTES];
  uint8_t xsk[crypto_scalarmult_curve25519_BYTES];
  uint8_t xpk[crypto_scalarmult_curve25519_BYTES];
  uint8_t shared[crypto_box_BEFORENMBYTES];
  rp_ed25519_keypair(ARG(0), pk, sk);
  rp_crypto_copy(ARG(1), peer, sizeof(peer));
  bool ok = crypto_sign_ed25519_sk_to_curve25519(xsk, sk) == 0 &&
            crypto_sign_ed25519_pk_to_curve25519(xpk, peer) == 0 &&
            crypto_box_beforenm(shared, xpk, xsk) == 0;
  pl_val out = ok ? rp_bar(t, shared, sizeof(shared)) : 0;
  sodium_memzero(sk, sizeof(sk));
  sodium_memzero(xsk, sizeof(xsk));
  sodium_memzero(shared, sizeof(shared));
  return out;
}

/* SecretSeal key nonce name message -> the message sealed under a 32-byte
 * key and a 24-byte nonce (XChaCha20-Poly1305), bound to name: bytes that
 * are authenticated with it and not hidden.  The result is the ciphertext
 * and its 16-byte tag.  0 when the key or nonce has the wrong length. */
pl_val pl_op83_secret_seal(pl_thread* t, size_t ab) {
  size_t kn, nn, an, mn;
  if (!rp_crypto_bar_size(ARG(0), &kn) ||
      kn != crypto_aead_xchacha20poly1305_ietf_KEYBYTES ||
      !rp_crypto_bar_size(ARG(1), &nn) ||
      nn != crypto_aead_xchacha20poly1305_ietf_NPUBBYTES ||
      !rp_crypto_bar_size(ARG(2), &an) || !rp_crypto_bar_size(ARG(3), &mn))
    return 0;
  rp_crypto_init(t);
  uint8_t key[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
  uint8_t nonce[crypto_aead_xchacha20poly1305_ietf_NPUBBYTES];
  rp_crypto_copy(ARG(0), key, sizeof(key));
  rp_crypto_copy(ARG(1), nonce, sizeof(nonce));
  uint8_t* name = rp_nat_bytes(ARG(2), true, &an);
  uint8_t* message = rp_nat_bytes(ARG(3), true, &mn);
  uint8_t* sealed = malloc(mn + crypto_aead_xchacha20poly1305_ietf_ABYTES);
  ax_assume(sealed != NULL, "oom");
  unsigned long long sealed_n = 0;
  (void)crypto_aead_xchacha20poly1305_ietf_encrypt(
      sealed, &sealed_n, message, (unsigned long long)mn, name,
      (unsigned long long)an, NULL, nonce, key);
  pl_val out = rp_bar(t, sealed, (size_t)sealed_n);
  sodium_memzero(key, sizeof(key));
  free(name);
  free(message);
  free(sealed);
  return out;
}

/* SecretOpen key nonce name sealed -> the message, when the tag verifies for
 * this key, nonce and name; 0 otherwise.  An empty message is the bar 1, so
 * it is not mistaken for a refusal.  Never raises on its arguments. */
pl_val pl_op83_secret_open(pl_thread* t, size_t ab) {
  size_t kn, nn, an, cn;
  if (!rp_crypto_bar_size(ARG(0), &kn) ||
      kn != crypto_aead_xchacha20poly1305_ietf_KEYBYTES ||
      !rp_crypto_bar_size(ARG(1), &nn) ||
      nn != crypto_aead_xchacha20poly1305_ietf_NPUBBYTES ||
      !rp_crypto_bar_size(ARG(2), &an) || !rp_crypto_bar_size(ARG(3), &cn) ||
      cn < crypto_aead_xchacha20poly1305_ietf_ABYTES)
    return 0;
  rp_crypto_init(t);
  uint8_t key[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
  uint8_t nonce[crypto_aead_xchacha20poly1305_ietf_NPUBBYTES];
  rp_crypto_copy(ARG(0), key, sizeof(key));
  rp_crypto_copy(ARG(1), nonce, sizeof(nonce));
  uint8_t* name = rp_nat_bytes(ARG(2), true, &an);
  uint8_t* sealed = rp_nat_bytes(ARG(3), true, &cn);
  uint8_t* message = malloc(cn);
  ax_assume(message != NULL, "oom");
  unsigned long long message_n = 0;
  bool ok = crypto_aead_xchacha20poly1305_ietf_decrypt(
                message, &message_n, NULL, sealed, (unsigned long long)cn, name,
                (unsigned long long)an, nonce, key) == 0;
  pl_val out = ok ? rp_bar(t, message, (size_t)message_n) : 0;
  sodium_memzero(key, sizeof(key));
  free(name);
  free(sealed);
  free(message);
  return out;
}

pl_val pl_op82_self(pl_thread* t, size_t ab) {
  if (ARG(0) != 0)
    pl_raise_msg(t, "Self expects 0");
  return rp_request(t, ab, 1);
}

/* ---- What a foot takes from the operating system ---------------------------
 *
 * Entropy gives bytes for a seed. Folder makes a folder inside the file root,
 * for the files a foot keeps there. Both are open to any process.
 */

pl_val pl_op83_entropy(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  uint64_t n = pl_nat_u64_clamp(rp_want_nat(t, ARG(0)));
  if (n == 0 || n > 64)
    return 0;
  rp_crypto_init(t);
  uint8_t b[64];
  randombytes_buf(b, (size_t)n);
  pl_val out = rp_bar(t, b, (size_t)n);
  sodium_memzero(b, sizeof(b));
  return out;
}

/* Whether a path is plain names joined by single slashes: relative, with no
 * empty part, no "." and no "..". */
static bool host_plain_path(const char* path) {
  if (path == NULL || path[0] == '\0' || path[0] == '/')
    return false;
  const char* part = path;
  while (part != NULL) {
    const char* slash = strchr(part, '/');
    size_t n = slash != NULL ? (size_t)(slash - part) : strlen(part);
    if (n == 0 || (n == 1 && part[0] == '.') ||
        (n == 2 && part[0] == '.' && part[1] == '.'))
      return false;
    part = slash != NULL ? slash + 1 : NULL;
  }
  return true;
}

/* Folder path: make a folder, and any above it that is missing, inside the
 * file root: 1 when it is there afterwards, else 0. The path is relative,
 * each part a plain name, and no link on the way is followed. A path that is
 * not plain makes nothing at all. A process with no file root makes none. */
static bool rp_make_folder(const char* root, char* part, int flags) {
  int at = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | flags);
  bool ok = at >= 0;
  while (ok && part != NULL && part[0] != '\0') {
    char* slash = strchr(part, '/');
    if (slash != NULL)
      *slash = '\0';
    ok = part[0] != '\0' && strcmp(part, ".") != 0 && strcmp(part, "..") != 0;
    if (ok && mkdirat(at, part, 0700) != 0 && errno != EEXIST)
      ok = false;
    int next =
        ok ? openat(at, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
           : -1;
    (void)close(at);
    at = next;
    ok = ok && at >= 0;
    part = slash != NULL ? slash + 1 : NULL;
  }
  if (at >= 0)
    (void)close(at);
  return ok;
}

pl_val pl_op83_folder(pl_thread* t, size_t ab) {
  t->effect_epoch++;
  char* path = pl_nat_to_cstr(ax_allocator_system(), rp_want_nat(t, ARG(0)));
  if (!path)
    return 0;
  bool ok = false;
  if (t->rplan_file_mounts.count) {
    /* Folder accepts plain components only, also under a named mount. */
    const char* relative = path + (*path == '/');
    if (host_plain_path(relative) || strcmp(path, "/") == 0) {
      char* name = rp_virtual_path(path);
      const char* suffix;
      const pl_file_mount* m =
          rp_find_mount(t->rplan_file_mounts, name, &suffix);
      if (m) {
        ok = rp_make_folder(m->root, (char*)suffix, O_NOFOLLOW);
      } else {
        for (size_t i = 0; i < t->rplan_file_mounts.count && !ok; i++)
          ok = rp_path_under_root(name, t->rplan_file_mounts.entries[i].prefix);
      }
      free(name);
    }
  } else if (host_plain_path(path) && t->rplan_file_root_c &&
             *t->rplan_file_root_c) {
    ok = rp_make_folder(t->rplan_file_root_c, path, 0);
  }
  ax_free(ax_allocator_system(), path);
  return ok ? 1 : 0;
}

/* ── op 83: BIP-340 Schnorr (secp256k1) ────────────────────────────────── */

static pthread_once_t rp_secp_once = PTHREAD_ONCE_INIT;
static secp256k1_context* rp_secp_ctx;

static void rp_secp_init_once(void) {
  secp256k1_context* ctx = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
  if (ctx == NULL)
    return;
  uint8_t seed[32];
  randombytes_buf(seed, sizeof(seed));
  int ok = secp256k1_context_randomize(ctx, seed);
  sodium_memzero(seed, sizeof(seed));
  if (ok != 1) {
    secp256k1_context_destroy(ctx);
    return;
  }
  rp_secp_ctx = ctx;
}

static const secp256k1_context* rp_secp_init(pl_thread* t) {
  rp_crypto_init(t);
  if (pthread_once(&rp_secp_once, rp_secp_init_once) != 0 ||
      rp_secp_ctx == NULL)
    rp_crypto_raise(t, "crypto: secp256k1 initialization failed");
  return rp_secp_ctx;
}

/* Bip340PublicKey seckey -> 32-byte x-only public key bar. */
pl_val pl_op83_bip340_public_key(pl_thread* t, size_t ab) {
  size_t n;
  if (!rp_crypto_bar_size(ARG(0), &n) || n != 32)
    rp_crypto_raise(t, "Bip340PublicKey: expected a 32-byte secret key bar");
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t seckey[32];
  secp256k1_keypair kp;
  rp_crypto_copy(ARG(0), seckey, sizeof(seckey));
  int ok = secp256k1_keypair_create(ctx, &kp, seckey);
  sodium_memzero(seckey, sizeof(seckey));
  if (ok != 1) {
    sodium_memzero(&kp, sizeof(kp));
    rp_crypto_raise(t, "Bip340PublicKey: invalid secret key");
  }
  secp256k1_xonly_pubkey xpk;
  uint8_t pk[32];
  (void)secp256k1_keypair_xonly_pub(ctx, &xpk, NULL, &kp);
  sodium_memzero(&kp, sizeof(kp));
  (void)secp256k1_xonly_pubkey_serialize(ctx, pk, &xpk);
  return rp_crypto_bar(t, pk, sizeof(pk));
}

/* Bip340Keygen _ -> (0 seckey-bar xonly-pubkey-bar) using OS CSPRNG. */
pl_val pl_op83_bip340_keygen(pl_thread* t, size_t ab) {
  AX_UNUSED(ab);
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t seckey[32];
  secp256k1_keypair kp;
  do {
    randombytes_buf(seckey, sizeof(seckey));
  } while (secp256k1_keypair_create(ctx, &kp, seckey) != 1);
  secp256k1_xonly_pubkey xpk;
  uint8_t pk[32];
  (void)secp256k1_keypair_xonly_pub(ctx, &xpk, NULL, &kp);
  sodium_memzero(&kp, sizeof(kp));
  (void)secp256k1_xonly_pubkey_serialize(ctx, pk, &xpk);
  size_t base = t->vsp;
  pl_val sk_val = rp_crypto_bar(t, seckey, sizeof(seckey));
  sodium_memzero(seckey, sizeof(seckey));
  pl_vpush(t, sk_val);
  pl_val pk_val = rp_crypto_bar(t, pk, sizeof(pk));
  pl_vpush(t, pk_val);
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}

/* Bip340Sign seckey message aux_rand -> 64-byte Schnorr signature bar.
 * Accepts arbitrary-length message bars and a 32-byte aux_rand bar (pass 32
 * zero bytes for deterministic BIP-340 default signing). */
pl_val pl_op83_bip340_sign(pl_thread* t, size_t ab) {
  size_t sk_n, msg_n, aux_n;
  if (!rp_crypto_bar_size(ARG(0), &sk_n) || sk_n != 32 ||
      !rp_crypto_bar_size(ARG(1), &msg_n) ||
      !rp_crypto_bar_size(ARG(2), &aux_n) || aux_n != 32)
    rp_crypto_raise(t, "Bip340Sign: expected a 32-byte secret key bar, message "
                       "bar, and 32-byte aux_rand bar");
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t seckey[32];
  secp256k1_keypair kp;
  rp_crypto_copy(ARG(0), seckey, sizeof(seckey));
  int kp_ok = secp256k1_keypair_create(ctx, &kp, seckey);
  sodium_memzero(seckey, sizeof(seckey));
  if (kp_ok != 1) {
    sodium_memzero(&kp, sizeof(kp));
    rp_crypto_raise(t, "Bip340Sign: invalid secret key");
  }
  uint8_t aux_rand[32];
  rp_crypto_copy(ARG(2), aux_rand, sizeof(aux_rand));
  uint8_t* message = rp_nat_bytes(ARG(1), true, &msg_n);
  secp256k1_schnorrsig_extraparams extra =
      SECP256K1_SCHNORRSIG_EXTRAPARAMS_INIT;
  extra.ndata = aux_rand;
  uint8_t sig[64];
  int ok =
      secp256k1_schnorrsig_sign_custom(ctx, sig, message, msg_n, &kp, &extra);
  sodium_memzero(&kp, sizeof(kp));
  sodium_memzero(aux_rand, sizeof(aux_rand));
  free(message);
  if (ok != 1)
    rp_crypto_raise(t, "Bip340Sign: signing failed");
  return rp_crypto_bar(t, sig, sizeof(sig));
}

/* Bip340Verify xonly-pubkey message signature -> 1 or 0.  Malformed input or
 * an unparseable public key is a verification failure. */
pl_val pl_op83_bip340_verify(pl_thread* t, size_t ab) {
  size_t pk_n, msg_n, sig_n;
  if (!rp_crypto_bar_size(ARG(0), &pk_n) || pk_n != 32 ||
      !rp_crypto_bar_size(ARG(1), &msg_n) ||
      !rp_crypto_bar_size(ARG(2), &sig_n) || sig_n != 64)
    return 0;
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t pk_bytes[32];
  uint8_t sig[64];
  rp_crypto_copy(ARG(0), pk_bytes, sizeof(pk_bytes));
  secp256k1_xonly_pubkey xpk;
  if (secp256k1_xonly_pubkey_parse(ctx, &xpk, pk_bytes) != 1)
    return 0;
  rp_crypto_copy(ARG(2), sig, sizeof(sig));
  uint8_t* message = rp_nat_bytes(ARG(1), true, &msg_n);
  int ok = secp256k1_schnorrsig_verify(ctx, sig, message, msg_n, &xpk);
  free(message);
  return ok == 1 ? 1 : 0;
}

/* Bip340TweakSecretKey seckey tweak -> 32-byte tweaked secret key bar.
 * Negates seckey if its public point has odd Y before adding tweak (BIP-341).
 */
pl_val pl_op83_bip340_tweak_secret_key(pl_thread* t, size_t ab) {
  size_t sk_n, tweak_n;
  if (!rp_crypto_bar_size(ARG(0), &sk_n) || sk_n != 32 ||
      !rp_crypto_bar_size(ARG(1), &tweak_n) || tweak_n != 32)
    rp_crypto_raise(t, "Bip340TweakSecretKey: expected a 32-byte secret key "
                       "bar and 32-byte tweak bar");
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t seckey[32];
  secp256k1_keypair kp;
  rp_crypto_copy(ARG(0), seckey, sizeof(seckey));
  int kp_ok = secp256k1_keypair_create(ctx, &kp, seckey);
  sodium_memzero(seckey, sizeof(seckey));
  if (kp_ok != 1) {
    sodium_memzero(&kp, sizeof(kp));
    rp_crypto_raise(t, "Bip340TweakSecretKey: invalid secret key");
  }
  uint8_t tweak[32];
  rp_crypto_copy(ARG(1), tweak, sizeof(tweak));
  int tw_ok = secp256k1_keypair_xonly_tweak_add(ctx, &kp, tweak);
  sodium_memzero(tweak, sizeof(tweak));
  if (tw_ok != 1) {
    sodium_memzero(&kp, sizeof(kp));
    rp_crypto_raise(t, "Bip340TweakSecretKey: tweak failed");
  }
  uint8_t out_sk[32];
  (void)secp256k1_keypair_sec(ctx, out_sk, &kp);
  sodium_memzero(&kp, sizeof(kp));
  pl_val out = rp_crypto_bar(t, out_sk, sizeof(out_sk));
  sodium_memzero(out_sk, sizeof(out_sk));
  return out;
}

/* Bip340TweakPublicKey xonly-pubkey tweak -> (0 tweaked-xonly-pubkey parity),
 * where parity is 0 (even Y) or 1 (odd Y) for BIP-341 Taproot compatibility. */
pl_val pl_op83_bip340_tweak_public_key(pl_thread* t, size_t ab) {
  size_t pk_n, tweak_n;
  if (!rp_crypto_bar_size(ARG(0), &pk_n) || pk_n != 32 ||
      !rp_crypto_bar_size(ARG(1), &tweak_n) || tweak_n != 32)
    rp_crypto_raise(t, "Bip340TweakPublicKey: expected a 32-byte public key "
                       "bar and 32-byte tweak bar");
  const secp256k1_context* ctx = rp_secp_init(t);
  uint8_t pk_bytes[32];
  rp_crypto_copy(ARG(0), pk_bytes, sizeof(pk_bytes));
  secp256k1_xonly_pubkey xpk;
  if (secp256k1_xonly_pubkey_parse(ctx, &xpk, pk_bytes) != 1)
    rp_crypto_raise(t, "Bip340TweakPublicKey: invalid public key");
  uint8_t tweak[32];
  rp_crypto_copy(ARG(1), tweak, sizeof(tweak));
  secp256k1_pubkey tweaked_full;
  if (secp256k1_xonly_pubkey_tweak_add(ctx, &tweaked_full, &xpk, tweak) != 1)
    rp_crypto_raise(t, "Bip340TweakPublicKey: tweak failed");
  secp256k1_xonly_pubkey tweaked_xpk;
  int parity = 0;
  (void)secp256k1_xonly_pubkey_from_pubkey(ctx, &tweaked_xpk, &parity,
                                           &tweaked_full);
  uint8_t out_pk[32];
  (void)secp256k1_xonly_pubkey_serialize(ctx, out_pk, &tweaked_xpk);
  size_t base = t->vsp;
  pl_val pk_val = rp_crypto_bar(t, out_pk, sizeof(out_pk));
  pl_vpush(t, pk_val);
  pl_vpush(t, parity ? 1 : 0);
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val out = pl_mk_app_from(t, 0, 2, &t->vstack[base]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return out;
}
