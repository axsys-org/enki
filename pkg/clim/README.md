# Shrine semantic interface

This directory implements the PLAN side of `shrine-clim-spec.md`. See
[GAPS.md](GAPS.md) for the inspected repository mapping and acceptance ledger.

The current executable portion is the immutable drawing algebra and exact
2D geometry. It is not yet a graphical playground or a complete M0 renderer.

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
