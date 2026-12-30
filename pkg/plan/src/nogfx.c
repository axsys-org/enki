#include "internal.h"
#include "axsys/diag.h"
#include "old_heap.h"
#include "plan/law_prof.h"
#include "plan/nogfx.h"
#include "plan/bytebuffer.h"
#include "plan/nat.h"
#include "plan/rplan.h"
#include "plan/store.h"
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#ifdef PL_NOGFX
#include "../../nogfx/include/bridge.h"
#endif
#define NOGFX_LIMIT ((size_t)16 << 20)
static const char nogfx_type;
bool pl_is_nogfx_handle(pl_val v) {
  return pl_wormhole_data(v, &nogfx_type) != NULL &&
         pl_wormhole_size(v) == sizeof(void*);
}
typedef struct {
  uint8_t* data;
  size_t n, cap;
} nogfx_bytes;
static bool put(nogfx_bytes* b, const void* src, size_t n) {
  if (n > NOGFX_LIMIT - b->n)
    return false;
  if (b->n + n > b->cap) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->n + n)
      cap *= 2;
    uint8_t* p = realloc(b->data, cap);
    ax_assume(p != NULL, "oom");
    b->data = p;
    b->cap = cap;
  }
  if (n)
    memcpy(b->data + b->n, src, n);
  b->n += n;
  return true;
}
static bool header(nogfx_bytes* b, uint8_t tag, size_t n) {
  uint8_t h[5] = {tag, (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16),
                  (uint8_t)(n >> 24)};
  return n <= UINT32_MAX && put(b, h, sizeof(h));
}
static bool encode(nogfx_bytes* b, pl_val v, unsigned depth) {
  if (depth > 64)
    return false;
  v = pl_resolve(v);
  if (pl_is_nat(v)) {
    size_t n = pl_nat_byte_len(v);
    if (n > NOGFX_LIMIT || !header(b, 0, n))
      return false;
    for (size_t i = 0; i < n; i++) {
      uint8_t c = pl_nat_byte_at(v, i);
      if (!put(b, &c, 1))
        return false;
    }
    return true;
  }
  if (pl_tag(v) != PL_TAG_APP)
    return false;
  pl_cell* p = pl_ptr(v);
  if (pl_app_head(p) != 0)
    return false;
  uint32_t n = pl_app_n(p);
  if (!header(b, 1, n))
    return false;
  for (uint32_t i = 0; i < n; i++)
    if (!encode(b, pl_app_args(p)[i], depth + 1))
      return false;
  return true;
}
static pl_val row(pl_thread* t, size_t base) {
  size_t n = t->vsp - base;
  if (!n)
    return 0;
  pl_gc_reserve(t, PL_APP_CELLS(n));
  pl_val v = pl_mk_app_from(t, 0, (uint32_t)n, t->vstack + base);
  t->vsp = base;
  return v;
}
static pl_val decode(pl_thread* t, const uint8_t** cursor, const uint8_t* end,
                     unsigned depth) {
  const uint8_t* b = *cursor;
  ax_assume(depth <= 64 && end - b >= 5, "bad Nogfx reply");
  uint8_t tag = b[0];
  uint32_t n = (uint32_t)b[1] | ((uint32_t)b[2] << 8) | ((uint32_t)b[3] << 16) |
               ((uint32_t)b[4] << 24);
  *cursor += 5;
  if (tag == 0) {
    ax_assume((size_t)(end - *cursor) >= n, "bad Nogfx nat");
    pl_val v = pl_nat_from_bytes(t, *cursor, n);
    *cursor += n;
    return v;
  }
  ax_assume(tag == 1, "bad Nogfx row");
  size_t base = t->vsp;
  for (uint32_t i = 0; i < n; i++)
    pl_vpush(t, decode(t, cursor, end, depth + 1));
  return row(t, base);
}
static pl_val failure(pl_thread* t, const char* message) {
  size_t base = t->vsp, n = strlen(message);
  uint8_t* bytes = malloc(n + 1);
  ax_assume(bytes != NULL, "oom");
  memcpy(bytes, message, n);
  bytes[n] = 1;
  pl_vpush(t, 1);
  size_t error = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)"bridge", 6));
  pl_vpush(t, 1);
  pl_vpush(t, pl_nat_from_bytes(t, bytes, n + 1));
  free(bytes);
  pl_vpush(t, row(t, error));
  pl_vpush(t, 0);
  return row(t, base);
}
bool pl_nogfx_service(pl_thread* t, const char* name, pl_val handles,
                      pl_val data, pl_val* result) {
  if (strcmp(name, "DiagMark") == 0) {
    pl_val d = pl_resolve(data);
    pl_cell* dp = pl_as(PL_TAG_APP, d);
    if (pl_resolve(handles) != 0 || dp == NULL || pl_app_head(dp) != 0 ||
        pl_app_n(dp) < 3) {
      *result = failure(t, "DiagMark expects empty handles and [cat,kind,ph,...]");
      return true;
    }
    if (ax_diag_enabled() || ax_unlikely(pl_law_prof_enabled)) {
      uint32_t dn = pl_app_n(dp);
      pl_val* da = pl_app_args(dp);
      uint16_t cat = (uint16_t)pl_nat_u64_clamp(pl_resolve(da[0]));
      uint16_t kind = (uint16_t)pl_nat_u64_clamp(pl_resolve(da[1]));
      uint32_t phase = (uint32_t)pl_nat_u64_clamp(pl_resolve(da[2]));
      uint64_t a = dn > 3 ? pl_nat_u64_clamp(pl_resolve(da[3])) : 0;
      uint64_t b = dn > 4 ? pl_nat_u64_clamp(pl_resolve(da[4])) : 0;
      uint64_t c = dn > 5 ? pl_nat_u64_clamp(pl_resolve(da[5])) : 0;
      uint64_t dd = dn > 6 ? pl_nat_u64_clamp(pl_resolve(da[6])) : 0;
      if (ax_diag_enabled())
        ax_diag_emit(cat, kind, phase, a, b, c, dd);
      if (ax_unlikely(pl_law_prof_enabled))
        pl_law_prof_on_diag_mark(t, cat, kind, a);
    }
    size_t base = t->vsp;
    pl_vpush(t, 0);
    pl_vpush(t, 0);
    pl_vpush(t, 0);
    *result = row(t, base);
    return true;
  }
  if (strcmp(name, "DiagConfig") == 0) {
    if (pl_resolve(handles) != 0 || pl_resolve(data) != 0) {
      *result = failure(t, "DiagConfig expects empty handles and data");
      return true;
    }
    uint64_t enabled = ax_diag_enabled() ? 1u : 0u;
    uint64_t level = ax_diag_level();
    uint64_t exp_mask = ax_diag_exp_mask();
    pl_heap* h = t->heap;
    uint64_t nursery_b =
        h ? (uint64_t)((size_t)(h->free - h->from) * sizeof(pl_cell)) : 0;
    uint64_t old_alloc =
        (h && h->old) ? (uint64_t)pl_old_allocated_bytes(h->old) : 0;
    uint64_t old_live =
        (h && h->old) ? (uint64_t)pl_old_live_bytes(h->old) : 0;
    uint64_t gc2_live = 0, gc2_alloc = 0;
    pl_store* st = h ? pl_heap_store(h) : NULL;
    if (st != NULL) {
      pl_gc2_stats gs = pl_store_gc_stats(st);
      gc2_live = (uint64_t)gs.live_bytes;
      gc2_alloc = (uint64_t)gs.allocated_bytes;
    }
    uint64_t cum_alloc = pl_heap_cum_alloc_bytes(h);
    uint64_t cum_promo = pl_heap_cum_promo_bytes(h);
    size_t base = t->vsp;
    pl_vpush(t, 0);
    size_t vb = t->vsp;
    pl_gc_reserve(t, PL_NAT_CELLS(1) * 10 + PL_APP_CELLS(10));
    pl_vpush(t, pl_mk_nat_u64(t, enabled));
    pl_vpush(t, pl_mk_nat_u64(t, level));
    pl_vpush(t, pl_mk_nat_u64(t, exp_mask));
    pl_vpush(t, pl_mk_nat_u64(t, nursery_b));
    pl_vpush(t, pl_mk_nat_u64(t, old_alloc));
    pl_vpush(t, pl_mk_nat_u64(t, old_live));
    pl_vpush(t, pl_mk_nat_u64(t, gc2_live));
    pl_vpush(t, pl_mk_nat_u64(t, gc2_alloc));
    pl_vpush(t, pl_mk_nat_u64(t, cum_alloc));
    pl_vpush(t, pl_mk_nat_u64(t, cum_promo));
    pl_val vrow = row(t, vb);
    pl_vpush(t, vrow);
    pl_vpush(t, 0);
    *result = row(t, base);
    return true;
  }
#ifndef PL_NOGFX
  (void)name;
  (void)handles;
  (void)data;
  *result = failure(t, "Nogfx support was disabled at build time");
  return true;
#else
  if (t->rplan_no_resources) {
    *result = failure(
        t, "Nogfx native resources are unavailable during record/replay");
    return true;
  }
  handles = pl_resolve(handles);
  pl_cell* p = handles == 0 ? NULL : pl_as(PL_TAG_APP, handles);
  if (handles != 0 && (!p || pl_app_head(p) != 0)) {
    *result = failure(t, "Nogfx handles must be a row");
    return true;
  }
  size_t n = p ? pl_app_n(p) : 0;
  if (n > 256) {
    *result = failure(t, "Nogfx handle limit");
    return true;
  }
  ng_handle* native[256];
  bool buffer_batch = strcmp(name, "GfxUploadBufferBatch") == 0;
  bool buffer_upload = strcmp(name, "GfxUploadBuffer") == 0 ||
                       strcmp(name, "GfxUploadBufferRelocated") == 0 ||
                       buffer_batch;
  size_t source_offset = 0, source_count = 0;
  if (buffer_upload && !buffer_batch) {
    pl_val d = pl_resolve(data);
    size_t fields = strcmp(name, "GfxUploadBufferRelocated") == 0 ? 4 : 3;
    if (n < 2 || pl_tag(d) != PL_TAG_APP || pl_app_head(pl_ptr(d)) != 0 ||
        pl_app_n(pl_ptr(d)) != fields) {
      *result = pl_buffer_failure(t, "argument");
      return true;
    }
    pl_val off = pl_resolve(pl_app_args(pl_ptr(d))[1]);
    pl_val len = pl_resolve(pl_app_args(pl_ptr(d))[2]);
    if (!pl_is_nat(off) || !pl_is_nat(len) ||
        pl_nat_bit_len(off) > sizeof(size_t) * 8 ||
        pl_nat_bit_len(len) > sizeof(size_t) * 8) {
      *result = pl_buffer_failure(t, "argument");
      return true;
    }
    source_offset = (size_t)pl_nat_u64_clamp(off);
    source_count = (size_t)pl_nat_u64_clamp(len);
  } else if (buffer_batch && n != 2) {
    *result = pl_buffer_failure(t, "argument");
    return true;
  }
  for (size_t i = 0; i < n; i++) {
    if (buffer_upload && i == 1) {
      native[i] = NULL;
      continue;
    }
    pl_val v = pl_resolve(pl_app_args(p)[i]);
    if (!pl_is_nogfx_handle(v)) {
      *result = failure(t, "expected Nogfx wormhole");
      return true;
    }
    const void* held = pl_wormhole_data(v, &nogfx_type);
    if (held == NULL) {
      *result = failure(t, "expected Nogfx wormhole");
      return true;
    }
    memcpy(&native[i], held, sizeof(native[i]));
  }
  nogfx_bytes bytes = {0};
  if (!encode(&bytes, data, 0)) {
    free(bytes.data);
    {
      *result = failure(t, "invalid Nogfx data or size limit");
      return true;
    }
  }
  /* The native call never enters PLAN; all input roots are retained below. */
  size_t base = t->vsp;
  pl_vpush(t, handles);
  pl_vpush(t, data);
  static atomic_uint_fast64_t next_session = 1;
  if (!t->nogfx_session)
    t->nogfx_session = atomic_fetch_add(&next_session, 1);
  bool lp_ng = ax_unlikely(pl_law_prof_active());
  uint64_t lp_t0 = lp_ng ? ax_diag_now_ns() : 0;
  uint64_t lp_a0 = lp_ng ? pl_heap_cum_alloc_bytes(t->heap) : 0;
  uint64_t lp_p0 = lp_ng ? pl_heap_cum_promo_bytes(t->heap) : 0;
  ng_reply* reply;
  if (buffer_upload) {
    const uint8_t* source;
    const char* error =
        buffer_batch
            ? pl_buffer_borrow_all(t, pl_app_args(pl_ptr(t->vstack[base]))[1],
                                   &source, &source_count)
            : pl_buffer_borrow(t, pl_app_args(pl_ptr(t->vstack[base]))[1],
                               source_offset, source_count, &source);
    if (error) {
      free(bytes.data);
      t->vsp = base;
      *result = pl_buffer_failure(t, error);
      return true;
    }
    reply = ng_call_buffer(name, native, n, bytes.data, bytes.n,
                           (uintptr_t)t->nogfx_session, source, source_count);
    pl_buffer_release();
  } else
    reply = ng_call(name, native, n, bytes.data, bytes.n,
                    (uintptr_t)t->nogfx_session);
  free(bytes.data);
  if (!reply) {
    t->vsp = base;
    *result = failure(t, "Nogfx allocation failed");
    return true;
  }
  if (ng_reply_pending(reply)) {
    ng_reply_free(reply);
    t->vsp = base;
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    if (buffer_upload && i == 1)
      continue;
    pl_val v = pl_resolve(pl_app_args(pl_ptr(t->vstack[base]))[i]);
    pl_store_gc_charge(pl_heap_store(t->heap), v, ng_handle_charge(native[i]));
  }
  size_t result_base = t->vsp;
  pl_vpush(t, ng_reply_status(reply));
  size_t len;
  const uint8_t* begin = ng_reply_bytes(reply, &len);
  const uint8_t* at = begin;
  pl_vpush(t, decode(t, &at, begin + len, 0));
  ax_assume(at == begin + len, "trailing Nogfx reply");
  size_t hb = t->vsp, count = ng_reply_count(reply);
  for (size_t i = 0; i < count; i++) {
    ng_handle* h = ng_reply_take(reply, i);
    pl_val v = pl_mk_resource(t, &nogfx_type, &h, sizeof(h), ng_handle_free, h);
    pl_vpush(t, v);
    pl_store_gc_charge(pl_heap_store(t->heap), v, ng_handle_charge(h));
  }
  ng_reply_free(reply);
  pl_vpush(t, row(t, hb));
  pl_val out = row(t, result_base);
  t->vsp = base;
  *result = out;
  if (lp_ng) {
    uint64_t lp_t1 = ax_diag_now_ns();
    uint64_t lp_a1 = pl_heap_cum_alloc_bytes(t->heap);
    uint64_t lp_p1 = pl_heap_cum_promo_bytes(t->heap);
    pl_law_prof_on_native_op(t, "nogfx", name, lp_t1 >= lp_t0 ? lp_t1 - lp_t0 : 0,
                             lp_a1 >= lp_a0 ? lp_a1 - lp_a0 : 0,
                             lp_p1 >= lp_p0 ? lp_p1 - lp_p0 : 0);
  }
  if (ax_unlikely(pl_law_prof_enabled) && strcmp(name, "GfxAcquire") == 0)
    pl_law_prof_on_gfx_acquire_done(t);
  return true;
#endif
}

