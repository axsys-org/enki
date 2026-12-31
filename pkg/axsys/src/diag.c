#include "axsys/diag.h"

#ifdef ENKI_WASM

void ax_diag_init(void) {}
void ax_diag_finish(void) {}
bool ax_diag_enabled(void) {
  return false;
}
uint32_t ax_diag_level(void) {
  return 0;
}
uint64_t ax_diag_exp_mask(void) {
  return 0;
}
uint64_t ax_diag_now_ns(void) {
  return 0;
}
void ax_diag_set_thread_name(const char* name) {
  (void)name;
}
void ax_diag_emit(uint16_t cat, uint16_t kind, uint32_t phase, uint64_t a,
                  uint64_t b, uint64_t c, uint64_t d) {
  (void)cat;
  (void)kind;
  (void)phase;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
}
void ax_diag_emit_at(uint64_t ts_ns, uint16_t cat, uint16_t kind,
                     uint32_t phase, uint64_t a, uint64_t b, uint64_t c,
                     uint64_t d) {
  (void)ts_ns;
  (void)cat;
  (void)kind;
  (void)phase;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
}

#else

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(__clang__)
#include <os/signpost.h>
#endif

#define AX_DIAG_CHUNK_CAP 65536u

typedef struct ax_diag_rec {
  uint64_t ts_ns;
  uint16_t cat;
  uint16_t kind;
  uint32_t phase;
  uint64_t a;
  uint64_t b;
  uint64_t c;
  uint64_t d;
} ax_diag_rec;

typedef struct ax_diag_chunk {
  struct ax_diag_chunk* next;
  uint32_t count;
  ax_diag_rec recs[AX_DIAG_CHUNK_CAP];
} ax_diag_chunk;

typedef struct ax_diag_tbuf {
  struct ax_diag_tbuf* next;
  uint32_t tid;
  char name[48];
  ax_diag_chunk* head;
  ax_diag_chunk* tail;
} ax_diag_tbuf;

static _Atomic bool g_diag_inited = false;
static _Atomic bool g_diag_enabled = false;
static _Atomic uint32_t g_diag_level = 0;
static _Atomic uint64_t g_diag_exp_mask = 0;
static _Atomic bool g_diag_signpost = false;
static _Atomic uint32_t g_diag_next_tid = 1;
static uint64_t g_diag_t0_ns = 0;
static char g_diag_prefix[512];
static pthread_mutex_t g_diag_mu = PTHREAD_MUTEX_INITIALIZER;
static ax_diag_tbuf* g_diag_tbufs = NULL;
static _Thread_local ax_diag_tbuf* tls_diag_buf = NULL;
static bool g_diag_finished = false;

#if defined(__APPLE__) && defined(__clang__)
static os_log_t g_signpost_log = NULL;
#endif

uint64_t ax_diag_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint64_t parse_exp_mask(const char* s) {
  if (!s || !s[0])
    return 0;
  uint64_t mask = 0;
  if (s[0] >= '0' && s[0] <= '9')
    return strtoull(s, NULL, 0);
  if (strstr(s, "no_present"))
    mask |= AX_EXP_NO_PRESENT;
  if (strstr(s, "static_scene"))
    mask |= AX_EXP_STATIC_SCENE;
  if (strstr(s, "state_only"))
    mask |= AX_EXP_STATE_ONLY;
  if (strstr(s, "capture_mode_d"))
    mask |= AX_EXP_CAPTURE_MODE_D;
  if (strstr(s, "unreflected"))
    mask |= AX_EXP_UNREFLECTED;
  if (strstr(s, "text_free"))
    mask |= AX_EXP_TEXT_FREE;
  return mask;
}

