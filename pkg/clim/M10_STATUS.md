# M10 implementation ledger

Status: implementation delivered; automated checks pass. **M10 is not yet fully
accepted:** human visual/behavior review is pending, and the provisional 16.7 ms
interaction budget is not met. Candidate captures are not approved goldens.

## Repository mapping

- Structure/local behavior: new `clim-ui-*` modules, ordinary immutable PLAN rows.
- Geometry: exact rational `clim-geometry`, retained `clim-records`, rectangular
  ancestor clipping, existing `clim-present` semantic identity.
- Text/editing: HarfBuzz shaping through `clim-text`, `clim-paragraph`, existing
  `clim-editor` piece table and `clim-input`/native IME.
- Paint: `clim-medium` algebra and `clim-render` Metal backend. Native handles
  remain in window/renderer ownership; portable themes contain no handles.
- GPU transfers: native byte buffers and relocated uploads already implemented.
- Authoring: bounded asynchronous local Metal compiler, adapted from the studio.
- Workbench: existing `clim-workbench-app`, actual Shrine world services,
  registry/typed acquisitions and M9 extension flow remain the domain boundary.

## Acceptance ledger

| Gate | Evidence and qualification |
|---|---|
| G1 Geometry | `ui-contracts`, `ui-gpu`, `ui-surface`: exact allocations, stable parts/hits, clipping, randomized bounds, scale and resize checks pass. |
| G2 Input | `ui-integration`, `ui-gestures`, `ui-app`: capture/release/cancel, disabled state, traversal, menus/modal isolation, move/resize/stack, editor selection, composition, clipboard and modifier regressions pass. Physical operator review remains pending. |
| G3 Semantic | `ui-workbench`, `capstone-native`, live-world check: existing typed routes, presentations, editor/acquisition and actual namespace behavior pass. |
| G4 Paint invariance | Theme/parameter changes retain geometry and hits; steady-state fixture reports zero additional layout/shaping. |
| G5 Shader authoring | `ui-authoring`: newly compiled hatch changes actual GPU pixels; invalid Metal reports a compiler diagnostic and retains the active pipeline; uniform-only changes reuse it. |
| G6 Scope/persistence | Resolver predicates, overrides, rollback and portable reload pass. Fresh real world commits `/<authority>/app/appearance/theme`; restart reload passes. Scope limitations below. |
| G7 Redisplay | Retained paint compared with full output in `ui-gpu`; state/animation changes reuse geometry. Full GPU redraw remains deliberate. |
| G8 Scale/visual | Actual 1×, 1.5×, 2×, narrow, transient, state and workbench PNGs captured. **Human visual rubric unscored/pending.** |
| G9 Performance/lifetime | 10,000-row virtualization, 100 shader preview/activation cycles, bounded cache, release assertions and counters pass. **60 Hz target missed.** GPU timestamp/input-to-display telemetry unavailable. |
| G10 Integration | Automated native replay and M0–M9 regressions pass; complete physical operator script/design review remains pending. |

The M10 suite comprises `paragraph`, `ui-contracts`, `ui-gestures`,
`ui-integration`, `ui-surface`, `ui-app`, `ui-workbench`, `ui-gpu`,
`ui-authoring`, and `ui-performance`. Results are archived in
`evidence/m10/acceptance.json`.

The broader passing regression run covered medium, render, direct-render,
playground (unchanged golden), layout, fonts, paragraph, input, editor, frame,
records, redisplay, host-keys, bytebuffer, present, commands, translators,
definition-model, workbench, workbench-app, workbench-lifecycle, capstone-core,
capstone-contracts, capstone-controller, capstone-durable, capstone-reload,
capstone-native, studio-snapshot, studio-layers, timed and timed-extension.
Durable/reload tests use the M9 dependency-lab overlay fixture. Later targeted
rechecks cover the final workbench and native changes. Native bytebuffer tests
passed 7/7 (1,282 assertions); no-gfx passed 9/9 (3,250 assertions).

Fresh-world and restart checks passed against
`.worlds/m10-release-check-20261127` on port 8144. They exercise real definitions,
authorized/stale/denied commits, subscriptions, `/app` pointer navigation,
source inspection, durable theme saves and native rendering. The interactive
final build uses `.worlds/m10-workbench-final-20261127` on port 8145. Older worlds
are preserved; resuming their persisted closures does not upgrade their program.

## Performance and remaining limits

Reference: Apple M5 Pro, 48 GiB, macOS 26.3, release SLJIT, Metal. Recorded host
median/p95: UI preparation **12.635/39.372 ms**, render/present frame
**12.874/31.949 ms**, packing/upload **3.491/19.077 ms**, submission/wait
**5.129/7.674 ms**. These phases overlap/nest; they are not GPU timestamps or
an input-to-display measurement. See `perf/m10` for raw measurements and counters.
The ordinary interaction budget remains above the provisional 16.7 ms target.

The 91-frame fixture retains 64 records, performs no repeated layout/shaping,
submits one draw per frame (808 instances), builds two startup pipelines and
grows the CPU upload buffer once. GPU upload storage is allocated each frame
and released after completion. Peak process RSS is 1,225.28 MiB, including the
compiler/JIT, PLAN heap and fonts; it is not a GPU memory measurement. The
100-cycle shader test records two compilation attempts (one intentionally
invalid), 100 cache hits and one successful cached source entry.

Architecture departures are detailed in `M10_API.md`: deterministic specimen
allocations; asynchronous file-mailbox compiler adapter; full GPU redraw and
synchronous completion; single-window session/window scope; subtree overrides
capture the stable descendant keys present at selection time. New descendants
need scope selection again. No platform accessibility adapter is included.
The compiler validates a restricted, trusted-local material function; it does
not promise safe execution or cancellation of arbitrary GPU programs.

Required remaining acceptance: review the actual candidate images using the
seven-criterion rubric in `evidence/m10/README.md`, run the physical operator
script in `M10_OPERATOR.md`, and record reviewer/scores. No automated check or
agent inspection substitutes for that review.

Historical direction: [Haiku community BeOS screenshots](https://discuss.haiku-os.org/t/post-your-beos-screenshots/11026)
and [BeOS archive](https://thebeosarchive.de/). Original icons and pinned DejaVu
fonts; no copied OS assets.
