#include <ctype.h>
#include <errno.h>
#ifndef ENKI_WASM
#include <fcntl.h>
#endif
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef ENKI_WASM
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

#include "axsys/allocator.h"
#include "axsys/assume.h"
#include "axsys/diag.h"
#include "plan/law_prof.h"
#include "axsys/profile.h"
#include "axsys/util.h"
#include "enki/actor.h"
#ifndef ENKI_WASM
#include "enki/bundle.h"
#endif
#include "enki/wisp.h"
#include "plan/build.h"
#include "plan/eval.h"
#include "plan/nat.h"
#include "plan/nogfx.h"
#include "plan/heap.h"
#ifndef ENKI_WASM
#include "plan/host_native.h"
#endif
#include "plan/store.h"
#include "plan/rplan.h"

/*
 * wisp [--gui] [--text-hash] [--file-root DIR | --file-mount /PATH=DIR ...]
 * [--profile-json FILE] DIR MODULE [FUNCTION ARGS...]
 *
 * Loads MODULE (and its @includes) from DIR, then optionally applies the
 * binding FUNCTION to a row of the remaining arguments.  Pins and the
 * saved root use the fixed-address native arena by default; --text-hash selects
 * the reference canonical-text snapshots.  Mirrors the reference loadAssembly /
 * runRepl drivers.
 */

/* 256 MiB per semispace, grows on demand.  The moving live set of a large
 * assembly is tens of MB (the compiled system lives in the store), so this
 * is sized for allocation throughput, not for the live set: halving it
 * again costs ~5% on the eden boot, and 512 MiB measured no faster. */
#ifdef ENKI_WASM
#define BOOT_HEAP_CELLS                ((size_t)1 << 20)
#define BOOT_GC_ALLOCATION_FLOOR_CELLS ((size_t)1 << 18) /* 2 MiB */
#else
#define BOOT_HEAP_CELLS                ((size_t)1 << 25)
#define BOOT_GC_ALLOCATION_FLOOR_CELLS ((size_t)1 << 20) /* 8 MiB */
#endif
// ./build/release/bin/wisp --file-root ../reaver/src ../reaver/src/plan
// main  35.43s user 0.55s system 99% cpu 36.136 total
#define BOOT_DEFAULT_FILE_ROOT "./reaver/src"
#define BOOT_DEFAULT_STORE_DIR "./snap"
#ifdef TRACY_ENABLE
#define BOOT_TRACY_QUANTUM "18446744073709551615"
#endif

typedef struct boot_module {
  pl_val key_v;
  en_env_entry* env;
  struct boot_module* next;
} boot_module;

#define BOOT_TMP_ENV_CAP 256

typedef struct boot_ctx {
  const ax_allocator* loc_a;
  en_wisp* w;
  const char* src_dir_c;
  boot_module* mod_v;
  /* rooted scratch for env lists under construction */
  en_env_entry* tmp_env_v[BOOT_TMP_ENV_CAP];
  size_t tmp_env_s;
  bool emit_top_level_f;
  bool bundled;
  int program_status;
} boot_ctx;

typedef char* (*boot_read_file_fn)(void* io_ctx, const ax_allocator* allocator,
                                   const char* path);
typedef void (*boot_emit_fn)(void* io_ctx, int channel, const char* bytes,
                             size_t len);

static boot_read_file_fn boot_read_file_hook;
static boot_emit_fn boot_emit_hook;
static void* boot_io_ctx;

static void boot_io_set(void* io_ctx, boot_read_file_fn read_file,
                        boot_emit_fn emit) {
  boot_io_ctx = io_ctx;
  boot_read_file_hook = read_file;
  boot_emit_hook = emit;
}

static void boot_emit_bytes(int channel, const char* bytes, size_t len) {
  if (boot_emit_hook != NULL) {
    boot_emit_hook(boot_io_ctx, channel, bytes, len);
    return;
  }
  FILE* file = channel == 1 ? stdout : stderr;
  (void)fwrite(bytes, 1, len, file);
}

static void boot_emitf(int channel, const char* format, ...) {
  char stack[512];
  va_list ap;
  va_start(ap, format);
  int needed = vsnprintf(stack, sizeof(stack), format, ap);
  va_end(ap);
  if (needed < 0)
    return;
  if ((size_t)needed < sizeof(stack)) {
    boot_emit_bytes(channel, stack, (size_t)needed);
    return;
  }
  char* heap = malloc((size_t)needed + 1);
  if (heap == NULL)
    return;
  va_start(ap, format);
  (void)vsnprintf(heap, (size_t)needed + 1, format, ap);
  va_end(ap);
  boot_emit_bytes(channel, heap, (size_t)needed);
  free(heap);
}

static void boot_trace_env(boot_ctx* ctx, pl_root_visit visit, void* gc_ctx,
                           en_env_entry* env) {
#ifndef PL_CACHE_STATS
  (void)ctx;
#endif
  for (en_env_entry* e = env; e != NULL; e = e->next) {
    pl_cache_stat_env_roots(ctx->w->t, 2);
    visit(&e->key_v, gc_ctx);
    visit(&e->val_v, gc_ctx);
  }
}

static void boot_roots(pl_root_visit visit, void* gc_ctx, void* src_ctx) {
  boot_ctx* ctx = src_ctx;
  for (boot_module* mod = ctx->mod_v; mod != NULL; mod = mod->next) {
    visit(&mod->key_v, gc_ctx);
    boot_trace_env(ctx, visit, gc_ctx, mod->env);
  }
  for (size_t i = 0; i < ctx->tmp_env_s; i++)
    boot_trace_env(ctx, visit, gc_ctx, ctx->tmp_env_v[i]);
}

