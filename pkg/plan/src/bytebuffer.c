#include "internal.h"
#include "axsys/diag.h"
#include "plan/bytebuffer.h"
#include "plan/law_prof.h"
#include "plan/nat.h"
#include "plan/store.h"
#ifndef ENKI_WASM
#include <gmp.h>
#include <pthread.h>
#endif
#include <stdlib.h>
#include <string.h>

#ifdef ENKI_WASM
#define BB_LOCK(m)    ((void)0)
#define BB_UNLOCK(m)  ((void)0)
#define BB_DESTROY(m) ((void)0)
#else
#define BB_LOCK(m)    pthread_mutex_lock(m)
#define BB_UNLOCK(m)  pthread_mutex_unlock(m)
#define BB_DESTROY(m) pthread_mutex_destroy(m)
#endif

/* Max bar payload representable as a PL_K_NAT with trailing sentinel byte 1
 * (PL_HDR_META_MAX = 0xFFFFF 64-bit limbs -> 8,388,600 bytes total). */
#define BB_BAR_LIMIT ((size_t)PL_HDR_META_MAX * sizeof(uint64_t) - 1u)
static const char buffer_type;
/* Lock order: per-session buffer mutex, then graphics mutex. Graphics never
 * calls back into buffers. No PLAN allocation occurs while a session mutex is
 * held. Every buffer belongs immutably to one thread's session, so distinct
 * actors pack/build buffers concurrently with zero lock contention. */
#ifndef ENKI_WASM
static _Thread_local pthread_mutex_t* borrowed_mu;
#endif
typedef struct buffer buffer;
typedef struct {
#ifndef ENKI_WASM
  pthread_mutex_t mu;
#endif
  size_t limit, budget, used, refs;
  buffer* first;
} session;
struct buffer {
  session* owner;
  buffer *next, *prev;
  uint8_t* bytes;
  size_t length, capacity;
  bool closed;
};

static session* get_session(pl_thread* t) {
  if (!t->buffer_session) {
    session* s = calloc(1, sizeof(*s));
    if (!s)
      return NULL;
#ifndef ENKI_WASM
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
      free(s);
      return NULL;
    }
#endif
    s->limit = (size_t)64 << 20;
    s->budget = (size_t)256 << 20;
    s->refs = 1;
    t->buffer_session = s;
  }
  return t->buffer_session;
}
static void close_buffer(buffer* b) {
  b->owner->used -= b->capacity;
  free(b->bytes);
  b->bytes = NULL;
  b->length = b->capacity = 0;
  b->closed = true;
}
static void drop_buffer(void* ptr) {
  buffer* b = ptr;
  session* s = b->owner;
  BB_LOCK(&s->mu);
  close_buffer(b);
  if (b->prev)
    b->prev->next = b->next;
  else
    s->first = b->next;
  if (b->next)
    b->next->prev = b->prev;
  free(b);
  bool dead = (--s->refs == 0);
  BB_UNLOCK(&s->mu);
  if (dead) {
    BB_DESTROY(&s->mu);
    free(s);
  }
}
void pl_buffer_shutdown(pl_thread* t) {
  session* s = t->buffer_session;
  if (s) {
    BB_LOCK(&s->mu);
    for (buffer* b = s->first; b; b = b->next)
      close_buffer(b);
    bool dead = (--s->refs == 0);
    t->buffer_session = NULL;
    BB_UNLOCK(&s->mu);
    if (dead) {
      BB_DESTROY(&s->mu);
      free(s);
    }
  }
}
bool pl_buffer_set_limits(pl_thread* t, size_t per_buffer, size_t per_session) {
  session* s = get_session(t);
  if (!s)
    return false;
  BB_LOCK(&s->mu);
  bool ok = !s->first && per_buffer <= per_session;
  if (ok) {
    s->limit = per_buffer;
    s->budget = per_session;
  }
  BB_UNLOCK(&s->mu);
  return ok;
}
static buffer* unwrap(pl_val v) {
  v = pl_resolve(v);
  void* p = pl_wormhole_data(v, &buffer_type);
  buffer* b = NULL;
  if (p && pl_wormhole_size(v) == sizeof(b))
    memcpy(&b, p, sizeof(b));
  return b;
}
static const char* check(pl_thread* t, buffer* b, bool closing) {
  if (!b)
    return "argument";
  if (b->owner != t->buffer_session)
    return "owner";
  if (b->closed && !closing)
    return "closed";
  return NULL;
}
static bool range(size_t length, size_t off, size_t n) {
  return off <= length && n <= length - off;
}
const char* pl_buffer_borrow(pl_thread* t, pl_val v, size_t off, size_t n,
                             const uint8_t** bytes) {
  buffer* b = unwrap(v);
  session* s = t->buffer_session;
  if (t->rplan_no_resources)
    return "unavailable";
  if (!b)
    return "argument";
  if (!s || b->owner != s)
    return "owner";
#ifndef ENKI_WASM
  ax_assume(borrowed_mu == NULL, "nested buffer borrow");
#endif
  BB_LOCK(&s->mu);
  const char* err = check(t, b, false);
  if (!err && !range(b->length, off, n))
    err = "bounds";
  if (err) {
    BB_UNLOCK(&s->mu);
  } else {
#ifndef ENKI_WASM
    borrowed_mu = &s->mu;
#endif
    *bytes = b->bytes ? b->bytes + off : NULL;
  }
  return err;
}
const char* pl_buffer_borrow_all(pl_thread* t, pl_val v, const uint8_t** bytes,
                                 size_t* length) {
  buffer* b = unwrap(v);
  session* s = t->buffer_session;
  if (t->rplan_no_resources)
    return "unavailable";
  if (!b)
    return "argument";
  if (!s || b->owner != s)
    return "owner";
#ifndef ENKI_WASM
  ax_assume(borrowed_mu == NULL, "nested buffer borrow");
#endif
  BB_LOCK(&s->mu);
  const char* err = check(t, b, false);
  if (err) {
    BB_UNLOCK(&s->mu);
  } else {
#ifndef ENKI_WASM
    borrowed_mu = &s->mu;
#endif
    *bytes = b->bytes;
    *length = b->length;
  }
  return err;
}
void pl_buffer_release(void) {
#ifndef ENKI_WASM
  if (borrowed_mu) {
    pthread_mutex_t* mu = borrowed_mu;
    borrowed_mu = NULL;
    pthread_mutex_unlock(mu);
  }
#endif
}

