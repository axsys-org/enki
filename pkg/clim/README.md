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