static void boot_env_root_push(boot_ctx* ctx, en_env_entry* env) {
  ax_assertf(ctx->tmp_env_s < BOOT_TMP_ENV_CAP, "env root overflow");
  ctx->tmp_env_v[ctx->tmp_env_s++] = env;
}

static void boot_collect_after_form(boot_ctx* ctx) {
  /*
   * A form boundary is a convenient safe point for dropping its temporary
   * graph, but copying the complete, growing module environment after every
   * form makes assembly quadratic.  Wait until new allocation can pay for
   * copying the prior live set (with a floor for small live sets).  Reserve
   * still collects on exhaustion, so this is a space/throughput policy only.
   */
  (void)pl_gc_collect_if_pressure(ctx->w->t, BOOT_GC_ALLOCATION_FLOOR_CELLS);
}

static void boot_collect_after_invocation(boot_ctx* ctx) {
  pl_gc_collect_now(ctx->w->t);
  pl_store* store = pl_heap_store(ctx->w->t->heap);
  if (store != NULL) {
    pl_store_gc_collect(store);
    pl_store_gc_wait(store);
  }
}

/* ── Environment list helpers (host-side, allocator-backed) ────────────── */

static void boot_env_free(boot_ctx* ctx, en_env_entry* env) {
  while (env != NULL) {
    en_env_entry* next = env->next;
    ax_free(ctx->loc_a, env);
    env = next;
  }
}

static en_env_entry* boot_env_find(boot_ctx* ctx, en_env_entry* env,
                                   pl_val key) {
#ifndef PL_CACHE_STATS
  (void)ctx;
#else
  size_t probes = 0;
#endif
  for (en_env_entry* e = env; e != NULL; e = e->next) {
#ifdef PL_CACHE_STATS
    probes++;
#endif
    if (pl_nat_eq(e->key_v, key)) {
      pl_cache_stat_env_lookup(ctx->w->t, probes, true);
      return e;
    }
  }
  pl_cache_stat_env_lookup(ctx->w->t, probes, false);
  return NULL;
}

static en_env_entry* boot_env_clone(boot_ctx* ctx, en_env_entry* env) {
  en_env_entry* head = NULL;
  en_env_entry** tail = &head;
  for (en_env_entry* e = env; e != NULL; e = e->next) {
    pl_cache_stat_env_clone(ctx->w->t);
    en_env_entry* copy = ax_calloc(ctx->loc_a, en_env_entry, 1);
    if (copy == NULL)
      return NULL;
    *copy = (en_env_entry){
        .key_v = e->key_v, .val_v = e->val_v, .mac_f = e->mac_f, .next = NULL};
    *tail = copy;
    tail = &copy->next;
  }
  return head;
}

static bool boot_env_put(boot_ctx* ctx, en_env_entry** env, en_env_entry* src) {
  en_env_entry* old = boot_env_find(ctx, *env, src->key_v);
  if (old != NULL) {
    old->val_v = src->val_v;
    old->mac_f = src->mac_f;
    return true;
  }
  pl_cache_stat_env_clone(ctx->w->t);
  en_env_entry* copy = ax_calloc(ctx->loc_a, en_env_entry, 1);
  if (copy == NULL)
    return false;
  *copy = (en_env_entry){.key_v = src->key_v,
                         .val_v = src->val_v,
                         .mac_f = src->mac_f,
                         .next = *env};
  *env = copy;
  return true;
}

static en_env_entry* boot_env_merge(boot_ctx* ctx, en_env_entry* old,
                                    en_env_entry* new_env) {
  en_env_entry* out = boot_env_clone(ctx, old);
  if (old != NULL && out == NULL)
    return NULL;
  for (en_env_entry* e = new_env; e != NULL; e = e->next) {
    if (!boot_env_put(ctx, &out, e))
      return NULL;
  }
  return out;
}

static boot_module* boot_module_find(boot_ctx* ctx, pl_val key) {
  for (boot_module* mod = ctx->mod_v; mod != NULL; mod = mod->next) {
    if (pl_nat_eq(mod->key_v, key))
      return mod;
  }
  return NULL;
}

static bool boot_module_put(boot_ctx* ctx, pl_val key, en_env_entry* env) {
  boot_module* mod = ax_calloc(ctx->loc_a, boot_module, 1);
  if (mod == NULL)
    return false;
  *mod = (boot_module){.key_v = key, .env = env, .next = ctx->mod_v};
  ctx->mod_v = mod;
  return true;
}

/* ── Module file handling ──────────────────────────────────────────────── */

static bool boot_eat(char** str_c) {
  for (;;) {
    if (**str_c == ';') {
      while (**str_c != '\n' && **str_c != 0)
        (*str_c)++;
    }
    if (**str_c == ' ' || **str_c == '\n') {
      (*str_c)++;
      continue;
    }
    return **str_c == 0;
  }
}

static bool boot_ok_file_char(char c) {
  return isalnum((unsigned char)c) || c == '_' || c == '-';
}

static bool boot_ok_module_name(const char* mod_c) {
  if (mod_c == NULL || *mod_c == '\0')
    return false;
  for (const char* c = mod_c; *c != '\0'; c++) {
    if (!boot_ok_file_char(*c))
      return false;
  }
  return true;
}

/* @module include forms */
static char* boot_read_include(boot_ctx* ctx, pl_val form) {
  if (!pl_is_nat(form))
    return NULL;
  size_t n = pl_nat_byte_len(form);
  if (n < 2 || pl_nat_byte_at(form, 0) != '@')
    return NULL;
  char* mod_c = ax_calloc(ctx->loc_a, char, n);
  if (mod_c == NULL)
    return NULL;
  for (size_t i = 1; i < n; i++) {
    char c = (char)pl_nat_byte_at(form, i);
    if (!boot_ok_file_char(c)) {
      ax_free(ctx->loc_a, mod_c);
      return NULL;
    }
    mod_c[i - 1] = c;
  }
  mod_c[n - 1] = '\0';
  return mod_c;
}

