# Native PlanGrm

`pl_plangrm_compile_p6` in `plan/plangrm.h` compiles a normal law or pin of a law
through the native P6 optimizer and emits the canonical bytecode row. The
original `pl_plangrm_compile` remains the unoptimized ingest/emitter entry point.
Neither API installs a compiler or changes the store's compiler generation.

## Runtime default

New and reopened stores use native P6 automatically. Saved law pins receive
bytecode lazily on first demand; unsaved functions keep their interpreter path.
The compiler heap is allocated only when needed. Native resource-limit or input
failures leave the affected law interpreted, with no repeated attempt until the
compiler generation changes.

`Install 6` selects native P6 explicitly, `Install 0` disables bytecode, and
`Install <saved compiler pin>` retains the existing custom PLAN compiler path.
The Reaver boot/resume code and performance adapter select `Install 6`.
An older saved program that explicitly installs a PLAN compiler still does so;
rebuilding that program or selecting `Install 6` restores the native default.

Native rows use a separate cache namespace and a build-generated SHA-256
identity covering the native passes, support implementation, and bytecode/value
ABI. The Makefile regenerates that identity when those inputs change. PLAN
compiler rows remain keyed by the supplied compiler pin hash. Switching modes
invalidates current code attachments but retains old code and literal graphs
for suspended frames. Compiler results are normalized and copied to store
lifetime before decoding, on the same cache/attachment path as PLAN compilers.

## Implementation

`tools/plangrm/generate.py` translates the reachable P6 pipeline from
`tools/plangrm/plangrm.rvr` into `$(BUILD_DIR)/generated/plangrm_passes.inc`.
It also translates the required persistent tree helpers from
`tools/plangrm/bst.rvr`. Both sources live in this repository. The compiler
merges Reaver `ax/main` at `37b2f9178790051e23558d58e202483d248f748e` with the
acyclic-prelude lowering, late tail-branch cleanup, and fresh-key tracking from
our original `cf25c7d1d55c688fb3b74e8e6bbf3ee3aaf4e5f2` fork. `bst.rvr` is
unchanged between those versions.
Each source expression/function becomes compiled C; there is no runtime source
parser, bytecode interpreter, or call to the PLAN evaluator. Make requires Python 3
to generate the passes and fingerprint the compiler sources and ABI for the cache
identity. Changes to the generator or reference sources regenerate the C before
compilation. Generated C is ignored by Git.

Nix includes the generator and these two local source files and runs generation
through Make. Compiler generation does not require the Reaver submodule. The
separate Reaver flake input continues to supply runtime assets, and differential
tests load these same local sources into Reaver as the reference implementation.

The generator interns identical callback bodies and emits them in dependency
order, eliminating duplicate functions and forward declarations. It also omits
reference helpers replaced by direct C implementations and their unreachable
dependencies; the same mapping generates their native initialization. Three small C
macros abbreviate callback signatures and single-expression bodies; the output
still compiles to ordinary native functions. Only code is shared: closures keep
their own environments and thunks keep their own lazy state.

`plangrm_native.c` supplies native tagged records, rows, lexical closures, and
lazy bindings. Preserving lazy binding demand and sharing is necessary for the
reference's pass ordering, recursive helpers, and conditional error paths.
Free-variable analysis, canonical key sets, persistent tree operations, and
placement candidate analysis have direct C implementations to avoid excessive
intermediate allocation. Tree rotations preserve the reference's tree shape
because its pre-order traversal can affect transformation order.

The translated pipeline includes acyclic prelude lowering, eager tail ingestion,
recursive-call and primitive-wrapper lowering, row/sequence lowering,
strictification, force deduplication, branch lowering/cleanup, dead-code removal,
thunk elimination, single-use procedure inlining, allocation placement, final
tail-conditional lowering, bounded transitive strictness signatures, and P6's
optimized slot/prologue/branch emitter. Unsupported optimized shapes take the
same unoptimized fallback as Reaver P6. Resource exhaustion is reported to the
caller instead of being mistaken for an ordinary optimizer fallback.

