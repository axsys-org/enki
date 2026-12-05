# Shrine semantic interface

This directory implements the PLAN side of `shrine-clim-spec.md`. See
[GAPS.md](GAPS.md) for the inspected repository mapping and acceptance ledger.

The executable portion includes exact geometry, the immutable drawing algebra,
a native Metal renderer, shaping and an interactive graphics playground.
Later semantic interface milestones are tracked in the acceptance ledger.

```sh
python3 pkg/clim/tools/run.py --wisp build/nogfx-full/bin/wisp \
  --reaver /Users/test/dev/reaver-two/src medium
```

The runner copies the specified Reaver sources and CLIM modules into a private
temporary directory, boots the real Enki PLAN runtime, evaluates assertions,
and checks both interpreter errors and a completion marker. Logs remain in the
printed directory. It never changes an existing REPL snapshot. For another
checkout, supply `--reaver` or `ENKI_REAVER_SRC_DIR`.

## Geometry

`clim-geometry` exports normalized exact signed rationals as
`[negative magnitude denominator]`, points as `[x y]`, affine matrices as
`[a b c d tx ty]`, and half-open rectangles as `[xmin ymin xmax ymax]`.
`[]` is empty. Constructors validate inputs. `inverse` returns `[]` for a
singular matrix or `[inverse]`. `compose a b` applies `b` then `a`.
Layout remains exact; raster conversion belongs at the native boundary.

## Drawing

`clim-medium` exports `empty`, `fill`, `stroke`, `glyphs`, `image`, `group`,
`transform`, `clip`, `opacity`, `bounds`, `commands`, `push-transform`,
`pop-transform`, and `from-commands`. Paths use tagged
`Move`, `Line`, `Quadratic`, `Cubic`, and `Close` segments. Colors are straight
RGBA scalar tuples in linear light; native compositing must premultiply and
use linear render targets, converting at presentation. Clips are rectangles
in their local coordinate space. Nested transforms can produce affine clips.

Bounds use the control-point hull for curves and conservatively inflate
strokes for caps and miter limits. Drawing order is retained. `commands`
brackets opacity with `BeginLayer`/`EndLayer`: the backend must composite an
isolated layer once. It cannot push alpha into overlapping children.

`push-transform(matrix)` and `pop-transform` construct scoped commands;
`from-commands` validates matching transforms, clips and layers and builds a
normal immutable drawing. Nested scopes compose in parent-to-child order;
a pop restores the parent's transform. Underflow, mismatched pops and unclosed
scopes are errors. For example:

```lisp
(m:from-commands
  [(m:push-transform pane-matrix)
   (m:push-transform scroll-matrix)
   document-drawing
   m:pop-transform
   heading-drawing
   m:pop-transform])
```

This is equivalent to nested `transform` drawings, so existing drawings use the
same renderer without conversion. `commands` also emits `PushClip`/`PopClip`
and `BeginLayer`/`EndLayer`; `from-commands` accepts these scopes.

Shaped runs retain text, glyph positions, clusters, direction and immutable
font identity. Images refer to foot-local cache keys. Resource handles must
never be embedded in a drawing or persisted with semantic state.

## Native rendering and playground

`clim-render.render(device, pso, context, width, height, scale, drawing)` returns
an immutable premultiplied **linear RGBA8** byte bar. `clim-window` converts to
sRGB at the native swapchain. `pipeline` compiles the supplied matching Metal
library into a device-local PSO. `frame` is the full-recompute reference; group
opacity uses an isolated offscreen layer. Native allocations are transient,
explicitly closed and retained by commands until their completion fence.
All glyphs and paths in a frame share one upload arena. Bounds include a
conservative two-device-pixel margin; `bounds-at-scale` accepts the target
scale, while `geometric-bounds` omits that raster margin.

`clim-text.shape` preserves UTF-8 source clusters, glyph advances/offsets,
direction, an immutable font key and encoded glyph data. Its result contains
no font handle and survives font closure. This is run shaping; paragraph bidi
and fallback selection are tracked separately for M3.

Build the graphics-enabled `wisp` in the Nix shell, then run:

```sh
nix develop --command python3 pkg/clim/tools/run.py medium
nix develop --command python3 pkg/clim/tools/run.py native
nix develop --command python3 pkg/clim/tools/run.py --gpu render
nix develop --command python3 pkg/clim/tools/run.py --gpu fonts
nix develop --command python3 pkg/clim/tools/run.py --gpu playground
nix develop --command python3 pkg/clim/tools/run.py --gpu demo
nix develop --command python3 pkg/clim/tools/run.py --gpu --interactive demo
```