void ax_diag_init(void) {
  if (atomic_load_explicit(&g_diag_inited, memory_order_acquire))
    return;
  pthread_mutex_lock(&g_diag_mu);
  if (!atomic_load_explicit(&g_diag_inited, memory_order_relaxed)) {
    const char* exp_env = getenv("SHRINE_DIAG_EXP");
    atomic_store_explicit(&g_diag_exp_mask, parse_exp_mask(exp_env),
                          memory_order_release);
    const char* path = getenv("SHRINE_DIAG_TRACE");
    if (path && path[0] != '\0') {
      size_t n = strlen(path);
      if (n >= sizeof(g_diag_prefix))
        n = sizeof(g_diag_prefix) - 1;
      memcpy(g_diag_prefix, path, n);
      g_diag_prefix[n] = '\0';
      g_diag_t0_ns = ax_diag_now_ns();
      const char* lvl = getenv("SHRINE_DIAG_LEVEL");
      uint32_t lv = (lvl && lvl[0]) ? (uint32_t)atoi(lvl) : 1u;
      if (lv < 1u)
        lv = 1u;
      atomic_store_explicit(&g_diag_level, lv, memory_order_release);
      const char* sp = getenv("SHRINE_DIAG_SIGNPOST");
      if (sp && sp[0] && sp[0] != '0') {
        atomic_store_explicit(&g_diag_signpost, true, memory_order_release);
#if defined(__APPLE__) && defined(__clang__)
        g_signpost_log = os_log_create("org.shrine.desktop",
                                       OS_LOG_CATEGORY_POINTS_OF_INTEREST);
#endif
      }
      atomic_store_explicit(&g_diag_enabled, true, memory_order_release);
      atexit(ax_diag_finish);
    }
    atomic_store_explicit(&g_diag_inited, true, memory_order_release);
  }
  pthread_mutex_unlock(&g_diag_mu);
}

bool ax_diag_enabled(void) {
  if (!atomic_load_explicit(&g_diag_inited, memory_order_acquire))
    ax_diag_init();
  return atomic_load_explicit(&g_diag_enabled, memory_order_acquire);
}

uint32_t ax_diag_level(void) {
  if (!atomic_load_explicit(&g_diag_inited, memory_order_acquire))
    ax_diag_init();
  return atomic_load_explicit(&g_diag_level, memory_order_acquire);
}

uint64_t ax_diag_exp_mask(void) {
  if (!atomic_load_explicit(&g_diag_inited, memory_order_acquire))
    ax_diag_init();
  return atomic_load_explicit(&g_diag_exp_mask, memory_order_acquire);
}

static ax_diag_tbuf* diag_get_tbuf(void) {
  ax_diag_tbuf* tb = tls_diag_buf;
  if (tb != NULL)
    return tb;
  tb = calloc(1, sizeof(*tb));
  if (!tb)
    return NULL;
  tb->tid =
      atomic_fetch_add_explicit(&g_diag_next_tid, 1u, memory_order_relaxed);
  (void)snprintf(tb->name, sizeof(tb->name), "thread-%u", tb->tid);
  ax_diag_chunk* ch = calloc(1, sizeof(*ch));
  if (!ch) {
    free(tb);
    return NULL;
  }
  tb->head = ch;
  tb->tail = ch;
  pthread_mutex_lock(&g_diag_mu);
  tb->next = g_diag_tbufs;
  g_diag_tbufs = tb;
  pthread_mutex_unlock(&g_diag_mu);
  tls_diag_buf = tb;
  return tb;
}

void ax_diag_set_thread_name(const char* name) {
  if (!name || !ax_diag_enabled())
    return;
  ax_diag_tbuf* tb = diag_get_tbuf();
  if (!tb)
    return;
  size_t n = strlen(name);
  if (n >= sizeof(tb->name))
    n = sizeof(tb->name) - 1;
  memcpy(tb->name, name, n);
  tb->name[n] = '\0';
}

