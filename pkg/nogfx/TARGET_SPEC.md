# no-gfx through PLAN primops

Status: implemented. [README.md](README.md) describes build, tests and current
platform/lifetime boundaries. The catalog remains the concrete interface
contract; the architecture and acceptance sections below preserve the design
rationale. The flake pins `axsys-org/no-gfx` at
`cfec2c1d69ce5383c7fbaf76c7aff1b22a536f54` and builds its three native libraries
on aarch64-darwin and x86_64-linux. ARM Linux has registered unavailable stubs.

[Mutable byte buffers](../plan/BYTEBUFFER_SPEC.md) supply independent CPU
primops and direct buffer uploads; the upload operations are cataloged below.

## Surface and calling convention

Use op-set 83, following the existing [Mesa bridge](../mesa/README.md).
Expose one named operation per public function, grouped as `Gfx...`,
`Input...`, and `Font...`. Preserve the low-level surface, then provide PLAN
convenience functions for descriptors, frames and text rendering.

Every operation takes `(handles, data)` and returns `[status, data, handles]`.
`handles` is a shallow row of typed resource wormholes; `data` is normal PLAN
data. Nested descriptors refer to entries in the handle row with explicit
`[1, index]` / `[0]` variants. Native pointers never become numeric object
IDs. Use structured failures `[domain code diagnosticBar]`, preserving native
status codes and distinguishing unavailable features from invalid arguments.

For evaluator-local calls, the descriptor has `argc=2`, `strict_mask=0`,
`deep_mask=0b10`, `host_mask=0`, `caps_mask=0b01`, `host_effect=true` and
`coord=false`, as Mesa does. Graphics resource operations, input operations
and waits instead use `coord=true` and an executor service. RPLAN mode gates
all native calls. Replies containing
handles require host observation; ordinary normalization, hashing and Save
must continue to reject them. Known-op and interpreted dispatch must agree.

Append entries after the existing op table without changing any established
index. First replace the current `pl_nops - PL_MESA_OP_COUNT` tail assumption
in `pkg/plan/src/op.c` with explicit family ranges (or generated lookup
buckets); otherwise appending graphics entries silently breaks Mesa lookup.
Keep operation names registered on unsupported builds, returning unavailable.

## Primop catalog

These op-set-83 names are registered in `pl_ops` through `include/ops.def`.
Every name below has exactly two PLAN arguments:

```text
Name(handles, data) -> [0, result_data, result_handles]
                   | [1, [domain, code, diagnostic_bar], []]
```

The tables spell out those two arguments and the successful result. `unit`
means `0` result data and no result handles. `value; -> Type` means that value
plus a new handle of that type; `-> Type` alone means result data `0`. Names
in the handle column specify positional types, not ordinary PLAN data.
`!` closes that handle and every alias on success; other inputs are borrowed.
Close is logically immediate, with physical destruction deferred as described
below. Empty rows are nat `0`. Errors return no new handles; already-performed
native effects are not rolled back.

`refs...` means additional handles used by nested records. `ref` is an index
into the entire input handle row, including the fixed leading handles.
`opt(ref)` is `[0]` for absent or `[1, index]` for present. The same tagged
option encoding applies to other optional values. `root` is an optional
reference to a `GpuRange`. `surface`, pointer/session/gesture IDs and request
IDs are native integer identifiers scoped to an `InputHost`, not pointers;
each call checks the owning host. `bar` is bytes followed by sentinel byte 1,
interpreted as a little-endian natural. Operation names are ordinary cord
naturals without a sentinel.

All graphics resource operations and all input operations except
`InputNoRange` and `InputNow` run through the UI/graphics owner as coordination
effects. `GfxDefault*`, `GfxGetBackend`, `GfxGetTextureFormatInfo`,
`InputNoRange`, `InputNow`, and `TextAnalyze` are evaluator-local. Font
operations are evaluator-local host effects with serialized access to each font
context. Timeline/idle waits park the caller until completion while the UI owner
continues processing work.

### Graphics defaults

Each operation has handles `[]`, data `[]`, and returns the named descriptor
as normal data with no handles. Every row maps to the identically named
`nogfx_default_*` function. Defaults containing required absent handles are
templates that must be completed before use.

| Primop | Result descriptor |
| --- | --- |
| `GfxDefaultSubmitDesc` | `SubmitDesc` |
| `GfxDefaultDeviceDesc` | `DeviceDesc` |
| `GfxDefaultTextureDesc` | `TextureDesc` |
| `GfxDefaultRenderViewDesc` | `RenderViewDesc` |
| `GfxDefaultTextureDescriptorDesc` | `TextureDescriptorDesc` |
| `GfxDefaultTextureCopyDesc` | `TextureCopyDesc` |
| `GfxDefaultSamplerDesc` | `SamplerDesc` |
| `GfxDefaultBlendState` | `BlendState` |
| `GfxDefaultColorTargetDesc` | `ColorTargetDesc` |
| `GfxDefaultRasterizationState` | `RasterizationState` |
| `GfxDefaultViewport` | `Viewport` |
| `GfxDefaultScissor` | `Scissor` |
| `GfxDefaultStencilFaceState` | `StencilFaceState` |
| `GfxDefaultDepthStencilState` | `DepthStencilState` |
| `GfxDefaultShaderStage` | `ShaderStage` |
| `GfxDefaultGraphicsPsoDesc` | `GraphicsPsoDesc` |
| `GfxDefaultMeshPsoDesc` | `MeshPsoDesc` |
| `GfxDefaultColorAttachment` | `ColorAttachment` |
| `GfxDefaultDepthAttachment` | `DepthAttachment` |
| `GfxDefaultStencilAttachment` | `StencilAttachment` |
| `GfxDefaultRenderingDesc` | `RenderingDesc` |

