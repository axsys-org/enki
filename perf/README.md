# PLAN performance suite

This is an opt-in, algorithm-matched suite for PLAN, C, OCaml, GHC Haskell,
Chez Scheme, Node/V8 and CPython. It implements Ackermann, integer Mandelbrot,
binary trees, persistent AVL maps, a higher-order list pipeline, first-order
unification and the Richards scheduler. No root build, shell or test target
includes these dependencies.

From the repository root, build **current** PLAN sources first. For example,
using the existing root development shell (this does not use the perf shell):

```sh
nix develop --command sh -c \
  'make -j4 BUILD_TYPE=release SLJIT_DIR="$SLJIT_DEFAULT_DIR" build/release-sljit/bin/wisp'
export PLAN_BIN="$PWD/build/release-sljit/bin/wisp"
export PLAN_BUILD_MODE=release-sljit
cd perf
nix develop
python3 run.py list
python3 run.py verify
python3 run.py run --quick
python3 run.py run --bench avl --lang plan,ocaml,c --size medium
python3 run.py run --all --output results/run.json
python3 run.py report results/run.json
```

`PLAN_BIN` or `--plan-bin` must identify an explicitly chosen executable. There
is no fallback to `result`, an old build directory, or a downloaded PLAN binary.
The runner rejects binaries older than runtime source files or the Makefile,
checks for the JIT configuration strings when JIT is requested, and records
path, SHA-256, source hash and the supplied `PLAN_BUILD_MODE` / `--plan-build-mode`.
The mtime check is a guard, not a reproducible build attestation: it cannot prove
which flags built an externally supplied binary. In particular, Nix-store
binaries with normalized timestamps need a fresh workspace build for this
adapter. An unspecified build mode is reported as `external/unspecified`.

The perf flake independently pins nixpkgs, initially to the same revision as the
root lock. It uses packaged toolchains, with the usual binary substitutes; it
does not introduce a GHC source build or reference the root flake. PLAN source
changes never require updating the perf lock. Before these new files are tracked
by Git, use `nix develop path:.` inside `perf/`: Nix Git flakes omit untracked
files. The flake declares four 64-bit Linux/Darwin systems; only the
host documented in `results/README.md` has actually been tested.

All build products, isolated runtime stores, copied Reaver sources, generated
fixtures and compiler output go under `.build/`. Trial directories/stores are
removed after each process. Results are ignored, except the recorded run summary
in `results/README.md`. Removing `.build/` is sufficient to force fresh builds.
Build cache keys include emitted source, driver, compiler path/version/flags;
PLAN additionally includes the executable and current Reaver source hashes.

## Workloads and representation

`manifest.json` is the source of truth for sizes, expected checksums, build and
launch argv, supported variants and iteration defaults. The initial requested
sizes are unchanged. Large cases uniformly use one warmup and one measured
iteration per trial; small and medium use three warmups and five measurements.
The three/five **process trials** selected by `--quick`/`--all` are separate from
these in-process counts.

The editable kernels are in `adapters/codegen/kernels.py`. This is a small,
statically typed, functional source language expressed as a subset of Python's
AST, **not an interpreter used in measurements**. `generate.py` emits all 49
inspectable native source files into `workloads/<workload>/<language>/`:

```sh
python3 adapters/codegen/generate.py
python3 adapters/codegen/generate.py --check
python3 -m unittest discover -s tests -v
# Optional C ownership/undefined-behavior diagnostic; never used as performance data:
python3 tests/check_c_sanitizers.py
```

To extend the suite, add typed kernels and independent reference cases, add the
workload sizes/entry/checksums to the manifest, and add any necessary prepared-input
handling to the driver. Regenerate, inspect the emitted code and verify all seven
languages. The emitter supports typed records, scalar expressions, assignments,
conditionals and function calls; it does not accept arbitrary Python programs.

Each port uses ordinary functions and records in its target language. Scalar
integers are native 64-bit values in C/Haskell, 63-bit OCaml integers, exact
Scheme/Python/PLAN integers, or exact-in-range JavaScript numbers. All arithmetic
and digests stay within JavaScript's exact range. There are no accelerators,
closed-form kernels, fused hand-written pipeline loops, shared binary subtrees,
or parallel kernels. The independent reference calculations can use closed
forms or a dictionary because their work is outside all measurements.

Material representation choices and deliberate deviations from conventional
handwritten language benchmarks:

- C uses immutable typed structs with intrusive reference counts. Constructor
  fields retain children; generated functions release owned temporaries and
  arguments on every return/tail iteration. An iterative destruction queue
  reclaims unreachable nodes, including old AVL paths, during the kernel.
  Every child exits with a zero-live-node check after input/output cleanup.
  Scalar-only functions have no allocator bookkeeping. Empty compiler barriers
  make inputs opaque at each timed invocation and consume the result before the
  stop clock, preventing whole-kernel hoisting across samples while leaving
  optimization inside the kernel enabled. This is a general RC allocator, not a
  special binary-tree arena.