The native playground uses `+`/`-` to zoom, `0` to reset, and Escape to close.
It waits for input without submitting idle frames. The finite `demo` check
opens and presents the same scene, polls input, then verifies complete cleanup.
The runner requires Apple's Metal compiler component for GPU tests and uses
`FontShaderSource` from the pinned library to compile the coverage helpers.

The two golden scenes in `golden/` were visually inspected. Their manifest
pins DejaVu Sans and Serif by SHA-256 and records the platform. Nix provides
the matching DejaVu 2.37 assets. Comparison permits at most 2/255 absolute
error per channel and 0.02/255 mean error across the image, accommodating
small GPU floating-point differences without tolerating missing geometry.
PNG previews contain linear sample values; actual native presentation applies
sRGB encoding. Goldens are never automatically updated by a test run.

Current explicit limits: macOS/Metal renderer; rectangular affine clips;
nonzero path coverage (upstream rejects even-odd encoding); no gradients or
dashes. The offscreen `render` API reads pixels for captures and reference tests.
Live windows use `record` to draw straight into the acquired sRGB target at
its actual pixel extent, scaling logical coordinates for Retina and fractional
display scales. Paths and glyph coverage are evaluated at that resolution;
there is no intermediate screen image to upscale or read back to the CPU.
Isolated opacity layers stay on the GPU (render target to GPU-only buffer),
including nested groups. A submission fence still protects command-pool reuse.
Device failure
is reported as a native error; automatic device recreation remains pending.
Native resource caching and performance work belong to the later retained
renderer. The 64-live-GPU-heap Metal limit includes closed heaps retained by
ranges or submitted work, and is checked before entering the native library.

The live renderer caches local encoded primitive blocks by drawing-tree
occurrence. Ancestor transforms and clips are separate scope records, shared
by every glyph in a run and applied by the vertex/fragment shaders. Moving a
pane, scrolling, changing a clip or changing drawable scale reuses its local
blocks. Run visibility is recomputed; an encoded run remains cached while
clipped out and can re-enter without encoding again. Paint/content changes
invalidate the corresponding local blocks. Native opacity resources never
enter the retained cache; unaffected siblings can still be reused.

This cache is immutable CPU data, scoped to the current drawing tree. It is
not persistent GPU storage: every presented frame still allocates and uploads
an arena containing visible blocks, an instance offset table and scope records.
Transforms are composed per drawing run on the CPU, then combined with local
glyph transforms on the GPU. This avoids per-glyph CPU matrix rebuilding;
it does not eliminate tree traversal, visibility work or full-frame upload.

`direct-render` compares the live recording path against the reference at
1×, 1.5× and 2×, checks nested opacity and sRGB output, and distinguishes native
Retina text from an upscaled 1× image. `--forbid-readback` makes any
`GfxReadback` request fail in the isolated test session:

```sh
python3 pkg/clim/tools/run.py --gpu direct-render
python3 pkg/clim/tools/run.py --gpu --forbid-readback window
python3 pkg/clim/tools/run.py --gpu --forbid-readback workbench-lifecycle
```

## Sheets, routing and the vector editor

`clim-sheets.sheet(id, matrix, clipOption, policy, children, hitRect)` constructs
an immutable coordinate scope. `[]` means no clip and `[[]]` means an empty
clip. Policies are `Hit`, `Pass` (children still participate), and `Ignore`
(skip the subtree). IDs must be unique in a published sheet tree. `hit`
returns frontmost-first `[id, localPoint, fullPath]` rows. `convert` returns
`Ok(point)` or `Error(reason)`; singular transforms cannot be hit.

`clim-input.route(state, root, fallbackFocus, event)` returns new transient
state plus declarative actions. Events are `[kind, monotonicNs, surface, device, modifiers, payload]`. Capture is per pointer; focus is independent.
Destroyed owners, focus loss and surface loss cancel captures and composition.
Text is accepted only through revision-checked native text events. Raw key
bindings never synthesize text. The host adapter opens/closes the native text
mirror and supplies caret/cluster geometry for IME candidate placement.

`clim-host.normalize` maps the pinned `shrine/input.h` ABI, retaining pointer
pressure/tilt, physical/logical keys, scroll units, gesture data, UTF-8 ranges
and text revision/sequence information. Queue capacity is explicit. Only
adjacent unpressed mouse hover samples coalesce; pen/contact/drag samples and
discrete events are preserved. Full queues return producer backpressure and
increment diagnostics; the adapter consumes only the accepted native prefix.

`clim-gestures.recognize` is pure: clicks, drag begin/update/end, incremental
pan, pinch/native zoom, scroll, cancellation and one-shot long press from
monotonic `Tick` events. Long press uses 500 ms and drag uses 3 logical units.
Pinch distance uses a deterministic 16-bit fixed-point square-root boundary.