static char* boot_module_path(boot_ctx* ctx, const char* mod_c) {
  size_t n = strlen(ctx->src_dir_c) + 1 + strlen(mod_c) + 6;
  char* path_c = ax_calloc(ctx->loc_a, char, n + 1);
  if (path_c == NULL)
    return NULL;
  (void)snprintf(path_c, n + 1, "%s/%s.plan", ctx->src_dir_c, mod_c);
  return path_c;
}

static char* boot_read_file(boot_ctx* ctx, const char* path_c) {
  if (boot_read_file_hook != NULL)
    return boot_read_file_hook(boot_io_ctx, ctx->loc_a, path_c);
  FILE* file = fopen(path_c, "rb");
  if (file == NULL) {
    boot_emitf(2, "wisp: failed to open %s\n", path_c);
    return NULL;
  }
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return NULL;
  }
  long len_l = ftell(file);
  if (len_l < 0 || fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return NULL;
  }
  size_t len = (size_t)len_l;
  char* text_c = ax_calloc(ctx->loc_a, char, len + 1);
  if (text_c == NULL) {
    fclose(file);
    return NULL;
  }
  size_t got = fread(text_c, 1, len, file);
  fclose(file);
  if (got != len) {
    ax_free(ctx->loc_a, text_c);
    return NULL;
  }
  text_c[len] = '\0';
  return text_c;
}

static bool boot_process_file(boot_ctx* ctx, const char* mod_c);

static bool boot_process_form(boot_ctx* ctx, pl_val form) {
  char* inc_c = boot_read_include(ctx, form);
  if (inc_c != NULL) {
    bool ok = boot_process_file(ctx, inc_c);
    ax_free(ctx->loc_a, inc_c);
    return ok;
  }

  en_wisp* w = ctx->w;
  pl_val exp = en_wisp_macroexpand(w, form);
  if (exp == 0) {
    boot_collect_after_form(ctx);
    return true;
  }
  pl_val out = en_wisp_thunk(w, exp);
  if (ctx->emit_top_level_f) {
    /* the reference prints `force (showVal out)`: deep-force first */
    out = en_run_nf(w, out);
    char* out_c = en_wisp_print(w, out, NULL);
    if (out_c == NULL)
      return false;
    boot_emitf(2, "%s\n", out_c);
    ax_free(ctx->loc_a, out_c);
  }
  boot_collect_after_form(ctx);
  return true;
}

static en_env_entry* boot_load_module(boot_ctx* ctx, const char* mod_c) {
  en_wisp* w = ctx->w;
  if (!boot_ok_module_name(mod_c)) {
    boot_emitf(2, "wisp: bad path: %s\n", mod_c);
    return NULL;
  }

  size_t mark = en_root_mark(w);
  en_root_push(w, en_string_nat(w, mod_c));
  boot_module* cached = boot_module_find(ctx, w->tmp_v[mark]);
  if (cached != NULL) {
    en_env_entry* out = boot_env_clone(ctx, cached->env);
    en_root_pop(w, mark);
    return out;
  }

  char* path_c = boot_module_path(ctx, mod_c);
  if (path_c == NULL) {
    en_root_pop(w, mark);
    return NULL;
  }
  char* text_c = boot_read_file(ctx, path_c);
  ax_free(ctx->loc_a, path_c);
  if (text_c == NULL) {
    en_root_pop(w, mark);
    return NULL;
  }

  boot_env_free(ctx, w->env);
  w->env = NULL; /* modules load in an empty environment */
  char* cur_c = text_c;
  while (!boot_eat(&cur_c)) {
    pl_val form = en_wisp_parse(w, &cur_c);
    if (!boot_process_form(ctx, form)) {
      ax_free(ctx->loc_a, text_c);
      en_root_pop(w, mark);
      return NULL;
    }
  }
  ax_free(ctx->loc_a, text_c);

  en_env_entry* module_env = boot_env_clone(ctx, w->env);
  if (w->env != NULL && module_env == NULL) {
    en_root_pop(w, mark);
    return NULL;
  }
  en_env_entry* cached_env = boot_env_clone(ctx, module_env);
  if (module_env != NULL && cached_env == NULL) {
    en_root_pop(w, mark);
    return NULL;
  }
  if (!boot_module_put(ctx, w->tmp_v[mark], cached_env)) {
    en_root_pop(w, mark);
    return NULL;
  }
  en_root_pop(w, mark);
  return module_env;
}

static bool boot_process_file(boot_ctx* ctx, const char* mod_c) {
  en_wisp* w = ctx->w;
  size_t mark = en_root_mark(w);
  size_t env_mark = ctx->tmp_env_s;
  en_root_push(w, en_string_nat(w, mod_c));

  en_env_entry* old_env = boot_env_clone(ctx, w->env);
  if (w->env != NULL && old_env == NULL) {
    en_root_pop(w, mark);
    return false;
  }
  boot_env_root_push(ctx, old_env);

  en_env_entry* mod_env = boot_load_module(ctx, mod_c);
  bool found = mod_env != NULL || boot_module_find(ctx, w->tmp_v[mark]) != NULL;
  if (!found) {
    ctx->tmp_env_s = env_mark;
    en_root_pop(w, mark);
    return false;
  }
  boot_env_root_push(ctx, mod_env);

  en_env_entry* merged = boot_env_merge(ctx, old_env, mod_env);
  if ((old_env != NULL || mod_env != NULL) && merged == NULL) {
    ctx->tmp_env_s = env_mark;
    en_root_pop(w, mark);
    return false;
  }
  boot_env_free(ctx, w->env);
  boot_env_free(ctx, old_env);
  boot_env_free(ctx, mod_env);
  w->env = merged;
  ctx->tmp_env_s = env_mark;
  en_root_pop(w, mark);
  return true;
}

