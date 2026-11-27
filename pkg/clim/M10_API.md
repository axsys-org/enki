# M10 shared desktop components

The component toolkit is ordinary Reaver/PLAN data. Native resources belong to
`clim-runner` / `clim-window`, never to persisted components or themes.

## Contracts and ownership

`clim-ui-chrome` defines these rows:

- Component: `[key kind label config children semantic]`.
- Measured: `[component desiredWidth desiredHeight shaped children]`.
- Geometry: `[key kind bounds clip parts children semantic config]`.
- Part: `[occurrenceKey role rect clip z semantic hitPolicy content]`.

Keys identify occurrences, not shared values. `control` constructs a leaf;
`component` constructs a container. Configuration is a key/value row. `measure`
receives a text measurer and bounded width/height. `arrange` receives an exact
rational allocation and ancestor clip. Child allocations use `config.rect`.
`parts`, `nodes`, and `hit` operate on the arranged result. Rectangles use
`clim-geometry` edge coordinates, not floating-point host widget coordinates.
Painter order and hit order agree. Occluding surfaces block hits beneath them.

`clim-ui-metrics` owns desktop/touch metric tokens. Paint definitions cannot change
these tokens. Rectangular borders have explicit top/right/bottom/left widths;
edge quads do not overlap at corners. Hairlines have physical-pixel coverage.
There are no undeclared shadow outsets in this milestone.

`clim-ui-controls.reduce(state, geometry, normalizedEvent)` returns
`[state intents]`. State contains focus, hover, capture, popup stack position and
local values. Press/release activation, cancellation, disabled rejection, range
dragging, keyboard traversal, modal isolation and focus restoration live here.
Intents include Activate, Select, Change, RangeDown, Split, Move, Resize,
Marquee and MenuAction. Domain adapters interpret these intentions; the reducer
never commits a namespace or invokes a command handler itself.

`clim-ui-editor` adapts the existing `clim-editor` piece table, ICU boundaries,
HarfBuzz paragraph layout, native text sessions and clipboard. Editors remain
in local state across repainting. Labels use grapheme-safe elision. Multiline
fields clip at their declared boundary; selection and caret use paragraph
geometry. Native IME layout is supplied through the existing TextLayout action.

## Retention and repainting

`clim-ui-app.with-ui` owns fonts and supplies initialize/transition/prepare.
A prepared specimen contains state, geometry, drawing, retained entries, extent,
layout/shaping counters, native input routing and per-component paint cache.
Unchanged component descriptions reuse measured geometry and shaped text.
Unchanged paint signatures reuse drawings. Full GPU repaint remains the backend
strategy; retained data avoids redoing unrelated semantic/layout work.

The 10,000-row collection generates only visible rows plus two overscan rows.
Table columns are geometry, not spaces in a label. The specimen demonstrates
independent split-button regions, range tracks/thumbs, overlapping movable
windows, clipping, menus, popup/modal dismissal, a nested horizontal viewport,
selection marquee and drag preview/drop indicator.

## Workbench adapter

`clim-ui-workbench` wraps the actual M9 controller. Toolbar actions become the
existing physical-key command routes. Namespace content, presentations,
translators, source editing, acquisition, extension compilation, subscriptions,
and revision-checked commits remain owned by the M9 controller and Shrine.
Splitters change `clim-frame` ratios; scrollbars change existing pane offsets.
Semantic records retain their identity and receive shared material surfaces.
The wrapper keeps the underlying editor and acquisition alive while paint is open.

Theme definitions save through the ordinary world document API at
`/<authority>/app/appearance/theme`. Local compiler trust is a separate source
SHA256 receipt. Reloaded source is automatically compiled only when that exact
source was previously requested locally. Other source requires Compile.

## Architecture departures and limits

- The specimen uses a deterministic allocation provider rather than introducing
  a second general constraint solver. It uses the repository's exact geometry,
  clipping, paragraph and native event contracts.
- The compiler mailbox follows the existing shader studio's file-based host
  boundary. Compilation runs in a separate host thread/process, not in the
  namespace event loop.
- Session and window scope coincide in the single-window demonstrations.
  Subtree overrides record the stable descendant occurrence keys present when
  picked; newly added descendants require picking the subtree again.
- Full GPU redraw and synchronous completion remain. CPU preparation and
  submission/wait are measured; GPU timestamp and end-to-end latency telemetry
  are not available through the current no-gfx interface.
- No accessibility platform adapter or custom native window manager is added.
  The specimen's windows are internal to one native surface.