static bool row_size(pl_val v, size_t* n) {
  v = pl_resolve(v);
  if (v == 0) {
    *n = 0;
    return true;
  }
  if (pl_tag(v) != PL_TAG_APP || pl_app_head(pl_ptr(v)) != 0)
    return false;
  *n = pl_app_n(pl_ptr(v));
  return true;
}
static bool record(pl_val v, size_t n) {
  size_t k;
  return row_size(v, &k) && k == n;
}
static pl_val at(pl_val v, size_t i) {
  return pl_resolve(pl_app_args(pl_ptr(pl_resolve(v)))[i]);
}
static bool uint_value(pl_val v, uint64_t* out) {
  v = pl_resolve(v);
  if (!pl_is_nat(v) || pl_nat_bit_len(v) > 64)
    return false;
  *out = pl_nat_u64_clamp(v);
  return true;
}
static bool size_value(pl_val v, size_t* out) {
  uint64_t n;
  if (!uint_value(v, &n) || n > SIZE_MAX)
    return false;
  *out = (size_t)n;
  return true;
}
static bool named(pl_val v, const char* name) {
  if (!pl_is_nat(v) || pl_nat_byte_len(v) != strlen(name))
    return false;
  for (size_t i = 0; name[i]; i++)
    if (pl_nat_byte_at(v, i) != (uint8_t)name[i])
      return false;
  return true;
}
static bool bar_size(pl_val v, size_t* n) {
  if (!pl_is_nat(v))
    return false;
  size_t k = pl_nat_byte_len(v);
  if (!k || pl_nat_byte_at(v, k - 1) != 1)
    return false;
  *n = k - 1;
  return true;
}
static void copy_bar(uint8_t* dst, pl_val v, size_t off, size_t n) {
  /* Copy the natural's payload directly; fast 64-bit limb path when aligned at
   * off == 0. */
  if (off == 0 && n >= 8) {
    size_t limbs = n / 8;
    for (size_t i = 0; i < limbs; i++) {
      uint64_t w = pl_nat_limb_at(v, i);
      memcpy(dst + i * 8, &w, 8);
    }
    for (size_t i = limbs * 8; i < n; i++)
      dst[i] = pl_nat_byte_at(v, i);
    return;
  }
  for (size_t i = 0; i < n; i++)
    dst[i] = pl_nat_byte_at(v, off + i);
}
static const char* reserve(buffer* b, size_t n) {
  session* s = b->owner;
  if (n <= b->capacity)
    return NULL;
  if (n > s->limit || n - b->capacity > s->budget - s->used)
    return "limit";
  size_t cap = b->capacity ? b->capacity : 64;
  while (cap < n && cap <= SIZE_MAX / 2)
    cap *= 2;
  if (cap < n || cap > s->limit || cap - b->capacity > s->budget - s->used)
    cap = n;
  uint8_t* p = realloc(b->bytes, cap);
  if (!p)
    return "allocation";
  s->used += cap - b->capacity;
  b->bytes = p;
  b->capacity = cap;
  return NULL;
}
static void put_uint(uint8_t* p, uint64_t value, size_t width) {
  for (size_t i = 0; i < width; i++)
    p[i] = (uint8_t)(value >> (8 * i));
}

/* Exact binary32 conversion using virtual shifts for comparisons, then one
 * mpn division for the 24-bit significand. No host double / double rounding. */