/* ── Running a bound function ──────────────────────────────────────────── */

static pl_val boot_make_row(boot_ctx* ctx, int argc, char** argv) {
  en_wisp* w = ctx->w;
  if (argc == 0)
    return 0;
  size_t mark = en_root_mark(w);
  for (int i = 0; i < argc; i++)
    en_root_push(w, en_string_nat(w, argv[i]));
  pl_val row = en_app_make(w, 0, (size_t)argc, &w->tmp_v[mark]);
  en_root_pop(w, mark);
  return row;
}

static pl_val boot_repl_fun(pl_val fun) {
  for (;;) {
    pl_cell* pin = pl_as(PL_TAG_PIN, fun);
    if (pin == NULL || pl_as(PL_TAG_LAW, pl_pin_body(pin)) != NULL)
      return fun;
    fun = pl_pin_body(pin);
  }
}

static bool boot_run_function(boot_ctx* ctx, pl_val fun, int argc,
                              char** argv) {
  en_wisp* w = ctx->w;
  en_env_entry* old_env = w->env;
  size_t env_mark = ctx->tmp_env_s;
  boot_env_root_push(ctx, old_env);
  w->env = NULL;
  w->t->rplan_f = true; /* runRepl runs the program in RPLAN mode */

  size_t mark = en_root_mark(w);
  en_root_push(w, boot_repl_fun(fun));
  en_root_push(w, 0);
  w->tmp_v[mark + 1] = boot_make_row(ctx, argc, argv);

  /* the reference runRepl: force (fun % args), in the root actor so
   * the program may spawn, send, and block on Recv.  Assembly deliberately
   * leaves w->exec NULL and uses the deterministic scheduler; create the
   * persistent worker pool only at this final-program boundary. */
  ax_assume(w->exec == NULL, "boot assembly must be single-threaded");
  er_mt_executor* exec = er_mt_executor_new(w->sched, (er_mt_config){0});
  pl_thread_start_call_nf(w->t, w->tmp_v[mark], w->tmp_v[mark + 1]);
  er_drive_status ds = er_mt_executor_drive(exec, w->self);
  er_mt_executor_free(exec);
  en_root_pop(w, mark);
  w->env = old_env;
  ctx->tmp_env_s = env_mark;
  if (ds != ER_DRIVE_DONE) {
    boot_emitf(2, "wisp: runtime error: %s\n",
               ds == ER_DRIVE_DEADLOCK
                   ? "deadlock: every actor is blocked on Recv"
               : w->t->exn_msg != NULL ? w->t->exn_msg
                                       : "PLAN exception");
    return false;
  }
  if (ctx->bundled) {
    pl_val result = pl_thread_result(w->t);
    if (!pl_is_nat(result) || pl_nat_u64_clamp(result) > 255) {
      boot_emitf(2, "enki: program result must be a natural from 0 to 255\n");
      return false;
    }
    ctx->program_status = (int)pl_nat_u64_clamp(result);
    return true;
  }
#ifndef ENKI_WASM
  /* Piped input the program never read is the signature of running a
   * snapshot whose root is not the repl (a bench or serve run Saved
   * last): the session exits 0 in silence and the user loses an hour.
   * One consumed byte is a fair price for the warning. */
  if (!isatty(0)) {
    struct pollfd pfd = {.fd = 0, .events = POLLIN};
    uint8_t leftover;
    /* zero-timeout poll: only peek at input that is already buffered —
     * a bare read() here blocks forever on a pipe that never closes */
    if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) != 0 &&
        read(0, &leftover, 1) == 1)
      boot_emitf(2, "wisp: warning: the program exited without consuming its "
                    "input — the snapshot root is probably not a repl "
                    "(re-root with a fresh boot)\n");
  }
#endif
  return true;
}

static bool boot_load_assembly(boot_ctx* ctx, const char* mod_c,
                               const char* fn_c, int argc, char** argv) {
  en_wisp* w = ctx->w;
  w->env = NULL;

  pl_store* store = pl_heap_store(w->t->heap);
  bool silo_root_f =
      (pl_store_get_format(store) == PL_STORE_FORMAT_SILO_V1 ||
       pl_store_get_format(store) == PL_STORE_FORMAT_NATIVE_V1) &&
      (strcmp(ctx->src_dir_c, "snap") == 0 ||
       strcmp(ctx->src_dir_c, "./snap") == 0) &&
      strcmp(mod_c, "root") == 0;
  if (silo_root_f) {
    uint8_t hash[32];
    if (!pl_store_get_root(store, hash)) {
      boot_emitf(2, "wisp: snapshot store has no root\n");
      return false;
    }
    pl_val root = pl_store_load(w->t, hash);
    if (fn_c == NULL)
      return true;
    if (strcmp(fn_c, "_") != 0) {
      boot_emitf(2, "wisp: snapshot root only binds _\n");
      return false;
    }
    /* A snapshot rooted at plain data (a value some non-repl run
     * Saved last) "runs" to itself and exits 0 in silence — an
     * infamous time sink.  Warn loudly; the run still proceeds. */
    {
      pl_val prog = boot_repl_fun(root);
      if (pl_is_nat63(prog) || pl_arity(prog) == 0)
        boot_emitf(2, "wisp: warning: snapshot root is not a runnable program "
                      "(saved by a non-repl run?) — stdin will be ignored; "
                      "re-root with a fresh boot to get a repl\n");
    }
    return boot_run_function(ctx, root, argc, argv);
  }

  /* the reference loadAssembly: snapshots load in RPLAN mode, plan
   * sources in BPLAN mode (op 82 is gated on this) */
  w->t->rplan_f = strcmp(ctx->src_dir_c, "snap") == 0;
  if (!boot_process_file(ctx, mod_c))
    return false;
  if (fn_c == NULL)
    return true;

  size_t mark = en_root_mark(w);
  en_root_push(w, en_string_nat(w, fn_c));
  en_env_entry* ent = en_wisp_getenv(w, w->tmp_v[mark]);
  en_root_pop(w, mark);
  if (ent == NULL) {
    boot_emitf(2, "wisp: program unbound: %s\n", fn_c);
    return false;
  }
  return boot_run_function(ctx, ent->val_v, argc, argv);
}

