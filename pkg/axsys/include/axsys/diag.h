#ifndef AX_DIAG_H
#define AX_DIAG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Low-overhead lock-free per-thread flight recorder for interactive
 * performance diagnostics.
 *
 * Activation (zero cost when unset):
 *   SHRINE_DIAG_TRACE=<prefix>  writes <prefix>.events.jsonl and
 *                               <prefix>.trace.json (Perfetto/Chrome Trace)
 *                               on process exit.
 *   SHRINE_DIAG_LEVEL=<0|1|2>   1 = native pipeline + GC + GPU + frames (default)
 *                               2 = detailed Foil sub-stages + work-amplification
 *   SHRINE_DIAG_EXP=<csv|hex>   diagnostic isolation experiment flags:
 *                                 bit 0 (1):  no_present
 *                                 bit 1 (2):  static_scene
 *                                 bit 2 (4):  state_only
 *                                 bit 3 (8):  capture_mode_d
 *                                 bit 4 (16): unreflected
 *                                 bit 5 (32): text_free
 *   SHRINE_DIAG_SIGNPOST=1      also emit macOS os_signpost intervals
 */

typedef enum ax_diag_cat {
  AX_DCAT_META = 0,
  AX_DCAT_INPUT = 1,
  AX_DCAT_SCHED = 2,
  AX_DCAT_FOIL = 3,
  AX_DCAT_LAYOUT = 4,
  AX_DCAT_RENDER = 5,
  AX_DCAT_GPU = 6,
  AX_DCAT_GC = 7,
  AX_DCAT_TRAJ = 8,
  AX_DCAT_AMP = 9,
} ax_diag_cat;

typedef enum ax_diag_phase {
  AX_DPH_INSTANT = 0,
  AX_DPH_BEGIN = 1,
  AX_DPH_END = 2,
  AX_DPH_COUNTER = 3,
  AX_DPH_COMPLETE = 4, /* a = dur_ns, b/c/d = payload */
} ax_diag_phase;

