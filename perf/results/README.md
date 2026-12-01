# Recorded validation and quick-run report

These are actual measurements from this workspace, not illustrative values. Raw JSON files are retained locally under this directory and ignored by Git. This README is the checked-in summary.

## origin/main versus HEAD and working tree (2026-11-29)

Freshly fetched `origin/main` (`c046d9f`) was compared with exact committed
`HEAD` (`d696949`) and, separately, the current working tree (uncommitted native-P6
default and merged local compiler). Each revision uses its own Reaver dependency.
These are branch-tip comparisons: origin/main has 16 commits absent from HEAD,
and HEAD has 3 absent from origin/main. The isolated Up-sharing work is excluded.

All seven PLAN workloads were run at small size, in JIT and interpreter modes.
Three fresh processes per cell used three warmups and five measured calls, with
versions interleaved and all timing serial. All builds used Clang 21.1.8, release
O3/LTO, the same SLJIT, and MESA=0. **126/126 timed trials passed, with all 1,008
checksums matching**, plus three separate correctness preflights.

Warm JIT kernel medians in milliseconds:

| Workload | origin/main | HEAD | Working tree |
|---|---:|---:|---:|
| ackermann | 0.950 | 0.734 | 0.704 |
| mandelbrot | 185.587 | 108.474 | 93.822 |
| binary-trees | 31.475 | 8.766 | 8.764 |
| avl | 40.435 | 23.090 | 22.859 |
| pipeline | 2.475 | 2.067 | 1.960 |
| unify | 10.637 | 4.996 | 5.000 |
| richards | 297.415 | 137.240 | 135.126 |

Geometric-mean JIT speedup versus origin/main: **HEAD 1.86×; working tree 1.93×**.
Interpreter speedups: **HEAD 1.32×; working tree 1.34×**.

Whole-process results include source loading, compilation, freezing, setup and
all kernel calls; the full report separates them from warm kernel measurements.
Medium/large sizes and other language ports were not rerun for this Enki revision
comparison. [Full results, variability, process memory and raw artifacts](origin-main-vs-head/REPORT.md)
are retained locally.

## P6 ax/main merge comparison (2026-11-29)

All seven workloads and seven language ports were rerun at small size, with
PLAN also in interpreter mode. The baseline is a fresh build of the compiler
immediately before the `ax/main` merge, using the same current runtime and
Clang 21.1.8 release/LTO toolchain. The isolated Up-sharing experiment is excluded.
Before/after PLAN pairs were interleaved; all measurements ran serially.
Three processes per cell used three warmups and five measurements each:
**210/210 trials passed, with 1,680 matching checksums**.

| Workload | JIT before ms | JIT merged ms | Time change |
|---|---:|---:|---:|
| ackermann | 0.742 | 0.709 | -4.4% |
| mandelbrot | 96.459 | 94.607 | -1.9% |
| binary-trees | 8.635 | 8.783 | +1.7% |
| avl | 22.600 | 22.620 | +0.1% |
| pipeline | 2.043 | 1.971 | -3.5% |
| unify | 4.938 | 4.977 | +0.8% |
| richards | 132.489 | 130.442 | -1.5% |

Geometric-mean warm time changed by **-1.3% JIT / -1.8% interpreter**:
essentially flat in these short runs. First JIT calls, including demand
compilation with the disk cache disabled, took **4–20% longer**.

Compiler measurements used three processes per version, each with one warmup
and five measured passes. Summing only the **454 canonically identical input
laws** shared by both corpora, native compilation rose from **1.699 s to
2.593 s (+52.7%)** per pass; Reaver rose from **13.290 s to 14.115 s (+6.2%)**.
All bootstrap and output comparisons passed. These are compilation costs,
separate from warm execution times.

[Full comparison and raw artifact index](p6-ax-main-merge/REPORT.md) are retained
locally. Medium/large matrices were not rerun; this repeats the original
small-size full-suite protocol. The historical measurements below are unchanged.

## Original quick run

Quick run started `2026-11-28T21:36:25.278063+00:00` on **Apple M5 Pro**, 18 logical CPUs, 48 GiB RAM, `macOS-26.3-arm64-arm-64bit-Mach-O`. Kernels were serial and single-threaded; runtime helper threads used defaults.

Root revision: `d1aa11ad34dfcb3274a09869cca98bc024cc3098`; working tree dirty (including this new suite and pre-existing changes). Reaver revision: `01731e75477960a359c1bba66a2559bf3931b281`.

PLAN: freshly built `build/release-sljit/bin/wisp`, mode `release-sljit-MESA0`, executable SHA-256 `f9f049c5bc95a55d03602f0455cc4690df4c21eca7f4b05cbd9e8c14cb3681b1`. Build used `make -j4 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/release-sljit/bin/wisp` in the existing root Nix shell. No runtime source was changed.

Perf lock SHA-256: `25923b2135a3a754f7cb966845835f515793d0bc206e08637d5defc4c9de123f`. The raw result records preserve the exact manifest, source, fixture and executable hashes used for each run.

| Language | Actual version | Baseline |
|---|---|---|
| c | clang version 21.1.8 | `-O3 -DNDEBUG -std=c11` |
| ocaml | 5.4.1 | `ocamlopt -O3` plus monotonic clock stub |
| haskell | 9.10.3 | `ghc -O2 -rtsopts` |
| scheme | 10.4.1 | Chez `compile-program`, optimization level 3 |
| js | v24.18.0 | normal V8 defaults |
| python | Python 3.14.6 | CPython, recursion limit 20,000 |
| plan | executable hash above | strict frozen `compileP6`; `PL_JIT=1`, `PL_CODECACHE=0` |

## Executed checks

| Check | Result |
|---|---|
| Harness, independent golden cases, AVL invariants/immutability, freeze coverage, generated-source consistency, driver repetition and failure handling | 20 tests passed |
| C ASan + UBSan, three invocations per workload, including zero-live-node checks | All 7 workloads passed |
| Small correctness matrix | 49/49 trials passed ([raw JSON](verify.json)) |
| Small quick suite: 3 processes per cell, 3 warmups + 5 measured samples | 147/147 trials passed ([raw JSON](quick.json)) |
| Medium matrix: 1 process per cell, 1 warmup + 1 measured sample | 49/49 trials passed ([raw JSON](medium.json)) |
| Selected large cases: Ackermann/pipeline/unify × C/OCaml/Python; 1 process, 1 warmup + 1 measurement | 9/9 trials passed ([raw JSON](large.json)) |
| PLAN interpreter: all 7 small workloads | 7/7 trials passed ([raw JSON](interpreter.json)) |
| Ackermann JIT/interpreter: clean runs plus separate instrumented processes | 2/2 trials passed ([raw JSON](counters.json)) |
| Repository formatter checks on the new C/Nix/Markdown files | Passed |

All 147 quick trials reused already-built adapters. All 1,176 quick warmup/measured checksums matched the reference values. No timing result was accepted from a failed trial.

GHC optimized Core was inspected: `tree_repeat` calls the recursive constructor on each iteration, then traverses it; leaves are `MkTree 1 stamp NilTree NilTree` with a runtime stamp, not one shared constant. This inspection prompted the common path field documented in the main README. C scalar-only functions do not poll the allocator; sample-boundary compiler barriers prevent whole-kernel hoisting.

Earlier development/diagnostic runs were retained separately, including the corrected fixture-jail/quoting/import issues. The tables below use the final successful quick run, after the tree and scalar-C corrections. Later source edits were formatting, attribution paths and failure-classification coverage; measured kernel behavior was unchanged.

The full `--all` large matrix was **not** run. Linux hardware counters were not tested on this Darwin host. Durable AVL and a lazy PLAN adapter remain unimplemented; the complete decisions/limitations are in [the suite README](../README.md).

## Commands

Executed from the repository root, inside `nix develop path:./perf`. PLAN commands supplied `--plan-bin build/release-sljit/bin/wisp --plan-build-mode release-sljit-MESA0`; those repeated flags are abbreviated as `$PLAN_FLAGS` below. Log redirections are omitted.

```sh
python3 perf/tests/check_c_sanitizers.py
python3 perf/run.py verify $PLAN_FLAGS --output perf/results/verify.json
python3 perf/run.py run --quick $PLAN_FLAGS --output perf/results/quick.json
python3 perf/run.py run --size medium --repeats 1 --warmup 1 --iterations 1 $PLAN_FLAGS --output perf/results/medium.json
python3 perf/run.py run --bench ackermann,pipeline,unify --lang c,ocaml,python --size large --repeats 1 --warmup 1 --iterations 1 --output perf/results/large.json
python3 perf/run.py verify --lang plan --variant interpreter $PLAN_FLAGS --output perf/results/interpreter.json
python3 perf/run.py run --bench ackermann --lang plan --variant jit,interpreter --size small --repeats 1 --warmup 1 --iterations 2 --counters $PLAN_FLAGS --output perf/results/counters.json
python3 -m unittest discover -s perf/tests -q
python3 perf/adapters/codegen/generate.py --check
python3 perf/run.py report perf/results/quick.json
```

## Quick report

Kernel medians and MAD are in milliseconds; wall time includes boot/setup/freezing, all warmups and measured calls. PLAN uses the existing realtime kernel clock; other ports use monotonic clocks. Peaks include setup/compiler/runtime memory. Treat these short, three-trial observations as a pilot, not stable language rankings.