- OCaml uses native variants; Scheme uses vectors; JS uses class instances;
  Python uses frozen slot dataclasses; PLAN uses strict rows/apps. Python sets
  its recursion limit to 20,000; genuine stack/resource failures are recorded.
- Haskell uses strict algebraic records and sequenced `IO` functions with
  `evaluate` for constructors and results. This prevents pure repeated
  applications from sharing a precomputed tree/result across samples. This is
  a strict Haskell port, not a lazy Haskell leaderboard implementation. Normal
  `-O2` optimizations remain enabled; no `-fno-cse`/`-fno-full-laziness` flags.
- Tail-recursive iteration is emitted as `while` loops in C, Python and JS;
  the other languages retain tail calls. **Ackermann is never transformed into
  a loop**, and retains its exact recursive definition. Compiler TCO is allowed.
- Mandelbrot uses native signed arithmetic in the six baselines, with explicit
  floor division in C/OCaml/JS. PLAN uses zig-zag natural encoding (even means
  nonnegative, odd means negative). That representation cost is included.
- Binary trees construct every leaf (payload 1) and internal node independently.
  Each node also carries its runtime binary path (`root=1`, `left=2*p`,
  `right=2*p+1`). The field leaves checksums unchanged and prevents constant
  leaves being lifted into shared values. This extra field/arithmetic is common
  to every port. GHC optimized Core was inspected for actual recursive
  construction, traversal and nonconstant leaves. A helper releases the stretch tree before building the retained tree. Timed
  traversal is recursive; results include stretch, retained and each depth's
  checks in that order.
- The pipeline fully materializes linked input outside timing. Reusable
  higher-order map/filter builders accumulate and reverse, and the fold is
  strict. Intermediate allocation/traversal is timed. Static function arguments
  may be inlined by the normal compiler. The linked representation and extra
  reversals are common to these ports.
- AVL performs immutable path copying, successor deletion and deterministic
  rotations. Every 256th root remains live through the final traversals. Output
  is lookup sum, final count, final key/value sum, then up to 16 chronological
  historical sums at indices `floor(i*(root_count-1)/(sample_count-1))`.
- Unification uses a dense **persistent linked substitution table**, indexed by
  variable ID, in place of a mutable array. Lookups/updates are O(id), with at
  most 13 variables plus one unused success sentinel slot in these fixtures.
  This is a documented logical representation choice, not a claim of identical
  layouts or array costs. There is no path compression. Child equations are
  pushed in reverse order so the leftmost is processed first; each case gets
  fresh bindings. Digests include only originally occurring variable IDs.
- Richards uses immutable task/packet records and persistent FIFO queue spines,
  with a six-way dispatcher. It preserves the upstream state machine,
  priorities, input queues, four-word packets, initial idle count 10,000 and
  independent reset per repetition. It is a functional port, not a comparison
  of the upstream object models. State construction is timed.

These choices keep algorithm changes synchronized while allowing native layouts,
GC and optimization. They also limit conclusions: these are these particular
strict ports, not each language's fastest possible idiomatic program. There is
no second representation-matched suite.

## Frozen PLAN execution

The adapter uses the repository's Reaver `.rvr` interface and `.plan` bridge;
it does not invent a Foil CLI. Each trial copies current `reaver/src` into an
isolated source root and starts `wisp` in a new directory/store. Fixtures are
copied inside that root and read with relative paths, as `ReadFile` requires.

Before setup or the first timer, the entrypoint executes, in order:

1. `Save compileP6`, then `Install compileP6`.
1. `Save (Pin [every kernel, constructor, setup and timing/helper function])`.
1. Strict input preparation, then the first sample.

`define` makes pinned functions. `Save` interns their complete reachable
closures and compiles them with the installed compiler. The explicit function
root includes higher-order callback functions and every timed helper; there are
no anonymous/local laws created in the measured kernels. Every build/run checks all definitions against the freeze root and rejects
missing or unpinned local functions. A unit test also verifies the installation/
save barrier order. Failed freezing aborts the process. The main orchestration
function executes outside the measured region.

Default `jit` sets `PL_JIT=1`; `--variant interpreter` sets `PL_JIT=0` with the
same frozen functions and compiler. `--variant jit,interpreter` runs both.
JIT native compilation is demand-driven and remains visible in first/warm
samples. No background compiler upgrade is installed. `PL_CODECACHE=0` and
fresh stores prevent persistent compiler caches from silently changing trials.
Inherited `PL_*` settings are cleared and the actual settings are recorded.

PLAN's existing `Now` uses **CLOCK_REALTIME**, not a monotonic kernel clock.
The adapter records that limitation and rejects backward/zero time samples.
Parent process wall time uses a monotonic clock on every platform. PLAN samples
fully force the result before stopping the timer. Source loading, installing,
freezing, fixture reads, setup and JSON serialization are outside kernel time
and inside process wall time. This means process time can be dominated by boot.

No lazy differential mode is implemented/validated. Native `Ice`/`Save` and
reopen APIs do exist (`Save` is the durable root-publication boundary), but a
durable AVL adapter with retained-root reopening checks is not implemented.
The manifest reports this explicitly; no in-memory result is called durable and
no durable/non-durable ratios are emitted. The runtime itself is unchanged.

