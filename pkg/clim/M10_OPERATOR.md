# M10 operator guide

Run from the enki checkout with the adjacent Reaver checkout containing
`src/reaver/bytebuffer.rvr`.

```sh
# Shared component specimen, real Metal window, direct Retina presentation.
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu --interactive ui-app

# Fresh real Shrine namespace and the actual M9 workbench.
nix develop --command python3 pkg/clim/tools/world.py \
  --world .worlds/m10-workbench --port 8145
```

Reusing the world directory resumes its persisted namespace. A fresh directory
loads the current workbench closures; an already-running old world retains its
persisted program. Keep the same port when resuming. Do not point acceptance
checks at an interactive world.

1. In the specimen, use the four tabs or sidebar categories. Toggle checkboxes,
   radio choices and segments; drag or page the range controls. Tab traverses
   controls, Enter/Space activates, Escape dismisses transient surfaces. Disabled
   actions report a reason. The Collections tab has 10,000 virtualized records;
   click Name to reverse sorting and drag its proportional scrollbar.
1. In Windows, drag either title tab to raise/move its window, resize the active
   utility with its grip, and open a confirmation or context menu. Drag in the
   marquee region, then drag the object toward the drop target. Hover Help for
   a tooltip; click it for a popover.
1. In the workbench, expand the real authority and `/app` rows. Select a source
   definition and use Source/F7. Commands/F1 and Inspect/F6 use the existing
   typed-command route. F3 cycles presentation views, F4 shows provenance;
   Ctrl-F6 opens the second semantic view. Drag pane splitters and scrollbars.
1. Select editor text and start a typed command. Open Paint or Shift-F2.
   F2 switches Wireframe → Bevel → Workshop. Escape closes paint while keeping
   the underlying editor and acquisition. The original M9 operator flow remains
   in `M9_OPERATOR.md`; all its extension keys remain available outside paint.
1. Alt-click a visible component to inspect its paint role. Pick a role/scope
   and edit a schema-generated parameter. Subtree scope applies to the picked
   component and its current descendants. Without a picked component it applies
   to the selected role. Session/window scope covers this demonstration window.
1. Replace the source with the hatch function in `M10_MATERIAL_ABI.md`. Use
   Compile & preview, inspect the isolated tile, then Activate. Try subtree
   activation, then session activation. Text and hit geometry stay unchanged.
1. Replace the return expression with `missing_symbol`, Compile, and observe the
   real compiler diagnostic. The previous material stays active. Rollback swaps
   the previous material. F12 restores built-in Wireframe independently of source.
1. Save from the toolbar. In a real world this commits
   `/<authority>/app/appearance/theme`; inspect that ordinary namespace record.
   Restart the same world to reload it. Only a source with a matching local
   trust receipt is automatically recompiled. A source edited elsewhere needs
   an explicit Compile action.

## Automated checks and captures

```sh
# Each command uses its own session unless --session is supplied. Never share
# a session concurrently. Reuse the printed /tmp/enki-clim-* path serially.
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu ui-gpu
python3 pkg/clim/tools/ui-captures.py /tmp/enki-clim-SESSION

# Run the complete serial M10 suite, including gesture and resize regressions.
nix develop --command python3 pkg/clim/tools/ui-check.py
# ui-authoring requires --gpu to run the asynchronous compiler adapter.
# ui-performance supports --profile --measure-memory --forbid-readback.

nix develop --command python3 pkg/clim/tools/world.py \
  --world .worlds/m10-check --port 8144 --check
# Repeat the exact command to check durable restart.
```

Screenshots under `evidence/m10` are actual GPU output, converted from linear
RGBA8 to sRGB PNG. They are candidate baselines, not human-approved goldens.
See `M10_STATUS.md` for gate results, measurements and remaining acceptance work.