| Workload / size | Language / variant | Correct / trials | Kernel median ms | MAD ms | First ms | Wall ms | Peak RSS MiB | PLAN / baseline | Status |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| ackermann / small | c / default | 3/3 | 0.092 | 0.002 | 0.093 | 8.385 | 1.406 | 10.728 | ok |
| ackermann / small | haskell / default | 3/3 | 0.038 | 0.000 | 0.044 | 20.727 | 11.328 | 25.974 | ok |
| ackermann / small | js / default | 3/3 | 0.176 | 0.000 | 0.471 | 34.856 | 42.797 | 5.601 | ok |
| ackermann / small | ocaml / default | 3/3 | 0.083 | 0.000 | 0.081 | 8.136 | 2.312 | 11.892 | ok |
| ackermann / small | plan / jit | 3/3 | 0.987 | 0.014 | 34.844 | 9555.031 | 600.391 | 1.000 | ok |
| ackermann / small | python / default | 3/3 | 0.902 | 0.024 | 0.967 | 38.916 | 19.125 | 1.094 | ok |
| ackermann / small | scheme / default | 3/3 | 0.038 | 0.004 | 0.039 | 39.596 | 50.016 | 25.974 | ok |
| avl / small | c / default | 3/3 | 2.756 | 0.150 | 3.077 | 33.252 | 5.125 | 18.149 | ok |
| avl / small | haskell / default | 3/3 | 1.542 | 0.004 | 1.675 | 57.167 | 25.531 | 32.438 | ok |
| avl / small | js / default | 3/3 | 2.913 | 0.098 | 7.770 | 71.716 | 79.672 | 17.173 | ok |
| avl / small | ocaml / default | 3/3 | 1.912 | 0.055 | 2.253 | 26.436 | 7.938 | 26.161 | ok |
| avl / small | plan / jit | 3/3 | 50.019 | 2.779 | 945.363 | 10963.718 | 603.781 | 1.000 | ok |
| avl / small | python / default | 3/3 | 44.203 | 0.584 | 44.107 | 398.761 | 26.422 | 1.132 | ok |
| avl / small | scheme / default | 3/3 | 1.353 | 0.112 | 1.912 | 52.251 | 50.016 | 36.969 | ok |
| binary-trees / small | c / default | 3/3 | 3.057 | 0.310 | 3.333 | 32.663 | 1.734 | 11.400 | ok |
| binary-trees / small | haskell / default | 3/3 | 0.587 | 0.018 | 0.658 | 20.674 | 11.484 | 59.368 | ok |
| binary-trees / small | js / default | 3/3 | 1.200 | 0.027 | 2.707 | 46.381 | 50.109 | 29.047 | ok |
| binary-trees / small | ocaml / default | 3/3 | 0.401 | 0.044 | 0.540 | 8.605 | 5.156 | 86.905 | ok |
| binary-trees / small | plan / jit | 3/3 | 34.849 | 0.713 | 186.652 | 9978.992 | 600.781 | 1.000 | ok |
| binary-trees / small | python / default | 3/3 | 43.494 | 2.847 | 41.032 | 376.243 | 20.031 | 0.801 | ok |
| binary-trees / small | scheme / default | 3/3 | 0.432 | 0.000 | 0.651 | 40.100 | 50.016 | 80.669 | ok |
| mandelbrot / small | c / default | 3/3 | 0.234 | 0.010 | 0.265 | 8.342 | 1.406 | 866.628 | ok |
| mandelbrot / small | haskell / default | 3/3 | 1.018 | 0.025 | 1.278 | 20.651 | 11.469 | 199.205 | ok |
| mandelbrot / small | js / default | 3/3 | 0.668 | 0.020 | 4.611 | 45.179 | 47.641 | 303.655 | ok |
| mandelbrot / small | ocaml / default | 3/3 | 0.500 | 0.009 | 0.529 | 14.340 | 2.297 | 405.582 | ok |
| mandelbrot / small | plan / jit | 3/3 | 202.791 | 5.612 | 505.282 | 11892.000 | 600.859 | 1.000 | ok |
| mandelbrot / small | python / default | 3/3 | 29.817 | 0.176 | 29.291 | 271.360 | 19.375 | 6.801 | ok |
| mandelbrot / small | scheme / default | 3/3 | 0.924 | 0.015 | 0.932 | 44.174 | 50.016 | 219.471 | ok |
| pipeline / small | c / default | 3/3 | 0.759 | 0.030 | 0.995 | 14.486 | 3.391 | 3.986 | ok |
| pipeline / small | haskell / default | 3/3 | 0.201 | 0.005 | 0.205 | 19.921 | 12.469 | 15.050 | ok |
| pipeline / small | js / default | 3/3 | 1.017 | 0.071 | 4.712 | 45.754 | 65.016 | 2.974 | ok |
| pipeline / small | ocaml / default | 3/3 | 0.170 | 0.005 | 0.170 | 8.193 | 5.406 | 17.794 | ok |
| pipeline / small | plan / jit | 3/3 | 3.025 | 0.003 | 139.333 | 10181.816 | 600.625 | 1.000 | ok |
| pipeline / small | python / default | 3/3 | 7.917 | 0.263 | 8.294 | 107.567 | 23.906 | 0.382 | ok |
| pipeline / small | scheme / default | 3/3 | 0.169 | 0.003 | 0.122 | 38.771 | 50.016 | 17.899 | ok |
| richards / small | c / default | 3/3 | 25.244 | 1.393 | 25.395 | 213.627 | 1.594 | 12.822 | ok |
| richards / small | haskell / default | 3/3 | 6.582 | 0.029 | 7.148 | 71.313 | 12.500 | 49.175 | ok |
| richards / small | js / default | 3/3 | 5.942 | 0.194 | 16.140 | 101.343 | 52.969 | 54.470 | ok |
| richards / small | ocaml / default | 3/3 | 3.627 | 0.033 | 4.167 | 38.747 | 4.812 | 89.239 | ok |
| richards / small | plan / jit | 3/3 | 323.670 | 13.474 | 2353.269 | 14525.607 | 602.344 | 1.000 | ok |
| richards / small | python / default | 3/3 | 335.607 | 8.144 | 350.585 | 2807.698 | 20.375 | 0.964 | ok |
| richards / small | scheme / default | 3/3 | 2.494 | 0.006 | 2.982 | 57.455 | 50.016 | 129.779 | ok |
| unify / small | c / default | 3/3 | 0.532 | 0.001 | 0.638 | 14.404 | 2.828 | 22.701 | ok |
| unify / small | haskell / default | 3/3 | 0.257 | 0.009 | 0.291 | 20.593 | 12.516 | 46.992 | ok |
| unify / small | js / default | 3/3 | 0.598 | 0.025 | 3.445 | 44.816 | 52.828 | 20.206 | ok |
| unify / small | ocaml / default | 3/3 | 0.177 | 0.034 | 0.211 | 8.272 | 5.172 | 68.232 | ok |
| unify / small | plan / jit | 3/3 | 12.077 | 0.406 | 758.643 | 11116.943 | 601.203 | 1.000 | ok |
| unify / small | python / default | 3/3 | 5.914 | 0.068 | 5.685 | 94.379 | 22.016 | 2.042 | ok |
| unify / small | scheme / default | 3/3 | 0.159 | 0.003 | 0.178 | 37.603 | 50.031 | 75.956 | ok |

Medians aggregate independent process medians. PLAN / baseline = PLAN time divided by baseline time; lower is better. Kernel scopes only; process wall includes setup. Failed trials are excluded, never zero-filled.

## Counter validation

Separate whole-process instrumented runs (including compiler/setup and all kernel calls):

| Variant | Compiled objects | Failed compilations | Native entries | JIT compile ns | Generated code bytes |
|---|---:|---:|---:|---:|---:|
| jit | 231 | 0 | 44144813 | 3685000 | 707716 |
| interpreter | 0 | 0 | 0 | 0 | 0 |

Both instrumented processes exited successfully. Hardware counters are explicitly unsupported on this OS; allocation/GC/thunk metrics remain null. Instrumented times are excluded from the performance table.

## Richards steady-state profile — 2026-11-28

**The dominant cost is evaluator/thunk/call machinery, with frequent returns from native code. GC is a small fraction of this profile.** All 50 adapter functions remain in the explicit freeze root. No law entered the raw interpreter for lack of bytecode during the instrumented measurement window. Compiled laws can nevertheless retain local bindings as legacy expression thunks; those bindings execute through the expression interpreter when forced.

Clean timings used the same release binary and host described above, with instrumentation disabled, three fresh processes per mode, three warmups and five measured simulations per process. All 48 checksums passed. Median of process medians:

| Mode | Warm median | MAD |
|---|---:|---:|
| Frozen P6 + JIT | 303.391 ms | 0.929 ms |
| Frozen P6, JIT disabled (bytecode evaluator retained) | 334.192 ms | 3.883 ms |

JIT provides **1.102× speedup**, or a 9.2% time reduction, on this workload. The earlier quick report remains an independent run. [Clean comparison JSON](richards-profile/comparison.json).

### Sampling results

macOS `sample` attached only after a marker following three complete warmups. Each process performed 80 additional standard simulations; all 83 checksums matched. We sampled the production release binary for 10 seconds and the existing optimized `BUILD_TYPE=profile` configuration for 15 seconds, at 1 ms intervals. The latter has symbols/frame pointers and omits LTO; it is for attribution, not replacement benchmark timings. Only the main evaluator thread is included below; sleeping executor workers are excluded. Percentages are exclusive stack-sample shares, not exact CPU accounting.

| Sample category | Release: 7,940 samples | Symbolized: 11,889 samples |
|---|---:|---:|
| Evaluator `pl_run` self | 56.27% | 50.35% |
| Generated native code | 31.41% | 29.45% |
| Separate JIT entry/exit wrapper | Inlined into release evaluator | 7.76% |
| GC/reserve paths, including `madvise` | 1.25% | 1.22% |
| Other runtime/library work | 11.07% | 11.22% |

The symbolized profile additionally attributes 3.57% to `pl_kal1` (legacy expression processing), 2.88% to `memmove` and its stub, and 1.40% to frame pushes; these are included in the other-runtime row. Allocation instructions inside the evaluator/native code are **not** included in the GC row, so the low GC percentage does not imply allocation is free. Unknown executable addresses under JIT calls are grouped as generated code; individual native instructions were not symbolized.