static uint64_t shifted_limb(pl_val v, size_t shift, size_t i) {
  size_t word = shift / 64, bits = shift % 64;
  if (i < word)
    return 0;
  uint64_t x = pl_nat_limb_at(v, i - word) << bits;
  if (bits && i > word)
    x |= pl_nat_limb_at(v, i - word - 1) >> (64 - bits);
  return x;
}
static int shifted_cmp(pl_val a, size_t sa, pl_val b, size_t sb) {
  size_t na = pl_nat_bit_len(a) + sa, nb = pl_nat_bit_len(b) + sb;
  if (na != nb)
    return na > nb ? 1 : -1;
  for (size_t i = (na + 63) / 64; i--;) {
    uint64_t x = shifted_limb(a, sa, i), y = shifted_limb(b, sb, i);
    if (x != y)
      return x > y ? 1 : -1;
  }
  return 0;
}
static bool app_arity(pl_val v, size_t n) {
  v = pl_resolve(v);
  return pl_tag(v) == PL_TAG_APP && pl_app_n(pl_ptr(v)) == n;
}
static uint32_t bb_f32_to_bits(float f) {
  uint32_t u = 0;
  memcpy(&u, &f, sizeof(u));
  return u;
}
static const char* float_bits(session* s, pl_val value, uint32_t* out) {
  value = pl_resolve(value);
  if (pl_is_nat63(value) && value <= UINT32_MAX) {
    *out = (uint32_t)value;
    return NULL;
  }
  if (!app_arity(value, 3))
    return "argument";
  uint64_t sign;
  pl_val a = at(value, 1), b = at(value, 2);
  if (!uint_value(at(value, 0), &sign) || sign > 1 || !pl_is_nat(a) ||
      !pl_is_nat(b) || pl_nat_is_zero(b))
    return "argument";
  if (pl_nat_is_zero(a)) {
    *out = 0;
    return NULL;
  }
  /* Exact single-rounding fast path: for a, b < 2^24, a/b cannot lie closer
   * than 2^-49 to an f32 midpoint (>> 2^-53 double ULP). */
  if (pl_is_nat63(a) && pl_is_nat63(b) && a < (UINT64_C(1) << 24) &&
      b < (UINT64_C(1) << 24)) {
    uint32_t u = bb_f32_to_bits((float)((double)a / (double)b));
    *out = ((uint32_t)sign << 31) | u;
    return NULL;
  }
  size_t na = pl_nat_bit_len(a), nb = pl_nat_bit_len(b);
  if (na > nb && na - nb > 128)
    return "float-overflow";
  *out = (uint32_t)sign << 31;
  if (nb > na && nb - na > 150)
    return NULL;
  int e = na >= nb ? (int)(na - nb) : -(int)(nb - na);
  if (shifted_cmp(a, e < 0 ? (size_t)-e : 0, b, e > 0 ? (size_t)e : 0) < 0)
    --e;
  if (e > 127)
    return "float-overflow";
  if (e < -150)
    return NULL;
  int shift = e < -126 ? 149 : 23 - e;
  size_t sa = shift > 0 ? (size_t)shift : 0,
         sb = shift < 0 ? (size_t)-shift : 0;
  size_t an = (na + sa + 63) / 64, bn = (nb + sb + 63) / 64;
  /* Reserve four arrays with room for normalization and twice-remainder. */
  size_t limbs = an > bn ? an + 2 : bn + 2;
#ifdef ENKI_WASM
  if (limbs > BB_BAR_LIMIT / (2 * sizeof(uint64_t)))
    return "limit";
  size_t bytes = limbs * 2 * sizeof(uint64_t);
  if (bytes > s->budget - s->used)
    return "limit";
  uint64_t* mem = calloc(1, bytes);
  if (!mem)
    return "allocation";
  uint64_t *r = mem, *bp = mem + limbs;
  for (size_t i = 0; i < an; i++)
    r[i] = shifted_limb(a, sa, i);
  for (size_t i = 0; i < bn; i++)
    bp[i] = shifted_limb(b, sb, i);
  uint32_t q0 = 0;
  for (int k = 23; k >= 0; k--) {
    int ge = 1;
    for (size_t i = limbs; i-- > 0;) {
      uint64_t bi = (i < bn ? (bp[i] << k) : 0) |
                    (k && i > 0 && i <= bn ? (bp[i - 1] >> (64 - k)) : 0);
      if (r[i] != bi) {
        ge = r[i] > bi;
        break;
      }
    }
    if (ge) {
      uint64_t borrow = 0;
      for (size_t i = 0; i < limbs; i++) {
        uint64_t bi = (i < bn ? (bp[i] << k) : 0) |
                      (k && i > 0 && i <= bn ? (bp[i - 1] >> (64 - k)) : 0);
        uint64_t sub = bi + borrow;
        borrow = (sub < bi || r[i] < sub) ? 1 : 0;
        r[i] -= sub;
      }
      q0 |= (1u << k);
    }
  }
  uint64_t carry = 0;
  for (size_t i = 0; i < bn; i++) {
    uint64_t next = r[i] >> 63;
    r[i] = (r[i] << 1) | carry;
    carry = next;
  }
  int cmp = carry ? 1 : 0;
  if (!cmp) {
    for (size_t i = bn; i-- > 0;) {
      if (r[i] != bp[i]) {
        cmp = r[i] > bp[i] ? 1 : -1;
        break;
      }
    }
  }
  uint32_t m = q0 + (uint32_t)(cmp > 0 || (cmp == 0 && (q0 & 1)));
  free(mem);
#else
  if (limbs > BB_BAR_LIMIT / (4 * sizeof(mp_limb_t)))
    return "limit";
  size_t bytes = limbs * 4 * sizeof(mp_limb_t);
  if (bytes > s->budget - s->used)
    return "limit";
  mp_limb_t* mem = calloc(1, bytes);
  if (!mem)
    return "allocation";
  mp_limb_t *ap = mem, *bp = mem + limbs, *q = mem + 2 * limbs,
            *r = mem + 3 * limbs;
  for (size_t i = 0; i < an; i++)
    ap[i] = (mp_limb_t)shifted_limb(a, sa, i);
  for (size_t i = 0; i < bn; i++)
    bp[i] = (mp_limb_t)shifted_limb(b, sb, i);
  if (an >= bn)
    mpn_tdiv_qr(q, r, 0, ap, (mp_size_t)an, bp, (mp_size_t)bn);
  else
    memcpy(r, ap, an * sizeof(*r));
  mp_limb_t carry = mpn_lshift(r, r, (mp_size_t)bn, 1);
  int cmp = carry ? 1 : mpn_cmp(r, bp, (mp_size_t)bn);
  uint32_t m = (uint32_t)q[0] + (uint32_t)(cmp > 0 || (cmp == 0 && (q[0] & 1)));
  free(mem);
#endif
  if (e < -126)
    *out |= m;
  else {
    if (m == (1u << 24)) {
      m >>= 1;
      ++e;
    }
    if (e > 127)
      return "float-overflow";
    *out |= ((uint32_t)(e + 127) << 23) | (m - (1u << 23));
  }
  return NULL;
}

static const char* pack(buffer* b, pl_val d) {
  size_t off, stride, nf, nr;
  if (!record(d, 4) || !size_value(at(d, 0), &off) ||
      !size_value(at(d, 1), &stride) || !stride || !row_size(at(d, 2), &nf) ||
      !nf || !row_size(at(d, 3), &nr))
    return "argument";
  if (nf > 64 || nr > 65536)
    return "limit";
  if (off > b->length || nr > (b->length - off) / stride)
    return "bounds";
  size_t offsets[64], widths[64], record_bytes = 0;
  bool floats[64];
  for (size_t j = 0; j < nf; j++) {
    pl_val f = at(at(d, 2), j);
    if (!record(f, 2) || !size_value(at(f, 0), &offsets[j]))
      return "argument";
    pl_val type = at(f, 1);
    floats[j] = named(type, "f32le");
    widths[j] = named(type, "u8")                   ? 1
                : named(type, "u16le")              ? 2
                : named(type, "u32le") || floats[j] ? 4
                : named(type, "u64le")              ? 8
                                                    : 0;
    if (!widths[j])
      return "argument";
    if (!range(stride, offsets[j], widths[j]))
      return "bounds";
    for (size_t k = 0; k < j; k++)
      if (offsets[j] < offsets[k] + widths[k] &&
          offsets[k] < offsets[j] + widths[j])
        return "argument";
    record_bytes += widths[j];
  }
  size_t bytes = nr * record_bytes;
  session* s = b->owner;
  if (bytes > BB_BAR_LIMIT || bytes > s->budget - s->used)
    return "limit";
  uint8_t* scratch = bytes ? malloc(bytes) : NULL;
  if (bytes && !scratch)
    return "allocation";
  s->used += bytes;
  const char* err = NULL;
  size_t cursor = 0;
  for (size_t i = 0; i < nr && !err; i++) {
    pl_val values = at(at(d, 3), i);
    if (!record(values, nf)) {
      err = "argument";
      break;
    }
    for (size_t j = 0; j < nf; j++) {
      uint64_t v = 0;
      if (floats[j]) {
        uint32_t f = 0;
        err = float_bits(s, at(values, j), &f);
        v = f;
      } else if (!uint_value(at(values, j), &v) ||
                 (widths[j] < 8 && v >= (UINT64_C(1) << (widths[j] * 8))))
        err = "argument";
      if (err)
        break;
      put_uint(scratch + cursor, v, widths[j]);
      cursor += widths[j];
    }
  }
  if (!err) {
    cursor = 0;
    for (size_t i = 0; i < nr; i++)
      for (size_t j = 0; j < nf; j++) {
        memcpy(b->bytes + off + i * stride + offsets[j], scratch + cursor,
               widths[j]);
        cursor += widths[j];
      }
  }
  s->used -= bytes;
  free(scratch);
  return err;
}