The vector editor demonstrates selection, movement, corner resize, pan, zoom
and bounded undo of completed operations. Escape closes; `Z` undoes; `+`/`-`
zoom; right-button drag pans. Cancelled operations restore their starting
snapshot and do not create undo entries. All state is session-local.

```sh
nix develop --command python3 pkg/clim/tools/run.py input
nix develop --command python3 pkg/clim/tools/run.py gestures
nix develop --command python3 pkg/clim/tools/run.py vector-model
nix develop --command python3 pkg/clim/tools/run.py --gpu ime-host
nix develop --command python3 pkg/clim/tools/run.py --gpu vector
nix develop --command python3 pkg/clim/tools/run.py --gpu --interactive vector
```

The native editor acceptance replays normalized select/move/up events through
the same transition and capture path as native input, presents the result,
and checks cleanup. IME acceptance covers mirror/caret/ack/close calls plus
pure commit/composition/cancellation/duplicate-revision tests. Physical touch
and platform composition UI have not been manually exercised.

## Retained output records

`clim-records.make(key, matrix, clipOption, drawing, children, layoutBounds, hitOption, annotations)` creates an immutable occurrence. Sibling keys must be
unique. Sharing the same child beneath different parents preserves different
full occurrence paths. Layout bounds are supplied by layout; ink bounds are
computed from drawing, children and clips. Default hit regions use layout
bounds, not antialiased ink. `[[]]` explicitly disables a record's own hit.

`drawing` reconstructs output in order. `replay(record, viewport)` clips it to
the viewport. `find(root, fullKeyPath)` returns an optional record; `extract`
also resets its parent transform, making it independently renderable.
`traverse` returns path/record/world-transform tuples and `hit` returns
frontmost child occurrences before their parents. Annotations are data and
are never invoked during replay or hit testing.

```sh
python3 pkg/clim/tools/run.py records
nix develop --command python3 pkg/clim/tools/run.py --gpu records-gpu
```

## Retained listener

`clim-listener` keeps a bounded row of output entries, stable serial occurrence
keys, selection, scroll and evaluator context. `submit` receives the existing
REPL evaluator and an output-record preparation function; successful output
and its new context are committed together. Evaluation failures preserve the
previous bindings. `extract` returns independently replayable selected output.

The graphical listener uses Shrine's actual `repl_language/eval` from
`stdlib/runtime/repl/language.foil`. It supports the existing bootstrap
language (`+`, `-`, `*`, `def`) and its existing rejection of arbitrary host
operations. It does not introduce a second evaluator or grant namespace
mutation rights. `clim-repl` also exposes the existing foot's `offer`,
`subscribe`, `next` and `unsubscribe` wire rows; delivering those to a live
foot requires a caller-supplied authorized service endpoint.

The listener shows a prompt, retained source/results, selectable occurrences,
and an inspector with child counts, layout/ink bounds, local transform and
extracted replay. Input uses the native text mirror with revision/sequence
checks, focus restoration and measured caret position. Scroll and history
remain local to the session.

These integration tests require the adjacent current Reaver sources: the
older flake pin predates the Shrine REPL modules. Use the optimized runtime
for the cold compiler load (the debug build exceeded the 180-second default):

```sh
python3 pkg/clim/tools/run.py --wisp build/nogfx-release-sljit/bin/wisp \
  --reaver ../reaver-two/src --timeout 600 listener
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu listener-app
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --gpu --interactive listener-app
```

Native acceptance evaluates real REPL expressions, then replays selection and
scrolling through the window. It does not manufacture native text revisions:
IME mirror changes must originate in the host. Protocol tests separately cover
commit/composition/cancel and duplicate rejection.

## Layout, paragraphs and large collections

`clim-layout.measure(constraints, layout)` is pure. Constraints are
`[minWidth,maxWidthOption,minHeight,maxHeightOption]`; an empty maximum is
unbounded. Measurements contain size, optional baseline, ink bounds and record.
Rows/columns support weighted flex and baseline/cross alignment. Wrap uses
intrinsic widths. Tables measure intrinsic columns, proportionally shrink them
when constrained, then remeasure cell heights. Cells can contain arbitrary
layouts. Graphs support explicit positions and a deterministic square grid.
Surround adds padding and decoration; viewport records its scroll extent.

`measure-with(textEnvironment, constraints, layout)` adds paragraph layouts.
The pure environment receives constraints and the paragraph payload and returns
an immutable prepared paragraph. Missing preparations are explicit diagnostics;
layout never implicitly performs native font calls.

