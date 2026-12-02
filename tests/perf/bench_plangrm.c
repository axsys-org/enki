/* Compile the same frozen laws with native and Reaver P6. Setup, bytecode
 * attachment, and output verification are outside each timed interval. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "test_plan.h"
#include "plan/canon.h"
#include "plan/plangrm.h"
#include "axsys/ds.h"

static void require(bool ok, const char* message) {
  if (!ok) {
    fprintf(stderr, "%s\n", message);
    exit(1);
  }
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static pl_val at(pl_val row, uint32_t i) {
  require(pl_tag(row) == PL_TAG_APP && i < pl_app_n(pl_ptr(row)),
          "invalid benchmark fixture");
  return pl_app_args(pl_ptr(row))[i];
}

/* Check the entire reachable graph, including local unpinned laws. */
static void require_frozen(pl_store* store, pl_val root) {
  struct {
    pl_val key;
    bool value;
  }* seen = NULL;
  pl_val* todo = NULL;
  size_t laws = 0;
  ax_arrpush(todo, root);
  while (ax_arrlen(todo)) {
    pl_val v = ax_arrpop(todo);
    if (!(v & PL_PTR_BIT))
      continue;
    require(pl_store_owns(store, v), "unfrozen benchmark value");
    if (ax_hmgeti(seen, v) >= 0)
      continue;
    ax_hmput(seen, v, true);
    switch (pl_tag(v)) {
    case PL_TAG_PIN:
      require(pl_pin_is_hashed(v), "unhashed benchmark pin");
      ax_arrpush(todo, pl_pin_body(pl_ptr(v)));
      break;
    case PL_TAG_LAW:
      ++laws;
      ax_arrpush(todo, pl_law_name(pl_ptr(v)));
      ax_arrpush(todo, pl_law_body(pl_ptr(v)));
      break;
    case PL_TAG_APP:
      ax_arrpush(todo, pl_app_head(pl_ptr(v)));
      for (uint32_t i = 0; i < pl_app_n(pl_ptr(v)); ++i)
        ax_arrpush(todo, at(v, i));
      break;
    default:
      require(pl_tag(v) == PL_TAG_NAT, "non-normal benchmark graph");
      break;
    }
  }
  fprintf(stderr, "verified frozen graph: %zu laws\n", laws);
  ax_arrfree(todo);
  ax_hmfree(seen);
}

/* Reaver may return a new, normal but unhashed Pin(66). Compare its body
 * structurally; the canonical printer deliberately displays it as 'liquid'.
 * Existing hashed dependencies still compare by full hash. */
static bool equal_normal(pl_val a, pl_val b) {
  typedef struct {
    pl_val a, b;
  } pair;
  pair* todo = NULL;
  ax_arrpush(todo, ((pair){a, b}));
  bool equal = true;
  while (equal && ax_arrlen(todo)) {
    pair p = ax_arrpop(todo);
    a = p.a;
    b = p.b;
    if (a == b)
      continue;
    if (pl_is_nat(a) && pl_is_nat(b)) {
      equal = pl_nat_eq(a, b);
      continue;
    }
    if (pl_is_nat63(a) || pl_is_nat63(b) || pl_tag(a) != pl_tag(b)) {
      equal = false;
      break;
    }
    switch (pl_tag(a)) {
    case PL_TAG_PIN:
      if (pl_pin_is_hashed(a) && pl_pin_is_hashed(b))
        equal = memcmp(pl_pin_hash(a), pl_pin_hash(b), 32) == 0;
      else
        ax_arrpush(todo,
                   ((pair){pl_pin_body(pl_ptr(a)), pl_pin_body(pl_ptr(b))}));
      break;
    case PL_TAG_LAW:
      equal = pl_law_arity(pl_ptr(a)) == pl_law_arity(pl_ptr(b));
      ax_arrpush(todo,
                 ((pair){pl_law_name(pl_ptr(a)), pl_law_name(pl_ptr(b))}));
      ax_arrpush(todo,
                 ((pair){pl_law_body(pl_ptr(a)), pl_law_body(pl_ptr(b))}));
      break;
    case PL_TAG_APP:
      equal = pl_app_n(pl_ptr(a)) == pl_app_n(pl_ptr(b));
      if (!equal)
        break;
      ax_arrpush(todo,
                 ((pair){pl_app_head(pl_ptr(a)), pl_app_head(pl_ptr(b))}));
      for (uint32_t i = 0; i < pl_app_n(pl_ptr(a)); ++i)
        ax_arrpush(todo, ((pair){at(a, i), at(b, i)}));
      break;
    default:
      equal = false;
    }
  }
  ax_arrfree(todo);
  return equal;
}

static void verify(pl_val got, pl_val expected, pl_val law) {
  if (equal_normal(got, expected))
    return;
  char* a = pl_canonize(ax_allocator_system(), got, NULL);
  char* b = pl_canonize(ax_allocator_system(), expected, NULL);
  pl_val body = pl_tag(law) == PL_TAG_PIN ? pl_pin_body(pl_ptr(law)) : law;
  char* name =
      pl_show_val(ax_allocator_system(), pl_law_name(pl_ptr(body)), NULL);
  fprintf(stderr, "compiler output differs for %s\ngot: %s\nexpected: %s\n",
          name, a, b);
  exit(1);
}

static void csv_string(const char* s) {
  putchar('"');
  for (; *s; ++s) {
    if (*s == '"')
      putchar('"');
    putchar(*s);
  }
  putchar('"');
}