pl_val pl_nogfx_call(pl_thread* t, const char* name, pl_val handles,
                     pl_val data) {
  pl_val result = 0;
  if (!pl_nogfx_service(t, name, handles, data, &result))
    return failure(t, "operation pending; use the actor executor");
  return result;
}
bool pl_nogfx_name(pl_val name, char out[80]) {
  if (!pl_is_nat(name) || pl_nat_byte_len(name) >= 80)
    return false;
  size_t n = pl_nat_byte_len(name);
  for (size_t i = 0; i < n; i++) {
    uint8_t c = pl_nat_byte_at(name, i);
    if (c == 0)
      return false;
    out[i] = (char)c;
  }
  out[n] = 0;
#define NG_OP(n, coord)                                                        \
  if (strcmp(out, n) == 0)                                                     \
    return true;
#include "../../nogfx/include/ops.def"
#include "../../nogfx/include/buffer_ops.def"
#undef NG_OP
  return false;
}
pl_val pl_op83_nogfx(pl_thread* t, size_t ab) {
  pl_val name = t->vstack[ab - 1];
  char buffer[80];
  const char* op = buffer;
  bool coord = false;
  if (pl_is_nat63(name) && name < pl_nops &&
      pl_ops[name].body == pl_op83_nogfx) {
    op = pl_ops[name].name_c;
    coord = pl_ops[name].coord;
  } else {
    ax_assume(pl_nogfx_name(name, buffer), "unknown nogfx operation");
    int ix = pl_op_lookup(83, name, 2);
    ax_assume(ix >= 0, "missing nogfx descriptor");
    coord = pl_ops[ix].coord;
  }
  if (!coord)
    return pl_nogfx_call(t, op, t->vstack[ab], t->vstack[ab + 1]);
  size_t base = t->vsp;
  pl_vpush(t, pl_nat_from_bytes(t, (const uint8_t*)op, strlen(op)));
  pl_gc_reserve(t, PL_APP_CELLS(2));
  PL_GC_FORBID(t);
  pl_val request = pl_mk_app_from(t, t->vstack[base], 2, &t->vstack[ab]);
  PL_GC_ALLOW(t);
  t->vsp = base;
  return request;
}
void pl_nogfx_poll(void) {
#ifdef PL_NOGFX
  ng_poll();
#endif
}
void pl_nogfx_shutdown(pl_thread* t) {
#ifdef PL_NOGFX
  if (t->nogfx_session) {
    ng_shutdown((uintptr_t)t->nogfx_session);
    t->nogfx_session = 0;
  }
#else
  (void)t;
#endif
}
void pl_nogfx_set_render_thread(void) {
#ifdef PL_NOGFX
  ng_set_render_thread();
#endif
}
void pl_nogfx_clear_render_thread(void) {
#ifdef PL_NOGFX
  ng_clear_render_thread();
#endif
}
bool pl_nogfx_in_frame(void) {
#ifdef PL_NOGFX
  return ng_in_frame();
#else
  return false;
#endif
}
void pl_nogfx_set_wake_callback(void (*fn)(void)) {
#ifdef PL_NOGFX
  ng_set_wake_callback(fn);
#else
  (void)fn;
#endif
}
void pl_nogfx_os_main_prepare(void) {
#ifdef PL_NOGFX
  ng_os_main_prepare();
#endif
}
void pl_nogfx_os_main_run(void) {
#ifdef PL_NOGFX
  ng_os_main_run();
#endif
}
void pl_nogfx_os_main_stop(void) {
#ifdef PL_NOGFX
  ng_os_main_stop();
#endif
}