`clim-paragraph.paragraph(fonts, utf8Bar, width, size, lineHeight, rgba, languageBar, baseDirection)` performs explicit native preparation. Fonts are
transient `[fontHandle, immutableFontKey, unitsPerEm]` descriptors. Results have
`[1,source,size,baseline,drawing,lines,carets,unicodeVersion]` and no handles.
ICU supplies grapheme boundaries, line opportunities, scripts and paragraph
bidi; each line preserves paragraph embedding context and is reshaped with
HarfBuzz. Fallback chooses a font per whole grapheme, coalescing adjacent runs.
If no font covers a grapheme, the last font supplies its missing glyph.
Emergency wrapping splits only at grapheme boundaries. Horizontal plain text
is supported; rich inline styling and vertical writing remain unsupported.

Carets retain UTF-8 byte offsets, direction, line and visual geometry. `caret`
returns every affinity for an offset; `hit` selects the nearest caret on a line;
`move` accepts a full caret token for visual movement; `selection` returns
separate visual rectangles and rejects endpoints inside a grapheme. Ligature
carets use the font's table where available, otherwise grapheme positions are
interpolated. Preparation currently repeats shaping while fitting lines; it is
a correctness reference, not a performance claim.

`clim-extents` provides a persistent compressed prefix-sum index. Uniform
100,000-row estimates occupy one node; an update changes a logarithmic path.
A provider supplies count, stable-key lookup, range lookup and this index.
`visible` realizes only a requested viewport plus bounded caller overscan;
`remeasure` adjusts the scroll offset to preserve an anchor after height changes.

Acceptance commands (all passed):

```sh
python3 pkg/clim/tools/run.py layout
python3 pkg/clim/tools/run.py extents
nix develop --command python3 pkg/clim/tools/run.py --gpu paragraph
```

The extent test realizes 25 rows from 100,000, checks variable-height updates and
anchor preservation. Paragraph tests cover combining marks, fallback, mixed
bidi, RTL end carets, visual movement, selections, empty/trailing-newline text,
unbreakable narrow text, repeated GPU output and native cleanup. The full M3
namespace-browser demonstration is tracked separately in the acceptance ledger.

`clim-namespace` compiles the thin `clim/namespace.foil` projection over Shrine's
actual `namespace_console/read`. It takes an authorized immutable namespace
snapshot and opaque Shrine paths. Pages retain epochs and continuation cursors;
stale reads are rejected by the existing namespace reader. The test fixture is
separate from the production adapter. `clim-browser` keeps expansion and paging
local, caps expanded pages at 64, and releases collapsed descendant pages.
`clim-pretty` inspects PLAN numbers, apps, pins and laws without executing them;
its row budget, child cap and depth limit are explicit.

The graphical browser combines expandable namespace paths, a nested structural
PLAN table, wrapped mixed-direction prose, code, a graph, and a 100,000-row lazy
provider. Click paths to expand/collapse; scroll changes the provider viewport.
The automated native trace realizes at most 13 rows, verifies expansion and
scroll, limits submissions to dirty frames, and checks native cleanup.

```sh
python3 pkg/clim/tools/run.py --wisp build/nogfx-release-sljit/bin/wisp \
  --reaver ../reaver-two/src --timeout 600 namespace
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu browser-app
# Add --interactive to keep the browser open.
```

## Semantic presentations and scoped definitions

`clim-registry.entry` records ID, kind, scope, optional exact Shrine type ID,
optional view ID, priority, revision, source, provenance and implementation.
`install` returns a new bounded registry snapshot; `revoke` removes a scoped
entry. Resolution ranks scope depth, exact-match specificity, then priority.
Ties produce an explicit ambiguity with a deterministic trace. IDs use the
existing `shrine-brand` codec; untyped PLAN representations use the generic
fallback. No subtype relation is invented.

`clim-present.local` and `reference` distinguish local values from namespace
paths with Current/Historical mode and revision. `present` accepts a registry,
scope, snapshot validator, label preparation function, reference, view and
occurrence key. Presenters return `[labelOrRecord, childRequests]`; requests are
`[ObjectRef, view, key]`. Arbitrary records are supported. Generic inspection
covers numbers, apps, laws, pins and unknown nominal values. Recursion is
limited to depth 8 and 256 semantic occurrences, with cycle diagnostics.

The result contains the record, a separately built semantic occurrence index,
diagnostics and remaining budget. `at` intersects record hits with that index,
returning nested child and parent candidates. Reserved annotations supplied by
custom output are stripped; annotations alone cannot forge semantic identity
or grant authority. Stale references and failing/ambiguous presenters remain
inspectable diagnostics. Command execution must revalidate references.

```sh
python3 pkg/clim/tools/run.py present
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --gpu inspector-app
# --interactive keeps the inspector open; P installs an independent presenter.
```