int main(int argc, char** argv) {
  /* Keep the in-process Memo cache, but exclude machine-wide disk caches. */
  require(setenv("PL_CODECACHE", "0", 1) == 0, "setenv failed");
  unsigned samples = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 5;
  if (argc < 2 || samples < 1 || samples > 100) {
    fprintf(stderr, "usage: bench_plangrm STORE [samples: 1..100]\n");
    return 2;
  }
  char error[256];
  pl_store* store = pl_store_new_native_ro(argv[1], error, sizeof error);
  require(store != NULL, error);
  /* Match pl_store_put_compiler's production heap size on both sides. */
  pl_heap* ch = pl_heap_new(1 << 22, store);
  pl_heap* rh = pl_heap_new(1 << 22, store);
  pl_thread* ct = pl_thread_new(ch);
  pl_thread* rt = pl_thread_new(rh);
  uint8_t hash[32];
  require(pl_store_get_root(store, hash), "missing fixture root");
  pl_vpush(ct, pl_store_load(ct, hash));
  pl_vpush(rt, ct->vstack[0]);
  pl_val fixture = pl_pin_body(pl_ptr(ct->vstack[0]));
  require_frozen(store, fixture);
  pl_val corpus = at(fixture, 0), compiler = at(fixture, 1);
  pl_val compiler_laws = at(fixture, 2);
  pl_code** codes = NULL;
  pl_val* pins = NULL;
  /* Use the identical P6 bytecode regardless of implementation. Verify this
   * bootstrap by asking the frozen Reaver compiler to reproduce every row. */
  for (uint32_t i = 0; i < pl_app_n(pl_ptr(compiler_laws)); ++i) {
    pl_val law = at(compiler_laws, i), row;
    if (pl_tag(law) != PL_TAG_PIN)
      continue;
    require(pl_plangrm_compile_p6(ct, law, &row) == PL_PLANGRM_OK,
            "native compiler bootstrap failed");
    pl_code* code = pl_bytecode_from_val(row);
    require(code != NULL, "compiler bytecode decoding failed");
    pl_pin_set_code(pl_ptr(law), code);
    pl_store_register_lawblks(store, code);
    ax_arrpush(codes, code);
    ax_arrpush(pins, law);
  }
  fprintf(stderr, "attached P6 to %td frozen compiler pins\n", ax_arrlen(pins));
  for (ptrdiff_t i = 0; i < ax_arrlen(pins); ++i) {
    pl_val row;
    require(pl_plangrm_compile_p6(ct, pins[i], &row) == PL_PLANGRM_OK,
            "native bootstrap verification failed");
    pl_vpush(ct, row);
    pl_val other = pl_nf(rt, pl_apply(rt, compiler, pins[i]));
    verify(other, ct->vstack[1], pins[i]);
    ct->vsp = 1;
  }
  fprintf(stderr, "compiler bootstrap verified; starting paired samples\n");
  puts("sample,law,name,native_ns,reaver_ns");
  uint32_t count = pl_app_n(pl_ptr(corpus));
  for (unsigned sample = 0; sample <= samples; ++sample) {
    uint64_t totals[2] = {0};
    uint64_t probes0, hits0, records0;
    pl_memo_stats(&probes0, &hits0, &records0);
    for (uint32_t i = 0; i < count; ++i) {
      pl_val pair = at(corpus, i), law = at(pair, 0), expected = at(pair, 2);
      uint64_t elapsed[2];
      /* Alternate order by law and sample; retain independent GC heaps. */
      for (unsigned turn = 0; turn < 2; ++turn) {
        unsigned which = (turn + sample + i) % 2;
        pl_val out;
        uint64_t start = now_ns();
        if (which == 0)
          require(pl_plangrm_compile_p6(ct, law, &out) == PL_PLANGRM_OK,
                  "native compilation failed");
        else
          out = pl_nf(rt, pl_apply(rt, compiler, law));
        elapsed[which] = now_ns() - start;
        totals[which] += elapsed[which];
        verify(out, expected, law);
      }
      pl_val body = pl_tag(law) == PL_TAG_PIN ? pl_pin_body(pl_ptr(law)) : law;
      char* name =
          pl_show_val(ax_allocator_system(), pl_law_name(pl_ptr(body)), NULL);
      printf("%u,%u,", sample, i);
      csv_string(name);
      printf(",%" PRIu64 ",%" PRIu64 "\n", elapsed[0], elapsed[1]);
      free(name);
    }
    fflush(stdout);
    fprintf(stderr, "sample %u: native %.3f ms, Reaver %.3f ms, %.2fx\n",
            sample, (double)totals[0] / 1e6, (double)totals[1] / 1e6,
            (double)totals[1] / (double)totals[0]);
    uint64_t probes, hits, records;
    pl_memo_stats(&probes, &hits, &records);
    fprintf(stderr,
            "Memo probes=%" PRIu64 " hits=%" PRIu64 " records=%" PRIu64 "\n",
            probes - probes0, hits - hits0, records - records0);
  }
  for (ptrdiff_t i = 0; i < ax_arrlen(pins); ++i) {
    pl_pin_set_code(pl_ptr(pins[i]), NULL);
    pl_bytecode_free(codes[i]);
  }
  ax_arrfree(codes);
  ax_arrfree(pins);
  pl_thread_free(rt);
  pl_thread_free(ct);
  pl_heap_free(rh);
  pl_heap_free(ch);
  pl_store_free(store);
  return 0;
}
