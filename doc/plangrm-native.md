# Native PlanGrm

`pl_plangrm_compile_p6` in `plan/plangrm.h` compiles a normal law or pin of a law
through the native P6 optimizer and emits the canonical bytecode row. The
original `pl_plangrm_compile` remains the unoptimized ingest/emitter entry point.
Neither API installs a compiler or changes the store's compiler generation.

## Implementation

`tools/plangrm/generate.py` translates the reachable P6 pipeline from
`reaver/src/reaver/plangrm.rvr` into the checked-in `plangrm_passes.inc`.
It also translates the required persistent tree helpers from `bst.rvr`.
Each source expression/function becomes compiled C; there is no runtime source
parser, bytecode interpreter, or call to the PLAN evaluator. Ordinary builds
need only the checked-in C sources.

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

The current corpus contains **461 laws**. Native output matches both the
unoptimized reference and **P6 exactly**, comparing canonical serialization with
literal dependency hashes. **437 P6 outputs differ from unoptimized output**.
Decoded native code is attached to the frozen function pins, then a 15-result
execution suite checks sharing, forward bindings, lazy branches, cyclic data,
captured closures, Ackermann recursion, nested conditionals, and exception order.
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

## Updating the reference

```sh
python3 tools/plangrm/generate.py
python3 tools/plangrm/generate.py --check
```

Generation rejects unknown dependencies and syntax and checks constructor field
layouts. Changes to reference helper semantics also require reviewing the direct
C implementations. Run the full differential after updating either side.

The next integration step is wiring native P6 into the store's compiler/cache
lifecycle, then measuring compile time and workloads with all functions frozen.
The production installed compiler remains Reaver P6 until that integration.