Both tests passed. The native inspector selects the same reference through
three distinct view occurrences, installs a scoped presenter, redraws, and
checks resource cleanup. Pure tests additionally cover nested selection,
fallback, unknown nominal values, ambiguity independent of installation order,
scoped overrides, cycles, stale references, renderer failure, arbitrary records
and forged annotations.

## Typed commands and acquisition

`clim-commands` owns explicit, foot-local invocation stacks. Arguments declare
an existing Shrine type ID, optional/default value, validator, text parser and
completion provider. Commands declare documentation, required grant labels,
confirmation policy and a planner; `with-result` adds result-type validation.
Grant labels describe availability; actual namespace authority is still checked
by the authorized service endpoint.

`push` captures the domain revision and focus. `resume` accepts a single current
token and a Value, Text, Default, Back, Cancel, Confirm, Execute or Complete
response. Each accepted transition renews the token. Nested acquisition restores
focus and renews the parent's token. Execution rechecks argument types,
validators, current references, snapshot revision and authority, then emits a
Request action exactly once. Only the effect boundary delivers it. Outcomes are
bounded and log command IDs/status without argument values.

`clim-manager` maps record inspect/copy/move/rename/compare onto real Shrine
snapshots and atomic `helm/commit` with revision preconditions. Existing
destinations are rejected. The initial demo moves leaf records into directory
destinations; subtree operations explicitly require a separate bounded plan.
Protected publications remain guarded by Shrine. Its test namespace is local
immutable fixture data, not a live user namespace.

```sh
python3 pkg/clim/tools/run.py commands
python3 pkg/clim/tools/run.py --wisp build/nogfx-release-sljit/bin/wisp \
  --reaver ../reaver-two/src --timeout 600 manager
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu manager-app
```

All passed. The native manager acquires source and destination through semantic
hits and also supports keyboard-only S/D selection, Enter confirmation/execution,
Backspace backtracking and Escape cancellation. M/C/R/I select operations.
Tests cover invalid selections, defaults/completion, cancellation at each step,
stale snapshots/references, authorization denial, duplicate resume, nested focus,
result types, destination conflicts and atomic real namespace transactions.

## Independent presentation translators

`clim-translators.candidates` takes definitions, a source reference, an input
context and a gesture. Contexts contain expected Shrine type, scope, snapshot
token, read-only domain snapshot and target validator. Translators declare exact
source/target patterns, gesture, pure applicability, conversion and documentation.
Only direct translations are considered; identity is the fallback for an exact
match. Ranking follows the registry rules and preserves all equally ranked
choices for explicit disambiguation.

`apply` rechecks the snapshot, scope, exact definition/revision, applicability
and target type/validator. Revoked or replaced candidates fail explicitly.
`menu` derives contextual command entries from first-argument types and direct
Menu translators. Selection only acquires a value; it does not execute commands
or convey authority. Hover never invokes conversion functions.

The address-book and composer modules have no dependencies on each other or
on `clim-person-email`, the independently installed translator module.

```sh
python3 pkg/clim/tools/run.py translators
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --gpu interop-app
```

Both passed. In the interactive demo, T installs the bridge, clicking Ada fills
the local draft, right-click shows applicable commands, and R revokes the bridge.
No message is sent. Tests cover gesture eligibility, competing candidates,
scoped overrides, invalid targets, revoked definitions, stale snapshots,
identity, and conversion failures without invoking conversion during hover.

## UI workers and mailbox polling

`clim-jobs.start/submit/close` owns a CPU worker capability. Submit immutable
`[id, dependencyToken, function, argument]` requests; replies are
`["WorkResult", id, token, TryResult, finishedMonotonicNs]`. The reply capability
is transferred explicitly and closed after delivery. Keep one active job and
coalesce pending invalidations with `clim-redisplay.request`.

The appended effect `(#pin 83) ("TryRecv" 0)` returns the ordinary receiver-local
`[message, capabilities]` row, or `0` if no message is queued. It does not park.
It preserves existing operation indices and the capability rules of `Recv`.
Polling is a scheduling observation, not deterministic domain data. Callers
must close any received capabilities they do not retain. `clim-jobs.poll n`
drains at most n messages. The native runner drains 32 per iteration and emits
normalized Message and Tick events while continuing native input polling.

The actor suite passed 28 tests / 6403 assertions in single-threaded and
multi-threaded modes. `jobs` and native `async-app` pass: input proceeds during
a long job, stale output is rejected, hits remain on the published tree, and
the accepted replacement is displayed before teardown.

## Frames and local text buffers

`clim-frame` arranges Pane providers with Split and Tabs trees. Placements use
logical edge rectangles and explicit safe insets; focus traversal visits visible
panes. Modal stacks restore focus, navigation history is bounded to 64 entries,
and close returns capture/acquisition cancellation, subscription release and
resource-destruction actions exactly once. The owning foot delivers these
actions. `accessibility` exposes roles, labels, values, actions, focus and bounds
as immutable data; a platform accessibility bridge remains deferred.