static uint64_t bb_mix64(uint64_t k) {
  k ^= k >> 30;
  k *= UINT64_C(0xbf58476d1ce4e5b9);
  k ^= k >> 27;
  k *= UINT64_C(0x94d049bb133111eb);
  k ^= k >> 31;
  return k;
}

static uint64_t bb_bar_hash(pl_val v, size_t len) {
  uint64_t h = bb_mix64((uint64_t)len ^ UINT64_C(0x9e3779b97f4a7c15));
  size_t nlimbs = (len + 8) / 8;
  if (nlimbs <= 8) {
    for (size_t i = 0; i < nlimbs; i++)
      h = bb_mix64(h ^ pl_nat_limb_at(v, i));
  } else {
    h = bb_mix64(h ^ pl_nat_limb_at(v, 0));
    h = bb_mix64(h ^ pl_nat_limb_at(v, 1));
    h = bb_mix64(h ^ pl_nat_limb_at(v, nlimbs / 4));
    h = bb_mix64(h ^ pl_nat_limb_at(v, nlimbs / 2));
    h = bb_mix64(h ^ pl_nat_limb_at(v, (nlimbs * 3) / 4));
    h = bb_mix64(h ^ pl_nat_limb_at(v, nlimbs - 1));
  }
  return h;
}

static bool bb_bar_eq(pl_val a, pl_val b, size_t len) {
  if (a == b)
    return true;
  size_t nlimbs = (len + 8) / 8;
  for (size_t i = 0; i < nlimbs; i++)
    if (pl_nat_limb_at(a, i) != pl_nat_limb_at(b, i))
      return false;
  return true;
}

static const char* bb_put_f32(session* s, uint8_t* dst, pl_val sc) {
  uint32_t bits = 0;
  const char* err = float_bits(s, sc, &bits);
  if (err)
    return err;
  put_uint(dst, bits, 4);
  return NULL;
}

static const char* pack_primitives(buffer* b, pl_val d, uint64_t* out_end_off,
                                   uint64_t** out_offsets, size_t* out_count) {
  size_t dst_off = 0, np = 0;
  uint64_t shared_flag = 0;
  if (!record(d, 3) || !size_value(at(d, 0), &dst_off) ||
      !row_size(at(d, 1), &np) || !uint_value(at(d, 2), &shared_flag) ||
      shared_flag > 1)
    return "argument";
  if (np > 262144)
    return "limit";
  bool shared_glyph = shared_flag != 0;
  pl_val prims = at(d, 1);

  session* s = b->owner;
  size_t offs_bytes = np * sizeof(uint64_t);
  if (offs_bytes > s->budget - s->used)
    return "limit";
  uint64_t* offs = np ? malloc(offs_bytes) : NULL;
  if (np && !offs)
    return "allocation";

  /* Pass 1: validate shapes and compute exact aligned block offsets. */
  size_t cursor = dst_off;
  for (size_t i = 0; i < np; i++) {
    pl_val pr = at(prims, i);
    uint64_t mode = 0, pw = 0, ph = 0;
    size_t nclips = 0, inline_sz = 0;
    if (!app_arity(pr, 10) || !uint_value(at(pr, 0), &mode) ||
        mode > UINT32_MAX || !app_arity(at(pr, 1), 6) ||
        !record(at(pr, 2), 4) || !record(at(pr, 3), 4) ||
        !row_size(at(pr, 7), &nclips) || !uint_value(at(pr, 8), &pw) ||
        pw > UINT32_MAX || !uint_value(at(pr, 9), &ph) || ph > UINT32_MAX) {
      free(offs);
      return "argument";
    }
    uint64_t eff_mode = (shared_glyph && mode == 0) ? 6u : mode;
    if (eff_mode != 3 && eff_mode != 6) {
      if (!bar_size(at(pr, 4), &inline_sz)) {
        free(offs);
        return "argument";
      }
      if (inline_sz > BB_BAR_LIMIT) {
        free(offs);
        return "limit";
      }
    }
    if (nclips > 64) {
      free(offs);
      return "limit";
    }
    size_t atlas_off = 128u + 48u * nclips;
    if (inline_sz > SIZE_MAX - atlas_off - 15u) {
      free(offs);
      return "limit";
    }
    size_t blk_len = ((atlas_off + inline_sz + 15u) / 16u) * 16u;
    if (blk_len > SIZE_MAX - cursor) {
      free(offs);
      return "limit";
    }
    offs[i] = (uint64_t)cursor;
    cursor += blk_len;
  }

  /* Pack into a budget-accounted scratch buffer first so any Pass 2 failure
   * leaves `b` completely unchanged and never exposes uninitialized bytes. */
  size_t total_len = cursor - dst_off;
  if (total_len > s->budget - s->used - offs_bytes) {
    free(offs);
    return "limit";
  }
  uint8_t* scratch = total_len ? calloc(1, total_len) : NULL;
  if (total_len && !scratch) {
    free(offs);
    return "allocation";
  }

  /* Pass 2: pack primitive headers, clip entries, and inline blobs into
   * scratch. */
  for (size_t i = 0; i < np; i++) {
    pl_val pr = at(prims, i);
    uint64_t mode = 0, pw = 0, ph = 0;
    size_t nclips = 0, inline_sz = 0;
    uint_value(at(pr, 0), &mode);
    uint_value(at(pr, 8), &pw);
    uint_value(at(pr, 9), &ph);
    row_size(at(pr, 7), &nclips);
    uint64_t eff_mode = (shared_glyph && mode == 0) ? 6u : mode;
    pl_val blob = at(pr, 4);
    if (eff_mode != 3 && eff_mode != 6)
      bar_size(blob, &inline_sz);
    size_t atlas_off = 128u + 48u * nclips;
    uint8_t* dst = scratch + ((size_t)offs[i] - dst_off);

    put_uint(dst + 8, (uint64_t)atlas_off, 4);
    put_uint(dst + 12, (uint64_t)nclips, 4);

    pl_val m = at(pr, 1);
    pl_val bds = at(pr, 2);
    pl_val col = at(pr, 3);
    const char* err = NULL;
    if (!err)
      err = bb_put_f32(s, dst + 48, at(m, 0)); /* a */
    if (!err)
      err = bb_put_f32(s, dst + 52, at(m, 2)); /* c */
    if (!err)
      err = bb_put_f32(s, dst + 56, at(m, 4)); /* tx */
    put_uint(dst + 60, 0, 4);
    if (!err)
      err = bb_put_f32(s, dst + 64, at(m, 1)); /* b */
    if (!err)
      err = bb_put_f32(s, dst + 68, at(m, 3)); /* d */
    if (!err)
      err = bb_put_f32(s, dst + 72, at(m, 5)); /* ty */
    put_uint(dst + 76, 0, 4);
    for (size_t k = 0; k < 4 && !err; k++)
      err = bb_put_f32(s, dst + 80 + 4 * k, at(bds, k));
    for (size_t k = 0; k < 4 && !err; k++)
      err = bb_put_f32(s, dst + 96 + 4 * k, at(col, k));
    put_uint(dst + 112, 0, 4);
    put_uint(dst + 116, eff_mode, 4);
    put_uint(dst + 120, pw, 4);
    put_uint(dst + 124, ph, 4);

    pl_val clips = at(pr, 7);
    for (size_t ci = 0; ci < nclips && !err; ci++) {
      pl_val cl = at(clips, ci);
      if (!app_arity(cl, 2) || !app_arity(at(cl, 0), 6)) {
        err = "argument";
        break;
      }
      pl_val inv = at(cl, 0);
      pl_val rect = at(cl, 1);
      uint8_t* cdst = dst + 128u + 48u * ci;
      if (!err)
        err = bb_put_f32(s, cdst + 0, at(inv, 0));
      if (!err)
        err = bb_put_f32(s, cdst + 4, at(inv, 2));
      if (!err)
        err = bb_put_f32(s, cdst + 8, at(inv, 4));
      put_uint(cdst + 12, 0, 4);
      if (!err)
        err = bb_put_f32(s, cdst + 16, at(inv, 1));
      if (!err)
        err = bb_put_f32(s, cdst + 20, at(inv, 3));
      if (!err)
        err = bb_put_f32(s, cdst + 24, at(inv, 5));
      put_uint(cdst + 28, 0, 4);
      if (app_arity(rect, 4)) {
        for (size_t k = 0; k < 4 && !err; k++)
          err = bb_put_f32(s, cdst + 32 + 4 * k, at(rect, k));
      } else {
        memset(cdst + 32, 0, 16);
      }
    }
    if (err) {
      free(scratch);
      free(offs);
      return err;
    }
    if (inline_sz > 0)
      copy_bar(dst + atlas_off, blob, 0, inline_sz);
  }

  if (cursor > b->capacity) {
    const char* err = reserve(b, cursor);
    if (err) {
      free(scratch);
      free(offs);
      return err;
    }
  }
  if (cursor > b->length) {
    if (dst_off > b->length)
      memset(b->bytes + b->length, 0, dst_off - b->length);
    b->length = cursor;
  }
  if (total_len)
    memcpy(b->bytes + dst_off, scratch, total_len);
  free(scratch);

  *out_end_off = (uint64_t)cursor;
  *out_offsets = offs;
  *out_count = np;
  return NULL;
}

