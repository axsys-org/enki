# M10 material ABI v1

A trusted local source defines:

```metal
float3 ui_material(UiMaterial p) {
    float hatch = step(.5f, fract((p.local.x + p.local.y * .63f) / 9.0f));
    return mix(p.base.rgb, float3(.12f, .28f, .42f), hatch * .38f);
}
```

This hatch is the acceptance test's newly authored variation. It is compiled by
Apple's actual Metal compiler and loaded as a real no-gfx pipeline. Source is
not a preset selector. The whole renderer template and source digest identify a
compiler cache entry; device-owned PSOs are created in their window's device.
Changing ordinary uniforms does not compile source or rebuild a pipeline.

`UiMaterial` contains `float2 uv`, `local`, `size`, `float4 base`, and floats
`scale`, `theme`, `flags`, `edge`, `grain`, `time`, `age`, `seed`, `custom`.
UV is normalized local position; local/size are logical pixels. `base.rgb` and
the returned RGB are **linear**, straight color; the renderer applies base alpha
and produces premultiplied output. Glyph and icon coverage stay in their normal
paths. A material cannot displace geometry, expand its hit region or evade the
existing clips. The built-in renderer separately owns edge and focus coverage.

The packed SurfacePaint payload is 16 float32 values:

| Index | Meaning |
|---|---|
| 0 | Theme: 0 Wireframe, 1 Bevel, 2 Workshop |
| 1 | State bits |
| 2 | Edge intensity, 0–2 |
| 3 | Grain scale, integer 1–16 |
| 4 | Local time offset; frame absolute time is added by the renderer |
| 5 | Monotonic transition start; negative means immediate/static |
| 6 | Deterministic seed |
| 7 | Device scale |
| 8 | Authored material enable |
| 9–15 | Reserved, zero |

Bits: disabled=1, pressed=2, selected=4, hover=8, focus=16, checked=32,
mixed=64, invalid=128, active=256, expanded=512, animated=1024.

The theme row is `[id revision mode parameters rules source]`. Resolution is
exact part/role/state, subtree/role, generic role, base theme. Rule order breaks
ties deterministically. Parameter controls are generated from the declared
integer schema. Wireframe uses neutral fills and physical hairlines; Bevel adds
directional edge lighting; Workshop adds deterministic grain and a bounded light
band on the visible preview tile. Hidden previews do not advance animation.
`age` is computed from frame time minus the occurrence transition start.
Hover/press entry uses a 120 ms transition in Bevel/Workshop; Wireframe is
immediate. `reduced-motion` disables preview and state animation. Absolute time is a frame uniform;
it does not trigger layout or shaping.

Source is capped at 32 KiB. ABI validation rejects preprocessor directives,
resource declarations, loops and kernel/vertex/fragment entry declarations.
The compiler has a bounded process deadline and an eight-entry binary cache.
Disk artifacts retain the current, rollback, candidate and newest revision only.
These restrictions are **not** a security sandbox or a GPU cancellation guarantee:
only trusted local/explicitly authorized source is supported.

Compile creates an isolated preview PSO. Activate transfers ownership to the
window; failure retains the last good material and displays the real diagnostic.
Rollback swaps the previous definition/revision. F12 restores built-in pipelines.
Replacement happens after the renderer's completion fence. Window close releases
both active and candidate pipelines. The 100-cycle test checks native resource
counts return to zero.

Portable V2 preferences are dependency-free data pins encoded in bounded hex.
The decoder rejects code dependencies/laws, oversized data and invalid schema
values. V1 decimal-header preferences remain readable. Serialized themes contain
no native handles. Source trust is separate from deserialization.