`clim-editor` is a byte-indexed immutable piece table, limited to 256 KiB per
document. Undo/redo retain at most 64 snapshots and 4 MiB of accounted document
bytes. `clim-editor-native` prepares ICU grapheme boundaries and validates UTF-8
at the explicit boundary. Replace/select reject stale analyses or interior
cluster positions. IME preedit is separate from committed text and creates one
undo step on commit. Save requests carry path, namespace revision, edit serial
and text; acknowledging an older edit cannot mark newer edits clean.

`editor` and `frame` acceptance tests passed, including combining marks,
Arabic composition/cancellation, stale ranges, undo/redo, bounded history,
resize/safe insets, keyboard focus, active-modal closure and repeated lifecycle.

`clim-document` compiles its adapter against actual `namespace_console/read`
and `helm/commit`. Save replaces only the text slot of an existing record,
preserves other slots, checks the local namespace revision and passes the
full feet revision into the atomic transaction. Missing records, conflicts and
protected destinations return diagnostics. The `document` acceptance test
passed against the isolated namespace fixture: edit/undo/save/readback,
conflicting stale save and protected system-record rejection.

`clim-meta` stores base/active registries, a monotonic dependency epoch, one
preview and diagnostics. Preview deeply prepares a display under the caller's
existing authority and rejects exceptions or presentation diagnostics. Activate
requires a preview of the current epoch; failed previews retain the active
registry. Revert restores the base. Recover bypasses custom tables and uses
generic presentation. Definition inspection retains provenance, scope, revision,
source reference and the exact resolution trace from the published occurrence.

The `meta` acceptance test passed for object/presenter/source inspection,
preview without activation, explicit activation, resolution, revert, failing
presenter isolation and generic recovery. `clim-source-tools` independently
contributes canonical Shrine type descriptors, a presenter, a typed command and
a direct source-location translator without owning a frame.

## Incremental publication and measured rendering

`clim-redisplay.patch-row` uses Reaver's actual structural ILC change rule.
`diff` matches stable sibling keys, skips equal shared records and reports old
and new world ink bounds; damage is clipped to the viewport. Reorders and
metadata changes conservatively replace a subtree. The Metal renderer uses full
redraw for correctness, batching primitives into one relocated arena and one
instanced draw. Immutable session states are deeply prepared before the next
iteration so lazy fields do not retain earlier frames.

`request/complete/hits` coalesce invalidations, reject stale dependency tokens
and publish a record with its traversal index atomically. Hits use the last
published record. `cache/get/put` provide a byte-budgeted LRU for prepared output;
keys must include every font, width, scale, registry and domain dependency.
The runner drains bounded input/mailbox batches and submits only dirty frames.

The live workbench reuses unchanged paragraphs, labels and presenter output.
The renderer caches immutable pane preparation and packed primitives from the
preceding frame and culls text outside pane clips. Native byte buffers pack
changed records and assemble each frame in reusable CPU storage, then upload
directly without a frame-sized PLAN bar or bridge payload serialization. Native opacity handles stay out
of the caches. `--profile workbench-perf` records separate interaction, layout,
preparation, packing and submission timings; see `perf/README.md` for the replay
and measurement limits.

The pure redisplay checks, native async publication and 1,200-frame differential
GPU soak passed. Performance budgets are not met; measurements, raw samples,
work counters and limitations are in [perf/README.md](perf/README.md).