typedef struct {
  uint64_t hash;
  pl_val blob;
  size_t len;
  size_t rel_off;
  bool used;
} bb_atlas_slot;

typedef struct {
  pl_val blob;
  size_t len;
  size_t rel_off;
} bb_atlas_entry;

typedef struct {
  size_t dst_off;
  uint32_t value;
} bb_atlas_patch;

static const char* build_atlas_scoped(buffer* b, pl_val d,
                                      uint64_t* out_end_off,
                                      uint64_t* out_unique) {
  size_t tbl_off = 0, atlas_base = 0, np = 0, nscopes = 0;
  if (!size_value(at(d, 0), &tbl_off) || !size_value(at(d, 1), &atlas_base) ||
      !size_value(at(d, 2), &np) || !row_size(at(d, 3), &nscopes))
    return "argument";
  if (np > 262144 || nscopes > 65536)
    return "limit";
  if (tbl_off > b->length || np * 8u > b->length - tbl_off ||
      atlas_base > b->length)
    return "bounds";
  pl_val scopes = at(d, 3);

  size_t cap = 16;
  while (cap < np * 2 + 8)
    cap *= 2;
  session* s = b->owner;
  size_t scratch_bytes = cap * sizeof(bb_atlas_slot) +
                         np * (sizeof(bb_atlas_entry) + sizeof(bb_atlas_patch));
  if (scratch_bytes > s->budget - s->used)
    return "limit";
  bb_atlas_slot* tbl = calloc(cap, sizeof(bb_atlas_slot));
  bb_atlas_entry* uniq = np ? malloc(np * sizeof(bb_atlas_entry)) : NULL;
  bb_atlas_patch* patches = np ? malloc(np * sizeof(bb_atlas_patch)) : NULL;
  if (!tbl || (np && (!uniq || !patches))) {
    free(tbl);
    free(uniq);
    free(patches);
    return "allocation";
  }

  size_t nuniq = 0, npatches = 0, a_off = 0, prim_idx = 0;
  const char* err = NULL;
  for (size_t si = 0; si < nscopes && !err; si++) {
    pl_val spec = at(scopes, si);
    size_t s_off = 0, dst_off = 0, n_offs = 0, n_prims = 0;
    if (!record(spec, 5) || !size_value(at(spec, 0), &s_off) ||
        !size_value(at(spec, 1), &dst_off) || !row_size(at(spec, 3), &n_offs) ||
        !row_size(at(spec, 4), &n_prims) || n_offs != n_prims) {
      err = "argument";
      break;
    }
    if (n_prims == 0)
      continue;
    pl_val packed_bar = at(spec, 2);
    size_t bsz = 0;
    if (!bar_size(packed_bar, &bsz) || bsz > BB_BAR_LIMIT) {
      err = "argument";
      break;
    }
    if (dst_off > b->length || bsz > b->length - dst_off) {
      err = "bounds";
      break;
    }
    if (bsz > 0)
      copy_bar(b->bytes + dst_off, packed_bar, 0, bsz);

    pl_val local_offs = at(spec, 3);
    pl_val prims = at(spec, 4);
    for (size_t k = 0; k < n_prims; k++) {
      if (prim_idx >= np) {
        err = "bounds";
        break;
      }
      size_t loff = 0;
      uint64_t mode = 0;
      pl_val pr = at(prims, k);
      if (!size_value(at(local_offs, k), &loff) || !app_arity(pr, 10) ||
          !uint_value(at(pr, 0), &mode)) {
        err = "argument";
        break;
      }
      size_t poff = dst_off + loff;
      if (poff > b->length || 12u > b->length - poff) {
        err = "bounds";
        break;
      }
      uint8_t* tp = b->bytes + tbl_off + prim_idx * 8u;
      put_uint(tp, (uint32_t)poff, 4);
      put_uint(tp + 4, (uint32_t)s_off, 4);
      prim_idx++;

      if (mode != 0)
        continue;
      pl_val blob = at(pr, 4);
      size_t gsz = 0;
      if (!bar_size(blob, &gsz) || gsz > BB_BAR_LIMIT) {
        err = "argument";
        break;
      }
      uint64_t h = bb_bar_hash(blob, gsz);
      size_t mask = cap - 1;
      size_t slot = (size_t)h & mask;
      size_t rel = 0;
      bool found = false;
      while (tbl[slot].used) {
        if (tbl[slot].hash == h && tbl[slot].len == gsz &&
            bb_bar_eq(tbl[slot].blob, blob, gsz)) {
          rel = tbl[slot].rel_off;
          found = true;
          break;
        }
        slot = (slot + 1) & mask;
      }
      if (!found) {
        size_t aligned = ((gsz + 15u) / 16u) * 16u;
        if (aligned > SIZE_MAX - a_off) {
          err = "limit";
          break;
        }
        rel = a_off;
        a_off += aligned;
        tbl[slot].hash = h;
        tbl[slot].blob = blob;
        tbl[slot].len = gsz;
        tbl[slot].rel_off = rel;
        tbl[slot].used = true;
        uniq[nuniq].blob = blob;
        uniq[nuniq].len = gsz;
        uniq[nuniq].rel_off = rel;
        nuniq++;
      }
      if (atlas_base > UINT32_MAX || rel > UINT32_MAX - atlas_base) {
        err = "limit";
        break;
      }
      patches[npatches].dst_off = poff + 8u;
      patches[npatches].value = (uint32_t)(atlas_base + rel);
      npatches++;
    }
  }

  if (!err) {
    if (a_off > SIZE_MAX - atlas_base) {
      err = "limit";
    } else {
      size_t end_off = atlas_base + a_off;
      if (end_off > b->capacity)
        err = reserve(b, end_off);
      if (!err) {
        if (end_off > b->length) {
          memset(b->bytes + b->length, 0, end_off - b->length);
          b->length = end_off;
        }
        for (size_t i = 0; i < npatches; i++)
          put_uint(b->bytes + patches[i].dst_off, patches[i].value, 4);
        for (size_t i = 0; i < nuniq; i++) {
          size_t aligned = ((uniq[i].len + 15u) / 16u) * 16u;
          uint8_t* dst = b->bytes + atlas_base + uniq[i].rel_off;
          if (uniq[i].len > 0)
            copy_bar(dst, uniq[i].blob, 0, uniq[i].len);
          if (aligned > uniq[i].len)
            memset(dst + uniq[i].len, 0, aligned - uniq[i].len);
        }
        *out_end_off = (uint64_t)end_off;
        *out_unique = (uint64_t)nuniq;
      }
    }
  }

  free(tbl);
  free(uniq);
  free(patches);
  return err;
}