void ax_diag_emit_at(uint64_t ts_ns, uint16_t cat, uint16_t kind,
                     uint32_t phase, uint64_t a, uint64_t b, uint64_t c,
                     uint64_t d) {
  if (!atomic_load_explicit(&g_diag_enabled, memory_order_relaxed))
    return;
  ax_diag_tbuf* tb = diag_get_tbuf();
  if (!tb)
    return;
  ax_diag_chunk* ch = tb->tail;
  if (ch->count >= AX_DIAG_CHUNK_CAP) {
    ax_diag_chunk* nch = calloc(1, sizeof(*nch));
    if (!nch)
      return;
    ch->next = nch;
    tb->tail = nch;
    ch = nch;
  }
  ax_diag_rec* r = &ch->recs[ch->count++];
  r->ts_ns = ts_ns;
  r->cat = cat;
  r->kind = kind;
  r->phase = phase;
  r->a = a;
  r->b = b;
  r->c = c;
  r->d = d;

#if defined(__APPLE__) && defined(__clang__)
  if (atomic_load_explicit(&g_diag_signpost, memory_order_relaxed) &&
      g_signpost_log != NULL) {
    if (kind == AX_DK_FRAME_BEGIN)
      os_signpost_interval_begin(g_signpost_log, (os_signpost_id_t)(a + 1),
                                 "Frame", "frame=%" PRIu64 " serial=%" PRIu64,
                                 a, b);
    else if (kind == AX_DK_FRAME_END)
      os_signpost_interval_end(g_signpost_log, (os_signpost_id_t)(a + 1),
                               "Frame", "shown=%" PRIu64, c);
    else if (kind == AX_DK_GFX_SUBMIT)
      os_signpost_event_emit(g_signpost_log, OS_SIGNPOST_ID_EXCLUSIVE,
                             "GfxSubmit", "serial=%" PRIu64, a);
    else if (kind == AX_DK_GC1_MINOR)
      os_signpost_event_emit(g_signpost_log, OS_SIGNPOST_ID_EXCLUSIVE,
                             "GC1Minor", "dur_us=%" PRIu64, a / 1000);
  }
#endif
}

void ax_diag_emit(uint16_t cat, uint16_t kind, uint32_t phase, uint64_t a,
                  uint64_t b, uint64_t c, uint64_t d) {
  if (!atomic_load_explicit(&g_diag_enabled, memory_order_relaxed))
    return;
  ax_diag_emit_at(ax_diag_now_ns(), cat, kind, phase, a, b, c, d);
}

static const char* cat_name(uint16_t cat) {
  switch (cat) {
  case AX_DCAT_META:
    return "meta";
  case AX_DCAT_INPUT:
    return "input";
  case AX_DCAT_SCHED:
    return "sched";
  case AX_DCAT_FOIL:
    return "foil";
  case AX_DCAT_LAYOUT:
    return "layout";
  case AX_DCAT_RENDER:
    return "render";
  case AX_DCAT_GPU:
    return "gpu";
  case AX_DCAT_GC:
    return "gc";
  case AX_DCAT_TRAJ:
    return "traj";
  case AX_DCAT_AMP:
    return "amp";
  default:
    return "other";
  }
}