### Graphics devices, memory and pipelines

Names map directly from `nogfx_snake_case` to `GfxPascalCase`, except the
error callback adapter described after the table.

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `GfxGetBackend` | [] | [] | backend enum |
| `GfxGetTextureFormatInfo` | [] | [format] | TextureFormatInfo |
| `GfxSetErrorCallback` | [] | [enabled] | unit; enable diagnostic capture for this caller's graphics session |
| `GfxCreateDevice` | [refs...] | [opt(DeviceDesc)] | -> Device |
| `GfxDestroyDevice` | [Device!] | [] | unit |
| `GfxGetDeviceCaps` | [Device] | [] | DeviceCaps |
| `GfxSupportsTextureFormat` | [Device] | [format, usage] | boolean |
| `GfxGetDrawableExtent` | [Device] | [] | [width, height] |
| `GfxSetSwapchainFormat` | [Device] | [format, color_space] | unit |
| `GfxCreateTimelineSemaphore` | [Device] | [initial_value] | -> Timeline |
| `GfxDestroyTimelineSemaphore` | [Timeline!] | [] | unit |
| `GfxTimelineCompletedValue` | [Timeline] | [] | completed value |
| `GfxWaitTimeline` | [Timeline] | [value] | unit after completion |
| `GfxWaitIdle` | [Device] | [] | unit after completion |
| `GfxAcquire` | [Commands] | [] | [extent, opt(output_view_index)]; -> FrameView when nonempty |
| `GfxSubmitAndPresent` | [Device, refs...] | [SubmitDesc] | unit; acceptance, not GPU completion |
| `GfxCreateGpuHeap` | [Device] | [byte_count, memory_type] | -> GpuHeap |
| `GfxDestroyGpuHeap` | [GpuHeap!] | [] | unit |
| `GfxGpuRangeOf` | [CpuGpuRange] | [] | -> GpuRange retaining the same allocation |
| `GfxGpuHeapRange` | [GpuHeap] | [] | -> GpuRange covering the heap |
| `GfxCreateTextureHeap` | [Device] | [byte_count] | -> TextureHeap |
| `GfxDestroyTextureHeap` | [TextureHeap!] | [] | unit |
| `GfxGetTextureSizeAlign` | [Device] | [TextureDesc] | [size, alignment] |
| `GfxCreateTexture` | [Device, TextureHeap] | [TextureDesc, offset] | -> Texture; initially uninitialized |
| `GfxDestroyTexture` | [Texture!] | [] | unit |
| `GfxCreateRenderView` | [Texture] | [opt(RenderViewDesc)] | -> RenderView |
| `GfxDestroyRenderView` | [RenderView!] | [] | unit; rejects borrowed FrameView |
| `GfxCreateTextureDescriptorHeap` | [Device] | [capacity] | -> TextureDescriptors |
| `GfxDestroyTextureDescriptorHeap` | [TextureDescriptors!] | [] | unit |
| `GfxWriteTextureDescriptor` | [TextureDescriptors, Texture] | [index, type, opt(TextureDescriptorDesc)] | unit |
| `GfxCopyTextureDescriptors` | [TextureDescriptors source, TextureDescriptors destination] | [source_index, destination_index, count] | unit |
| `GfxCreateSamplerDescriptorHeap` | [Device] | [capacity] | -> SamplerDescriptors |
| `GfxDestroySamplerDescriptorHeap` | [SamplerDescriptors!] | [] | unit |
| `GfxWriteSamplerDescriptor` | [SamplerDescriptors] | [index, opt(SamplerDesc)] | unit |
| `GfxCopySamplerDescriptors` | [SamplerDescriptors source, SamplerDescriptors destination] | [source_index, destination_index, count] | unit |
| `GfxCreateGraphicsPso` | [Device] | [GraphicsPsoDesc] | -> Pso |
| `GfxCreateMeshPso` | [Device] | [MeshPsoDesc] | -> Pso |
| `GfxCreateComputePso` | [Device] | [ShaderStage] | -> Pso |
| `GfxDestroyPso` | [Pso!] | [] | unit |

`GfxSetErrorCallback` installs a native capture callback on the owner thread
for each serviced call, restoring the default callback afterward (upstream has no callback getter). It accepts
no PLAN function pointer. Capture is enabled by default; errors always retain
their diagnostic even when queued notifications are disabled. Drain queued
diagnostics with `GfxPollErrors` below. Fatal native aborts remain fatal.