## Workbench

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu --interactive workbench-app
```

The frame places an actual snapshot namespace browser and sandboxed PLAN
listener beside a local source editor, documentation and semantic inspector.
F5 evaluates the source buffer in the existing bootstrap listener. F6 invokes
the independently registered typed inspect command; F7 uses its direct
source-location translator. F8 explicitly saves to the test namespace. Native
IME supplies committed text, composition and selection; raw key presses never
become text. F2 is an explicit sample-insertion command for acceptance replay.
Modified Z/Y undo/redo, modified C/V copy/paste, arrows navigate visual carets,
Shift extends selection, Home/End move to document boundaries, pointer drag
selects, Tab traverses panes, scrolling moves the focused editor/documentation viewport, and F1 opens the command palette. Escape dismisses
an acquisition/palette or closes the frame. Resize and safe-area events relayout
logical panes. Display and caret geometry share paragraph source positions.

F4 explains the selected visible occurrence, including its executable presenter,
source, candidates, scope and dependencies. Click a presenter definition and use
F7 to edit its actual source. F9 compiles and previews the editor buffer in an
isolated registry; F10 activates the candidate set. F3 discovers/cycles views,
Ctrl-F6 opens a second textual semantic pane, and F1 resolves typed commands from
the current registry. F11 rolls back, Shift-F11 disables/enables stored overlay
definitions, and F12 enters independent recovery. Shift-F8 saves and exports the
overlay through the namespace authorization path.

The replacement M9 capstone connects source authoring, typed acquisition,
translation, self-inspection and durable overlays to this existing frame. Clean
startup installs only generic inspectors and editing tools. Dependency analysis,
its path command/translator, and the custom provenance presenter are authored
live from the source materials in `extensions/`. Follow
[`M9_OPERATOR.md`](M9_OPERATOR.md) for the exact sequence and saved-overlay launch
commands; [`M9_STATUS.md`](M9_STATUS.md) records acceptance results and limits.
The compiler adapter and `TryTimed` wrapper require Reaver commit `50d064b8` or
later and a fresh compiler session. Timed extension evaluation is cooperative;
it cannot preempt an arbitrary native call.

The independent `clim-source-tools` module contributes Shrine type descriptors,
presentation, typed command and translator without a frame definition. Its
source-location translator navigates to the represented source range; semantic
symbol-to-binding definition lookup across modules is not implemented.

Acceptance includes `workbench`, `workbench-app`, `workbench-lifecycle`, `editor`,
`frame`, `document`, `meta` and `ime-host`. Run clipboard acceptance through
`tools/clipboard.py` with the same Wisp/Reaver arguments; its macOS helper saves
and restores all pasteboard formats, including non-text data. Native accessibility
bridging, physical multi-touch/mobile verification and manual OS IME interaction
remain platform tests, not claims made by the normalized-event replay.

The initial workbench uses explicit immutable namespace snapshots, with updates
through Save. It does not silently create live subscriptions; a live foot supplies
the existing subscription endpoint and delivers frame teardown actions. Transient
focus, selection, composition, pointer motion and scroll do not call `helm/commit`.

Additional boundary checks passed: cropped editor pieces no longer retain
large discarded backing bars, modal focus traversal cannot escape its scope,
and exceptions from translator target validators become explicit invalid-target
diagnostics. Native keyboard commands decode USB keyboard-page usages while
preserving the original physical code in events; IME-consumed keys are ignored,
except the independent F12 recovery binding.

## Shader studio

The studio combines a material laboratory, an editable Metal notebook and a
3D exploded view of the real workbench's pane drawings:

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 900 --gpu --forbid-readback --interactive studio-app
```

Startup prepares the workbench's actual namespace and providers; that currently
includes roughly a minute of Foil initialization. The studio opens after this
snapshot is ready. The runner prints its isolated session directory.

- **Materials / F1:** sphere, torus and sculpted box; silver, ceramic, copper
  and iridescent presets; roughness, metallic and clear-coat sliders. Drag the
  preview to orbit, Shift-drag to move the light, and scroll to zoom. Space or
  the Play/Pause button freezes or resumes animation.
- **Notebook / F2:** click the source to edit. Cmd/Ctrl+Enter or Run Shader
  compiles it in the background. Successful compilation replaces the pipeline;
  a failure displays its source location and keeps the last good shader live.
  The Example button cycles copper waves, pearl and ink contours. The editor
  supports native text input, selection, arrow navigation, undo/redo and
  clipboard copy/paste. Cmd/Ctrl+S saves `src/notebook.saved.metal` in the printed
  session directory. Full compiler output is in `src/studio.diagnostics.txt`.
- **Workbench / F3:** orbit the six GPU layers, select a pane in the inspector,
  change separation, or isolate it. These are the five actual pane drawings
  plus status output, rendered at 1920×1120 and retained on the GPU. Pane
  contents are a startup snapshot; restarting refreshes them.

Escape leaves text editing, then closes the studio. The UI and preview render
at the window's physical pixel size, with input mapped from logical points.

`shaders/studio.metal` owns the 3D raymarcher, procedural studio environment,
GGX lighting, and ray/plane intersections for exploded layers. The notebook
edits `notebook_material(...)`; the three examples document its inputs and the
`studio_lighting(...)` helper. All draw commands, resource ownership, input and
pipeline swaps use the existing PLAN/no-gfx interface. `tools/studio.py` is a
bounded background compiler using Apple's `xcrun metal` and `metallib`; it
publishes immutable source revisions and atomic replies in the isolated session.
Closing the runner cancels an active compiler process. Failed or stale replies
cannot replace the current pipeline.

The CLIM renderer exposes `record-cached-load(..., load)` for the load-preserving
UI overlay, and `gpu-layer` for GPU-only isolated drawings. The workbench's
`snapshot(services)` uses the same providers/preparation as its live window,
without opening another window. No native handles enter the returned snapshot.