typedef enum ax_diag_kind {
  /* META (0..15) */
  AX_DK_CLOCK_SYNC = 1, /* a=mono_ns, b=sdl_ns */
  AX_DK_THREAD_META = 2,

  /* INPUT (16..47) */
  AX_DK_REPLAY_PUSH = 16,      /* a=ev_id, b=intended_ns, c=sdl_type, d=(x<<32)|y */
  AX_DK_OS_SDL_RX = 17,        /* a=sdl_type, b=sdl_ts_ns, c=win_id, d=(x<<32)|y */
  AX_DK_OS_SI_FEED = 18,       /* a=sdl_type, b=woke, c=dur_ns, d=0 */
  AX_DK_OS_WAKE = 19,          /* a=wake_gen, b=0, c=0, d=0 */
  AX_DK_INPUT_WAIT_B = 20,     /* a=timeout_ms, b=0, c=0, d=0 */
  AX_DK_INPUT_WAIT_E = 21,     /* a=has_events, b=pending_polls, c=dur_ns, d=0 */
  AX_DK_INPUT_POLL = 22,       /* a=batch_serial, b=count, c=newest_seq, d=newest_sdl_ts */
  AX_DK_INPUT_CONSUME = 23,    /* a=batch_serial, b=count, c=dur_ns, d=0 */
  AX_DK_RUN_ON_MAIN = 24,      /* complete: a=dur_ns, b=op_code */

  /* SCHED (48..79) */
  AX_DK_CTRL_WAIT = 48,        /* complete: a=dur_ns, b=gfx_pending_n, c=woken_by_gfx */
  AX_DK_GFX_PUMP = 49,         /* complete: a=dur_ns, b=pending_n */
  AX_DK_MUTATOR_WAIT = 50,     /* complete: a=dur_ns */
  AX_DK_SLICE = 51,            /* complete: a=dur_ns, b=status, c=is_root */

  /* GPU / NOGFX (80..127) */
  AX_DK_GFX_WAIT_TL_B = 80,    /* a=want_serial, b=completed_val */
  AX_DK_GFX_WAIT_TL_E = 81,    /* a=want_serial, b=polls, c=dur_ns */
  AX_DK_GFX_ACQUIRE = 82,      /* complete: a=dur_ns, b=ext_w, c=ext_h, d=ok */
  AX_DK_GFX_UPLOAD = 83,       /* complete: a=dur_ns, b=bytes, c=relocs, d=kind */
  AX_DK_GFX_SUBMIT = 84,       /* instant: a=serial, b=in_flight, c=present, d=0 */
  AX_DK_GFX_GPU_DONE = 85,     /* instant: a=serial, b=gpu_lat_ns, c=submit_ns, d=0 */
  AX_DK_GFX_END_CMDS = 86,     /* complete: a=dur_ns */
  AX_DK_GFX_RESET_POOL = 87,   /* complete: a=dur_ns */
  AX_DK_GFX_READBACK = 88,     /* complete: a=dur_ns, b=bytes */
  AX_DK_FONT_SHAPE = 89,       /* complete: a=dur_ns, b=glyph_count */
  AX_DK_FONT_ENCODE = 90,      /* complete: a=dur_ns, b=glyph_count, c=cache_hits */
  AX_DK_NOGFX_CALL = 91,       /* complete: a=dur_ns, b=op_hash, c=in_bytes, d=out_bytes */

  /* GC (128..159) */
  AX_DK_GC1_MINOR = 128,       /* complete: a=dur_ns, b=used_bytes, c=promo_bytes, d=old_alloc */
  AX_DK_GC1_MANUAL = 129,      /* complete: a=dur_ns, b=threshold_bytes, c=did_collect, d=used_bytes */
  AX_DK_OLD_P1 = 130,          /* complete: a=dur_ns, b=alloc_bytes, c=live_bytes */
  AX_DK_OLD_P2 = 131,          /* complete: a=dur_ns, b=conc_ns, c=live_bytes, d=satb_n */
  AX_DK_GC2_P1 = 132,          /* complete: a=dur_ns, b=stop_wait_ns, c=live_bytes, d=in_frame */
  AX_DK_GC2_P2 = 133,          /* complete: a=dur_ns, b=stop_wait_ns, c=live_bytes, d=conc_ns */
  AX_DK_GC2_SWEEP = 134,       /* complete: a=dur_ns, b=reclaimed_bytes */

  /* FOIL / APP (160..223) — emitted via DiagMark from Foil */
  AX_DK_FRAME_BEGIN = 160,     /* a=frame_id, b=serial, c=rev, d=dirty */
  AX_DK_FRAME_END = 161,       /* a=frame_id, b=serial, c=shown, d=still_anim */
  AX_DK_POLL_STAGE_B = 162,    /* a=frame_id, b=poll_ms */
  AX_DK_POLL_STAGE_E = 163,    /* a=frame_id, b=ev_count, c=newest_ev_ts, d=newest_ev_seq */
  AX_DK_HANDLE_EV_B = 164,     /* a=frame_id, b=ev_count, c=rev */
  AX_DK_HANDLE_EV_E = 165,     /* a=frame_id, b=ev_count, c=new_rev, d=dirty */
  AX_DK_LAYOUT_B = 166,        /* a=frame_id, b=rev, c=figma_rev */
  AX_DK_LAYOUT_E = 167,        /* a=frame_id, b=hit_count, c=cache_hit, d=nodes_placed */
  AX_DK_SCOPES_B = 168,        /* a=frame_id, b=rev */
  AX_DK_SCOPES_E = 169,        /* a=frame_id, b=scope_count, c=dirty_scopes */
  AX_DK_PRESENT_B = 170,       /* a=frame_id, b=serial, c=scope_count */
  AX_DK_PRESENT_E = 171,       /* a=frame_id, b=serial, c=shown, d=heap_reused */
  AX_DK_FORCE_GC_B = 172,      /* a=frame_id, b=serial */
  AX_DK_FORCE_GC_E = 173,      /* a=frame_id, b=serial */
  AX_DK_PREP_B = 174,          /* a=frame_id, b=scope_idx, c=fast_path */
  AX_DK_PREP_E = 175,          /* a=frame_id, b=prim_count, c=atlas_bytes, d=fast_path */
  AX_DK_FIGMA_EV = 176,        /* a=ev_kind, b=ev_ts, c=x, d=y */
  AX_DK_FIGMA_DRAW_LIVE_B = 177,
  AX_DK_FIGMA_DRAW_LIVE_E = 178, /* a=nodes, b=hits */
  AX_DK_FIGMA_DRAW_REFL_B = 179,
  AX_DK_FIGMA_DRAW_REFL_E = 180, /* a=nodes, b=hits */
  AX_DK_FIGMA_OV_B = 181,
  AX_DK_FIGMA_OV_E = 182,
  AX_DK_FIGMA_REMOUNT_B = 183,
  AX_DK_FIGMA_REMOUNT_E = 184, /* a=def_count, b=layout_nodes */
  AX_DK_ALLOC_SNAP = 185,      /* a=frame_id, b=nursery_bytes, c=old_alloc, d=gc2_live */

  /* VISUAL TRAJECTORY (224..239) */
  AX_DK_TRAJ_SAMPLE = 224,     /* a=frame_id, b=ev_seq, c=(raw_x<<32)|raw_y, d=(obj_x<<32)|obj_y */
  AX_DK_TRAJ_CAND = 225,       /* a=frame_id, b=stage_id, c=(x<<32)|y, d=(w<<32)|h */

  /* WORK AMPLIFICATION COUNTERS (240..255) */
  AX_DK_AMP_FRAME = 240,       /* a=frame_id, b=nodes_placed, c=draw_prims, d=hits_built */
  AX_DK_AMP_GPU = 241,         /* a=frame_id, b=upload_bytes, c=sc_reused, d=pr_reused */
} ax_diag_kind;

/* Experiment bitmask constants */
#define AX_EXP_NO_PRESENT     (1ULL << 0)
#define AX_EXP_STATIC_SCENE   (1ULL << 1)
#define AX_EXP_STATE_ONLY     (1ULL << 2)
#define AX_EXP_CAPTURE_MODE_D (1ULL << 3)
#define AX_EXP_UNREFLECTED    (1ULL << 4)
#define AX_EXP_TEXT_FREE      (1ULL << 5)

void ax_diag_init(void);
void ax_diag_finish(void);
bool ax_diag_enabled(void);
uint32_t ax_diag_level(void);
uint64_t ax_diag_exp_mask(void);
uint64_t ax_diag_now_ns(void);
void ax_diag_set_thread_name(const char* name);

void ax_diag_emit(uint16_t cat, uint16_t kind, uint32_t phase,
                  uint64_t a, uint64_t b, uint64_t c, uint64_t d);

void ax_diag_emit_at(uint64_t ts_ns, uint16_t cat, uint16_t kind,
                     uint32_t phase, uint64_t a, uint64_t b, uint64_t c,
                     uint64_t d);

#ifdef __cplusplus
}
#endif

#endif