#ifndef ENKI_WISP_EMBEDDED

static bool boot_parse_double(const char* s, double* out) {
  char* end = NULL;
  double v = strtod(s, &end);
  if (end == s || *end != '\0' || v < 0.0)
    return false;
  *out = v;
  return true;
}

static void boot_usage(const char* argv0_c) {
  fprintf(stderr,
          "usage: %s [--gui] [--text-hash] "
          "[--file-root DIR | --file-mount /PATH=DIR ...] "
          "[--wait-for-tracy[=SECONDS]] "
          "[--profile-json FILE] DIR MODULE [FUNCTION ARGS...]\n",
          argv0_c);
}

static const char* boot_env_file_root(void) {
  const char* env_c = getenv("ENKI_WISP_FILE_ROOT");
  return env_c != NULL && env_c[0] != '\0' ? env_c : BOOT_DEFAULT_FILE_ROOT;
}

/* Default the global compile cache to ~/.cache/enki/codecache: the
 * store layer opens it lazily and disables itself when the directory
 * cannot be created (CI sandboxes).  PL_CODECACHE=0 or an explicit
 * PL_CODECACHE_DIR always wins. */
static void boot_default_codecache(void) {
  if (getenv("PL_CODECACHE_DIR") != NULL)
    return;
  const char* home = getenv("HOME");
  if (home == NULL || home[0] == '\0')
    return;
  static char dir_c[1024];
  int n = snprintf(dir_c, sizeof(dir_c), "%s/.cache", home);
  if (n < 0 || (size_t)n >= sizeof(dir_c) - 32)
    return;
  (void)mkdir(dir_c, 0755);
  (void)snprintf(dir_c + n, sizeof(dir_c) - (size_t)n, "/enki");
  (void)mkdir(dir_c, 0755);
  (void)snprintf(dir_c + n, sizeof(dir_c) - (size_t)n, "/enki/codecache");
  (void)setenv("PL_CODECACHE_DIR", dir_c, 0);
}

/* A normal scheduler quantum repeatedly closes and reopens every live Tracy
 * zone.  Profiling favors a compact trace over scheduler fairness, so make a
 * Tracy-enabled wisp run effectively non-preemptive. */
static bool boot_configure_tracy_quantum(void) {
#ifdef TRACY_ENABLE
  return setenv("ENKI_QUANTUM", BOOT_TRACY_QUANTUM, 1) == 0 &&
         setenv("ENKI_ROOT_QUANTUM", BOOT_TRACY_QUANTUM, 1) == 0;
#else
  return true;
#endif
}

static bool boot_bundle_load(pl_thread* t, const uint8_t hash[32], pl_val* pin,
                             char* err, size_t cap) {
  pl_catch c;
  pl_catch_init(t, &c);
  if (setjmp(c.jb) == 0) {
    *pin = pl_store_load(t, hash);
    pl_catch_pop(t, &c);
    return true;
  }
  pl_catch_unwind(t, &c);
  (void)snprintf(err, cap, "%s",
                 t->exn_msg != NULL ? t->exn_msg : "cannot load entry pin");
  return false;
}

