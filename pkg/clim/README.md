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
`transform`, `clip`, `opacity`, `bounds`, and `commands`. Paths use tagged
`Move`, `Line`, `Quadratic`, `Cubic`, and `Close` segments. Colors are straight
RGBA scalar tuples in linear light; native compositing must premultiply and
use linear render targets, converting at presentation. Clips are rectangles
in their local coordinate space. Nested transforms can produce affine clips.

Bounds use the control-point hull for curves and conservatively inflate
strokes for caps and miter limits. Drawing order is retained. `commands`
brackets opacity with `BeginLayer`/`EndLayer`: the backend must composite an
isolated layer once. It cannot push alpha into overlapping children.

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
dashes. Opacity currently reads back its isolated layer before re-uploading,
so this is a correctness reference, not a performance claim. Device failure
is reported as a native error; automatic device recreation remains pending.
Native resource caching and performance work belong to the later retained
renderer. The 64-live-GPU-heap Metal limit includes closed heaps retained by
ranges or submitted work, and is checked before entering the native library.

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