static const char* kind_name(uint16_t kind) {
  switch (kind) {
  case AX_DK_CLOCK_SYNC:
    return "clock_sync";
  case AX_DK_REPLAY_PUSH:
    return "replay_push";
  case AX_DK_OS_SDL_RX:
    return "os_sdl_rx";
  case AX_DK_OS_SI_FEED:
    return "os_si_feed";
  case AX_DK_OS_WAKE:
    return "os_wake";
  case AX_DK_INPUT_WAIT_B:
  case AX_DK_INPUT_WAIT_E:
    return "InputWait";
  case AX_DK_INPUT_POLL:
    return "InputPoll";
  case AX_DK_INPUT_CONSUME:
    return "InputConsume";
  case AX_DK_RUN_ON_MAIN:
    return "run_on_os_main";
  case AX_DK_CTRL_WAIT:
    return "er_controller_wait";
  case AX_DK_GFX_PUMP:
    return "er_gfx_pump";
  case AX_DK_MUTATOR_WAIT:
    return "mutator_wait";
  case AX_DK_SLICE:
    return "actor_slice";
  case AX_DK_GFX_WAIT_TL_B:
  case AX_DK_GFX_WAIT_TL_E:
    return "GfxWaitTimeline";
  case AX_DK_GFX_ACQUIRE:
    return "GfxAcquire";
  case AX_DK_GFX_UPLOAD:
    return "GfxUpload";
  case AX_DK_GFX_SUBMIT:
    return "GfxSubmitAndPresent";
  case AX_DK_GFX_GPU_DONE:
    return "GpuTimelineDone";
  case AX_DK_GFX_END_CMDS:
    return "GfxEndCommands";
  case AX_DK_GFX_RESET_POOL:
    return "GfxResetCommandPool";
  case AX_DK_GFX_READBACK:
    return "GfxReadback";
  case AX_DK_FONT_SHAPE:
    return "FontShape";
  case AX_DK_FONT_ENCODE:
    return "FontEncodeGlyphs";
  case AX_DK_NOGFX_CALL:
    return "NogfxCall";
  case AX_DK_GC1_MINOR:
    return "GC1_minor";
  case AX_DK_GC1_MANUAL:
    return "GC1_manual";
  case AX_DK_OLD_P1:
    return "GC_old_P1";
  case AX_DK_OLD_P2:
    return "GC_old_P2";
  case AX_DK_GC2_P1:
    return "GC2_P1";
  case AX_DK_GC2_P2:
    return "GC2_P2";
  case AX_DK_GC2_SWEEP:
    return "GC2_sweep";
  case AX_DK_FRAME_BEGIN:
  case AX_DK_FRAME_END:
    return "Frame";
  case AX_DK_POLL_STAGE_B:
  case AX_DK_POLL_STAGE_E:
    return "PollEvents";
  case AX_DK_HANDLE_EV_B:
  case AX_DK_HANDLE_EV_E:
    return "HandleEvents";
  case AX_DK_LAYOUT_B:
  case AX_DK_LAYOUT_E:
    return "EnsurePaneLayout";
  case AX_DK_SCOPES_B:
  case AX_DK_SCOPES_E:
    return "BuildGpuScopes";
  case AX_DK_PRESENT_B:
  case AX_DK_PRESENT_E:
    return "PresentGpuScopes";
  case AX_DK_FORCE_GC_B:
  case AX_DK_FORCE_GC_E:
    return "ForceAndGC";
  case AX_DK_PREP_B:
  case AX_DK_PREP_E:
    return "UploadPrepare";
  case AX_DK_FIGMA_EV:
    return "FigmaEvent";
  case AX_DK_FIGMA_DRAW_LIVE_B:
  case AX_DK_FIGMA_DRAW_LIVE_E:
    return "FigmaDrawLive";
  case AX_DK_FIGMA_DRAW_REFL_B:
  case AX_DK_FIGMA_DRAW_REFL_E:
    return "FigmaDrawReflected";
  case AX_DK_FIGMA_OV_B:
  case AX_DK_FIGMA_OV_E:
    return "FigmaDrawOverlay";
  case AX_DK_FIGMA_REMOUNT_B:
  case AX_DK_FIGMA_REMOUNT_E:
    return "FigmaRemount";
  case AX_DK_ALLOC_SNAP:
    return "AllocSnap";
  case AX_DK_TRAJ_SAMPLE:
    return "TrajSample";
  case AX_DK_TRAJ_CAND:
    return "TrajCand";
  case AX_DK_AMP_FRAME:
    return "AmpFrame";
  case AX_DK_AMP_GPU:
    return "AmpGpu";
  default:
    return "unknown";
  }
}