[Release sample](richards-profile/release.sample.txt), [symbolized sample](richards-profile/symbols.sample.txt), [sample summary](richards-profile/symbols.sample.summary.json).

### Diagnostic counters and interpretation

A separate, instrumented copy of the runtime lives under `perf/.build/richards-profile/runtime`. Production runtime sources were not edited. Counters switch on after three warmups and off before final result serialization. All 13 checksums passed in the final counter run. Instrumented durations are excluded from performance comparisons. Counts below are per standard simulation, averaged over ten simulations; minor non-integral averages reflect fuel checkpoints and per-sample harness work.

- **15.510 million native entries**, **14.563 million exits back to bytecode**, and 0.947 million native returns.
- **5.517 million compiled-law entries** through the evaluator's `judge` path.
- **276,096 entries into compiled laws requiring recursive-let environment construction**. For example, `k_schedule` has arity 1 but reads variable slot 2; `k_queue_packet` has arity 2 but reads through slot 7.
- No observed law entry missing bytecode after warmup; no `OP_INTERP` bytecode dispatches. The raw expression work instead comes from deferred local bindings and their expressions.

| Reason for native exit | Exits / simulation | Share of exits |
|---|---:|---:|
| Force (`OP_FORCE`) | 4,716,347 | 32.39% |
| Thunk construction (`OP_MK_THK`) | 2,596,297 | 17.83% |
| Tail application (`OP_TAILCALL`, `OP_TAIL_READY`) | 3,506,009 | 24.07% |
| Return (`OP_RET_READY`, `OP_RET`) | 1,054,715 | 7.24% |
| Single app/row construction (`OP_MK_APP`) | 994,726 | 6.83% |
| Primitive/direct calls (`OP_CALL_KNOWN`, `OP_CALL_READY`, `OP_CALL_FAST`) | 1,695,189 | 11.64% |

Force exits break down into **2.314 million legacy `THUNK`**, **1.095 million `THKE`**, and **1.306 million already-resolved `IND`** values, plus about 640 non-deferred fuel exits. Thus **27.7% of force exits encounter an indirection**, not an unevaluated thunk. The current native force guard exits on the entire `PL_TAG_DEFER` tag and does not follow `IND` targets. Exit counts measure frequency, not time; they do not establish an achievable speedup.

The largest native-region entry counts are `k_task_at` (2.388 million), `Ix` (2.130 million), `mk_Tasks` (1.901 million), `k_task_put` (1.408 million), `mk_Task` (1.330 million), and `mk_Scheduler` (1.188 million). These are transition counts, not a per-function CPU ranking.

[Counter summary](richards-profile/counts-summary.json), [raw counters](richards-profile/counts-force.stderr), [diagnostic patch](richards-profile/instrumentation.patch), [metadata](richards-profile/profile-metadata.json).

### Optimization targets suggested by the evidence

1. **Compile local bindings into bytecode/stack slots where semantics permit.** The current `judge_scan` path creates an environment and legacy thunks even for compiled laws that need chain slots. This explains why expression interpretation remains in a frozen P6 workload. See `pkg/plan/src/eval.c` around `judge_scan` and `pl_mk_thunk`.
1. **Follow resolved indirections in native force/projection paths.** The 1.306 million `IND` force exits are a concrete candidate for a bounded fast path, with existing fuel, rooting and suspension behavior preserved. See `pkg/plan/src/jit.c`, `OP_FORCE`, and `pl_resolve` in `pkg/plan/include/plan/value.h`.
1. **Keep more call/return and individual row construction work native.** General law calls/returns currently leave native regions, and construction batching requires at least two allocations. Small constructors and frequent task lookup amplify transition overhead. See `supported` in `pkg/plan/src/jit.c` and the allocation threshold in `pkg/plan/src/batch.c`.

These are profiling conclusions and proposed experiments, not implemented runtime optimizations or measured speedup promises. Mutability may reduce the functional port's allocation and copying, but this profile also exposes evaluator/JIT overhead relevant to other workloads.

### Reproduction

From the repository root, using the existing root Nix shell to build the symbolized binary:

```sh
nix develop --command sh -c 'make -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
python3 perf/run.py run --bench richards --lang plan --variant jit,interpreter --size small --repeats 3 --warmup 3 --iterations 5 --plan-bin build/release-sljit/bin/wisp --plan-build-mode release-sljit-MESA0 --output perf/results/richards-profile/comparison.json
python3 perf/results/richards-profile/capture.py symbols-repeat build/profile-sljit/bin/wisp
python3 perf/results/richards-profile/analyze_sample.py perf/results/richards-profile/symbols-repeat.sample.txt
python3 perf/results/richards-profile/instrument.py
nix develop --command sh -c 'make -C perf/.build/richards-profile/runtime -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
PROFILE_ITERATIONS=10 PROFILE_SECONDS=0 python3 perf/results/richards-profile/capture.py counts-force perf/.build/richards-profile/runtime/build/profile-sljit/bin/wisp
python3 perf/results/richards-profile/analyze_counts.py
```

Profiler attachment needs host process-inspection permission; the initial sandboxed attachment was denied and the subsequent host-authorized attachment succeeded. Profiling scripts, patches, logs and raw data are retained locally in the ignored results directory. The checked-in summary is this README. Do not run benchmarks concurrently with builds or other benchmarks.

## Native indirection chasing: Richards before/after — 2026-11-28

Implemented bounded indirection chasing in the JIT's `OP_FORCE` / `OP_FORCE_READY` emitter (`pkg/plan/src/jit.c`). Native code follows at most eight `IND` links to a terminal value. It charges one evaluation step per link plus one for the terminal value. All speculation uses scratch registers: encountering a thunk/blackhole/wormhole, a longer/cyclic chain, or an impending fuel checkpoint resumes the original opcode with its original operand and fuel. The fast path does not allocate, collect, mutate the chain, or call back into the evaluator. Primitive-specific force/projection helpers remain unchanged.

### Measured effect

The original release binary was copied **before editing runtime source** and its hash verified against the original quick report. The changed binary was rebuilt with the same release/LTO, SLJIT and `MESA=0` settings. Six adjacent pairs used balanced AB/BA order shuffled with seed 20261128. Each trial used a fresh process/store, three warmups and ten measured standard Richards simulations. Builds/tests completed before measurements; benchmarks ran serially without profiling counters.

**All 50 adapter functions were frozen before warmup in both implementations.** Source hashes for the emitted benchmark match across all twelve trials. All **156 warmup/measured checksums** matched `1,23246,9297`.

| Implementation | Median of process medians | MAD |
|---|---:|---:|
| Before | 328.866 ms | 6.822 ms |
| Native indirection chasing | 311.987 ms | 5.077 ms |

This is **5.13% less median time**, or **1.054× throughput**. The median paired time reduction is **4.27%**. Five of six pairs improved; one regressed 1.81%. This is a modest measured benefit with visible host variation, not a guaranteed universal speedup. The prior profile's timings were a different run; the comparisons here use freshly measured controls.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 331.964 | 307.078 | 7.50% |
| 2 | after → before | 323.272 | 306.743 | 5.11% |
| 3 | after → before | 336.915 | 308.948 | 8.30% |
| 4 | before → after | 325.767 | 315.026 | 3.30% |
| 5 | before → after | 339.820 | 328.187 | 3.42% |
| 6 | after → before | 316.705 | 322.431 | -1.81% |

[Raw paired results](richards-indirections/paired.json), [summary](richards-indirections/summary.json), [comparison script](richards-indirections/compare.py), [runtime/test patch](richards-indirections/runtime.patch).

### Validation and provenance

- Evaluator: **105 tests passed**, including direct assertions that indirections really execute natively, bounded-cycle/long-chain fallback, unchanged operands/fuel on failed speculation, exception equivalence, exact yield/frame checkpoints and moving GC between suspensions.
- Construction batching: **5 tests passed**.
- Full release unit/property command completed successfully: **455 passed, 0 failed, 1 skipped** in test-suite summaries, plus **five property checks × 250 trials**. The skipped CLI test needs an unavailable Reaver oracle binary.
- C formatting and `git diff --check` passed.
- Existing benchmark algorithms, freezing/installation order and runtime flags were unchanged. The pre-existing Reaver working-tree change was left intact.

Executable SHA-256:

- before: `f9f049c5bc95a55d03602f0455cc4690df4c21eca7f4b05cbd9e8c14cb3681b1`
- after: `7bc30036b9d6cfe96802ed69ba7514072b60df2966cc025dc778064b9e9136e7`

Commands executed from the repository root:

```sh
# Done before editing jit.c; this historical control is explicitly hash-verified.
cp build/release-sljit/bin/wisp perf/.build/richards-indirections/wisp-before
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/release-sljit/tests/unit/test_plan_eval build/release-sljit/tests/unit/test_plan_batch build/release-sljit/bin/wisp'
build/release-sljit/tests/unit/test_plan_eval
build/release-sljit/tests/unit/test_plan_batch
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-unit test-property'
python3 perf/results/richards-indirections/compare.py
```

The comparison script validates the changed binary against current runtime sources using the standard runner check. Its old binary is an intentional historical control with recorded original source hash, not a current-source executable; the script verifies the exact preserved SHA-256 instead of disguising its age or altering the runner's stale-binary policy. Rerunning the comparison requires retaining that saved baseline. Raw results, logs, binaries and the reproduction script are local ignored artifacts; this README retains the measured summary.

## Bytecode slots for local bindings: Richards before/after — 2026-11-28

P6 now lowers acyclic local-binding preludes into the existing lazy allocation and stack-slot IR before optimization (`lowerAcyclicPrelude` in `reaver/src/reaver/plangrm.rvr`). It resolves dependencies in topological order, substitutes constant/argument aliases, and gives every use of a computed binding the same returned atom. Existing strictness and thunk-elimination passes can then turn demanded locals into direct bytecode calls and slot references. Residual lazy expressions remain shared bytecode thunks. Laws without remaining local-environment references enter without constructing the legacy AST-thunk environment.