static int boot_bundle_command(int argc, char** argv, en_bundle* existing) {
  const char* output = NULL;
  const char* hash_text = NULL;
  const char* dir = "./snap";
  bool explicit_store = false;
  for (int i = 2; i < argc; i++) {
    if (i + 1 >= argc) {
      goto usage;
    }
    if (strcmp(argv[i], "--entry") == 0 && hash_text == NULL) {
      hash_text = argv[++i];
    } else if (strcmp(argv[i], "-o") == 0 && output == NULL) {
      output = argv[++i];
    } else if (strcmp(argv[i], "--store") == 0 && !explicit_store) {
      dir = argv[++i];
      explicit_store = true;
    } else {
      goto usage;
    }
  }
  if (hash_text == NULL || output == NULL || output[0] == '\0' ||
      strlen(hash_text) != 64) {
    goto usage;
  }
  uint8_t hash[32];
  for (size_t i = 0; i < 32; i++) {
    unsigned value = 0;
    for (size_t j = 0; j < 2; j++) {
      unsigned char ch = (unsigned char)hash_text[(2 * i) + j];
      if (!isxdigit(ch)) {
        goto usage;
      }
      value = (value * 16) +
              (unsigned)(isdigit(ch) ? ch - '0' : tolower(ch) - 'a' + 10);
    }
    hash[i] = (uint8_t)value;
  }
  char err[256] = {0};
  pl_val pin = 0;
  pl_store* store;
  if (existing->payload != NULL && !explicit_store) {
    store = pl_store_new_bundle(existing->payload, existing->payload_len,
                                existing->entry_hash, &pin, err, sizeof(err));
  } else {
    size_t n = strlen(dir) + sizeof("/arena.dat");
    char* native = malloc(n);
    if (native == NULL) {
      fprintf(stderr, "enki: out of memory\n");
      return 1;
    }
    (void)snprintf(native, n, "%s/arena.dat", dir);
    if (access(native, F_OK) == 0) {
      store = pl_store_new_native_ro(dir, err, sizeof(err));
    } else {
      store = pl_store_new_silo_ro(dir, (size_t)1 << 30);
      if (store == NULL) {
        (void)snprintf(err, sizeof(err), "cannot open source store %s", dir);
      }
    }
    free(native);
  }
  if (store == NULL) {
    fprintf(stderr, "enki: %s\n", err);
    return 1;
  }
  pl_heap* heap = pl_heap_new(1U << 16, store);
  pl_thread* t = pl_thread_new(heap);
  uint8_t* payload = NULL;
  uint8_t* blob = NULL;
  size_t payload_len = 0;
  size_t blob_len = 0;
  bool ok =
      boot_bundle_load(t, hash, &pin, err, sizeof(err)) &&
      pl_store_bundle_encode(pin, &payload, &payload_len, err, sizeof(err)) &&
      en_bundle_blob(payload, payload_len, hash, &blob, &blob_len, err,
                     sizeof(err)) &&
      en_bundle_write(output, blob, blob_len, err, sizeof(err));
  free(blob);
  free(payload);
  pl_thread_free(t);
  pl_heap_free(heap);
  pl_store_free(store);
  if (!ok) {
    fprintf(stderr, "enki: %s\n", err);
  }
  return ok ? 0 : 1;
usage:
  fprintf(stderr, "usage: enki bundle --entry <64-hex SHA-256> -o <path> "
                  "[--store <directory>]\n");
  return 2;
}

static int boot_bundle_run(int argc, char** argv, const en_bundle* bundle) {
  char err[256];
  pl_val entry;
  pl_store* store =
      pl_store_new_bundle(bundle->payload, bundle->payload_len,
                          bundle->entry_hash, &entry, err, sizeof(err));
  if (store == NULL) {
    fprintf(stderr, "enki: %s\n", err);
    return 126;
  }
  pl_heap* heap = pl_heap_new(BOOT_HEAP_CELLS, store);
  en_wisp* w = en_wisp_new(heap);
  if (w == NULL) {
    fprintf(stderr, "enki: out of memory\n");
    pl_heap_free(heap);
    pl_store_free(store);
    return 126;
  }
  er_scheduler* sched = er_scheduler_new(store, (er_config){0});
  w->sched = sched;
  w->self = er_scheduler_adopt(sched, w->t);
  boot_ctx ctx = {.loc_a = ax_allocator_system(), .w = w, .bundled = true};
  pl_gc_add_root_source(heap, boot_roots, &ctx);
  int status =
      boot_run_function(&ctx, entry, argc, argv) ? ctx.program_status : 1;
  pl_gc_del_root_source(heap, boot_roots, &ctx);
  er_scheduler_free(sched);
  en_wisp_free(w);
  pl_heap_free(heap);
  pl_store_free(store);
  pl_nogfx_poll();
  return status;
}

static int wisp_run_body(int argc, char** argv, int argi,
                         const char* file_root_c, pl_file_mount* mounts,
                         size_t mount_count, const char* profile_json_c,
                         double tracy_wait_s, bool text_hash_f) {
  if (profile_json_c != NULL && !ax_profile_json_start(profile_json_c)) {
    fprintf(stderr, "wisp: cannot open profile JSON `%s`: %s\n", profile_json_c,
            strerror(errno));
    return 1;
  }

  ax_wait_for_tracy(tracy_wait_s);

  pl_store* store;
  if (text_hash_f) {
    store = pl_store_new_mem();
  } else {
    bool created = mkdir(BOOT_DEFAULT_STORE_DIR, 0777) == 0;
    if (!created && errno != EEXIST) {
      fprintf(stderr, "wisp: cannot create snapshot store %s\n",
              BOOT_DEFAULT_STORE_DIR);
      (void)ax_profile_json_finish();
      return 1;
    }
    /* Reopening also finishes a directory barrier interrupted during an
     * earlier creation attempt. */
    {
      int parent = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
      int synced = parent < 0 ? -1 : fsync(parent);
      if (parent >= 0)
        close(parent);
      if (synced != 0) {
        fprintf(stderr,
                "wisp: cannot synchronize snapshot directory creation: %s\n",
                strerror(errno));
        (void)ax_profile_json_finish();
        return 1;
      }
    }
    char store_err[256];
    store = pl_store_new_native(BOOT_DEFAULT_STORE_DIR, store_err,
                                sizeof(store_err));
    if (store == NULL) {
      fprintf(stderr, "wisp: cannot open native store %s: %s\n",
              BOOT_DEFAULT_STORE_DIR, store_err);
      (void)ax_profile_json_finish();
      return 1;
    }
  }
  pl_heap* heap = pl_heap_new(BOOT_HEAP_CELLS, store);
  en_wisp* w = en_wisp_new(heap);
  if (w == NULL) {
    fprintf(stderr, "wisp: oom\n");
    pl_heap_free(heap);
    pl_store_free(store);
    if (!ax_profile_json_finish())
      fprintf(stderr, "wisp: failed to finalize profile JSON\n");
    return 1;
  }
  pl_file_mounts file_mounts = {.entries = mounts, .count = mount_count};
#ifndef ENKI_WASM
  pl_native_host_install();
  pl_native_host_set_file_root(w->t, file_root_c);
#else
  pl_thread_set_host_scope(w->t, (void*)file_root_c);
#endif
  w->t->rplan_file_mounts = file_mounts;

  /* the boot thread is the root actor (the reference withNewRts);
   * spawned actors inherit the ReadFile jail */
  er_scheduler* sched =
      er_scheduler_new(store, (er_config){.file_root_c = file_root_c,
                                          .file_mounts = file_mounts});
  w->sched = sched;
  w->self = er_scheduler_adopt(sched, w->t);

  boot_ctx* ctx = malloc(sizeof(*ctx));
  ax_assume(ctx != NULL, "oom");
  *ctx = (boot_ctx){
      .loc_a = ax_allocator_system(),
      .w = w,
      .src_dir_c = argv[argi],
      .mod_v = NULL,
      .emit_top_level_f = true,
  };
  pl_gc_add_root_source(heap, boot_roots, ctx);

  volatile int exit_code = 1;
  w->err_f = true;
  if (setjmp(w->errjmp) != 0) {
    fprintf(stderr, "wisp: %s\n",
            w->msg_c == NULL ? "unknown error" : w->msg_c);
  } else {
    const char* fn_c = argc - argi >= 3 ? argv[argi + 2] : NULL;
    int run_argc = argc - argi >= 4 ? argc - argi - 3 : 0;
    char** run_argv = argc - argi >= 4 ? argv + argi + 3 : NULL;
    bool ok = boot_load_assembly(ctx, argv[argi + 1], fn_c, run_argc, run_argv);
    exit_code = ok ? 0 : 1;
  }

  pl_gc_del_root_source(heap, boot_roots, ctx);
  for (boot_module* mod = ctx->mod_v; mod != NULL;) {
    boot_module* next = mod->next;
    boot_env_free(ctx, mod->env);
    ax_free(ctx->loc_a, mod);
    mod = next;
  }
  free(ctx);
  er_scheduler_free(sched); /* leftover actors die with the program */
  en_wisp_free(w);
  pl_heap_free(heap);
  pl_store_free(store);
  pl_nogfx_poll();
  if (!ax_profile_json_finish()) {
    fprintf(stderr, "wisp: failed to finalize profile JSON\n");
    exit_code = 1;
  }
  return exit_code;
}