Compilation uses a bounded native arena (512 MiB), work budget, and nesting
guards. Inputs must already be deeply normal. No PLAN evaluation occurs. Every
borrowed output literal is rooted before allocating the result row; any boxed
constants owned by the native arena are copied into the PLAN heap. Compilation
preserves the caller's machine state and restores its value stack on failure.

## Reference parity and execution

Inside the project's Nix development shell:

```sh
make BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-plangrm
```

This opt-in target checks generated-source freshness, builds the binaries, and
generates an isolated reference store. The fixture combines standard-library
and optimizer laws, synthetic emission cases, the binding/conditional regression
functions, and every function in all seven benchmark kernels. Saving the fixture
freezes its reachable function graph before the C compiler checks it.

The current corpus contains **478 laws**. Native output matches both the
unoptimized reference and **P6 exactly**, comparing canonical serialization with
literal dependency hashes. **456 P6 outputs differ from unoptimized output**.
Decoded native code is attached to the frozen function pins, then a 28-result
execution suite checks sharing, forward bindings, lazy branches, cyclic data,
captured closures, Ackermann recursion, nested conditionals, exception order,
known closure calls, recursive local blocks, and escaping nested laws. The
reference fixture also checks substituted bodies during batch inlining and
requires a law-block directory for the escaping-closure case.
The ordinary unit target skips corpus generation; the integration target
requires the full corpus and execution suite.

For repeated native changes, retain the reference store:

```sh
python3 tests/integration/plangrm.py \
  build/release-sljit/bin/wisp build/release-sljit/tests/unit/test_plan_plangrm \
  --work-dir /tmp/plangrm-reference
```

The driver fingerprints its reference sources and binary and rejects stale
retained fixtures. Repeat with `PL_JIT=0` to check interpreted bytecode dispatch.
The focused C tests also cover moving collection during output construction,
invalid inputs, bounded recursion, and failure cleanup. These checks do not
measure workload performance.

## Compiler performance

`tests/perf/bench_plangrm.c` compares native C and Reaver P6 compilation on the
same corpus used by the differential. The benchmark fixture also saves the complete Reaver
compiler graph. The harness verifies that every reachable object is frozen,
attaches native P6 bytecode to all compiler function pins, and asks Reaver to
reproduce that bytecode before starting the benchmark.

Inside the Nix development shell:

```sh
make BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" \
  build/release-sljit/tests/perf/bench_plangrm build/release-sljit/bin/wisp
PL_JIT=1 python3 tests/integration/plangrm.py \
  build/release-sljit/bin/wisp build/release-sljit/tests/perf/bench_plangrm \
  --benchmark --samples 5 --work-dir /tmp/plangrm-benchmark > compiler.csv
```

For additional independent processes, invoke `bench_plangrm` directly with the
saved `/tmp/plangrm-benchmark/snap` directory and sample count. Sample zero is
the warmup. Each subsequent sample compiles every law once with each compiler,
alternating execution order by law and sample. Each result is compared against
reference P6 outside the timed interval, structurally checking fresh primitive
pins and comparing existing dependency hashes. No completed compilation result
is reused between iterations.

Both sides use independent heaps with the production compiler's initial size
(2^22 cells). Timings include compilation, result normalization, and allocation/
GC, but exclude fixture loading, compiler bootstrap, JIT warmup, code attachment,
and output verification. Reaver keeps its normal in-process signature memo
cache; native P6 currently memoizes only within each compilation. The harness
disables the machine-wide disk cache. CSV output contains per-law timings in
nanoseconds; stderr reports sample totals and Reaver memo counters.

This measures compiler throughput. Both implementations emit equivalent
bytecode, so these measurements do not imply a change in workload execution
speed.

### Recorded comparison (2026-11-28)

These measurements predate the `ax/main` merge and use the original 461-law
fixture. The merged compiler was measured separately below; the expanded
478-law execution fixture has not been timed.

On this macOS ARM64 host, release + LTO + SLJIT (`MESA=0`, `PL_JIT=1`),
three sequential processes each ran one warmup and five measured corpus passes.
The frozen graph contained 968 laws; all 206 compiler function pins received P6
bytecode. All bootstrap and measured output comparisons passed. Reaver's measured
passes each had 656 signature memo hits out of 656 probes, with no new records.

