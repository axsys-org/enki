# Repository mapping and bring-up gaps

Inspected before implementation, 2026-11-26.

- Enki's `.plan` assembly loads with `wisp SOURCE MODULE ENTRY`; Reaver's
  `.rvr` modules compile to PLAN through `src/plan/reaver.plan`. The adjacent
  `reaver-two` checkout supplies `std`, `reef`, `shrine-brand`, and ILC modules.
  CLIM sources will be Reaver modules executing on Enki, with a reproducible
  test runner using a private snapshot rather than modifying the user's REPL.
- `pkg/nogfx/primops.plan` and op set 83 expose graphics, HarfBuzz shaping,
  outline/coverage encoding and SDL input. Native handles are session-local
  capabilities. PLAN's ordinary deep normalization rejects them, so effect
  results must be destructured without normalizing their handle rows.
- NoGraphicsAPI is a low-level command API, not a vector medium. The pinned
  upstream `demo/text.metal` demonstrates HarfBuzz coverage encoding and its
  exact shader ABI. It does not implement arbitrary affine clips, stroke
  expansion, isolated group opacity, or the CLIM drawing tree. Those require
  a renderer, with actual offscreen composition for opacity.
- Existing PLAN arithmetic is natural-number arithmetic. Geometry will use
  exact signed rationals, validated at construction, converting to finite
  IEEE f32 only at the native boundary. This avoids introducing an unrelated
  host floating-point object model or rounding during layout.
- The pinned font API provides shaping, glyph clusters, metrics, coverage,
  outlines and compatible shader helpers. It explicitly does not provide a
  Unicode bidi/segmentation/line-breaking pipeline. The TextAnalyze adapter now uses ICU for this pipeline; HarfBuzz alone is insufficient.
- `reaver-two/src/foil/stdlib/runtime/repl/foot.foil` provides transient actor
  state, bounded subscriber queues and single-shot replies. Its console uses
  the existing evaluator/authority boundary; CLIM must consume that protocol.
- `runtime/presentation/namespace_console.foil` and `runtime/reads/*.foil`
  provide paged, revision-checked snapshot reads. `runtime/helm` owns namespace
  requests. UI state must remain outside the durable request stream.
- `shrine-brand.rvr` supplies nominal type IDs; exact ID matching plus a
  generic fallback suffices initially. Do not introduce separate type IDs.
- `ilc-retained.rvr`, `ilc-structural.rvr` and `ilc-watch.rvr` provide change
  rules, retained traces and dependency tracking. First establish the full
  display reference; apply ILC only where differential tests prove correctness.
- Enki's actor executor marshals graphics/input to its controller; fonts can
  execute on workers. Namespace effects, UI resources, subscriptions and jobs
  need explicit shutdown ownership. Current native-window presentation is
  macOS only; Linux headless Vulkan is wired, Linux surface glue is missing.
- Test tooling: C unit/property suites under Make/Nix; Reaver `assert` tests
  through a fresh native snapshot. Golden images now cover the M0 playground at scales 1 and 2. UI performance
  is measured in perf/README.md; provisional frame budgets are not met.

## Acceptance ledger

| Stage | Status |
| --- | --- |
| Native primops | Committed 3c96cda; full Nix debug suite and 7 hardware GC-stress tests pass |
| Native drawing adapters | Committed 2d0c3fc; 8 hardware tests, 2878 assertions pass; 150-operation catalog checked |
| M0 geometry/bounds | PLAN assertions pass: empty/transformed bounds, scale-aware raster margins, clips, invalid inputs, immutable command construction |
| M0 drawing acceptance | Passed on macOS/Metal: native playground, zoom control, scale 1/2 pinned-font goldens (exact match), immutable repeat rendering, isolated opacity/source-over pixels, nested clips, stroke styles, font clusters, 20 render/cleanup cycles and zero remaining native resources |
| M1 sheets/input | Passed: input, gestures, vector-model, native ime-host and vector acceptance; physical touch and manual OS composition UI remain untested |
| M2 retained records | Passed: occurrence/hit/extraction tests, native replay pixel comparisons, actual Shrine REPL evaluation and bounded history, native graphical listener selection/scroll/cleanup |
| M3 formatted output | Passed layout, extents, native paragraph, actual namespace snapshot/epoch tests and native browser expansion/scroll/13-row realization/cleanup |
| M4 presentations | Passed semantic resolution/reference/occurrence tests and native three-view inspector, selection, extension installation and cleanup |
| M5 typed commands | Passed acquisition/validation/authority tests, actual helm record transactions and native click/keyboard manager acceptance; subtree moves require an explicit bounded plan |
| M6 translators | Passed direct/identity/scope/ambiguity/revocation tests and native independent-app bridge/context-menu demonstration |
| M7 | Differential images/hits, stale worker publication, bounded realization/cache and 1,200-frame memory soak passed; 60/120 Hz and CPU timing goals remain unmet/unresolved; see perf/README.md |
| M8 | Editor/frame/document tests passed; native workbench acceptance in progress |
| M9 | Preview/activation/trace/recovery tests passed; native workbench acceptance in progress |

Only mark a milestone passing after its runnable demonstration and every
applicable acceptance check have been exercised. Hardware-dependent omissions
and failing provisional performance budgets remain explicit.

## M0 implementation limits

Even-odd coverage is explicitly rejected by the pinned upstream font encoder;
nonzero is implemented. The renderer currently targets Metal with rectangular
affine clips. Device errors propagate without mutating the immutable scene;
automatic device recreation is not implemented. Offscreen opacity performs a
readback/re-upload and the reference renderer does not yet cache prepared
resources. These remain explicit implementation gaps, not passing performance
or device-recovery claims. Paragraph bidi/fallback is implemented through ICU and HarfBuzz.

Acceptance commands and golden tolerance are in README.md. The last acceptance
run used the Nix-pinned Reaver and DejaVu 2.37: medium, native, render, fonts,
demo and playground all completed successfully. Native tests used
`ENKI_TEST_GPU=1`; no hardware test was silently skipped.

Full Nix `checks.aarch64-darwin.tests-debug` passed after 898d1a2. All eight
native tests also passed with `GC_STRESS=1` (2878 assertions). M1 native IME
validation caught and corrected the distinction between versioned event
records and unversioned point/range/rectangle tuples.

The M2 listener compiles the actual adjacent Reaver REPL module. The flake
Reaver pin predates that module; integration commands explicitly select the
newer checkout. Cold debug compilation timed out at 180 seconds; optimized
interpreter and JIT runs passed with a 600-second per-phase ceiling. No
namespace mutation capability is added by the local bootstrap listener.