## Fixtures, correctness and attribution

`fixtures/reference.py` independently implements the reference PRNG, signed
Mandelbrot, a dictionary-based AVL oracle and an array-based unifier.
`verify` first runs the harness/golden/invariant tests, then builds and runs every
selected small port. A mismatch in **any** warmup or measured iteration rejects
the trial. `run` applies the same result gates, using manifest reference values.
Every raw checksum and sample is retained.

Fixture version 1 is ASCII nonnegative decimal integers, **one per line**, with
a final newline and no header. It is generated deterministically before launch
and hashed with SHA-256. AVL has two xorshift32 words per operation. Unification
has four words per case: template ID `i%6`, constant `r%1024`, symbol `s%128`,
depth `2+t%11`. The six templates are ground equality, repeated-variable clash,
variable chain, nested binding, symbol clash and occurs failure. Prepared cases
are processed in reverse fixture order consistently in all ports. Their success,
failure and modular digest totals are order-independent. Exact digest rules are
in the manifest. Golden tests separately cover `f(X,X)=f(a,b)`, `X=f(X)` and
`f(X,Y)=f(Y,a)`, arity mismatch and ground cases.

Richards is ported from [Are We Fast Yet?](https://github.com/smarr/are-we-fast-yet/tree/f35aed0a61171594804a44efe9d75f1f35360700),
revision `f35aed0a61171594804a44efe9d75f1f35360700`.
The unmodified Python reference, its `benchmark.py`, and upstream license text (`LICENSE.txt`)
are retained in `workloads/richards/upstream/`. The source header attributes the
SOM/Smalltalk lineage (Mario Wolczko) and carries a CC BY-NC-SA 1.0 notice;
upstream's license document links the original terms. The functional Richards
ports are adaptations of that work and retain that attribution/license notice
in `workloads/richards/NOTICE.md`. Do not assume the repository's MIT license
relicenses those files. Tests execute the pinned upstream scheduler and confirm
23,246 queued packets and 9,297 holds before checking our port.

## Measurement and results

Options include comma-separated `--bench`, `--lang`, `--size`, `--variant`,
`--repeats`, `--warmup`, `--iterations`, `--timeout` (120 seconds per process by
default), `--seed`, `--output` and `--counters`. Runs are serial. The recorded
seed shuffles the complete trial order. There is no affinity/governor change,
root requirement, forced collection, artificial disabling of optimizer features,
or fixed-duration warmup.

Each native entrypoint accepts `N iterations warmups fixture-path size-label` and
emits one JSON object. Its `kernel_ns` includes warmups first, followed by measured
iterations. `first_kernel_ns` always names the first invocation;
`warm_kernel_ns` is the measured suffix. With `--warmup 0` (including `verify`),
that suffix includes the cold first invocation: it is **not** evidence of a
warmed runtime. New processes are cold runtime trials, not cold OS page caches.

Parent wall time includes process launch, startup, freezing/setup, all warmups
and measurements, serialization and exit. On Unix, `wait4` supplies the peak RSS
of that specific child; Linux KiB and Darwin bytes are normalized to bytes.
Polling can add up to roughly 5 ms to the parent wall measurement. RSS includes
setup/runtime/compiler heaps and is never presented as allocation bytes.

Version-1 JSON contains environment metadata and flat trial records, including
actual argv, build duration/reuse, executable/fixture/source/lock hashes, compiler
versions, OS/kernel/CPU/memory, revision/dirty status, flags, ordering and raw
samples. Build time is separate from process time. Results are atomically
checkpointed after each trial. Missing compilers, build errors, incorrect results,
timeouts, stack overflows, reported OOM, signal kills and crashes remain distinct
statuses. An unexplained SIGKILL is **not** guessed to be OOM. The command exits
nonzero if any cell fails while preserving other results.

`report` gives per-process medians, their median and MAD, first-kernel and process
wall medians, maximum RSS, correctness coverage and explicit failed cells.
`PLAN / baseline` is PLAN median kernel time divided by baseline median kernel
time (lower is better), matched by workload, size, mode and iteration counts.
No cross-workload geometric/overall headline score is produced. Different kernel
clock implementations are disclosed above. Thermal throttling, CPU frequency,
background activity, GC scheduling and cache state can dominate short samples;
increase iterations/trials and inspect dispersion before drawing conclusions.

`--counters` makes **separate instrumented processes** after clean trials. PLAN's
existing `PL_JIT_STATS=1` exposes compiled/failed objects, native entries, compile
nanoseconds and code bytes for the whole process including setup. On Linux,
`perf stat` is used if installed/permitted for cycles, instructions, branches,
branch misses and cache misses. Permission failures/unsupported events remain
unavailable, never zero. Instrumentation output and scope are retained. Other
allocation/GC/thunk/persistence counters remain null: the adapter does not infer
them or add runtime instrumentation. Darwin supports basic timings/correctness;
Linux hardware counters were not tested on the Darwin validation host.

See `results/README.md` for commands actually executed and their outcomes.
There is no ordinary CI threshold or automatic heavyweight benchmark job.