### Graphics commands

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `GfxCreateCommandPool` | [Device] | [queue_index] | -> CommandPool |
| `GfxDestroyCommandPool` | [CommandPool!] | [] | unit |
| `GfxResetCommandPool` | [CommandPool] | [] | unit; invalidate old Commands; reject pending submissions |
| `GfxBeginCommands` | [CommandPool] | [] | -> Commands |
| `GfxEndCommands` | [Commands] | [] | unit; transition to executable |
| `GfxSubmit` | [Device, refs...] | [SubmitDesc, queue_index] | unit; acceptance, not GPU completion |
| `GfxSetTextureDescriptorHeap` | [Commands, TextureDescriptors] | [] | unit |
| `GfxSetSamplerDescriptorHeap` | [Commands, SamplerDescriptors] | [] | unit |
| `GfxInitializeTexture` | [Commands, Texture] | [] | unit |
| `GfxCopyMemory` | [Commands, GpuRange source, GpuRange destination] | [] | unit |
| `GfxCopyMemoryToTexture` | [Commands, GpuRange source, Texture destination] | [opt(TextureCopyDesc)] | unit |
| `GfxCopyTextureToMemory` | [Commands, Texture source, GpuRange destination] | [opt(TextureCopyDesc)] | unit |
| `GfxBarrier` | [Commands] | [before_stage, before_access, after_stage, after_access] | unit |
| `GfxWriteTimestamp` | [Commands] | [stage] | -> Timestamp; owns the native CPU destination |
| `GfxReadTimestamps` | [CommandPool] | [] | unit; marks that pool's completed Timestamp values readable |
| `GfxBeginRenderPass` | [Commands, refs...] | [RenderingDesc, flags] | unit |
| `GfxEndRenderPass` | [Commands] | [] | unit |
| `GfxSetViewport` | [Commands] | [Viewport] | unit |
| `GfxSetScissor` | [Commands] | [Scissor] | unit |
| `GfxSetDepthStencil` | [Commands] | [DepthStencilState] | unit |
| `GfxBindPso` | [Commands, Pso] | [] | unit |
| `GfxDraw` | [Commands, refs...] | [root, vertex_count, instance_count, first_vertex, first_instance] | unit |
| `GfxDrawIndexed` | [Commands, GpuRange indices, refs...] | [root, index_type, index_count, instance_count, first_index, vertex_offset, first_instance] | unit |
| `GfxDrawIndirect` | [Commands, GpuRange arguments, refs...] | [root, draw_count, stride] | unit |
| `GfxDrawIndexedIndirect` | [Commands, GpuRange indices, GpuRange arguments, refs...] | [root, index_type, draw_count, stride] | unit |
| `GfxDispatch` | [Commands, refs...] | [root, group_count] | unit |
| `GfxDispatchIndirect` | [Commands, GpuRange arguments, refs...] | [root] | unit |
| `GfxDrawMeshlets` | [Commands, refs...] | [root, group_count] | unit |
| `GfxDrawMeshletsIndirect` | [Commands, GpuRange arguments, refs...] | [root, draw_count, stride] | unit |

Render attachments accept both owned `RenderView` and unexpired `FrameView`.
Command resources are retained through GPU completion. Duplicate aliases in
the input row are allowed where the native operation permits aliasing; lock
each distinct control block once. Data references can reuse one handle index.

### Input and SDL host adapter

`InputX` maps to `si_x`; `InputSdlX` maps to `si_sdl_x`.
Native `SI_*` status failures use the error branch of the common reply.
Clipboard acceptance returns unit; its eventual result is a clipboard event.

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `InputNoRange` | [] | [] | [18446744073709551615, 18446744073709551615] |
| `InputSdlCreate` | [] | [flags] | -> InputHost; host service initializes SDL video |
| `InputSdlDestroy` | [InputHost!] | [] | unit; leaves windows alive |
| `InputSdlAttach` | [InputHost, Window] | [] | surface ID |
| `InputSdlDetach` | [InputHost] | [surface] | unit |
| `InputSdlWindow` | [InputHost] | [surface] | opt(output_window_index); -> Window alias if attached |
| `InputSdlSurface` | [InputHost, Window] | [] | surface ID, or 0 if unattached |
| `InputSdlFeed` | [InputHost, SdlEvent] | [] | handled boolean |
| `InputSdlFailed` | [InputHost] | [] | boolean |
| `InputPoll` | [InputHost] | [] | [batch_id, events]; copies payloads, leaves native batch outstanding |
| `InputConsume` | [InputHost] | [batch_id, count] | unit; rejects stale batch or excess count |
| `InputCapture` | [InputHost] | [surface, pointer_id, enabled] | unit |
| `InputRawPointer` | [InputHost] | [surface, enabled] | unit |
| `InputCursor` | [InputHost] | [surface, cursor] | unit |
| `InputTextOpen` | [InputHost] | [surface, TextState] | unit |
| `InputTextClose` | [InputHost] | [surface, session_id] | unit |
| `InputTextAck` | [InputHost] | [surface, session_id, epoch, revision] | unit |
| `InputTextLayout` | [InputHost] | [surface, TextGeometry] | unit |
| `InputTextKeyboard` | [InputHost] | [surface, visible] | unit |
| `InputClipboardRead` | [InputHost] | [surface, request_id, mime_bar] | unit |
| `InputClipboardWrite` | [InputHost] | [surface, request_id, mime_bar, bytes_bar] | unit |

After partial consume, the next poll returns the remaining events with a new
batch ID; copied old rows remain ordinary valid data. Only the most recent
batch can be acknowledged. `SI_SDL_PUMP` selects managed mode: input polling
pumps the backend and Enki handles remaining events such as quit. With flags
0, manual mode exposes owned `SdlEvent` handles through `InputNextSdlEvent`
below, so even platform-private SDL events can be fed without exposing raw
pointers or defining a second SDL union ABI. Do not feed events twice.

### Font lifecycle and queries