The pass moves only allocation-only prefixes, preserving demand and effect sharing. Any true cycle or unsupported binding body retains the entire original recursive group. P1–P5 and the unoptimized compiler are unchanged. This is a compiler-only change; both measurements use the native-indirection runtime from the preceding experiment.

### Measured effect

Six adjacent pairs, balanced AB/BA and shuffled with seed 20261128, each used a fresh process/store, three warmups, and ten measured standard Richards simulations. Benchmarks ran serially after validation finished, without profiling counters. The historical Reaver source was copied before editing; its compiler file exactly matches Reaver HEAD (`01731e75477960a359c1bba66a2559bf3931b281`). Both adapters use the same executable, benchmark/driver source, inputs and flags (`PL_JIT=1`, `PL_CODECACHE=0`). Source hashes and adapter paths are recorded in the raw report.

**All 50 adapter functions were frozen before warmup in every trial. All 156 checksums matched `1,23246,9297`.**

| Compiler | Median of process medians | MAD |
|---|---:|---:|
| Previous P6 | 326.931 ms | 4.172 ms |
| P6 with local slots | 209.812 ms | 4.452 ms |

This is **35.82% less median warm time**, or **1.558× throughput**. The median paired reduction is **37.07%**. All six pairs improved. These freshly measured controls supersede the pilot's approximate 198 ms result for this comparison.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 323.076 | 196.234 | 39.26% |
| 2 | after → before | 331.421 | 211.653 | 36.14% |
| 3 | after → before | 326.591 | 202.501 | 38.00% |
| 4 | before → after | 337.776 | 207.971 | 38.43% |
| 5 | before → after | 327.270 | 214.986 | 34.31% |
| 6 | after → before | 314.134 | 213.542 | 32.02% |

The tradeoff is startup cost: the median **cold first kernel invocation, including compilation, increased from 2.240 s to 3.699 s**. The richer IR exposes more work to the optimizer. The complete 13-simulation process medians were 16.356 s before and 16.803 s after; peak RSS medians were 602.3 and 603.6 MiB. The substantial gain is in steady-state execution, not short-process startup.

[Raw paired results](richards-bindings/paired.json), [summary](richards-bindings/summary.json), [comparison script](richards-bindings/compare.py), [compiler/test patch](richards-bindings/compiler.patch), [all seven PLAN correctness checks](richards-bindings/verify-small.json).

### Validation and provenance

- Full `plangrm-tests` module passed through its direct bridge with JIT enabled and disabled. Added IR checks cover forward aliases, sharing, constant/argument aliases, branch laziness, self/mutual cycles, and conservative rejection of eager binding bodies.
- Added frozen execution checks compare the shipped compiler with P6 on shared computations, forward references, dependent locals, chosen/unchosen exceptions, productive recursive data, captured locals and effects. Both execution modes printed the shared-effect marker exactly once per compiler and the completion marker once.
- Emitted-bytecode checks require representative shared, forward and dependent local-binding functions to reference only argument environment slots. They detect missed lowering and silent fallback to the unoptimized compiler.
- All seven PLAN small workloads passed checksum verification with every benchmark function frozen. The benchmark harness's 20 Python tests also passed.
- `git diff --check` passed in both repositories. The inventory-driven runner could not start because the existing inventory references an absent `foil-grove-debugger-tests` module; the compiler suite was run directly instead. This unrelated drift was left unchanged.

Both implementations used executable SHA-256 `7bc30036b9d6cfe96802ed69ba7514072b60df2966cc025dc778064b9e9136e7` (release/LTO, SLJIT, `MESA=0`). Compiler-source SHA-256:

- before: `015c8de9d80ce56de9c59d7391008db7cf92ea9d1cc72ee13cf480c6bc27bc5e`
- after: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`

Commands (direct tests were run in separate fresh working directories):

```sh
PL_CODECACHE=0 /Users/test/dev/enki-two/build/release-sljit/bin/wisp --file-root /Users/test/dev/enki-two/reaver/src /Users/test/dev/enki-two/reaver/src/plan plangrm-tests main
PL_JIT=0 PL_CODECACHE=0 /Users/test/dev/enki-two/build/release-sljit/bin/wisp --file-root /Users/test/dev/enki-two/reaver/src /Users/test/dev/enki-two/reaver/src/plan plangrm-tests main
python3 perf/run.py verify --lang plan --plan-bin build/release-sljit/bin/wisp --plan-build-mode release-sljit-MESA0 --output perf/results/richards-bindings/verify-small.json
python3 perf/results/richards-bindings/compare.py
```

## Richards profile after native indirection chasing and local slots — 2026-11-28

**Legacy local-binding interpretation is gone from the measured steady state. The remaining cost is chiefly evaluator/native transitions, bytecode thunks and small call/return/construction paths. GC remains small.** A particularly concrete next target is indirection handling inside primitive fast paths: the existing chasing optimization covers `FORCE`, but primitive operand/result guards still exit on already-computed indirections.

All **50 benchmark/adapter functions were frozen before warmup** in every run. All **400 checksums** passed across sampling, counter runs and clean timing comparisons. Neither production runtime nor compiler source was changed for this profiling task. Diagnostics live in an isolated runtime copy under `perf/.build/richards-slots-profile/runtime`.

### Where sampled time goes

Both samples began after three complete warmups, ran for 15 seconds at a 1 ms interval, and used 160 further simulations so the sample ended well before serialization/teardown. Only the main evaluator thread is counted. These are exclusive stack-sample shares, not exact CPU accounting. The symbolized `profile` build uses optimized code/frame pointers without release LTO; use it for attribution, not benchmark timings.

| Category | Release: 11,847 samples | Symbolized: 11,964 samples |
|---|---:|---:|
| Evaluator `pl_run` self | 48.41% | 42.87% |
| Generated native code | 43.40% | 40.83% |
| Separate JIT entry/exit wrapper | Inlined into evaluator | 8.43% |
| GC/reserve paths, including `madvise` | 1.30% | 1.14% |
| Other runtime/library work | 6.89% | 6.73% |

`memmove` and its stub account for 3.27% of the release sample, included in the last row. Allocation work inside the evaluator/native code is not counted as GC. Generated addresses are not symbolized by law, so native-entry counts below must not be read as a per-law CPU ranking.

The symbolized evaluator's source locations reinforce the transition/thunk diagnosis: approximately 4.47% of all samples fall in bytecode-thunk entry, 3.67% in the thunk-construction opcode, 1.26% in deferred-thunk handling, 1.95% in thunk updates, 3.59% in general return dispatch, 3.20% in law entry and 2.37% in tail application. These are approximate source-region attributions within the evaluator row, not additional percentages; optimized line tables leave another 5.42% of all samples unattributed within `pl_run`.

[Release sample](richards-slots-profile/release.sample.txt), [release summary](richards-slots-profile/release.sample.summary.json), [symbolized sample](richards-slots-profile/symbols.sample.txt), [symbolized summary](richards-slots-profile/symbols.sample.summary.json), [evaluator regions](richards-slots-profile/eval-regions.json).

### What the local-slot change removed

A separate diagnostic run counts ten standard simulations after three warmups, stopping before result serialization. Instrumented durations are excluded from all timing conclusions.

| Counter per simulation | Original profile, before both changes | Current |
|---|---:|---:|
| Native-region entries | 15,509,936.5 | 11,179,344.1 |
| Native exits to evaluator | 14,563,396.1 | 10,823,939.0 |
| Compiled-law entries through `judge` | 5,516,676.4 | 3,457,155.7 |
| Compiled-law entries needing local environment construction | 276,096 | **0** |
| Force exits on legacy `THUNK` | 2,314,000 approximately | **0** |
| Law entries lacking bytecode / `OP_INTERP` dispatches | 0 / 0 | **0 / 0** |

Native entries fell 27.9%, exits 25.7%, and law entries 37.3% relative to the original profile. Those comparisons include **both** native `FORCE` chasing and local-slot lowering; they do not isolate either change. The elimination of legacy binding environments confirms the intended compiler effect. The final diagnostic run also confirms representative laws now have `max_var == arity`: `k_schedule` 1/1, `k_task_at` 2/2, `k_task_put` 3/3 and `mk_Task` 11/11.

### Remaining native exits

| Exit category | Exits per simulation | Share |
|---|---:|---:|
| Thunk-construction opcode (`MK_THK`) | 3,307,718 | 30.56% |
| Tail application | 2,060,992 | 19.04% |
| Primitive/direct calls | 1,729,167 | 15.98% |
| Force | 1,699,873 | 15.70% |
| Return | 1,031,462 | 9.53% |
| Single application/row construction | 994,726 | 9.19% |

There are also about 0.6 batch-construction exits per simulation. **Opcode exits are not allocation counts or time shares.** In particular, a `MK_THK` exit can compute the value through the C speculation path without allocating a thunk.

Of force exits, **1,698,364 (99.91%) encounter bytecode `THKE` thunks**. Only about 770 encounter an indirection and 739 a non-deferred value. Bounded diagnostic resolution finds all of those 770 indirections terminate in values, consistent with the native fuel-check fallback rather than missing ordinary `FORCE` chasing. No legacy thunk is involved.

The largest native-entry counts are `mk_Tasks` (1.769M), `k_task_at` (1.742M), `k_task_put` (1.362M), `k_queue_packet` (0.945M) and `k_schedule` (0.767M). Small task-list lookup/update and constructors dominate transition frequency.

[Counter summary](richards-slots-profile/counts-summary.json), [raw counters](richards-slots-profile/counts-force.stderr), [exit sites](richards-slots-profile/exit-sites.json).

### Primitive guards still reject resolved indirections

A second counter run inspects operands at native primitive exits without forcing or mutating them. It follows at most 64 indirection links diagnostically and separates fuel-threshold cases first. It found:

| Observed exit condition | Per simulation |
|---|---:|
| Deferred strict operand(s), all resolving to WHNF | **1,355,232** |
| `Ix` selected result is an indirection resolving to WHNF | **818,094** |
| Strict operand still needs evaluation | 1,097,766 |
| Other primitive guards | 439,668 |
| Primitive fuel threshold | 3,691 |

The first two rows total **2.173M exits, about 20.1% of all native exits**. Among strict-operand indirections, `Ix` accounts for 634,497, `Eq` 455,879 and `Ne` 169,155. Another 818,094 exits select an already-computed `Ix` result behind an indirection. The returned-result classification covers `Ix`, not every lazy selector, so it does not exhaust all possible indirection-related exits.

This matches the implementation: `whnf` (`pkg/plan/src/jit.c:519`) rejects every deferred tag, `small_nat` (`:561`) rejects deferred numeric operands, and returned lazy selections use `whnf` (`:942`). Only `emit_force` currently follows indirections. The C `MK_THK` speculation path already resolves them before deciding whether allocation is necessary. These observations identify an optimization opportunity, **not a prediction of 20% less execution time**; other guards, fuel accounting and laziness still need to be preserved.

[Primitive guard breakdown](richards-slots-profile/primitive-guards.json), [raw guard counters](richards-slots-profile/counts-guards.stderr), [diagnostic patch](richards-slots-profile/instrumentation.patch).

### Next experiments suggested by this profile

1. **Extend bounded native indirection handling to primitive inputs and projection results.** The 2.173M observed cases give a focused target, particularly `Ix`, `Eq` and `Ne`. Preserve the stricter rules for speculative thunk construction, exact evaluation/fuel behavior and fallback state.
1. **Keep single-row construction and returns native.** There are 994,726 `MK_APP` exits and 1,031,462 return exits per simulation. `mk_Tasks` alone contributes 644,532 of each; `mk_Scheduler` adds 251,330 of each. Together they explain 90.1% of single-row construction exits. Current construction batching requires at least two allocations (`pkg/plan/src/batch.c:123`), and ordinary returns are not in the JIT allowlist.
1. **Reduce general law-call and residual thunk boundaries.** About 1.650M tail-law applications and 313,291 direct law calls exit at unsupported native instructions. `k_task_put` creates a recursive-call thunk 479,693 times, and `mk_Tasks` exits on forcing its argument 479,769 times. These point to further compiler demand propagation and/or native law-call support. The separate JIT wrapper alone occupies 8.43% of the symbolized sample.

No further runtime/compiler optimization was implemented during profiling.

### Clean timings and reproduction

Three fresh processes per mode, three warmups and five measured simulations, all frozen, with sampling and counters disabled:

| Mode | Median of process medians | MAD |
|---|---:|---:|
| P6 + JIT | **182.772 ms** | 1.356 ms |
| P6 + bytecode evaluator, JIT disabled | **243.458 ms** | 5.930 ms |

JIT now gives **1.332× speedup / 24.93% less time**, versus 1.102× in the original profile. All 48 checksums passed. These are new host measurements with unchanged production code, not an additional improvement over the previous 209.812 ms paired result. [Clean comparison](richards-slots-profile/comparison.json).

The production binary remains SHA-256 `7bc30036b9d6cfe96802ed69ba7514072b60df2966cc025dc778064b9e9136e7`; compiler source remains `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`. [Metadata](richards-slots-profile/profile-metadata.json) records all binary/source hashes, runtime flags, commands and validation. Fresh builds and runs were serial; no benchmark overlapped another benchmark or a build. The isolated diagnostic build is optimized with symbols, not a production timing binary.

```sh
nix develop --command sh -c 'make -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
PROFILE_ITERATIONS=160 PROFILE_SECONDS=15 python3 perf/results/richards-slots-profile/capture.py release build/release-sljit/bin/wisp
PROFILE_ITERATIONS=160 PROFILE_SECONDS=15 python3 perf/results/richards-slots-profile/capture.py symbols build/profile-sljit/bin/wisp
python3 perf/results/richards-slots-profile/instrument.py
nix develop --command sh -c 'make -C perf/.build/richards-slots-profile/runtime -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
PROFILE_ITERATIONS=10 PROFILE_SECONDS=0 python3 perf/results/richards-slots-profile/capture.py counts-guards perf/.build/richards-slots-profile/runtime/build/profile-sljit/bin/wisp
python3 perf/results/richards-slots-profile/analyze_guards.py
python3 perf/run.py run --bench richards --lang plan --variant jit,interpreter --size small --repeats 3 --warmup 3 --iterations 5 --plan-bin build/release-sljit/bin/wisp --plan-build-mode release-sljit-MESA0 --output perf/results/richards-slots-profile/comparison.json
```

Sampling requires host process-inspection permission. Raw results/scripts are retained in the ignored results directory; this README is the persistent summary.

## Native primitive indirection chasing: Richards before/after — 2026-11-28

Implemented bounded indirection chasing for native primitive operands and eager results in `pkg/plan/src/jit.c`. This extends the earlier `FORCE` optimization to numeric inputs, field projections, predicates and lazy selectors, including conditional `Nor` and the existing scalar `Force`/`DeepSeq` fast paths.

Each chase follows at most eight links. Eager paths charge one evaluation step per link; speculative `MK_THK` paths preserve the evaluator's fuel-free resolution behavior and do not force their selected result. Proven-ready operands retain their existing checks. A thunk/blackhole/wormhole, long/cyclic chain, representation/arithmetic failure or impending checkpoint falls back to the original opcode with the original stack operands and fuel. The emitter uses the flushed top-cache register to save fuel until commit, requiring no extra machine registers or stack frame. Compact direct-nat arithmetic remains on its existing fast path; pointer operands join the general primitive path. Chasing does not allocate, collect, mutate indirections or write resolved operands back to the VM stack.

### Measured effect

The previous release binary was copied before editing and hash-verified against the preceding profile. Both implementations use the unchanged P6 local-slot compiler, identical benchmark/driver source, release/LTO + SLJIT + `MESA=0`, and `PL_JIT=1`, `PL_CODECACHE=0`. Six adjacent pairs used balanced AB/BA order shuffled with seed 20261128. Every trial used a fresh process/store, three warmups and ten measured standard simulations. Benchmarks ran serially after builds/tests completed, without profiling or counters.

**All 50 benchmark/adapter functions were frozen before warmup in all twelve trials. All 156 checksums matched `1,23246,9297`.**

| Implementation | Median of process medians | MAD |
|---|---:|---:|
| Before: local slots + native FORCE chasing | 181.899 ms | 7.175 ms |
| After: primitive operand/result chasing | 165.396 ms | 8.502 ms |

This is **9.07% less median warm time**, or **1.100× throughput**. The median paired time reduction is **9.55%**. Five of six pairs improved; one regressed 2.36%. Process timings varied substantially, so the paired results and dispersion are retained rather than treating the first pilot pair as definitive.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 186.919 | 171.159 | 8.43% |
| 2 | after → before | 227.955 | 194.784 | 14.55% |
| 3 | after → before | 206.493 | 211.369 | -2.36% |
| 4 | before → after | 174.280 | 159.633 | 8.40% |
| 5 | before → after | 175.168 | 156.472 | 10.67% |
| 6 | after → before | 176.878 | 157.316 | 11.06% |

The median cold first kernel invocation, including compilation, was 3.489 s before and 3.049 s after; these are separate from the warm comparison.

[Raw paired results](richards-primitive-indirections/paired.json), [summary](richards-primitive-indirections/summary.json), [comparison script](richards-primitive-indirections/compare.py), [incremental runtime/test patch](richards-primitive-indirections/runtime.patch).

### Validation and provenance

- Full release unit/property command passed: **456 tests passed, 0 failed, 1 skipped**, plus **five property checks × 250 trials**. The existing skipped CLI test requires an unavailable Reaver oracle binary.
- Evaluator: **106 tests passed**. Native coverage now explicitly requires the supported primitive set to execute through one- and eight-link chains, including zero/nonzero selector branches and speculative forms.
- New direct native tests sweep fuel, chain lengths 0–9, ordinary/tail calls, both operands and projection results, boxed results, unevaluated/throwing targets and cycles. They assert exact exit PCs, unchanged stack/fuel on failure, exact fuel charges on success and no allocation.
- Expanded interpreter/native differential checks cover normal, tail and speculative forms with chain depths 0, 1, 8 and 9. Every suspension collects the moving heap; return/exception values, yield counts, resume kinds and frame checkpoints must match.
- C formatting and `git diff --check` passed. Production compiler source and benchmark algorithms/freezing order were unchanged. The prior native `FORCE` implementation and local-slot compiler changes remain intact.

Executable SHA-256:

- before: `7bc30036b9d6cfe96802ed69ba7514072b60df2966cc025dc778064b9e9136e7`
- after: `f5938efeba1f67b1ea3ec3bca85de89a7ef05acd3b5b0bd048b8f223bce441bc`

Compiler SHA-256: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`.

```sh
# Historical control was copied before editing jit.c.
cp build/release-sljit/bin/wisp perf/.build/richards-primitive-indirections/wisp-before
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-unit test-property'
python3 perf/results/richards-primitive-indirections/compare.py
build/release-sljit/tests/unit/test_plan_eval
```

## Native single-row construction and returns: Richards before/after — 2026-11-28

Implemented native `MK_APP` for individual data rows with 1–32 fields and a direct-nat head, including dynamic heads. The emitter checks stack operands, head representation and available heap space before any heap stores, then writes the header and lazy fields and commits the bump allocation. No batch is required; existing multi-allocation batches remain unchanged. Other heads, larger rows and insufficient space resume the original C instruction. GC-stress and cache-statistics builds retain C allocation so their instrumentation is preserved.

