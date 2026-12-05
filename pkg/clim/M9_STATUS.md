# M9 capstone implementation and evidence

The replacement capstone is implemented in the existing workbench. Its normal
startup installs only generic textual inspection, explanation and editing tools.
The dependency graph, path command, edge translator and provenance graph are
source materials in `extensions/`, not startup registrations.

## Runtime boundary

`TryTimed milliseconds function argument` is provisional op 83, with the same
success/exception result as `Try`. Expiry returns `(1 "timeout")`. Nested timers
use the earliest deadline; an inner `Try` cannot swallow an outer timeout.
Interpreter, SLJIT, suspended-thread resume and GC-stress regressions pass.

Live compilation and candidate validation/preview have 2-second deadlines;
individual extension callbacks have 100 ms and a whole publication has 1 second.
Trusted lazy host inputs are prepared before the compiler deadline. Timeouts are
cooperative at evaluator checkpoints, not preemption of an arbitrary native C
call. They do not roll back effects or impose a heap quota. The source environment
therefore excludes filesystem, native resources, actors, raw PLAN constructors,
module loading and macro definition.

Authored geometry is validated before reaching the renderer. Glyph shaping is a
trusted label operation; authored code cannot forge glyph/image resource data.
The native stroke adapter also rejects the crash condition discovered in actual
graph rendering: contours with no movement now produce an empty outline. Graph
self-references are drawn as loops.

## Implementation

- `clim-definition-model.rvr` reads actual direct PIN references using `PinParts`,
  plus lexical self-reference. `clim-example.rvr` supplies eight executable
  bindings, including the A/B/C/D diamond and H's self-reference. Generated test
  modules are executable PLAN laws introspected through the same adapter.
- `clim-live.rvr` compiles edited source through Reaver, previews isolated
  candidate sets on distinct objects, and activates atomically with scope,
  expected-revision and authorization checks.
- `clim-workbench-extension.rvr` connects the editor, registry commands, typed
  acquisition, explicit translation choices, source navigation, two semantic
  panes, history, disable/enable, recovery and export. Authored definitions never
  receive pane IDs, native handles or per-node callbacks.
- Published occurrences retain the actual resolver trace, executable candidates,
  registry identity, semantic identity, view, scope, record path, domain tokens,
  faults and definition source. The workbench adds publication epoch and sheet
  context. F4 explains the selected publication, not a later guessed resolution.
- Pane caching re-resolves positive and negative registry dependencies. It reuses
  output when all selected executable definitions are unchanged. Prepared slot
  12 counts main/secondary publication rebuilds. The native test compares reused
  publications against full recomputation after translator activation.
- Overlays keep 16 registry versions. Every activation, disable, enable or
  rollback cancels active acquisition. Historical explanation objects remain
  historical; editing a definition no longer present in the active registry
  produces a conflict.
- Shift-F8 commits source through `clim/document.save_as` and the existing
  `helm/commit` authorization path. Only a successful commit exports source to
  `overlays/<name>.rvr`; `run.py --overlay-store` copies it out of the isolated
  runtime directory. `--overlay` recompiles, previews and activates that source
  in a fresh session. No native resources or continuations are serialized.

## Acceptance evidence

Observed on 2026-11-26 with `build/nogfx-release-sljit/bin/wisp`: all 14 backend
checks (`timed`, `timed-extension`, `author`, `live`, `live-reflection`,
`explanation`, `present`, `meta`, `commands`, `translators`, `definition-model`,
`capstone-core`, `capstone-controller`, `capstone-contracts`) passed. The native
`capstone-native`, `render` and original `workbench-app` checks passed, as did
`capstone-durable` and separate `capstone-reload` processes with and without
the saved overlay. Both reload runs forbade GPU readback. Native captures below
are evidence-only readbacks; normal window presentation renders directly.