void ax_diag_finish(void) {
  pthread_mutex_lock(&g_diag_mu);
  if (g_diag_finished ||
      !atomic_load_explicit(&g_diag_enabled, memory_order_relaxed)) {
    pthread_mutex_unlock(&g_diag_mu);
    return;
  }
  atomic_store_explicit(&g_diag_enabled, false, memory_order_release);
  g_diag_finished = true;

  char jsonl_path[600];
  char trace_path[600];
  (void)snprintf(jsonl_path, sizeof(jsonl_path), "%s.events.jsonl",
                 g_diag_prefix);
  (void)snprintf(trace_path, sizeof(trace_path), "%s.trace.json",
                 g_diag_prefix);

  FILE* fj = fopen(jsonl_path, "wb");
  FILE* ft = fopen(trace_path, "wb");
  uint64_t pid = (uint64_t)getpid();
  bool first_t = true;

  if (ft)
    (void)fputs("{\"traceEvents\":[", ft);

  for (ax_diag_tbuf* tb = g_diag_tbufs; tb != NULL; tb = tb->next) {
    if (ft) {
      if (!first_t)
        (void)fputc(',', ft);
      first_t = false;
      (void)fprintf(ft,
                    "{\"cat\":\"__metadata\",\"name\":\"thread_name\","
                    "\"ph\":\"M\",\"pid\":%" PRIu64 ",\"tid\":%u,"
                    "\"args\":{\"name\":\"%s\"}}",
                    pid, tb->tid, tb->name);
    }
    for (ax_diag_chunk* ch = tb->head; ch != NULL; ch = ch->next) {
      for (uint32_t i = 0; i < ch->count; i++) {
        const ax_diag_rec* r = &ch->recs[i];
        uint64_t rel_ns =
            (r->ts_ns >= g_diag_t0_ns) ? (r->ts_ns - g_diag_t0_ns) : 0;
        const char* cn = cat_name(r->cat);
        const char* kn = kind_name(r->kind);
        if (fj) {
          (void)fprintf(fj,
                        "{\"t\":%" PRIu64 ",\"rt\":%" PRIu64
                        ",\"tid\":%u,\"tn\":\"%s\",\"cat\":\"%s\",\"k\":%u,"
                        "\"kn\":\"%s\",\"ph\":%u,\"a\":%" PRIu64
                        ",\"b\":%" PRIu64 ",\"c\":%" PRIu64 ",\"d\":%" PRIu64
                        "}\n",
                        r->ts_ns, rel_ns, tb->tid, tb->name, cn, r->kind, kn,
                        r->phase, r->a, r->b, r->c, r->d);
        }
        if (ft) {
          if (!first_t)
            (void)fputc(',', ft);
          first_t = false;
          double ts_us = (double)rel_ns / 1000.0;
          if (r->phase == AX_DPH_COMPLETE) {
            double dur_us = (double)r->a / 1000.0;
            double start_us = ts_us >= dur_us ? (ts_us - dur_us) : 0.0;
            (void)fprintf(ft,
                          "{\"cat\":\"%s\",\"name\":\"%s\",\"ph\":\"X\","
                          "\"ts\":%.3f,\"dur\":%.3f,\"pid\":%" PRIu64
                          ",\"tid\":%u,\"args\":{\"b\":%" PRIu64
                          ",\"c\":%" PRIu64 ",\"d\":%" PRIu64 "}}",
                          cn, kn, start_us, dur_us, pid, tb->tid, r->b, r->c,
                          r->d);
          } else if (r->phase == AX_DPH_BEGIN || r->phase == AX_DPH_END) {
            char ph = r->phase == AX_DPH_BEGIN ? 'B' : 'E';
            (void)fprintf(ft,
                          "{\"cat\":\"%s\",\"name\":\"%s\",\"ph\":\"%c\","
                          "\"ts\":%.3f,\"pid\":%" PRIu64 ",\"tid\":%u,"
                          "\"args\":{\"a\":%" PRIu64 ",\"b\":%" PRIu64
                          ",\"c\":%" PRIu64 ",\"d\":%" PRIu64 "}}",
                          cn, kn, ph, ts_us, pid, tb->tid, r->a, r->b, r->c,
                          r->d);
          } else if (r->phase == AX_DPH_COUNTER) {
            (void)fprintf(ft,
                          "{\"cat\":\"%s\",\"name\":\"%s\",\"ph\":\"C\","
                          "\"ts\":%.3f,\"pid\":%" PRIu64 ",\"tid\":%u,"
                          "\"args\":{\"a\":%" PRIu64 ",\"b\":%" PRIu64
                          ",\"c\":%" PRIu64 ",\"d\":%" PRIu64 "}}",
                          cn, kn, ts_us, pid, tb->tid, r->a, r->b, r->c, r->d);
          } else {
            (void)fprintf(ft,
                          "{\"cat\":\"%s\",\"name\":\"%s\",\"ph\":\"i\","
                          "\"s\":\"t\",\"ts\":%.3f,\"pid\":%" PRIu64
                          ",\"tid\":%u,\"args\":{\"a\":%" PRIu64
                          ",\"b\":%" PRIu64 ",\"c\":%" PRIu64 ",\"d\":%" PRIu64
                          "}}",
                          cn, kn, ts_us, pid, tb->tid, r->a, r->b, r->c, r->d);
          }
        }
      }
    }
  }

  if (ft) {
    (void)fputs("],\"displayTimeUnit\":\"ms\"}\n", ft);
    (void)fclose(ft);
  }
  if (fj)
    (void)fclose(fj);

  pthread_mutex_unlock(&g_diag_mu);
}

#endif