Ordinary `RET` and `RET_READY` can now finish a native region through the existing return trampoline. Unknown results use the existing bounded eight-link indirection chase; ready results return directly. Native code preserves the evaluator's fuel charges and falls back before a suspension, pending thunk or long/cyclic chain. The VM still removes the execution frame and resumes its caller; this does not add native calls between laws.

### Measured effect

The control is the release binary preserved before these edits, already containing local-slot lowering and native primitive operand/result chasing. Both versions use the same unchanged compiler and benchmark source, release/LTO + SLJIT + `MESA=0`, `PL_JIT=1` and `PL_CODECACHE=0`. Six adjacent pairs used balanced AB/BA order shuffled with seed 20261128. Each trial had a fresh process/store, three warmups and ten measured simulations. Builds and tests completed before the serial benchmark runs; profiling and counters were disabled.

**All 50 benchmark/adapter functions were frozen before warmup in all twelve trials. All 156 checksums matched `1,23246,9297`.**

| Implementation | Median of process medians | MAD |
|---|---:|---:|
| Before: native primitive indirection chasing | 159.767 ms | 1.560 ms |
| After: native single rows and returns | 153.367 ms | 2.464 ms |

This is **4.01% less median warm time**, or **1.042× throughput**. The median paired time reduction is **3.32%**. All six pairs improved, with reductions ranging from 0.90% to 5.16%. These measurements isolate the combined row/return change, not the contribution of either part separately. The control was rerun for this comparison; the previous section's timings came from a different set of host measurements.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 161.930 | 157.008 | 3.04% |
| 2 | after → before | 160.135 | 151.880 | 5.16% |
| 3 | after → before | 159.399 | 154.548 | 3.04% |
| 4 | before → after | 160.987 | 159.544 | 0.90% |
| 5 | before → after | 157.737 | 149.925 | 4.95% |
| 6 | after → before | 157.867 | 152.186 | 3.60% |

The median cold first kernel invocation, including compilation, was 2.886 s before and 2.847 s after, separate from the warm comparison.

[Raw paired results](richards-rows-returns/paired.json), [summary](richards-rows-returns/summary.json), [comparison script](richards-rows-returns/compare.py), [incremental runtime/test patch](richards-rows-returns/runtime.patch), [validation](richards-rows-returns/validation.json).

### Validation and provenance

- Full release unit/property checks: **459 tests passed, 0 failed, 1 skipped**, plus **five property checks × 250 trials**. The existing skipped CLI test requires an unavailable Reaver oracle binary.
- Evaluator: **108 tests passed**. Native/interpreted differential checks compare results, exceptions, yield counts and frame checkpoints under both stack and heap environments, collecting the moving heap at every suspension. Row tests also force nursery exhaustion and verify that throwing fields remain lazy and shared.
- Allocation suite: **6 tests passed**, including direct native checks for 1, 2, 11, 32 and 33 fields, exact-fit allocations, insufficient space, unsupported heads and stack underflow. Failed construction guards must leave allocation, operands and fuel untouched. With `PL_BATCH=0`, **2 tests passed, 4 batch-specific tests skipped**, confirming the new row path works independently of batching.
- Direct native return checks cover fuel boundaries, indirection depths 0–9, boxed values, lazy rows, pending/throwing thunks and cycles. Existing primitive and batch tests now account for completed native returns.
- C formatting and `git diff --check` passed. Compiler source, benchmark algorithms and freezing order were unchanged.

Executable SHA-256:

- before: `f5938efeba1f67b1ea3ec3bca85de89a7ef05acd3b5b0bd048b8f223bce441bc`
- after: `517f8faafce8a9117b1092436dcdce0564e85d28bda819a4ef8193273d2157ed`

Compiler SHA-256: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`.

```sh
# Historical control was copied before editing the runtime.
cp build/release-sljit/bin/wisp perf/.build/richards-rows-returns/wisp-before
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-unit test-property'
PL_BATCH=0 build/release-sljit/tests/unit/test_plan_batch
python3 perf/results/richards-rows-returns/compare.py
```

## Richards profile after native primitive chasing, rows and returns — 2026-11-28

**The main remaining costs are bytecode-thunk handling and law-call/native-region transitions.** Task-list lookup and update are the largest named native hotspots. The previous optimizations substantially reduced exits, and single-row construction no longer exits in the measured workload.

All **50 benchmark/adapter functions were frozen before warmup** in all four runs. All **352 checksums** passed: two sampling runs of 3 warmups + 160 simulations, and two diagnostic runs of 3 warmups + 10 simulations. Production runtime and compiler source were unchanged. Counter instrumentation and JIT address mapping were built in separate copies under `perf/.build/richards-rows-profile/`.

### Sampled time

Samples began after three warmups and covered 15 seconds at a 1 ms interval on the main evaluator thread. Both samples ended while the workload was still running. The release executable is exactly the one measured in the preceding row/return comparison. The symbolized build is optimized without LTO and prints generated-code address ranges at compilation, with no per-instruction or per-call counters.

| Category | Release: 11,989 samples | Symbolized/mapped: 11,852 samples |
|---|---:|---:|
| Generated native code | **48.68%** | **45.11%** |
| Evaluator `pl_run` self | **44.63%** | **40.92%** |
| Separate JIT entry/exit wrapper | Inlined into evaluator | **7.60%** |
| Other runtime/library work | 5.12% | 4.94% |
| GC/reserve, including `madvise` | **1.57%** | **1.43%** |

The release sample includes 2.69% in `memmove` and its stub. Allocation instructions inside native/evaluator code are not included in the GC category. Sampled/profile-build durations are not used as clean speedup measurements; the preceding paired benchmark remains the timing comparison for the implementation change.

Within the symbolized evaluator, bytecode-thunk entry accounts for approximately **5.65% of all samples**, thunk construction **3.84%**, thunk updates **1.90%**, law entry (`judge`) **4.08%**, tail application **2.75%**, and general return handling **3.22%**. These approximate source-region attributions are subsets of the evaluator row, not additional percentages. Optimized line tables leave 4.84% of all samples unattributed within the evaluator.

[Release sample](richards-rows-profile/release.sample.txt), [release summary](richards-rows-profile/release.sample.summary.json), [symbolized sample](richards-rows-profile/symbols.sample.txt), [symbolized summary](richards-rows-profile/symbols.sample.summary.json), [evaluator regions](richards-rows-profile/eval-regions.json).

### Which native functions are hot

The mapping diagnostic attributes all **5,346 anonymous native leaf samples** to generated-code ranges, with no unknown or overlapping ranges. These are **native self samples**: they exclude time spent in the C evaluator, callees and GC on behalf of each function.

| Function | Share of all symbolized samples | Share of native samples |
|---|---:|---:|
| `k_task_put` | 5.63% | 12.48% |
| `k_task_at` | 5.47% | 12.12% |
| `k_schedule` | 3.45% | 7.65% |
| `k_queue_packet` | 3.11% | 6.90% |
| `mk_Task` | 3.04% | 6.73% |
| `k_idle_task` | 3.00% | 6.66% |
| `k_handler_task` | 2.90% | 6.43% |
| `mk_Tasks` | 2.54% | 5.63% |
| `mk_Scheduler` | 2.19% | 4.84% |

Task-list lookup/update together consume **24.60% of native samples**, or **11.10% of the whole symbolized sample** before their evaluator/callee overhead. Their recursive calls and the strict task-list constructor are concrete places to investigate PLAN execution overhead without changing the benchmark algorithm.

[Native function attribution](richards-rows-profile/native-laws.json), [address-map diagnostic patch](richards-rows-profile/native-map.patch).

### What changed since the preceding profile

The preceding profile was taken before **both** native primitive operand/result chasing and native single-row construction/returns. These counters compare that combined change; they do not isolate the two implementations.

| Counter per simulation | Previous profile | Current |
|---|---:|---:|
| Native-region entries | 11,179,344.1 | 8,030,243.7 |
| Native exits to evaluator, excluding completed native returns | 10,823,939.0 | 6,639,341.5 |
| Completed native returns | 355,405.1 | 1,390,902.2 |
| Compiled-law entries through `judge` | 3,457,155.7 | 3,457,155.7 |
| Single-row `MK_APP` exits | 994,726.0 | **0** |
| `RET` + `RET_READY` fallback exits | 1,031,462.1 | **5,248.4** |

Native-region entries fell **28.17%** and fallback exits fell **38.66%**. The current run has no law entries lacking bytecode and no legacy local-binding environments. Successful native returns still use the VM return trampoline, which explains why general return dispatch remains visible in the sample even though return-opcode fallbacks nearly disappear.

### Remaining exits

The diagnostic scope is ten simulations after three warmups, ending before result serialization, with small per-sample driver overhead included. Counts are not CPU-time percentages. The initial and refined diagnostic runs produced identical aggregate execution counts.

| Exit group | Per simulation | Share of remaining exits |
|---|---:|---:|
| `MK_THK`: thunk construction / failed speculation | **2,536,053.5** | **38.20%** |
| `FORCE` | **1,699,873.2** | **25.60%** |
| Unsupported general tail-law application | **1,649,638.0** | **24.85%** |
| Unsupported direct law call (`CALL_FAST`) | **313,291.3** | **4.72%** |
| Other primitive/control/fuel exits | 440,485.5 | 6.63% |

Of `FORCE` exits, **1,698,364 per simulation (99.91%) encounter bytecode `THKE` thunks**. The remaining roughly 1,509 encounter resolved indirections or non-deferred values. No legacy thunk is involved. The two unsupported law-call groups total **1,962,929.3 exits per simulation**.

The largest individual sites are:

- `k_task_at`: **592,588** recursive tail-call exits.
- `k_task_put`: **479,693** recursive-call thunk constructions and **644,526** tail calls into `mk_Tasks` across its two branches.
- `mk_Tasks`: **479,769** force exits at its second argument. The source constructs a recursive `k_task_put` thunk and immediately passes it to this strict constructor; this is a concrete demand-propagation opportunity.
- `k_put_task`: **164,833** direct law calls and **164,833** tail calls.

Among `MK_THK` exits, 1,215,848.9 are unsupported general-call constructions; another 204,648.9 are unsupported primitive constructions, including `Mod` (91,517), `Div` (89,871), and `If` (23,250). Supported primitive construction exits are led by `Ix` (808,842), `Add` (154,067), and `Mul` (79,872).

[Counter summary](richards-rows-profile/counts-summary.json), [exit sites](richards-rows-profile/exit-sites.json), [raw refined counters](richards-rows-profile/counts-refined.stderr).

### Remaining primitive guards

The refined observer follows the current eight-link bound and accounts for evaluation fuel while inspecting strict operands and common lazy selectors (`Ix`, `Seq`, `If`, `Ifz`, `Or`, `And`). It does not force, mutate or execute them. Categories describe observed pre-instruction conditions, not machine-code guard IDs.

| Observed condition | Exits per simulation |
|---|---:|
| Strict operand still needs evaluation | **1,097,765.7** |
| Selected result still needs evaluation | **431,173.1** |
| Other representation/control guard | 17,794.4 |
| Fuel threshold, including chased links | 4,059.0 |
| Observed chain longer than eight links | **0** |

Thus **98.59% of supported primitive exits encounter actual pending evaluation**. Lazy selected-result cases are led by `Seq` (285,192), `If` (116,232), `Or` (14,997.4), and `And` (14,751.7). Most remaining other cases are speculative `Nil` on a representation outside its current fast path (17,790). Extending the chase bound has no support from these observations.

[Primitive conditions](richards-rows-profile/primitive-guards.json), [refined instrumentation patch](richards-rows-profile/refined-instrumentation.patch). The initial observer is retained for reproducibility but its old indirection-first categories are superseded by this refined classification.

### Next PLAN experiments

1. **Native single-THKE allocation, including the allocation fallback after failed primitive speculation.** This targets the largest exit group while preserving lazy operands and current demand order. Existing multi-object batching does not cover these individual constructions.
1. **Native exact-arity law calls and tail calls.** About 1.96M unsupported call exits remain per simulation; task-list traversal supplies particularly hot sites. The 7.60% standalone JIT wrapper sample also supports reducing transitions, although exit counts cannot predict the eventual speedup.
1. **Improve callee demand analysis and propagation at call sites.** The recursive `k_task_put` → strict `mk_Tasks` pattern points to eliminating thunks and subsequent forcing. `mk_Tasks` currently exposes a strict-entry mask of `0x1`, even though its source forces both arguments; this needs investigation beyond simply consuming the existing signature. Any change must preserve evaluation order, exceptions and fuel checkpoints.

No new production optimization was implemented during this profiling task.

### Provenance and reproduction

Production executable SHA-256: `517f8faafce8a9117b1092436dcdce0564e85d28bda819a4ef8193273d2157ed`. Compiler SHA-256: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`. Source hashes were checked before and after profiling; production sources were unchanged. All runs used `PL_JIT=1`, `PL_CODECACHE=0`, fresh stores, and identical frozen driver source. Sampling, builds and workloads ran serially.