| Compilation input | Laws | Native C median | Reaver P6 median | Speedup |
|---|---:|---:|---:|---:|
| Complete corpus | 461 | 2.072 s | 16.749 s | 8.08× |
| ackermann kernel functions | 2 | 4.26 ms | 23.00 ms | 5.39× |
| avl kernel functions | 19 | 121.33 ms | 869.48 ms | 7.17× |
| binary-trees kernel functions | 8 | 19.35 ms | 105.59 ms | 5.46× |
| mandelbrot kernel functions | 9 | 33.46 ms | 206.80 ms | 6.18× |
| pipeline kernel functions | 12 | 18.74 ms | 96.73 ms | 5.16× |
| richards kernel functions | 22 | 387.66 ms | 3543.22 ms | 9.14× |
| unify kernel functions | 19 | 121.06 ms | 913.02 ms | 7.54× |

Medians are over 15 whole-group totals, not medians of individual law latencies.
Kernel rows select the named `k_*` functions, excluding generic record
constructors and standard-library dependencies. Shared helpers can occur in more
than one kernel row; these rows should not be summed.

Complete-corpus paired speedups ranged from 7.93× to 8.51×. Native C was faster
for 432/461 individual laws by median latency; the aggregate speedup is not
uniform across laws.

[Raw timings, sample logs, build hashes, and summaries](../perf/results/plangrm-native-vs-reaver.json) are retained locally (the results directory is ignored by Git).

### ax/main merge comparison (2026-11-29)

Fresh pre-merge and merged builds used the same runtime and Clang 21.1.8
release/LTO toolchain. Three processes per version each ran one warmup and five
measured passes. The original fixture source produced 461 pre-merge and 462
merged input laws; aggregate comparisons include only the **454 canonically
identical laws** shared by both, matched by SHA-256 of canonical serialization.
All compiler bootstrap and output comparisons passed.

| Compiler | Before median/pass | Merged median/pass | Time change |
|---|---:|---:|---:|
| Native C | 1.699 s | 2.593 s | +52.7% |
| Reaver P6 | 13.290 s | 14.115 s | +6.2% |

Native compilation remains 5.44× faster than Reaver on this common subset.
Warm execution across the seven small workloads was essentially unchanged
(-1.3% JIT and -1.8% interpreter geometric-mean time), while first JIT calls
including demand compilation took 4–20% longer with the disk cache disabled.
[The full report](../perf/results/p6-ax-main-merge/REPORT.md) includes raw samples,
input identities, build provenance, cross-language results, and peak memory.

The compilation increase is dominated by local-function blocks: the merged
compiler optimizes nested helpers that previously stayed interpreted. On the
454 common inputs it emits 258 local blocks in 85 laws, increasing total emitted
words from 41,961 to 74,630. A separate diagnostic run reduced native compilation
from 2.610 s to 1.784 s by bypassing `localBlocks`; this changes the generated code
and is an attribution experiment, not a proposed optimization. Cumulative native
arena capacity increased from 4.52 GB to 7.51 GB per corpus pass (not peak RSS).

Reaver also benefits from this feature in its own compiler implementation.
Running the unchanged merged pipeline with local blocks disabled only in the
compiler's bootstrap bytecode took 21.615 s/pass, versus 15.170 s normally. Both
variants passed bootstrap and output comparisons. This execution benefit offsets
much of Reaver's added compilation work; native C already runs its helpers as
native callbacks. [Diagnostic details and raw samples](../perf/results/p6-ax-main-merge/diagnosis/REPORT.md)
record the isolated experiments; production compiler sources were unchanged.

## Updating the reference

```sh
make check-plangrm-generated
```

Generation rejects unknown dependencies and syntax and checks constructor field
layouts. Changes to reference helper semantics also require reviewing the direct
C implementations. Run the full differential after updating either side.

The production default is native P6. Reaver P6 remains available for explicit
installation, differential testing, and compiler performance comparisons.