`FontX` maps to `sf_x`. `mode` is 0 to copy the complete result into normal
PLAN data and release its native owner, or 1 to return a typed `FontResult`
handle retaining that owner. In the table, `R(Type)` means the normal `Type`
value for mode 0, or `[kind, count]; -> FontResult` for mode 1. Count is the
top-level item count, byte length for Bytes, and 1 for a scalar record.
The result kinds are cord nats: `FaceInfo`, `Coverage`, `Bytes`, `MetricRun`,
`Carets`, `Run`, `Path`, `EncodedRun`. All native errors preserve `SF_*` codes.

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `FontCreate` | [] | [] | -> FontContext |
| `FontDestroy` | [FontContext!] | [] | unit; retire after descendants are released |
| `FontBuildId` | [FontContext] | [] | UTF-8 build ID bar |
| `FontRelease` | [FontResult!] | [] | unit |
| `FontOpenFace` | [FontContext] | [font_bytes_bar, collection_index] | -> Face; copies font bytes |
| `FontCloseFace` | [Face!] | [] | unit; existing Fonts retain native face |
| `FontOpenFont` | [Face] | [opt(FontConfig)] | -> Font |
| `FontCloseFont` | [Font!] | [] | unit |
| `FontGetFaceInfo` | [Face] | [mode] | R(FaceInfo) |
| `FontFaceCoverage` | [Face] | [mode] | R(Coverage) |
| `FontFaceTable` | [Face] | [opentype_tag, mode] | R(Bytes) |
| `FontFontMetrics` | [Font] | [] | Metrics |
| `FontGetGlyphMetrics` | [Font] | [glyph_ids, mode] | R(MetricRun) |
| `FontGlyphCarets` | [Font] | [direction, glyph_id, mode] | R(Carets) |
| `FontMapGlyphs` | [Font] | [characters] | glyph ID row, preserving order |
| `FontShape` | [Font] | [ShapeRequest, mode] | R(Run) |
| `FontOutline` | [Font] | [glyph_id, mode] | R(Path) |
| `FontEncodeGlyphs` | [Font] | [EncodeOptions, glyph_ids, mode] | R(EncodedRun) |
| `FontEncodePath` | [FontContext] | [Path, units_per_em, mode] | R(EncodedRun) |
| `FontShaderSource` | [FontContext] | [format_id_bar, language, stage, mode] | R(Bytes) |

### Additional bridge primops

These operations supply the pointer access, window ownership and result
inspection needed to use the C surface from PLAN. They are bridge additions,
not claims about extra no-gfx functions.

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `GfxPollErrors` | [] | [max_count] | diagnostic rows [fatal, message_bar] for caller's session |
| `GfxGpuHeapCpuRange` | [GpuHeap] | [] | -> CpuGpuRange; error if not CPU-accessible |
| `GfxRangeSlice` | [GpuRange or CpuGpuRange] | [offset, byte_count] | -> same range kind, retaining heap |
| `GfxRangeInfo` | [GpuRange or CpuGpuRange] | [] | [heap_offset, byte_count, memory_type] |
| `GfxUpload` | [CpuGpuRange] | [offset, bytes_bar] | unit; checked copy, reject conflicting GPU use |
| `GfxUploadRelocated` | [CpuGpuRange, refs...] | [offset, bytes_bar, relocations] | unit; relocation = [byte_offset_in_bar, gpu_range_ref] |
| `GfxReadback` | [CpuGpuRange] | [offset, byte_count] | copied bar; reject unfinished GPU writes |
| `GfxTimestampValue` | [Timestamp] | [] | raw u64 ticks; error until read_timestamps has populated it |
| `GfxRelease` | [GpuRange or CpuGpuRange or Timestamp!] | [] | unit; close the specified view/result handle |
| `InputOpenWindow` | [] | [title_bar, width, height, flags] | -> Window; SDL window flags, checked supported subset |
| `InputCloseWindow` | [Window!] | [] | unit; detach input and retire dependent presentation resources |
| `InputNextSdlEvent` | [InputHost] | [] | opt(output_event_index); -> SdlEvent in manual mode, if queued |
| `InputSdlEventInfo` | [SdlEvent] | [] | [sdl_type, timestamp_ns, window_id]; for routing unhandled/quit events |
| `InputReleaseSdlEvent` | [SdlEvent!] | [] | unit |
| `FontResultExport` | [FontResult] | [] | complete normal result; subject to reply-size limit |
| `FontResultSlice` | [FontResult] | [start, count] | copied slice with same result kind and metadata |

`GfxRelease`'s `!` applies to any of its three accepted types. Relocations
write a backend pointer of the required native width at each checked offset;
the referenced range's start is the pointer value. Use `GfxRangeSlice` for
pointer offsets. Retain all referenced allocations with the upload's storage
and every command using it. `InputNextSdlEvent` copies/owns nested SDL payloads
and is unavailable in automatic-feed mode. `FontResultSlice` slices items
for run/path/coverage results, bytes for Bytes, and only [0,1]
for FaceInfo; Run direction, Path fill rule and EncodedRun encoding metadata
are preserved. FontContext closure prevents new work on descendants but
allows releasing them and exporting already-created immutable results.

### Record layouts

All named structs are versioned rows `[1, field0, field1, ...]`. Fixed numeric
vectors (`extent`, `group_count`, points, rectangles, colors and bounds) are
unversioned rows in coordinate order. Arrays are rows, with their C count
derived from row length. Enum/flag values match the pinned headers. Input
and output scalars use declared C widths, booleans use 0/1, signed values use
zigzag (`n >= 0 ? 2*n : -2*n-1`), and floats use their IEEE-754 f32 bits.