#if defined(PL_NOGFX) && defined(__APPLE__)
typedef struct wisp_gui_args {
  int argc;
  char** argv;
  int argi;
  const char* file_root_c;
  pl_file_mount* mounts;
  size_t mount_count;
  const char* profile_json_c;
  double tracy_wait_s;
  bool text_hash_f;
  int rc;
} wisp_gui_args;

static void* wisp_gui_render_thread(void* raw) {
  wisp_gui_args* a = raw;
  ax_diag_set_thread_name("Render/VM-Root");
  pl_nogfx_set_render_thread();
  a->rc = wisp_run_body(a->argc, a->argv, a->argi, a->file_root_c, a->mounts,
                        a->mount_count, a->profile_json_c, a->tracy_wait_s,
                        a->text_hash_f);
  pl_nogfx_clear_render_thread();
  pl_nogfx_os_main_stop();
  return NULL;
}
#endif

static bool boot_add_mount(pl_file_mount* entries, size_t count, char* spec) {
  char* eq = strchr(spec, '=');
  if (eq == NULL || !eq[1]) {
    fprintf(stderr, "wisp: expected --file-mount /PATH=DIR\n");
    return false;
  }
  *eq = 0;
  if (!pl_rplan_mount_allowed((pl_file_mounts){entries, count}, spec)) {
    fprintf(stderr, "wisp: invalid or overlapping file mount: %s\n", spec);
    return false;
  }
  char* root = realpath(eq + 1, NULL);
  struct stat st;
  if (!root || stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "wisp: file mount is not a directory: %s\n", eq + 1);
    free(root);
    return false;
  }
  entries[count] = (pl_file_mount){.prefix = spec, .root = root};
  return true;
}