static const char* build_atlas(buffer* b, pl_val d, uint64_t* out_end_off,
                               uint64_t* out_unique) {
  if (record(d, 4))
    return build_atlas_scoped(b, d, out_end_off, out_unique);
  size_t atlas_base = 0, noffs = 0, np = 0;
  if (!record(d, 3) || !size_value(at(d, 0), &atlas_base) ||
      !row_size(at(d, 1), &noffs) || !row_size(at(d, 2), &np) || noffs != np)
    return "argument";
  if (np > 262144)
    return "limit";
  pl_val prim_offs = at(d, 1);
  pl_val prims = at(d, 2);

  size_t cap = 16;
  while (cap < np * 2 + 8)
    cap *= 2;
  session* s = b->owner;
  size_t scratch_bytes = cap * sizeof(bb_atlas_slot) +
                         np * (sizeof(bb_atlas_entry) + sizeof(bb_atlas_patch));
  if (scratch_bytes > s->budget - s->used)
    return "limit";
  bb_atlas_slot* tbl = calloc(cap, sizeof(bb_atlas_slot));
  bb_atlas_entry* uniq = np ? malloc(np * sizeof(bb_atlas_entry)) : NULL;
  bb_atlas_patch* patches = np ? malloc(np * sizeof(bb_atlas_patch)) : NULL;
  if (!tbl || (np && (!uniq || !patches))) {
    free(tbl);
    free(uniq);
    free(patches);
    return "allocation";
  }

  size_t nuniq = 0, npatches = 0, a_off = 0;
  const char* err = NULL;
  for (size_t i = 0; i < np; i++) {
    pl_val pr = at(prims, i);
    uint64_t mode = 0;
    size_t poff = 0;
    if (!app_arity(pr, 10) || !uint_value(at(pr, 0), &mode) ||
        !size_value(at(prim_offs, i), &poff)) {
      err = "argument";
      break;
    }
    if (mode != 0)
      continue;
    if (poff > b->length || 12u > b->length - poff) {
      err = "bounds";
      break;
    }
    pl_val blob = at(pr, 4);
    size_t gsz = 0;
    if (!bar_size(blob, &gsz)) {
      err = "argument";
      break;
    }
    if (gsz > BB_BAR_LIMIT) {
      err = "limit";
      break;
    }
    uint64_t h = bb_bar_hash(blob, gsz);
    size_t mask = cap - 1;
    size_t slot = (size_t)h & mask;
    size_t rel = 0;
    bool found = false;
    while (tbl[slot].used) {
      if (tbl[slot].hash == h && tbl[slot].len == gsz &&
          bb_bar_eq(tbl[slot].blob, blob, gsz)) {
        rel = tbl[slot].rel_off;
        found = true;
        break;
      }
      slot = (slot + 1) & mask;
    }
    if (!found) {
      size_t aligned = ((gsz + 15u) / 16u) * 16u;
      if (aligned > SIZE_MAX - a_off) {
        err = "limit";
        break;
      }
      rel = a_off;
      a_off += aligned;
      tbl[slot].hash = h;
      tbl[slot].blob = blob;
      tbl[slot].len = gsz;
      tbl[slot].rel_off = rel;
      tbl[slot].used = true;
      uniq[nuniq].blob = blob;
      uniq[nuniq].len = gsz;
      uniq[nuniq].rel_off = rel;
      nuniq++;
    }
    if (atlas_base > UINT32_MAX || rel > UINT32_MAX - atlas_base) {
      err = "limit";
      break;
    }
    patches[npatches].dst_off = poff + 8u;
    patches[npatches].value = (uint32_t)(atlas_base + rel);
    npatches++;
  }

  if (!err) {
    if (a_off > SIZE_MAX - atlas_base) {
      err = "limit";
    } else {
      size_t end_off = atlas_base + a_off;
      if (end_off > b->capacity)
        err = reserve(b, end_off);
      if (!err) {
        if (end_off > b->length) {
          memset(b->bytes + b->length, 0, end_off - b->length);
          b->length = end_off;
        }
        for (size_t i = 0; i < npatches; i++)
          put_uint(b->bytes + patches[i].dst_off, patches[i].value, 4);
        for (size_t i = 0; i < nuniq; i++) {
          size_t aligned = ((uniq[i].len + 15u) / 16u) * 16u;
          uint8_t* dst = b->bytes + atlas_base + uniq[i].rel_off;
          if (uniq[i].len > 0)
            copy_bar(dst, uniq[i].blob, 0, uniq[i].len);
          if (aligned > uniq[i].len)
            memset(dst + uniq[i].len, 0, aligned - uniq[i].len);
        }
        *out_end_off = (uint64_t)end_off;
        *out_unique = (uint64_t)nuniq;
      }
    }
  }

  free(tbl);
  free(uniq);
  free(patches);
  return err;
}