Validation commands (use `--session /tmp/enki-clim-SESSION` to reuse a prepared
compiler session):

```sh
python3 pkg/clim/tools/run.py studio-model
python3 pkg/clim/tools/run.py --gpu studio-gpu
python3 pkg/clim/tools/run.py --gpu --forbid-readback studio-layers
python3 pkg/clim/tools/run.py --gpu --forbid-readback studio-app
python3 pkg/clim/tools/run.py --gpu studio-snapshot
```

`studio-gpu` checks material/light/shape changes, separation and isolation,
compiler and pipeline failure preserving pixels, successful shader replacement, idempotent
reply handling and zero remaining native resources. It captures 600×380 BGRA8
sRGB images for inspection. Readback is confined to that test. `studio-app`
replays orbiting, sliders, notebook selection/navigation, all three tabs and pane
isolation without readback. The window acceptance test also checks that opening
a window attaches its native input host before any caller reads the surface ID.

## Workbench explosion demo

`explode-app` boots into the ordinary, editable workbench. **F3** lifts its
current five panes and status output into an exploded 3D view; F3 again brings
them back and restores editing. Escape also reassembles from the exploded view.
The window title carries the shortcut, so there is no separate studio screen.

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 900 --gpu --forbid-readback --interactive explode-app
```

Every explosion captures the current pane drawings into GPU buffers once.
While exploded, editing is suspended; reassembly restores the same workbench
state. Resizing during the animation is applied to the live layout on return.
The 750 ms camera/separation animation runs in Metal from absolute monotonic
seconds in the uniforms, together with the toggle timestamp and starting/target
amounts. No per-frame delta integration, CPU pane transforms, or readback is
involved. Pressing F3 mid-transition reverses continuously.

`explode-model` tests absolute timing and reversal; `explode-gpu` compares flat,
intermediate, exploded and reassembled pixels, including shifted absolute
clocks. `explode-app` replays explosion/reassembly, evaluates in the restored
workbench, captures it again, and checks cleanup while still exploded. Run the
latter with `--gpu --forbid-readback`.

## Namespace Time Machine

`time-machine-app` presents six actual namespace revisions as a perspective
stack. The isolated demo workspace is created through revision-checked
`helm/commit` calls: create, edit, add a nested shader, change a palette, delete,
and restore. Browsing reads the retained assertion histories at each epoch;
it does not replay writes or change the current namespace. The data adapter
compiles all its services together, once, rather than compiling separate readers.
It still incurs the cold Foil compilation described above.

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu --forbid-readback --interactive time-machine-app
```

- Click a timeline entry, use the arrow keys, or scroll to travel through time.
  Home selects the first revision; End or Escape returns to the present.
- Click a child to inspect it; Backspace or **< UP** returns to its parent.
  Tab selects a child and Enter opens it. PgUp/PgDn page through child rows.
- The selected path survives revision changes. Future and deleted paths remain
  listed so their absence can be inspected. Field markers show added (`+`),
  removed (`-`), changed (`~`), and unchanged (`=`) values against the preceding
  revision. Change detection compares pinned values, even when previews clip.

This is a read-only browser of an isolated demo history, not a connection to a
running Shrine world. It is bounded to six revisions, 40 direct children per
path, and previews of the first three of up to 20 record slots. Native logical
resize events are decoded before hit testing. The six 2x-resolution page buffers
are rebuilt only when the path or child page/selection changes. Timeline motion
uses absolute-time shader uniforms and bilinear GPU sampling, with no readback.
`run-with` accepts a history provider `[versions readPage root ...]` for another
history; the bundled provider confines reads to its demo subtree.

Acceptance tests: `time-machine-data` verifies actual epoch reads, tombstones,
restoration and historical directories; `time-machine-model` verifies path
stability, field diffs, reversal and scaled input; `time-machine-gpu --gpu`
compares frames at fixed absolute timestamps; `time-machine-app --gpu --forbid-readback` replays native navigation and verifies buffer reuse and cleanup.

For a persistent production Shrine namespace with live definitions, commits, MCP
and subscriptions, use the [live world launcher](WORLD.md). The `run.py` demos
remain isolated acceptance fixtures.

## M10 material desktop

The shared component specimen and real Shrine workbench now use separated
component geometry, interaction state and programmable material paint. See
[M10_OPERATOR.md](M10_OPERATOR.md) for launch and shader authoring,
[M10_API.md](M10_API.md) for component contracts,
[M10_MATERIAL_ABI.md](M10_MATERIAL_ABI.md) for the actual Metal ABI, and
[M10_STATUS.md](M10_STATUS.md) for acceptance evidence and limitations.