[Metadata](richards-rows-profile/profile-metadata.json), [source snapshot](richards-rows-profile/source-snapshot.json), [capture script](richards-rows-profile/capture.py).

```sh
# Capture labels require fresh stores; choose new labels when rerunning.
PROFILE_ITERATIONS=160 PROFILE_SECONDS=15 python3 perf/results/richards-rows-profile/capture.py release build/release-sljit/bin/wisp
python3 perf/results/richards-rows-profile/map_native.py
nix develop --command sh -c 'make -C perf/.build/richards-rows-profile/mapped-runtime -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
PROFILE_ITERATIONS=160 PROFILE_SECONDS=15 python3 perf/results/richards-rows-profile/capture.py symbols perf/.build/richards-rows-profile/mapped-runtime/build/profile-sljit/bin/wisp
python3 perf/results/richards-rows-profile/instrument.py
python3 perf/results/richards-rows-profile/refine_guards.py
nix develop --command sh -c 'make -C perf/.build/richards-rows-profile/runtime -j6 BUILD_TYPE=profile MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/profile-sljit/bin/wisp'
PROFILE_ITERATIONS=10 PROFILE_SECONDS=0 python3 perf/results/richards-rows-profile/capture.py counts-refined perf/.build/richards-rows-profile/runtime/build/profile-sljit/bin/wisp
```

## Native single-thunk allocation: Richards before/after — 2026-11-28

Implemented native allocation of individual bytecode `THKE` objects in `pkg/plan/src/jit.c`. The emitter supports general fast/slow calls, dynamic primitive applications, and known primitive applications with 1–32 captured stack operands, preserving the known-op index, `NOUPD` flag and lazy argument sharing. Heap exhaustion and larger objects retain the C reserve/GC path. GC-stress and cache-statistics builds retain instrumented C allocation.

Failed native primitive speculation now branches to one shared allocation handler per instruction, outside the successful fast path. That handler proves that the C evaluator would also allocate: numeric inputs must include a non-direct-nat after bounded resolution; field-read speculation must encounter a strict operand still requiring evaluation. It preserves the C field-read path's resolved strict-operand prefix and captures the original remaining operands. Successful speculation still works with no heap headroom. Long/cyclic chains and direct-nat failures such as overflow retain the original C decision path. All allocation checks precede heap stores; allocation neither forces arguments nor charges evaluation fuel. The handler materializes its result before rejoining bytecode with either top-cache convention.

### Measured effect

The control was copied before editing and hash-verified against the preceding row/return benchmark and profile. Both implementations use the unchanged compiler and benchmark source, release/LTO + SLJIT + `MESA=0`, `PL_JIT=1` and `PL_CODECACHE=0`. Six adjacent pairs used balanced AB/BA order shuffled with seed 20261128. Each trial had a fresh process/store, three warmups and ten measured standard simulations. Benchmarks ran serially after builds/tests completed, without counters or profiling.

**All 50 benchmark/adapter functions were frozen before warmup in all twelve trials. All 156 checksums matched `1,23246,9297`.**

| Implementation | Median of process medians | MAD |
|---|---:|---:|
| Before: native primitive chasing, rows and returns | 161.263 ms | 4.477 ms |
| After: native single-thunk allocation | 155.224 ms | 6.933 ms |

This is **3.74% less median warm time**, or **1.039× throughput**. The median paired reduction is **5.49%**. **Five of six pairs improved**, but process timings varied substantially: one pair regressed 23.74% and another improved 14.43%. This is a modest observed gain with considerable dispersion; all pairs are retained below. The control was rerun for this comparison, so its timings should not be substituted with the preceding experiment's measurements.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 185.827 | 183.554 | 1.22% |
| 2 | after → before | 157.394 | 194.757 | -23.74% |
| 3 | after → before | 185.803 | 158.999 | 14.43% |
| 4 | before → after | 156.178 | 148.905 | 4.66% |
| 5 | before → after | 160.847 | 147.679 | 8.19% |
| 6 | after → before | 161.679 | 151.450 | 6.33% |

The median cold first kernel invocation, including compilation, was 3.133 s before and 2.998 s after, separate from the warm comparison.

[Raw paired results](richards-single-thunks/paired.json), [summary](richards-single-thunks/summary.json), [comparison script](richards-single-thunks/compare.py), [incremental runtime/test patch](richards-single-thunks/runtime.patch), [validation](richards-single-thunks/validation.json).

### Validation and provenance

- Full release unit/property checks: **462 tests passed, 0 failed, 1 skipped**, plus **five property checks × 250 trials**. The existing skipped CLI test requires an unavailable Reaver oracle binary.
- Evaluator: **111 tests passed**, also **111 passed with `PL_BATCH=0`**, confirming single-thunk allocation works independently of construction batching.
- Direct native tests require actual allocation for general and known calls, numeric/field-read speculation misses, both `NOUPD` settings, and 1, 2, 3, 11 and 32 operands. They verify the 33-operand fallback, exact-fit heaps, insufficient space, stack underflow, object headers, opcode indices, unchanged fuel, and shared throwing arguments that remain unevaluated.
- Speculation tests cover indirection depths 0–9, cycles, boxed values, ready inputs and pending/throwing inputs. They verify partial-prefix capture, untouched operands on heap-guard failure, successful speculation with zero headroom, and rejoining a branch target with its top cache cleared.
- Native/interpreted differential checks cover fast/slow calls, dynamic/known primitives, lazy selectors, arithmetic overflow, exceptions, both stack and heap environments, normal/`NOUPD` thunks, exhausted nurseries and collections at every suspension. Return/exception values, yield counts, resume kinds and frame checkpoints match.
- C formatting and `git diff --check` passed. Compiler source, benchmark algorithms and freezing order were unchanged.

Executable SHA-256:

- before: `517f8faafce8a9117b1092436dcdce0564e85d28bda819a4ef8193273d2157ed`
- after: `eb821f83f91e5576465827fcf677ee713f66e7ef2eca71ba9f64637ac3729b2b`