/* Reply construction is outside the native lock and roots each allocation. */
static pl_val row_from(pl_thread* t, size_t base) {
  size_t n = t->vsp - base;
  pl_gc_reserve(t, PL_APP_CELLS(n));
  pl_val v = pl_mk_app_from(t, 0, (uint32_t)n, t->vstack + base);
  t->vsp = base;
  return v;
}
static pl_val cord(pl_thread* t, const char* s) {
  return pl_nat_from_bytes(t, (const uint8_t*)s, strlen(s));
}
pl_val pl_buffer_failure(pl_thread* t, const char* code) {
  size_t base = t->vsp;
  pl_vpush(t, 1);
  pl_vpush(t, cord(t, "buffer"));
  pl_vpush(t, cord(t, code));
  uint8_t msg[80];
  size_t n = strlen(code);
  if (n >= sizeof(msg))
    n = sizeof(msg) - 1;
  memcpy(msg, code, n);
  msg[n] = 1;
  pl_vpush(t, pl_nat_from_bytes(t, msg, n + 1));
  pl_vpush(t, row_from(t, base + 1));
  pl_vpush(t, 0);
  return row_from(t, base);
}

pl_val pl_buffer_call(pl_thread* t, const char* name, pl_val h, pl_val d) {
  size_t base = t->vsp;
  pl_vpush(t, h);
  pl_vpush(t, d);
  buffer *b = NULL, *created = NULL;
  uint8_t* snapshot = NULL;
  size_t snap_len = 0, numbers_n = 0;
  uint64_t numbers[2] = {0};
  uint64_t* pack_offs = NULL;
  size_t pack_offs_n = 0;
  bool has_pack_offs = false;
  uint64_t pack_end_off = 0;
  const char* err = NULL;
  session* s = get_session(t);
  if (!s) {
    t->vsp = base;
    return pl_buffer_failure(t, "allocation");
  }
  BB_LOCK(&s->mu);
  size_t nh = 0, off = 0, count = 0, width = 0, source = 0;
  uint64_t value = 0;
  bool create = !strcmp(name, "BufferCreate"),
       from = !strcmp(name, "BufferFromBar");
#define REQUIRE(cond, code)                                                    \
  do {                                                                         \
    if (!(cond)) {                                                             \
      err = code;                                                              \
      goto done;                                                               \
    }                                                                          \
  } while (0)
  REQUIRE(!t->rplan_no_resources, "unavailable");
  REQUIRE(row_size(h, &nh), "argument");
  if (create || from) {
    REQUIRE(nh == 0 && record(d, 1), "argument");
    REQUIRE(from ? bar_size(at(d, 0), &count) : size_value(at(d, 0), &count),
            "argument");
    REQUIRE(!from || count <= BB_BAR_LIMIT, "limit");
    created = calloc(1, sizeof(*created));
    REQUIRE(created, "allocation");
    created->owner = s;
    err = reserve(created, count);
    if (err) {
      free(created);
      created = NULL;
      goto done;
    }
    created->length = count;
    if (count) {
      if (from)
        copy_bar(created->bytes, at(d, 0), 0, count);
      else
        memset(created->bytes, 0, count);
    }
    created->next = s->first;
    if (s->first)
      s->first->prev = created;
    s->first = created;
    ++s->refs;
    goto done;
  }
  REQUIRE(nh == (!strcmp(name, "BufferCopy") ? 2u : 1u), "argument");
  b = unwrap(at(h, 0));
  err = check(t, b, !strcmp(name, "BufferClose"));
  if (err)
    goto done;
  if (!strcmp(name, "BufferInfo")) {
    REQUIRE(record(d, 0), "argument");
    numbers[0] = b->length;
    numbers[1] = b->capacity;
    numbers_n = 2;
  } else if (!strcmp(name, "BufferClose") || !strcmp(name, "BufferClear")) {
    REQUIRE(record(d, 0), "argument");
    if (!strcmp(name, "BufferClose"))
      close_buffer(b);
    else
      b->length = 0;
  } else if (!strcmp(name, "BufferResize") || !strcmp(name, "BufferReserve")) {
    REQUIRE(record(d, 1) && size_value(at(d, 0), &count), "argument");
    err = reserve(b, count);
    if (!err && !strcmp(name, "BufferResize")) {
      if (count > b->length)
        memset(b->bytes + b->length, 0, count - b->length);
      b->length = count;
    }
  } else if (!strcmp(name, "BufferPack"))
    err = pack(b, d);
  else if (!strcmp(name, "BufferPackPrimitives")) {
    err = pack_primitives(b, d, &pack_end_off, &pack_offs, &pack_offs_n);
    if (!err)
      has_pack_offs = true;
  } else if (!strcmp(name, "BufferBuildAtlas")) {
    err = build_atlas(b, d, &numbers[0], &numbers[1]);
    if (!err)
      numbers_n = 2;
  } else if (!strcmp(name, "BufferFill")) {
    REQUIRE(record(d, 3) && size_value(at(d, 0), &off) &&
                size_value(at(d, 1), &count) && uint_value(at(d, 2), &value) &&
                value <= 255,
            "argument");
    REQUIRE(range(b->length, off, count), "bounds");
    if (count)
      memset(b->bytes + off, (int)value, count);
  } else if (!strcmp(name, "BufferWriteBar")) {
    size_t len;
    REQUIRE(record(d, 4) && size_value(at(d, 0), &off) &&
                bar_size(at(d, 1), &len) && size_value(at(d, 2), &source) &&
                size_value(at(d, 3), &count),
            "argument");
    REQUIRE(len <= BB_BAR_LIMIT, "limit");
    REQUIRE(range(b->length, off, count) && range(len, source, count),
            "bounds");
    if (count)
      copy_bar(b->bytes + off, at(d, 1), source, count);
  } else if (!strcmp(name, "BufferCopy")) {
    buffer* dst = unwrap(at(h, 1));
    err = check(t, dst, false);
    if (err)
      goto done;
    REQUIRE(record(d, 3) && size_value(at(d, 0), &source) &&
                size_value(at(d, 1), &off) && size_value(at(d, 2), &count),
            "argument");
    REQUIRE(range(b->length, source, count) && range(dst->length, off, count),
            "bounds");
    if (count)
      memmove(dst->bytes + off, b->bytes + source, count);
  } else if (!strcmp(name, "BufferReadBar")) {
    REQUIRE(record(d, 2) && size_value(at(d, 0), &off) &&
                size_value(at(d, 1), &count),
            "argument");
    REQUIRE(range(b->length, off, count), "bounds");
    REQUIRE(count <= BB_BAR_LIMIT &&
                count + 1 <= b->owner->budget - b->owner->used,
            "limit");
    snapshot = malloc(count + 1);
    REQUIRE(snapshot, "allocation");
    if (count)
      memcpy(snapshot, b->bytes + off, count);
    snapshot[count] = 1;
    snap_len = count + 1;
    b->owner->used += snap_len;
  } else if (!strcmp(name, "BufferReadUint") ||
             !strcmp(name, "BufferWriteUint")) {
    bool write = !strcmp(name, "BufferWriteUint");
    REQUIRE(record(d, write ? 3 : 2) && size_value(at(d, 0), &off) &&
                size_value(at(d, 1), &width) &&
                (width == 1 || width == 2 || width == 4 || width == 8),
            "argument");
    REQUIRE(range(b->length, off, width), "bounds");
    if (write) {
      REQUIRE(uint_value(at(d, 2), &value) &&
                  (width == 8 || value < (UINT64_C(1) << (width * 8))),
              "argument");
      put_uint(b->bytes + off, value, width);
    } else {
      for (size_t i = 0; i < width; i++)
        numbers[0] |= (uint64_t)b->bytes[off + i] << (8 * i);
      numbers_n = 1;
    }
  } else
    err = "argument";
done:
  /* Only the live input resource is charged here, never an unrooted alias. */
  if (b && b->owner == s)
    pl_store_gc_charge(pl_heap_store(t->heap), at(h, 0), b->capacity);
  BB_UNLOCK(&s->mu);
  if (err) {
    free(pack_offs);
    t->vsp = base;
    return pl_buffer_failure(t, err);
  }
  pl_vpush(t, 0);
  if (has_pack_offs) {
    uint8_t raw[8];
    put_uint(raw, pack_end_off, 8);
    pl_vpush(t, pl_nat_from_bytes(t, raw, 8));
    size_t row_base = t->vsp;
    for (size_t i = 0; i < pack_offs_n; i++) {
      put_uint(raw, pack_offs[i], 8);
      pl_vpush(t, pl_nat_from_bytes(t, raw, 8));
    }
    free(pack_offs);
    pl_vpush(t, pack_offs_n ? row_from(t, row_base) : 0);
    pl_vpush(t, row_from(t, base + 3));
  } else if (snapshot) {
    pl_vpush(t, pl_nat_from_bytes(t, snapshot, snap_len));
    free(snapshot);
    BB_LOCK(&s->mu);
    s->used -= snap_len;
    BB_UNLOCK(&s->mu);
  } else if (numbers_n) {
    for (size_t i = 0; i < numbers_n; i++) {
      uint8_t raw[8];
      put_uint(raw, numbers[i], 8);
      pl_vpush(t, pl_nat_from_bytes(t, raw, 8));
    }
    if (numbers_n == 2)
      pl_vpush(t, row_from(t, base + 3));
  } else
    pl_vpush(t, 0);
  if (created) {
    pl_val resource = pl_mk_resource(t, &buffer_type, &created, sizeof(created),
                                     drop_buffer, created);
    pl_vpush(t, resource);
    pl_store_gc_charge(pl_heap_store(t->heap), resource, created->capacity);
    pl_vpush(t, row_from(t, base + 4));
  } else
    pl_vpush(t, 0);
  pl_val result = row_from(t, base + 2);
  t->vsp = base;
  return result;
#undef REQUIRE
}

