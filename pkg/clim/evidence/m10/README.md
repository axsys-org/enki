# M10 candidate visual baselines

These are **actual Metal renderer captures**, not HTML, generated artwork or
recolored images. RGB readback is linear RGBA8; `tools/ui-captures.py` applies the
sRGB transfer function once and writes lossless PNG. UI geometry is logical;
scale controls the real render target and transform.

- `ui-{wireframe,bevel,workshop}-{1,2}.png`: same 1280×800 layout, at 1×/2×.
- `ui-fractional.png`: 1.5×, 1920×1200 physical pixels.
- `ui-narrow-{1024,800}.png`: actual narrower allocations.
- `ui-{Collections,Windows,Paint,popup,selection}.png`: live component states.
- `crop-*.png`: unscaled native-pixel crops, including selection, table header,
  scrollbar, focus, title and button states.
- `ui-shader-{before,after,failed,recovery}.png`: actual newly authored shader,
  compiler error with last good material retained, and built-in recovery.
- `ui-authored.png`: isolated material output used by the pixel-change assertion.
- `workbench-{wireframe,bevel,workshop}.png`: one snapshot of a fresh **real
  Shrine world**, painted by each theme, including actual namespace definitions.
- `workbench-before.png`: pre-retrofit capture made at the start of this task.
  Its older fixture content differs from the later live-world captures; it is
  historical evidence, not a same-content pixel comparison.

Reproduce with `ui-gpu`, `ui-authoring`, and a fresh `tools/world.py --check`,
then pass each printed session/world directory to `tools/ui-captures.py`.
Use the pinned Nix DejaVu font. Time is fixed to zero for captures; native UI
animation uses monotonic frame time during interaction. 2× and fractional images
are rendered in two exact vertical strips to respect PLAN's immutable-natural
size limit, then joined without resizing or interpolation.

## Review status

Human/designated visual reviewer: **pending**. These files must not be promoted
to approved goldens automatically. The spec's required 0/1/2 scores are not yet
assigned by a human reviewer:

| Criterion | Review |
|---|---|
| Articulation | Pending |
| Hierarchy | Pending |
| Density | Pending |
| Craft | Pending |
| Behavior | Pending native operator review |
| Paint independence | Automated geometry/pixel checks pass; human review pending |
| Workbench integration | Automated semantic replay passes; human review pending |

The agent inspected the actual captures while implementing the UI. That is not
human approval. For future GPU comparisons, use exact geometry/state assertions
and inspect any visual difference; allow at most 2/255 per channel for isolated
rasterization differences and require review if over 0.5% of pixels differ.
There is no automatic baseline update on failure.