static int boot_from_files(int argc, char** argv, pl_file_mount* mounts) {
  boot_default_codecache();
  if (!boot_configure_tracy_quantum()) {
    fprintf(stderr, "wisp: cannot configure Tracy quantum: %s\n",
            strerror(errno));
    return 1;
  }
  const char* file_root_c = NULL;
  size_t mount_count = 0;
  const char* profile_json_c = NULL;
  double tracy_wait_s = 0.0;
  bool text_hash_f = false;
  bool gui_split_f = false;
  int argi = 1;
  while (argi < argc && strncmp(argv[argi], "--", 2) == 0) {
    if (strcmp(argv[argi], "--") == 0) {
      argi++;
      break;
    }
    if (strcmp(argv[argi], "--gui") == 0) {
      gui_split_f = true;
      argi++;
      continue;
    }
    if (strcmp(argv[argi], "--text-hash") == 0) {
      text_hash_f = true;
      argi++;
      continue;
    }
    bool mount =
        strcmp(argv[argi], "--file-mount") == 0 ||
        strncmp(argv[argi], "--file-mount=", sizeof("--file-mount=") - 1) == 0;
    if (mount || strcmp(argv[argi], "--file-root") == 0 ||
        strncmp(argv[argi], "--file-root=", sizeof("--file-root=") - 1) == 0) {
      char* value = strchr(argv[argi++], '=');
      if (value) {
        value++;
      } else if (argi < argc) {
        value = argv[argi++];
      }
      if (!value || !*value) {
        boot_usage(argv[0]);
        return 2;
      }
      if (mount) {
        if (!boot_add_mount(mounts, mount_count, value))
          return 2;
        mount_count++;
      } else {
        file_root_c = value;
      }
      continue;
    }
    if (strcmp(argv[argi], "--profile-json") == 0) {
      if (argi + 1 >= argc || argv[argi + 1][0] == '\0') {
        boot_usage(argv[0]);
        return 2;
      }
      profile_json_c = argv[argi + 1];
      argi += 2;
      continue;
    }
    const char json_prefix_c[] = "--profile-json=";
    size_t json_prefix_s = sizeof(json_prefix_c) - 1;
    if (strncmp(argv[argi], json_prefix_c, json_prefix_s) == 0) {
      profile_json_c = argv[argi] + json_prefix_s;
      if (profile_json_c[0] == '\0') {
        boot_usage(argv[0]);
        return 2;
      }
      argi++;
      continue;
    }
    if (strcmp(argv[argi], "--wait-for-tracy") == 0) {
      tracy_wait_s = 10.0;
      if (argi + 1 < argc && strncmp(argv[argi + 1], "--", 2) != 0) {
        double parsed_s;
        if (boot_parse_double(argv[argi + 1], &parsed_s)) {
          tracy_wait_s = parsed_s;
          argi++;
        }
      }
      argi++;
      continue;
    }
    const char tracy_prefix_c[] = "--wait-for-tracy=";
    size_t tracy_prefix_s = sizeof(tracy_prefix_c) - 1;
    if (strncmp(argv[argi], tracy_prefix_c, tracy_prefix_s) == 0) {
      if (!boot_parse_double(argv[argi] + tracy_prefix_s, &tracy_wait_s)) {
        boot_usage(argv[0]);
        return 2;
      }
      argi++;
      continue;
    }
    boot_usage(argv[0]);
    return 2;
  }

  if (argc - argi < 2) {
    boot_usage(argv[0]);
    return 2;
  }
  if (mount_count && file_root_c) {
    fprintf(stderr, "wisp: --file-root and --file-mount overlap at /\n");
    return 2;
  }
  if (!mount_count && !file_root_c)
    file_root_c = boot_env_file_root();

#if defined(PL_NOGFX) && defined(__APPLE__)
  if (gui_split_f) {
    pl_nogfx_os_main_prepare();
    wisp_gui_args ga = {
        .argc = argc,
        .argv = argv,
        .argi = argi,
        .file_root_c = file_root_c,
        .mounts = mounts,
        .mount_count = mount_count,
        .profile_json_c = profile_json_c,
        .tracy_wait_s = tracy_wait_s,
        .text_hash_f = text_hash_f,
        .rc = 1,
    };
    pthread_t tid;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
      fprintf(stderr, "wisp: failed to init GUI render thread attributes\n");
      return 1;
    }
    if (pthread_attr_setstacksize(&attr, (size_t)16 * 1024 * 1024) != 0) {
      pthread_attr_destroy(&attr);
      fprintf(stderr, "wisp: failed to set GUI render thread stack size\n");
      return 1;
    }
    if (pthread_create(&tid, &attr, wisp_gui_render_thread, &ga) != 0) {
      pthread_attr_destroy(&attr);
      fprintf(stderr, "wisp: failed to spawn GUI render thread\n");
      return 1;
    }
    pthread_attr_destroy(&attr);
    pl_nogfx_os_main_run();
    ax_assume(pthread_join(tid, NULL) == 0, "wisp GUI render thread join");
    return ga.rc;
  }
#else
  if (gui_split_f) {
#ifndef PL_NOGFX
    fprintf(stderr, "wisp: --gui requested on build without NOGFX support\n");
#endif
  }
#endif

  return wisp_run_body(argc, argv, argi, file_root_c, mounts, mount_count,
                       profile_json_c, tracy_wait_s, text_hash_f);
}

int main(int argc, char** argv) {
  ax_diag_init();
  pl_law_prof_init();
  ax_diag_set_thread_name("OS-Main/Cocoa-SDL");
  en_bundle bundle;
  char bundle_err[256];
  int found = en_bundle_locate(&bundle, bundle_err, sizeof(bundle_err));
  if (found < 0) {
    fprintf(stderr, "enki: %s\n", bundle_err);
    return 126;
  }
  const char* mode = getenv("ENKI_BUNDLE_MODE");
  bool rebundle = found > 0 && mode != NULL && strcmp(mode, "1") == 0;
  if (found > 0 || (argc > 1 && strcmp(argv[1], "bundle") == 0)) {
    /* Neither the bundle writer nor a bundled program opens a global cache. */
    if (setenv("PL_CODECACHE", "0", 1) != 0) {
      fprintf(stderr, "enki: cannot disable persistent cache\n");
      en_bundle_close(&bundle);
      return 126;
    }
    int status;
    if (found > 0 && !rebundle) {
      struct sigaction action = {.sa_handler = SIG_DFL};
      sigemptyset(&action.sa_mask);
      if (sigaction(SIGPIPE, &action, NULL) != 0) {
        fprintf(stderr, "enki: cannot restore SIGPIPE\n");
        en_bundle_close(&bundle);
        return 126;
      }
      pl_rplan_unix_tool();
      status = boot_bundle_run(argc, argv, &bundle);
    } else if (argc > 1 && strcmp(argv[1], "bundle") == 0) {
      status = boot_bundle_command(argc, argv, &bundle);
    } else {
      fprintf(stderr, "enki: ENKI_BUNDLE_MODE=1 requires the bundle command\n");
      status = 2;
    }
    en_bundle_close(&bundle);
    return status;
  }

  pl_file_mount* mounts = calloc((size_t)argc + 1, sizeof(*mounts));
  ax_assume(mounts != NULL, "oom");
  int status = boot_from_files(argc, argv, mounts);
  pl_law_prof_finish();
  ax_diag_finish();
  for (size_t i = 0; mounts[i].root; i++)
    free((void*)mounts[i].root);
  free(mounts);
  return status;
}
#endif