| Gate | Tests and observed result |
|---|---|
| G1 | `explanation`, `live-reflection`, `capstone-native`: exact selected executable/source, candidates/rejection reasons, scope/revision, domain and sheet evidence; native pointer-to-Explain-to-source flow. |
| G2 | `capstone-controller`, `capstone-native`: normalized text commits enter actual source, F9 renders candidates, F10 activates; source changes alter the next publication without restarting. |
| G3 | `capstone-native`: graph and textual occurrences share semantic identity; endpoints are selected from different panes. |
| G4 | `capstone-core`, `capstone-reload`: shortest paths, diamond, self, cycle and no-path; unseen executable modules of sizes 8–13; result nodes feed the preexisting inspect command. |
| G5 | `capstone-core`, `capstone-contracts`, `capstone-native`: edge rejected before translator, accepted afterward, translated B named in the prompt; scope/gesture/stale-context/equal-ranked alternatives; activation explicitly cancels acquisition. |
| G6 | `capstone-native`: author metapresenter, explain its rendering, select its semantic definition, open its actual source, replace `Provenance` with `Edited provenance`, activate, and verify presenter revision 4. |
| G7 | `timed-extension`, `capstone-contracts`, `capstone-native`: malformed source/records/resource data, preview throw, unpreviewed runtime failure, looping presenter, broken metapresenter, F12 recovery and rollback. |
| G8 | `capstone-core`, `capstone-native`: both pane rebuild counters remain unchanged on unrelated translator activation; refreshed publications equal a full recompute. |
| G9 | `document`, `capstone-durable`, `capstone-reload`: authorized namespace save, denied write, stale revision, actual exported source loaded in a different process on a generated 13-definition module; clean baseline lacks the extension. Disable/enable restores stored definitions. |
| G10 | `capstone-native`: `extensions/registry-history.rvr` adds fresh nominal types, a typed command, and an ancestry graph of actual registry history through the same editor/compiler/palette. No domain-specific framework dispatcher. |

Native tests open a real Metal window, use the ordinary workbench transition,
and present/capture the same drawing. Synthetic text commits deliberately skip
OS-owned text acknowledgements/layout revisions; these are covered by the
existing native input tests. The full replay uses lightweight namespace readers
so it tests the UI independently of Foil bootstrap; persistence is separately
run against the namespace implementation in an isolated fixture. `run.py`
continues to use those fixture providers. The [live world launcher](WORLD.md)
now runs the workbench as a foot in a persistent production Eden world: actual
published artifacts and source, revision-checked commits, independent MCP
writes, coalesced subscriptions, unsubscribe, and saved namespace overlay
reactivation are covered by its `--check` fresh/restart acceptance runs.

Direct macOS inspection also observed a clean baseline, selection of Definition B,
its live explanation, the registry palette, and reserved F12 recovery. Automated
pointer delivery was inconsistent on later clicks (the logged event coordinates
differed from requested targets); the complete metacircular flow is established
by the normalized native replay, not claimed as a complete manual CUA run.

## Reproduce

From the repository root, build the SLJIT/no-gfx binary with the development shell.
Then use `pkg/clim/tools/run.py --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src <test>`. Reuse the printed `--session` for subsequent
runs; shader/font-dependent tests run inside `nix develop` with `--gpu` on the
first native run. Do not run two tests concurrently in one session.

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu capstone-native

# Reuse the session printed above; this source was exported by the native flow.
python3 pkg/clim/tools/run.py --session /tmp/enki-clim-SESSION \
  --wisp build/nogfx-release-sljit/bin/wisp --timeout 600 \
  --overlay /tmp/enki-clim-SESSION/src/m9-authored.rvr \
  --overlay-store pkg/clim/evidence/m9 capstone-durable

nix develop --command python3 pkg/clim/tools/run.py \
  --session /tmp/enki-clim-SESSION --wisp build/nogfx-release-sljit/bin/wisp \
  --forbid-readback --overlay pkg/clim/evidence/m9/dependency-lab.rvr capstone-reload

# Same test, another process, no overlay: asserts baseline isolation.
nix develop --command python3 pkg/clim/tools/run.py \
  --session /tmp/enki-clim-SESSION --wisp build/nogfx-release-sljit/bin/wisp \
  --forbid-readback capstone-reload
```

The full operator flow and exact source inputs are in `M9_OPERATOR.md` and
`extensions/`. `evidence/m9/` contains the actual saved overlay and before,
graph, self-edit and second-domain renders.

## Scope and limits

Dependency analysis covers direct named PIN references and lexical self-reference,
not dynamic call-graph inference. `DependencyPath` is the adapter's pre-existing
checked path type; the second-domain extension demonstrates live nominal type
declaration. History is bounded to 16 versions and applies to this workbench's
local overlay registry. Cross-session durability is source export/import via the
authorized namespace transaction, not persistence of the entire transient GUI
session. Plain F8 still saves the original domain document; use Shift-F8 for an
overlay. The fixed-pane UI is intentionally basic; long structural explanations
can be explored with the Raw view and semantic-pane scrolling.