The following table gives fields after the version word. Nested names refer
to this table. `view` is an optional reference to a RenderView/FrameView;
`window` is an optional Window reference. Required references also use the
option encoding so default constructors can return an absent placeholder;
the consuming operation rejects absence where native code requires a value.

| Record | Fields in order |
| --- | --- |
| DeviceDesc | window, swapchain_format, swapchain_color_space, vsync, desired_swapchain_image_count, steam_overlay_compatibility, desired_queue_count, desired_compute_queue_count, desired_copy_queue_count, timestamp_query_count, allow_descriptor_buffer_fallback |
| SubmitDesc | command_refs, waits, completion; commands are opt(ref), waits/completion are TimelinePoint |
| TimelinePoint | semaphore opt(ref), value |
| TextureDesc | type, extent [x,y,z], mip_levels, layer_count, format, mutable_format, srgb_views, usage |
| RenderViewDesc | format, mip_level, slice |
| TextureDescriptorDesc | format, aspect, base_mip, mip_count, base_layer, layer_count |
| TextureCopyDesc | mip_level, base_slice, slice_count, offset [x,y,z], extent [x,y,z], row_pitch_bytes, slice_pitch_bytes |
| SamplerDesc | min_filter, mag_filter, mip_filter, address_u, address_v, address_w, anisotropic, compare_enabled, compare |
| BlendComponentState | source, destination, operation |
| BlendState | enabled, color BlendComponentState, alpha BlendComponentState |
| ColorTargetDesc | format, blend BlendState, write_mask |
| RasterizationState | cull, depth_bias_constant, depth_bias_clamp, depth_bias_slope |
| Viewport | x, y, width, height, min_depth, max_depth |
| Scissor | x, y, width, height |
| StencilFaceState | compare, fail, pass, depth_fail, reference |
| DepthStencilState | depth_test, depth_write, depth_compare, stencil_test, stencil_read_mask, stencil_write_mask, front StencilFaceState, back StencilFaceState |
| ShaderStage | code_bar, entry_point_bar, threadgroup_size [x,y,z]; empty code omits optional stage |
| GraphicsPsoDesc | vertex ShaderStage, fragment ShaderStage, color_targets, depth_format, stencil_format, rasterization RasterizationState |
| MeshPsoDesc | task ShaderStage, mesh ShaderStage, fragment ShaderStage, color_targets, depth_format, stencil_format, rasterization RasterizationState |
| ColorAttachment | view, load, store, clear [r,g,b,a] |
| DepthAttachment | view, load, store, clear |
| StencilAttachment | view, load, store, clear |
| RenderingDesc | colors, depth DepthAttachment, stencil StencilAttachment |
| TextureFormatInfo | block_extent [x,y], bytes_per_block, depth, stencil |
| DeviceCaps | device_name_bar, queue_count, general_queue_count, compute_queue_count, copy_queue_count, copy_texture_granularity [x,y,z], max_push_data_size, root_alignment, texture_heap_alignment, timestamp_period_ns, sub_texel_precision_bits, texture_compression_bc, texture_compression_astc, storage_input_output16, indirect_mesh_draw, storage_push_constant16, storage_root16, descriptor_buffer_fallback |
| TextState | id, epoch, revision, text_bar, selection [start,end], marked [start,end], flags, keyboard |
| TextGeometry | id, epoch, revision, caret [x,y,w,h], viewport [x,y,w,h], boxes |
| TextBox | range [start,end], rect [x,y,w,h], rtl |
| InputEvent | surface, time_ns, seq, kind, payload; payload record selected by kind below |
| PointerEvent | id, kind, phase, buttons, changed_button, modifiers, valid, position [x,y], pressure, tilt [x,y], twist, contact [x,y] |
| KeyEvent | physical, logical, phase, modifiers, flags |
| ScrollEvent | position [x,y], delta [x,y], unit, phase, momentum, modifiers |
| GestureEvent | id, kind, phase, modifiers, center [x,y], translate [x,y], scale, rotation |
| TextEvent | session, epoch, before, after, kind, action, modifiers, range [start,end], text_bar, selection [start,end] |
| SurfaceEvent | kind, value, width, height, scale, inset_top, inset_right, inset_bottom, inset_left |
| ClipboardEvent | request, status, mime_bar, bytes_bar |
| FontConfig | variations, xscale, yscale, xppem, yppem, ptem |
| Variation | tag, value |
| FaceInfo | upem, glyph_count, render_flags, family_bar, style_bar, axes, features, scripts |
| Axis | tag, minimum, default_value, maximum |
| Coverage | ranges; each range [first,last] has inclusive Unicode endpoints |
| Metrics | horizontal_valid, vertical_valid, h_ascent, h_descent, h_gap, v_ascent, v_descent, v_gap, cap_height, x_height, underline_position, underline_thickness, strikeout_position, strikeout_thickness; last six are opt(signed) |
| GlyphMetrics | id, h_advance, v_advance, h_origin_valid, v_origin_valid, bounds_valid, h_origin [x,y], v_origin [x,y], bounds [xmin,ymin,xmax,ymax] |
| MetricRun | items (GlyphMetrics row) |
| Carets | positions (signed integer row) |
| Character | scalar, selector |
| Feature | tag, value, range [start,end] |
| ShapeRequest | text_bar, range [start,end], direction, script, language_bar, features, flags, cluster_level |
| Glyph | id, cluster, advance [x,y], offset [x,y], flags |
| Run | glyphs, direction |
| Segment | op, points; always three [x,y] points, unused points zero |
| Path | segments, fill_rule |
| EncodeOptions | kind, palette |
| EncodingInfo | format_id_bar, kind, texel_format, bytes_per_texel, shader_abi_bar |
| Encoded | glyph, bounds [xmin,ymin,xmax,ymax], empty, data_bar |
| EncodedRun | encoding EncodingInfo, items (Encoded row) |