Compiler SHA-256: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`.

```sh
# Historical control was copied before editing the runtime.
cp build/release-sljit/bin/wisp perf/.build/richards-single-thunks/wisp-before
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-unit test-property'
PL_BATCH=0 build/release-sljit/tests/unit/test_plan_eval
python3 perf/results/richards-single-thunks/compare.py
```

## Native exact-arity law calls and tail calls: Richards before/after — 2026-11-28

Generated code now transfers directly between hot native law bodies for `CALL_FAST` and fast-law `TAILCALL` with 1–32 arguments. A small non-allocating C entry helper validates the published pin/code/native entry and prepares the VM frame; generated code then jumps into the callee's native entry stub without returning to evaluator dispatch or `judge`. Non-tail calls save their continuation on the VM frame stack; tail calls relocate arguments and reuse the current frame. All regions share one native calling convention, so recursive transfers do not accumulate native stack frames. Ordinary returns still use the existing VM trampoline.

The helper preserves strict-entry selection and partial strict-argument normalization, charges the original call fuel, and commits only after all guards pass. It uses the existing pin accessors for proxy pins and native-store code slots, plus acquire publication of compiled entries. Cold/uncompiled or bare laws, mismatched arity, recursive heap environments, long/cyclic strict indirections, full frame stacks, low fuel and active entry hooks retain the evaluator path. Profiling, GC-stress and cache-statistics builds retain instrumented entry. The evaluator reloads the current frame and dispatch stream after native execution, since an exit PC or return sentinel can now belong to a different law.

### Measured effect

The control executable was preserved before editing and hash-verified against the preceding single-thunk result. Both implementations use the same compiler and benchmark source, release/LTO + SLJIT + `MESA=0`, `PL_JIT=1` and `PL_CODECACHE=0`. Six adjacent pairs used balanced AB/BA order shuffled with seed 20261128. Every trial used a fresh process/store, three warmups and ten measured standard simulations. Benchmark processes ran serially after builds and tests finished, without counters or profiling.

**All 50 benchmark/adapter functions were frozen before warmup in all twelve trials. All 156 checksums matched `1,23246,9297`.**

| Implementation | Median of process medians | MAD |
|---|---:|---:|
| Before: native single-thunk allocation | 154.642 ms | 4.041 ms |
| After: native exact-arity law transfers | 151.219 ms | 6.781 ms |

This is **2.21% less median warm time**, or **1.023× throughput**. The median paired reduction is **2.32%**. **Five of six pairs improved**, but the aggregate difference is smaller than the process dispersion. The first control was unusually slow (220.947 ms), and one pair regressed 7.85%; all measurements are retained. This is a small observed gain, not evidence of a large or precisely established speedup. The control was rerun for this comparison rather than reusing earlier timings.

| Pair | Order | Before ms | After ms | Time reduction |
|---|---|---:|---:|---:|
| 1 | before → after | 220.947 | 152.912 | 30.79% |
| 2 | after → before | 146.850 | 143.862 | 2.03% |
| 3 | after → before | 155.756 | 143.026 | 8.17% |
| 4 | before → after | 153.528 | 149.526 | 2.61% |
| 5 | before → after | 151.896 | 163.826 | -7.85% |
| 6 | after → before | 159.977 | 157.424 | 1.60% |

Median cold first invocation, including compilation: 3.008 s before and 3.045 s after, separate from the warm comparison.

[Raw paired results](richards-law-calls/paired.json), [summary](richards-law-calls/summary.json), [comparison script](richards-law-calls/compare.py), [incremental runtime/test patch](richards-law-calls/runtime.patch), [validation](richards-law-calls/validation.json).

### Validation and provenance

- Full release unit/property checks: **466 passed, 0 failed, 1 skipped**, plus **five property checks × 250 trials**. The existing skipped CLI test requires an unavailable Reaver oracle binary.
- Evaluator: **115 tests passed**, also **115 with `PL_BATCH=0`**.
- Direct native tests verify actual cross-law entry and tail-frame reuse, canonical/proxy pins, checked/strict entry, stack/heap caller frames, resolved indirection chains and unchanged allocation/fuel on failed guards. Bare laws, unsaved pins, non-law heads, arity mismatch, heap-environment callees, full stacks, pending/uncompiled code, hooks, low fuel, long chains and cycles fall back without modifying the caller or argument prefix.
- Interpreter/native differential runs compare results, exceptions, yields, hook invocation counts and frame checkpoints across strict/lazy callees, tail/non-tail calls, heap/stack environments, pending and throwing arguments, boxed values, exhausted nurseries and collection at every suspension.
- A 20,000-call tail-recursion test completes in one native invocation with one VM frame, even at frame capacity. Non-tail recursion exceeds the initial frame capacity and verifies stack growth, continuation correctness and checkpoint equivalence under multiple fuel budgets.
- Formatting and `git diff --check` passed. Compiler source, benchmark algorithms and freezing order were unchanged.

Executable SHA-256:

- before: `eb821f83f91e5576465827fcf677ee713f66e7ef2eca71ba9f64637ac3729b2b`
- after: `411d12903b6fc4e5fdfe6195d0b46790d9a027324c0bef3fa93b95031c576428`

Compiler (`reaver/src/reaver/plangrm.rvr`) SHA-256: `d3d59f846db443dc0d0462bb90d2d507002a63770100f7a5c9e63dddbd4f7667`.

```sh
# Historical control was copied before editing the runtime.
cp build/release-sljit/bin/wisp perf/.build/richards-law-calls/wisp-before
nix develop --command sh -c 'make -j6 BUILD_TYPE=release MESA=0 SLJIT_DIR="$SLJIT_DEFAULT_DIR" test-unit test-property'
PL_BATCH=0 build/release-sljit/tests/unit/test_plan_eval
python3 perf/results/richards-law-calls/compare.py
```

## Full workload rerun after native law calls — 2026-11-28

Reran **all seven workloads across all seven languages at small size**, matching the original baseline as requested: three fresh processes per cell, three warmups and five measured iterations, serial and uninstrumented. The pinned toolchains, build flags, inputs, checksums, trial order and protocol match. All PLAN functions remain frozen before setup/warmup. This measures cumulative runtime/compiler improvements since the original quick run, including native indirection chasing, local stack bindings, primitive chasing, rows/returns, single-thunk allocation and exact-arity law transfers.

**147/147 trials passed; all 1,176 checksums matched.** The 20 harness tests and generated-source consistency check also passed.

| Workload | Original PLAN ms | Current PLAN ms | Speedup | Time reduction |
|---|---:|---:|---:|---:|
| ackermann | 0.987 | 1.021 | 0.97× | -3.4% |
| mandelbrot | 202.791 | 169.660 | 1.20× | 16.3% |
| binary-trees | 34.849 | 9.401 | 3.71× | 73.0% |
| avl | 50.019 | 32.036 | 1.56× | 36.0% |
| pipeline | 3.025 | 2.363 | 1.28× | 21.9% |
| unify | 12.077 | 5.422 | 2.23× | 55.1% |
| richards | 323.670 | 159.543 | 2.03× | 50.7% |

Binary trees, unification and Richards show the largest cumulative gains. Ackermann was 3.4% slower in this run. Mandelbrot retains the signed-arithmetic encoding cost. These are historical comparisons, not paired before/after trials; short timings and three-process estimates should not be treated as precise rankings. The unchanged six language ports were rerun too: their geometric-mean speedups versus their historical measurements range from about 1.00× to 1.07×, providing context for run-to-run variation rather than a correction to PLAN results.

Emitted benchmark source is unchanged except for an added formatter comment/blank line in each C file. The manifest file hash differs from the original record; comparison checks instead verify recorded workload parameters, expected results, fixture hashes, toolchains/build flags and protocol individually. Full hashes, freeze counts and the exact C-only differences are retained in the validation data.

[Full comparison, current cross-language timings and ratios](full-suite-after-law-calls/REPORT.md), [current raw results](full-suite-after-law-calls/quick.json), [original raw baseline](quick.json), [machine-readable comparison and validation](full-suite-after-law-calls/comparison.json), [reproducible comparison script](full-suite-after-law-calls/compare.py).

Current executable SHA-256: `411d12903b6fc4e5fdfe6195d0b46790d9a027324c0bef3fa93b95031c576428`.

```sh
nix develop path:./perf --command python3 perf/run.py run --quick --plan-bin build/release-sljit/bin/wisp --plan-build-mode release-sljit-MESA0 --output perf/results/full-suite-after-law-calls/quick.json
python3 perf/results/full-suite-after-law-calls/compare.py
```

## Ackermann slowdown follow-up — 2026-11-28

A longer, balanced comparison of the original runtime/compiler, immediately before native law calls, and current runtime gives **0.95275 / 0.94150 / 0.95975 ms**. The current/original difference is +0.73% by aggregate medians and −0.32% by median within-block ratio, so the quick suite's +3.4% historical result is not a stable regression estimate. The latest law-call change has a small observed cost: +1.94% aggregate, +2.54% median within-block, with five of six blocks slower and one retained noisy control. All 30 functions were frozen; all 2,160 clean checksums passed.

Bytecode inspection shows the inner `If` still contains recursive application thunks, so this kernel gets little benefit from the new direct law-call path. A separate warmed profile puts about 49% of main-thread samples in the evaluator, with no sampled native entry-helper frames. The new frame/dispatch reload on every native exit is a plausible cost, alongside code-layout effects; no individual instruction was isolated causally.

[Full investigation and evidence](ackermann-regression-check/REPORT.md).

## Ackermann inner-conditional lowering — 2026-11-28

P6 now revisits conditionals exposed by final tail-thunk elimination. The structural closure runs after strictness/alias passes and preserves the unique-key supply. Ackermann now emits **two branches, zero primitive If/Ifz applications and two fast-law tail sites**. Shared computations and unchosen arms retain their laziness.

Six balanced paired runs with the same runtime binary and unchanged benchmark source gave **0.93550 → 0.76225 ms**, **18.52% less warm time / 1.227× throughput**. All six pairs improved; median paired reduction is 18.20%. All 30 functions were frozen before warmup and all 1,440 checksums matched. Each fresh process used 20 warmups and 100 measured iterations.

Compiler regressions pass with JIT on/off, including nested If/Ifz, laziness, exception order and shared effects. All seven frozen PLAN correctness workloads and the 20 harness tests pass, with no optimizing-compiler errors after installation.

[Full report and provenance](ackermann-inner-branches/REPORT.md), [raw results](ackermann-inner-branches/paired.json), [incremental patch](ackermann-inner-branches/compiler.patch).