pl_val pl_op83_buffer(pl_thread* t, size_t ab) {
  pl_val v = t->vstack[ab - 1];
  const char* name = NULL;
  if (pl_is_nat63(v) && v < pl_nops && pl_ops[v].body == pl_op83_buffer)
    name = pl_ops[v].name_c;
  else {
#define BB_OP(n)                                                               \
  if (named(v, n))                                                             \
    name = n;
#include "plan/bytebuffer_ops.def"
#undef BB_OP
  }
  if (!name)
    return pl_buffer_failure(t, "argument");
  if (ax_unlikely(pl_law_prof_active())) {
    uint64_t t0 = ax_diag_now_ns();
    uint64_t a0 = pl_heap_cum_alloc_bytes(t->heap);
    uint64_t p0 = pl_heap_cum_promo_bytes(t->heap);
    pl_val out = pl_buffer_call(t, name, t->vstack[ab], t->vstack[ab + 1]);
    uint64_t t1 = ax_diag_now_ns();
    uint64_t a1 = pl_heap_cum_alloc_bytes(t->heap);
    uint64_t p1 = pl_heap_cum_promo_bytes(t->heap);
    pl_law_prof_on_native_op(t, "bytebuf", name, t1 >= t0 ? t1 - t0 : 0,
                             a1 >= a0 ? a1 - a0 : 0, p1 >= p0 ? p1 - p0 : 0);
    return out;
  }
  return pl_buffer_call(t, name, t->vstack[ab], t->vstack[ab + 1]);
}