`Bytes` is a bar, not a versioned struct. `characters`, `variations`, `features`,
`boxes`, `axes`, `glyphs`, `segments` and `events` are arrays of their named
record types. All input event union variants are included. OpenType tags are
u32 values in `SF_TAG` byte order; the tag constructor and enum/flag constants
belong in the PLAN library and need no native primop.

### Example calls

Reaver's existing `splan` macro can declare the two-argument wrappers directly:

```lisp
(splan ("GfxCreateDevice" handles data))
(splan ("GfxDrawIndexed" handles data))
(splan ("InputTextAck" handles data))
(splan ("FontShape" handles data))
```

This is calling-convention pseudocode, not executable PLAN source. Every
line shows both arguments and the complete response. Evaluate calls in order.

```text
GfxCreateDevice([], [[0]])
  -> [0, 0, [device]]                       # absent desc: headless defaults
GfxCreateGpuHeap([device], [4096, 0])
  -> [0, 0, [heap]]                         # CPU_VISIBLE
GfxGpuHeapCpuRange([heap], [])
  -> [0, 0, [cpu_range]]
GfxUpload([cpu_range], [0, bar(bytes)])
  -> [0, 0, []]
GfxCreateCommandPool([device], [0])
  -> [0, 0, [pool]]
GfxBeginCommands([pool], [])
  -> [0, 0, [commands]]
GfxEndCommands([commands], [])
  -> [0, 0, []]
GfxCreateTimelineSemaphore([device], [0])
  -> [0, 0, [timeline]]
GfxSubmit([device, commands, timeline],
          [[1, [[1, 1]], [], [1, [1, 2], 1]], 0])
  -> [0, 0, []]                            # command ref 1; completion ref 2
GfxWaitTimeline([timeline], [1])
  -> [0, 0, []]                            # safe to retire submission resources

FontCreate([], [])
  -> [0, 0, [context]]
FontOpenFace([context], [bar(font_bytes), 0])
  -> [0, 0, [face]]
FontOpenFont([face], [[0]])
  -> [0, 0, [font]]
FontShape([font],
          [[1, bar("Hello"), [0, 5], 1, 1281455214, bar("en"), [], 3, 0], 0])
  -> [0, [1, glyphs, 1], []]               # LTR, Latn, BOT|EOT, copied Run
```

Explicitly close/release returned handles when finished; the abbreviated
examples omit cleanup. Window/input setup uses `InputOpenWindow`,
`InputSdlCreate`, `InputSdlAttach`, then `InputPoll`/`InputConsume`.

## Complete API coverage

Maintain a checked manifest against these four pinned public headers:

- [nogfx/nogfx.h](https://github.com/axsys-org/no-gfx/blob/cfec2c1d69ce5383c7fbaf76c7aff1b22a536f54/include/nogfx/nogfx.h)
- [shrine/input.h](https://github.com/axsys-org/no-gfx/blob/cfec2c1d69ce5383c7fbaf76c7aff1b22a536f54/include/shrine/input.h)
- [shrine/input_sdl.h](https://github.com/axsys-org/no-gfx/blob/cfec2c1d69ce5383c7fbaf76c7aff1b22a536f54/include/shrine/input_sdl.h)
- [shrine/font.h](https://github.com/axsys-org/no-gfx/blob/cfec2c1d69ce5383c7fbaf76c7aff1b22a536f54/include/shrine/font.h)

Each exported function, inline helper, enum, flag and public struct field needs
a mapping or a documented host adaptation. Generate registrations, codecs,
PLAN wrappers and reference tables from that manifest; check header coverage
on dependency updates. Write lifetime and execution code by hand.

| Area | Proposed coverage |
| --- | --- |
| Graphics defaults and queries | Every `nogfx_default_*`, backend, texture format info, device caps, format support and drawable extent. Initialize C descriptors with the actual default functions, then apply overrides. |
| Device and presentation | Create/destroy device, swapchain format, acquire, submit/present; headless creation accepts no surface. |
| Synchronization | Create/destroy timeline semaphore, completed value, timeline wait, device idle and submission waits/completion. |
| Memory and textures | GPU/texture heap creation/destruction, both inline range helpers, texture size/alignment, placed textures and render views. Add bounded range slicing, upload and readback operations to replace CPU pointer access. |
| Descriptor heaps | Create/destroy, write and copy both texture and sampler descriptors, preserving all descriptor fields. |
| Pipelines | Graphics, mesh and compute PSOs, all shader stages, entry points, threadgroup sizes and destruction. |
| Commands | Pool create/destroy/reset; begin/end commands; submit; descriptor binding; initialize texture; all copies/barriers; timestamps; render passes; viewport/scissor/depth-stencil; PSO binding; every direct/indirect draw, indexed draw, dispatch and meshlet variant. |
| Input queue | Poll and consume, every tagged event payload, pointer capture/raw mode, cursors, text open/close/ack/layout/keyboard and clipboard read/write. Preserve event sequence, timestamp, UTF-8 byte ranges, session, epoch and revision. |
| SDL adapter | Create/destroy input host, attach/detach, window/surface lookup, feed and failure status. Window lookup returns a typed host handle; feed accepts an owned SdlEvent handle, never an SDL union's memory image. |
| Font lifecycle | Create/destroy context, build ID, open/close face and font, variations and configuration, result release. |
| Font data | Face info/coverage/tables; font/glyph metrics; carets; nominal glyph mapping; shaping with all features, flags and cluster modes; outlines; glyph/path GPU encoding; matching shader source. |

The optional upstream C++ utility library is not part of no-gfx's public C
surface. Arbitrary native callbacks are adapted to queued diagnostics/events.
Window creation and shader compilation are separate integration work, below.

## Data representation

- Unsigned integers, enums and flags are checked naturals of the declared
  width. Signed integers use documented zigzag encoding. Float32 fields use
  32-bit IEEE-754 bit patterns with PLAN conversion helpers; reject nonfinite
  values wherever the native API requires finite coordinates.
- Byte spans use sentinel bars, preserving embedded and trailing zero bytes.
  UTF-8 fields have separate validation. C strings get explicit termination.
  Structs become versioned rows with generated constructors/accessors; arrays
  become rows or documented packed bars. Do not serialize C struct padding.
- Preserve default-vs-explicit-zero and absent-vs-present distinctions.
  `NOGFX_FORMAT_UNDEFINED` is nonzero. Counts derive from decoded arrays and
  are checked against limits, including size arithmetic and alignment.
- GPU ranges are typed views retaining their heap and recording offset/length.
  A shader root is an optional aligned GPU range. To support pointer-containing
  shader data, add an upload form with validated relocation entries referencing
  resource ranges; patch backend addresses in native staging storage and retain
  those resources through completion. Validate each relocation's width,
  alignment and bounds. Raw GPU addresses are not persistable PLAN values.
- Shader code arrives as a binary bar; allocate appropriately aligned native
  storage for SPIR-V. Timestamp destinations live in native-owned storage until
  `read_timestamps`, after which results are copied to naturals.
- Copy small font results into normal rows/bars and release their `sf_result`
  after encoding. Offer native result handles with typed slice/export and
  explicit `FontRelease` for large coverage, outlines and encoded glyph runs.
  Views retain the result owner. Preserve `build_id`, `format_id`, `shader_abi`
  and texel format alongside GPU blobs.

## Ownership and GPU completion

Use `pl_mk_resource` and gc2 foreign-memory accounting, with a native control
block containing resource kind, owner, generation, state and dependencies.
Aliases share close state. Validate types, devices and generations before
every call. References between native control blocks retain native ownership;
any retained PLAN values must instead be registered roots.

Track dependencies: views retain textures, placed textures retain heaps,
command buffers retain pools, descriptors retain referenced textures, and
recorded commands retain everything they may access. Submission retains the
whole dependency set through its completion timeline. Shader pointer
relocations participate in the same set. Prevent descriptor updates and CPU
writes that race recorded/in-flight access, or use explicit versioned storage.

Explicit close makes a handle unusable immediately but defers native
destruction until dependents and GPU submissions release it. Device shutdown
drains work and destroys children before their parents. Pool reset requires
completed submissions and invalidates previous command buffers by generation.
Acquired render views are borrowed frame handles and expire with their frame;
they must not call the ordinary render-view destructor. Enforce acquire,
render-pass, end, submit and present transitions, including zero-sized windows.

GC finalizers only enqueue release requests. They may run on arbitrary host
threads, whereas UI destruction belongs on the UI thread and GPU destruction
must respect completion. Drain releases during execution and orderly shutdown.
Do not reenter PLAN from finalizers, error callbacks or SDL callbacks.

## Execution and platform integration

Add `pkg/plan/src/nogfx.c` for op decoding and resource wrappers, a native
`pkg/nogfx` bridge for API adapters, and a service in `pkg/enki` for UI and
completion work. Add conditional Make linking through
`pkg-config --cflags --libs nogfx shrine-input-sdl shrine-font-hb freetype2 icu-uc icu-i18n` and an
explicit disabled build path. The Makefile links these dependencies when graphics is enabled.

Run SDL, input, window/surface lifetime and presentation on the process UI
thread. Start with one serialized graphics owner there too. A worker actor
initiates a coordination request and parks; the UI loop services it and the
executor publishes a rooted reply before resuming the actor. Extend the
executor's pending-request/root lifecycle explicitly for wormhole-bearing
requests. Existing `SendCaps` only transfers actor capabilities, so it is not
a transport for graphics wormholes. Other actors send normal commands to the
owning actor. The UI loop must keep pumping while PLAN workers execute.

Timeline waits park actors and complete via polling or a completion worker;
they must not block the UI loop. Keep native payloads alive while pending and
make cancellation/shutdown release them safely. Start by rejecting native
graphics/input/font resource calls during actor record/replay, as Mesa does;
persist ordinary event rows and exported data only.

`InputPoll` copies borrowed event payloads before publishing them and records
one outstanding batch; `InputConsume` acknowledges that batch on the UI
thread. A convenience drain can combine them, but the low-level operations
remain available. Route SDL events through `si_sdl_feed` and handle events it
does not consume (including quit). Surface failures must be observable.

Provide Enki window open/close operations backed by SDL and adapt the window
to the backend's native surface (CAMetalLayer on macOS). Linux package support
does not establish Linux window-presentation support: verify the pinned
upstream Vulkan surface path before promising it; return unsupported if absent.
macOS graphics requires macOS 26+. Headless operation remains independently
testable.

Install a per-thread native error callback around graphics calls and copy
diagnostics into replies/queues. The header says fatal execution errors still
abort after callback return: an in-process bridge cannot promise to recover
from those. If crash isolation becomes a requirement, put the graphics owner
in a separate process with an explicit command protocol.

Font shader-source operations return source, while no-gfx pipelines consume
SPIR-V or metallib. Ship precompiled shaders matched to the font encoding ABI
or add a separate compilation toolchain; forwarding source does not make a
working text renderer. The upstream Metal demo requires Xcode's Metal
Toolchain and is deliberately outside the default package.

## Implementation and acceptance

1. Build the manifest, codecs, unavailable stubs and append-only registration;
   verify every public symbol/field and both dispatch paths.
1. Implement font APIs and headless device/resources/commands; test range
   validation, wrong types, closed aliases, GC stress, copied bytes, result
   lifetimes, signed/float round trips and explicit backend errors.
1. Add the UI service, SDL windows/input, presentation and completion-aware
   retirement. Test parked requests, cancellation, thread affinity, pool/frame
   invalidation, closing resources during in-flight work and shutdown ordering.
1. Add PLAN modules and examples: headless copy/readback, triangle, input/text
   editing and shaped GPU text. Add optional command-list batching using the
   same validated operation schema to avoid one evaluator transition per draw.
   Validate batches before execution and report partial native failures; do
   not claim GPU commands are transactional.

Run codec/lifetime/dispatch tests without a GPU, input tests on SDL's dummy
driver, and font tests against fixed fonts. GPU integration tests need real
Metal/Vulkan devices: verify readback, timeline retirement, timestamp storage,
presentation and shader/encoding compatibility. A headless package test that
skips for no device is not evidence those GPU paths passed.

### Drawing-medium adapter

`FontStrokePath` uses FreeType's outline stroker; it expands paths without
rasterizing them. Coordinates and width use finite f32 wire scalars, converted
to 16.16 coordinates for stroking. Coordinates are limited to +/-100000, width
to (0,100000\], miter limit to [1,10000], output to 30000 points/contours.

| Primop | Input handles | Data argument | Successful result |
| --- | --- | --- | --- |
| `FontStrokePath` | [] | [Path, width, join, cap, miter_limit] | Path; join 0=miter,1=round,2=bevel; cap 0=butt,1=round,2=square |
| `GfxResourceStats` | [] | [] | [native_objects, heap_bytes, in_flight_submissions]; session-local, includes retained closed dependencies |
| `InputNow` | [] | [] | monotonic host nanoseconds; same clock as input event timestamps |
| `InputWait` | [InputHost] | [timeout_ms] | boolean: events available; parks until an event or timeout (0–60000 ms), never consumes the batch |

The pinned Metal backend has 64 GPU buffer slots per device. `GfxCreateGpuHeap`
returns a structured error before exceeding that capacity. Closed heaps still
retained by ranges or in-flight commands count until native destruction.

| Operation | Handles | Data | Result |
| --- | --- | --- | --- |
| `TextAnalyze` | [] | [utf8_bar, locale_bar, base_direction, line_range] | [1, grapheme_byte_boundaries, line_breaks, visual_bidi_runs, script_runs, unicode_version_bar] |

`TextAnalyze` uses ICU UAX #9/#14/#29. Direction is 0=auto, 1=LTR, 2=RTL.
Line range is [] for the full paragraph or [start,end] UTF-8 byte offsets;
line resolution retains the full paragraph's bidi context and rejects split
graphemes. A line-break entry is [byte_offset,mandatory]. A visual bidi run is
[start,end,direction,embedding_level]; script runs are [start,end,HB_script_tag].
All offsets refer to the original UTF-8 bytes, never UTF-16 indices. Invalid
UTF-8 is rejected. Text is limited to 262144 bytes per call; locale to 128.

### Direct mutable-buffer uploads

These entries are registered after TryRecv, TryTimed and the CPU buffer family
in `include/buffer_ops.def`, preserving all existing operation indices.

| Primop | Handles | Data | Result |
| --- | --- | --- | --- |
| `GfxUploadBuffer` | [CpuGpuRange, ByteBuffer] | [destination_offset, source_offset, count] | unit |
| `GfxUploadBufferRelocated` | [CpuGpuRange, ByteBuffer, refs...] | [destination_offset, source_offset, count, relocations] | unit |
| `GfxUploadBufferBatch` | [CpuGpuRange, ByteBuffer] | \[\[[destination_offset, source_offset, count], ...\]\] | unit |
| `DiagMark` | [] | [cat, kind, phase, a, b, c, d] | 0 |
| `DiagConfig` | [] | [] | [enabled, level, exp_mask, nursery_bytes, old_alloc, old_live, gc2_live, gc2_alloc] |
| `GfxSetSwapchainVsync` | [Device] | [enabled] | unit |
| `GfxSetPresentInterval` | [Device] | [nanoseconds] | bool: whether current swapchain supports requested interval |

Source bytes are borrowed until completion of the call, copied directly to the
CPU-visible GPU allocation, and never encoded through the bar bridge protocol.
Relocations are [byte_offset_in_uploaded_slice, handle_index]; references start
at index 2. Patches affect only the destination. Validate every patch before
copying; overlapping patches, cross-device references and GPU hazards fail.
The source can be reused after the reply, independently of GPU completion.
