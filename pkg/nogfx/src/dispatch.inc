if (op == "GfxDefaultSubmitDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_submit_desc());
  return c.result;
}
if (op == "GfxDefaultDeviceDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_device_desc());
  return c.result;
}
if (op == "GfxDefaultTextureDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_texture_desc());
  return c.result;
}
if (op == "GfxDefaultRenderViewDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_render_view_desc());
  return c.result;
}
if (op == "GfxDefaultTextureDescriptorDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_texture_descriptor_desc());
  return c.result;
}
if (op == "GfxDefaultTextureCopyDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_texture_copy_desc());
  return c.result;
}
if (op == "GfxDefaultSamplerDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_sampler_desc());
  return c.result;
}
if (op == "GfxDefaultBlendState") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_blend_state());
  return c.result;
}
if (op == "GfxDefaultColorTargetDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_color_target_desc());
  return c.result;
}
if (op == "GfxDefaultRasterizationState") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_rasterization_state());
  return c.result;
}
if (op == "GfxDefaultViewport") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_viewport());
  return c.result;
}
if (op == "GfxDefaultScissor") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_scissor());
  return c.result;
}
if (op == "GfxDefaultStencilFaceState") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_stencil_face_state());
  return c.result;
}
if (op == "GfxDefaultDepthStencilState") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_depth_stencil_state());
  return c.result;
}
if (op == "GfxDefaultShaderStage") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_shader_stage());
  return c.result;
}
if (op == "GfxDefaultGraphicsPsoDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_graphics_pso_desc());
  return c.result;
}
if (op == "GfxDefaultMeshPsoDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_mesh_pso_desc());
  return c.result;
}
if (op == "GfxDefaultColorAttachment") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_color_attachment());
  return c.result;
}
if (op == "GfxDefaultDepthAttachment") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_depth_attachment());
  return c.result;
}
if (op == "GfxDefaultStencilAttachment") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_stencil_attachment());
  return c.result;
}
if (op == "GfxDefaultRenderingDesc") {
  c.args(d, 0, 0);
  c.result = val(nogfx_default_rendering_desc());
  return c.result;
}
if (op == "GfxGetBackend") {
  c.args(d, 0, 0);
  c.result = num(nogfx_get_backend());
  return c.result;
}
if (op == "GfxGetTextureFormatInfo") {
  c.args(d, 1, 0);
  auto f = get<nogfx_format>(c, at(d, 0));
  require(f < NOGFX_FORMAT_UNDEFINED, "invalid texture format");
  c.result = val(nogfx_get_texture_format_info(f));
  return c.result;
}
if (op == "InputNoRange") {
  c.args(d, 0, 0);
  c.result = row({num(UINT64_MAX), num(UINT64_MAX)});
  return c.result;
}
if (op == "FontCreate") {
  c.args(d, 0, 0);
  sf_context* x = nullptr;
  sfcheck(sf_create(&x));
  c.output(make("FontContext", x, [x] { sf_destroy(x); }));
  return c.result;
}
if (op == "FontBuildId") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "FontContext");
  c.result = val(sf_build_id((sf_context*)p->ptr));
  return c.result;
}
if (op == "FontOpenFace") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "FontContext");
  sf_face* x = nullptr;
  sfcheck(sf_open_face((sf_context*)p->ptr, get<sf_bytes>(c, at(d, 0)),
                       get<uint32_t>(c, at(d, 1)), &x));
  std::weak_ptr<N> wctx = p;
  auto q = make("Face", x, [x, wctx] {
    if (auto fc = wctx.lock()) {
      std::lock_guard<std::mutex> g(fc->op_mu);
      sf_close_face(x);
    } else {
      sf_close_face(x);
    }
  });
  q->size = bytes(at(d, 0)).size();
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "FontOpenFont") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Face");
  for (auto& a : p->deps)
    live(a);
  sf_font_config cfg{};
  const sf_font_config* cp = nullptr;
  if (present(at(d, 0))) {
    cfg = get<sf_font_config>(c, at(at(d, 0), 1));
    cp = &cfg;
  }
  sf_font* x = nullptr;
  sfcheck(sf_open_font((sf_face*)p->ptr, cp, &x));
  auto ctx = find_font_context({p});
  std::weak_ptr<N> wctx = ctx;
  auto q = make("Font", x, [x, wctx] {
    if (auto fc = wctx.lock()) {
      std::lock_guard<std::mutex> g(fc->op_mu);
      sf_close_font(x);
    } else {
      sf_close_font(x);
    }
  });
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "FontFontMetrics") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Font");
  sf_metrics v{};
  sfcheck(sf_font_metrics((sf_font*)p->ptr, &v));
  c.result = val(v);
  return c.result;
}
if (op == "FontMapGlyphs") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Font");
  size_t n = length(at(d, 0));
  auto in = c.array<sf_character>(at(d, 0));
  auto out = c.alloc<sf_gid>(n);
  sfcheck(sf_map_glyphs((sf_font*)p->ptr, in, n, out));
  c.result = arrayval(out, n);
  return c.result;
}
if (op == "FontGetFaceInfo") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Face");
  unsigned mode = get<unsigned>(c, at(d, 0));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_face_info* out = nullptr;
  sfcheck(sf_get_face_info((sf_face*)p->ptr, &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = 1;
  guard.release();
  font_result(c, owner, std::move(v), "FaceInfo", count, mode, p);
  return c.result;
}
if (op == "FontFaceCoverage") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Face");
  unsigned mode = get<unsigned>(c, at(d, 0));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_coverage* out = nullptr;
  sfcheck(sf_face_coverage((sf_face*)p->ptr, &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "Coverage", count, mode, p);
  return c.result;
}
if (op == "FontFaceTable") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Face");
  unsigned mode = get<unsigned>(c, at(d, 1));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_bytes* out = nullptr;
  sfcheck(
      sf_face_table((sf_face*)p->ptr, get<sf_tag>(c, at(d, 0)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->len;
  guard.release();
  font_result(c, owner, std::move(v), "Bytes", count, mode, p);
  return c.result;
}
if (op == "FontGetGlyphMetrics") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Font");
  unsigned mode = get<unsigned>(c, at(d, 1));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_metric_run* out = nullptr;
  sfcheck(sf_get_glyph_metrics((sf_font*)p->ptr, c.array<sf_gid>(at(d, 0)),
                               length(at(d, 0)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "MetricRun", count, mode, p);
  return c.result;
}
if (op == "FontGlyphCarets") {
  c.args(d, 3, 1);
  auto p = c.handle(0, "Font");
  unsigned mode = get<unsigned>(c, at(d, 2));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_carets* out = nullptr;
  sfcheck(sf_glyph_carets((sf_font*)p->ptr, get<uint32_t>(c, at(d, 0)),
                          get<sf_gid>(c, at(d, 1)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "Carets", count, mode, p);
  return c.result;
}
if (op == "FontShape") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Font");
  unsigned mode = get<unsigned>(c, at(d, 1));
  require(mode <= 1, "result mode");
  auto input = get<sf_shape_request>(c, at(d, 0));
  sf_result* owner = nullptr;
  const sf_run* out = nullptr;
  uint64_t fs_t0 =
      (ax_diag_enabled() && ax_diag_level() >= 2) ? ax_diag_now_ns() : 0;
  sfcheck(sf_shape((sf_font*)p->ptr, &input, &owner, &out));
  if (fs_t0) {
    uint64_t fs_t1 = ax_diag_now_ns();
    ax_diag_emit_at(fs_t1, AX_DCAT_LAYOUT, AX_DK_FONT_SHAPE, AX_DPH_COMPLETE,
                    fs_t1 - fs_t0, out ? (uint64_t)out->count : 0, 0, 0);
  }
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "Run", count, mode, p);
  return c.result;
}
if (op == "FontOutline") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Font");
  unsigned mode = get<unsigned>(c, at(d, 1));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_path* out = nullptr;
  sfcheck(sf_outline((sf_font*)p->ptr, get<sf_gid>(c, at(d, 0)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "Path", count, mode, p);
  return c.result;
}
if (op == "FontEncodeGlyphs") {
  c.args(d, 3, 1);
  auto p = c.handle(0, "Font");
  unsigned mode = get<unsigned>(c, at(d, 2));
  require(mode <= 1, "result mode");
  auto input = get<sf_encode_options>(c, at(d, 0));
  sf_result* owner = nullptr;
  const sf_encoded_run* out = nullptr;
  sfcheck(sf_encode_glyphs((sf_font*)p->ptr, &input, c.array<sf_gid>(at(d, 1)),
                           length(at(d, 1)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "EncodedRun", count, mode, p);
  return c.result;
}
if (op == "FontEncodePath") {
  c.args(d, 3, 1);
  auto p = c.handle(0, "FontContext");
  unsigned mode = get<unsigned>(c, at(d, 2));
  require(mode <= 1, "result mode");
  auto input = get<sf_path>(c, at(d, 0));
  sf_result* owner = nullptr;
  const sf_encoded_run* out = nullptr;
  sfcheck(sf_encode_path((sf_context*)p->ptr, &input,
                         get<uint32_t>(c, at(d, 1)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->count;
  guard.release();
  font_result(c, owner, std::move(v), "EncodedRun", count, mode, p);
  return c.result;
}
if (op == "FontShaderSource") {
  c.args(d, 4, 1);
  auto p = c.handle(0, "FontContext");
  unsigned mode = get<unsigned>(c, at(d, 3));
  require(mode <= 1, "result mode");
  sf_result* owner = nullptr;
  const sf_bytes* out = nullptr;
  sfcheck(sf_shader_source((sf_context*)p->ptr, get<sf_bytes>(c, at(d, 0)),
                           get<uint32_t>(c, at(d, 1)),
                           get<uint32_t>(c, at(d, 2)), &owner, &out));
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  V v = val(*out);
  size_t count = out->len;
  guard.release();
  font_result(c, owner, std::move(v), "Bytes", count, mode, p);
  return c.result;
}
if (op == "FontDestroy") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "FontContext");
  close_resource(p);
  return c.result;
}
if (op == "FontRelease") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "FontResult");
  close_resource(p);
  return c.result;
}
if (op == "FontCloseFace") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Face");
  close_resource(p);
  return c.result;
}
if (op == "FontCloseFont") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Font");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyDevice") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Device");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyTimelineSemaphore") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Timeline");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyGpuHeap") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "GpuHeap");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyTextureHeap") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "TextureHeap");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyTexture") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Texture");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyRenderView") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "RenderView");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyTextureDescriptorHeap") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "TextureDescriptors");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroySamplerDescriptorHeap") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "SamplerDescriptors");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyPso") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Pso");
  close_resource(p);
  return c.result;
}
if (op == "GfxDestroyCommandPool") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "CommandPool");
  close_resource(p);
  return c.result;
}
if (op == "InputSdlDestroy") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "InputHost");
  close_resource(p);
  return c.result;
}
if (op == "InputCloseWindow") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Window");
  close_resource(p);
  return c.result;
}
if (op == "InputReleaseSdlEvent") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "SdlEvent");
  close_resource(p);
  return c.result;
}
if (op == "FontResultExport") {
  c.args(d, 0, 1);
  c.result = c.handle(0, "FontResult")->result;
  return c.result;
}
if (op == "FontResultSlice") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "FontResult");
  size_t start = get<size_t>(c, at(d, 0)), n = get<size_t>(c, at(d, 1));
  require(start <= p->result_count && n <= p->result_count - start,
          "slice bounds");
  if (p->result_kind == "Bytes") {
    auto b = bytes(p->result);
    c.result = bar(b.data() + start, n);
  } else if (p->result_kind == "FaceInfo") {
    require(start == 0 && n == 1, "scalar slice");
    c.result = p->result;
  } else {
    size_t field = p->result_kind == "EncodedRun" ? 2 : 1;
    V out;
    out.isrow = true;
    out.a.reserve(p->result.a.size());
    for (size_t i = 0; i < p->result.a.size(); ++i) {
      if (i == field) {
        const auto& src = p->result.a[field].a;
        V slice;
        slice.isrow = true;
        slice.a.assign(src.begin() + start, src.begin() + start + n);
        out.a.push_back(std::move(slice));
      } else {
        out.a.push_back(p->result.a[i]);
      }
    }
    c.result = std::move(out);
  }
  return c.result;
}
if (op == "GfxCreateDevice") {
  record(d, 1, 0);
  auto desc = optional(c, at(d, 0), nogfx_default_device_desc());
  P window;
  if (desc.window) {
    for (auto& h : c.h)
      if (h->kind == "Window" && h->ptr == desc.window)
        window = h;
    require(bool(window), "window reference");
    desc.window = window->deps.empty() ? nullptr : window->deps[0]->ptr;
    require(desc.window, "presentation unsupported on this backend");
    const char* vs_env = std::getenv("SHRINE_VSYNC");
    if (vs_env && vs_env[0] == '0')
      desc.vsync = false;
  }
  require(desc.desired_queue_count > 0, "zero queues");
  auto init = nogfx_create_device(&desc);
  gfcheck(init.error);
  auto x = init.device;
  auto p = make("Device", x, [x] { nogfx_destroy_device(x); });
  if (window)
    depend(p, window);
  c.output(p);
  return c.result;
}
if (op == "GfxGetDeviceCaps") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "Device");
  c.result = val(*nogfx_get_device_caps((nogfx_device*)p->ptr));
  return c.result;
}
if (op == "GfxSupportsTextureFormat") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Device");
  auto f = get<nogfx_format>(c, at(d, 0));
  require(f < NOGFX_FORMAT_UNDEFINED, "format");
  auto usage = get<nogfx_texture_usage>(c, at(d, 1));
  require((uint64_t(usage) &
           ~uint64_t(NOGFX_TEXTURE_USAGE_NONE | NOGFX_TEXTURE_USAGE_SAMPLED |
                     NOGFX_TEXTURE_USAGE_STORAGE |
                     NOGFX_TEXTURE_USAGE_COLOR_ATTACHMENT |
                     NOGFX_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT |
                     NOGFX_TEXTURE_USAGE_TRANSFER_SOURCE |
                     NOGFX_TEXTURE_USAGE_TRANSFER_DESTINATION)) == 0,
          "invalid nogfx_texture_usage");
  c.result =
      num(nogfx_supports_texture_format((nogfx_device*)p->ptr, f, usage));
  return c.result;
}
if (op == "GfxGetDrawableExtent") {
  c.args(d, 0, 1);
  auto dev = c.handle(0, "Device");
  sync_linux_window_extent(dev);
  c.result = val(nogfx_get_drawable_extent((nogfx_device*)dev->ptr));
  return c.result;
}
if (op == "GfxSetSwapchainFormat") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Device");
  require(!device_busy(p), "device busy");
  auto fmt = get<nogfx_format>(c, at(d, 0));
  auto cs = get<nogfx_color_space>(c, at(d, 1));
  require(fmt < NOGFX_FORMAT_UNDEFINED, "invalid nogfx_format");
  require(cs <= NOGFX_COLOR_SPACE_EXTENDED_SRGB_LINEAR,
          "invalid nogfx_color_space");
  gfcheck(nogfx_set_swapchain_format((nogfx_device*)p->ptr, fmt, cs));
  return c.result;
}
if (op == "GfxSetSwapchainVsync") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  require(!device_busy(p), "device busy");
  auto en = get<bool>(c, at(d, 0));
  gfcheck(nogfx_set_swapchain_vsync((nogfx_device*)p->ptr, en));
  return c.result;
}
if (op == "GfxSetPresentInterval") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto ns = get<uint64_t>(c, at(d, 0));
  c.result = num(nogfx_set_present_interval((nogfx_device*)p->ptr, ns));
  return c.result;
}
if (op == "GfxCreateTimelineSemaphore") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto initial = get<uint64_t>(c, at(d, 0));
  auto x = nogfx_create_timeline_semaphore((nogfx_device*)p->ptr, initial);
  auto q = make("Timeline", x, [x] { nogfx_destroy_timeline_semaphore(x); });
  q->value = initial;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxTimelineCompletedValue") {
  c.args(d, 0, 1);
  c.result = num(nogfx_timeline_completed_value(
      (nogfx_timeline_semaphore*)c.handle(0, "Timeline")->ptr));
  return c.result;
}
if (op == "GfxWaitTimeline") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Timeline");
  auto* sem = (nogfx_timeline_semaphore*)p->ptr;
  auto want = get<uint64_t>(c, at(d, 0));
  /* Never block the UI/executor controller thread: park the actor until
   * completed >= want so other actors can still submit/signal work. */
  uint64_t comp = nogfx_timeline_completed_value(sem);
  c.pending = comp < want;
  if (c.pending)
    arm_timeline_wake(p, want);
  if (ax_diag_enabled()) {
    uint64_t& wstart = p->wait_deadlines[c.session];
    if (c.pending) {
      if (!wstart) {
        wstart = ax_diag_now_ns();
        ax_diag_emit_at(wstart, AX_DCAT_GPU, AX_DK_GFX_WAIT_TL_B, AX_DPH_BEGIN,
                        want, comp, 0, 0);
      }
    } else if (wstart) {
      uint64_t wend = ax_diag_now_ns();
      ax_diag_emit_at(wend, AX_DCAT_GPU, AX_DK_GFX_WAIT_TL_E, AX_DPH_END, want,
                      comp, wend - wstart, 0);
      p->wait_deadlines.erase(c.session);
    }
  }
  return c.result;
}
if (op == "GfxWaitIdle") {
  c.args(d, 0, 1);
  auto dev = c.handle(0, "Device");
  c.pending = device_busy(dev);
  if (c.pending)
    arm_device_idle_wake(dev);
  return c.result;
}
if (op == "GfxCreateGpuHeap") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "Device");
  uint64_t n = get<uint64_t>(c, at(d, 0));
  auto m = get<nogfx_memory_type>(c, at(d, 1));
  require(n > 0 && n <= (uint64_t(1) << 32) && m <= NOGFX_MEMORY_TYPE_READBACK,
          "heap size or memory type");
  auto x = nogfx_create_gpu_heap((nogfx_device*)p->ptr, n, m);
  require(x.owner, "GPU heap creation failed");
  auto q = plain("GpuHeap");
  q->gpu = x;
  q->size = n;
  q->memory = m;
  q->destroy = [x] { nogfx_destroy_gpu_heap(&x); };
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateTextureHeap") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  uint64_t n = get<uint64_t>(c, at(d, 0));
  require(n > 0 && n <= (uint64_t(1) << 32), "texture heap size");
  auto x = nogfx_create_texture_heap((nogfx_device*)p->ptr, n);
  require(x.owner, "texture heap creation failed");
  auto q = plain("TextureHeap");
  q->texheap = x;
  q->size = n;
  q->destroy = [x] { nogfx_destroy_texture_heap(&x); };
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxGetTextureSizeAlign") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto desc = get<nogfx_texture_desc>(c, at(d, 0));
  validate_texture(desc);
  auto sa = nogfx_get_texture_size_align((nogfx_device*)p->ptr, &desc);
  c.result = row({num(sa.size), num(sa.align)});
  return c.result;
}
if (op == "GfxCreateTexture") {
  c.args(d, 2, 2);
  auto p = c.handle(0, "Device"), heap = c.handle(1, "TextureHeap");
  same_device(p, heap);
  auto desc = get<nogfx_texture_desc>(c, at(d, 0));
  validate_texture(desc);
  auto off = get<uint64_t>(c, at(d, 1));
  auto sa = nogfx_get_texture_size_align((nogfx_device*)p->ptr, &desc);
  require(sa.align && off % sa.align == 0 && off <= heap->size &&
              sa.size <= heap->size - off,
          "texture placement");
  auto x =
      nogfx_create_texture((nogfx_device*)p->ptr, &desc, &heap->texheap, off);
  auto q = make("Texture", x, [x] { nogfx_destroy_texture(x); });
  q->texture = desc;
  depend(q, heap);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateRenderView") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Texture");
  auto desc = optional(c, at(d, 0), nogfx_default_render_view_desc());
  require(desc.format <= NOGFX_FORMAT_UNDEFINED &&
              desc.mip_level < p->texture.mip_levels &&
              desc.slice < p->texture.layer_count,
          "render view bounds");
  auto x = nogfx_create_render_view((nogfx_texture*)p->ptr, &desc);
  auto q = make("RenderView", x, [x] { nogfx_destroy_render_view(x); });
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateTextureDescriptorHeap") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto n = get<uint32_t>(c, at(d, 0));
  require(n > 0 && n <= 1000000, "descriptor capacity");
  auto x = nogfx_create_texture_descriptor_heap((nogfx_device*)p->ptr, n);
  auto q = make("TextureDescriptors", x,
                [x] { nogfx_destroy_texture_descriptor_heap(x); });
  q->size = n;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCopyTextureDescriptors") {
  c.args(d, 3, 2);
  auto s = c.handle(0, "TextureDescriptors"),
       t = c.handle(1, "TextureDescriptors");
  same_device(s, t);
  require(!recorded(t), "descriptor heap in use");
  auto si = get<uint32_t>(c, at(d, 0)), ti = get<uint32_t>(c, at(d, 1)),
       n = get<uint32_t>(c, at(d, 2));
  require(si <= s->size && n <= s->size - si && ti <= t->size &&
              n <= t->size - ti,
          "descriptor bounds");
  nogfx_copy_texture_descriptors((nogfx_texture_descriptor_heap*)s->ptr, si,
                                 (nogfx_texture_descriptor_heap*)t->ptr, ti, n);
  for (auto& dep : s->deps)
    depend(t, dep);
  return c.result;
}
if (op == "GfxCreateSamplerDescriptorHeap") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto n = get<uint32_t>(c, at(d, 0));
  require(n > 0 && n <= 1000000, "descriptor capacity");
  auto x = nogfx_create_sampler_descriptor_heap((nogfx_device*)p->ptr, n);
  auto q = make("SamplerDescriptors", x,
                [x] { nogfx_destroy_sampler_descriptor_heap(x); });
  q->size = n;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCopySamplerDescriptors") {
  c.args(d, 3, 2);
  auto s = c.handle(0, "SamplerDescriptors"),
       t = c.handle(1, "SamplerDescriptors");
  same_device(s, t);
  require(!recorded(t), "descriptor heap in use");
  auto si = get<uint32_t>(c, at(d, 0)), ti = get<uint32_t>(c, at(d, 1)),
       n = get<uint32_t>(c, at(d, 2));
  require(si <= s->size && n <= s->size - si && ti <= t->size &&
              n <= t->size - ti,
          "descriptor bounds");
  nogfx_copy_sampler_descriptors((nogfx_sampler_descriptor_heap*)s->ptr, si,
                                 (nogfx_sampler_descriptor_heap*)t->ptr, ti, n);
  for (auto& dep : s->deps)
    depend(t, dep);
  return c.result;
}
if (op == "GfxWriteTextureDescriptor") {
  c.args(d, 3, 2);
  auto p = c.handle(0, "TextureDescriptors"), t = c.handle(1, "Texture");
  same_device(p, t);
  require(!recorded(p), "descriptor heap in use");
  auto i = get<uint32_t>(c, at(d, 0));
  require(i < p->size, "descriptor index");
  auto type = get<nogfx_texture_descriptor_type>(c, at(d, 1));
  require(type <= NOGFX_TEXTURE_DESCRIPTOR_TYPE_STORAGE, "descriptor type");
  auto desc = optional(c, at(d, 2), nogfx_default_texture_descriptor_desc());
  require(desc.base_mip < t->texture.mip_levels &&
              desc.mip_count <= t->texture.mip_levels - desc.base_mip &&
              desc.base_layer < t->texture.layer_count &&
              desc.layer_count <= t->texture.layer_count - desc.base_layer,
          "texture descriptor mip/layer bounds");
  nogfx_write_texture_descriptor((nogfx_texture_descriptor_heap*)p->ptr, i,
                                 (nogfx_texture*)t->ptr, type, &desc);
  depend(p, t);
  return c.result;
}
if (op == "GfxWriteSamplerDescriptor") {
  c.args(d, 2, 1);
  auto p = c.handle(0, "SamplerDescriptors");
  require(!recorded(p), "descriptor heap in use");
  auto i = get<uint32_t>(c, at(d, 0));
  require(i < p->size, "descriptor index");
  auto desc = optional(c, at(d, 1), nogfx_default_sampler_desc());
  nogfx_write_sampler_descriptor((nogfx_sampler_descriptor_heap*)p->ptr, i,
                                 &desc);
  return c.result;
}
if (op == "GfxCreateGraphicsPso") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto desc = get<nogfx_graphics_pso_desc>(c, at(d, 0));
  validate_pipeline(desc);
  auto x = nogfx_create_graphics_pso((nogfx_device*)p->ptr, &desc);
  auto q = make("Pso", x, [x] { nogfx_destroy_pso(x); });
  q->state = 2;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateMeshPso") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto desc = get<nogfx_mesh_pso_desc>(c, at(d, 0));
  validate_pipeline(desc);
  auto x = nogfx_create_mesh_pso((nogfx_device*)p->ptr, &desc);
  auto q = make("Pso", x, [x] { nogfx_destroy_pso(x); });
  q->state = 2;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateComputePso") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto desc = get<nogfx_shader_stage>(c, at(d, 0));
  validate_pipeline(desc);
  auto x = nogfx_create_compute_pso((nogfx_device*)p->ptr, &desc);
  auto q = make("Pso", x, [x] { nogfx_destroy_pso(x); });
  q->state = 1;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxCreateCommandPool") {
  c.args(d, 1, 1);
  auto p = c.handle(0, "Device");
  auto queue = get<uint32_t>(c, at(d, 0));
  require(queue < nogfx_get_device_caps((nogfx_device*)p->ptr)->queue_count,
          "queue index");
  auto x = nogfx_create_command_pool((nogfx_device*)p->ptr, queue);
  auto q = make("CommandPool", x, [x] { nogfx_destroy_command_pool(x); });
  q->value = queue;
  depend(q, p);
  c.output(q);
  return c.result;
}
if (op == "GfxResetCommandPool") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "CommandPool");
  require(!busy(p), "pool in flight");
  nogfx_reset_command_pool((nogfx_command_pool*)p->ptr);
  ++p->generation;
  p->timestamps.clear();
  auto cmds = std::move(p->pool_cmds);
  p->pool_cmds.clear();
  for (auto& w : cmds)
    if (auto q = w.lock()) {
      q->state = 4;
      q->deps.clear();
      close_resource(q, /*stale_gen=*/true);
    }
  retire();
  return c.result;
}
if (op == "GfxBeginCommands") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "CommandPool");
  auto x = nogfx_begin_commands((nogfx_command_pool*)p->ptr);
  auto q = make("Commands", x);
  q->parent = p;
  q->parent_generation = p->generation;
  q->value = p->value;
  depend(q, p);
  p->pool_cmds.push_back(q);
  register_recording(q);
  c.output(q);
  return c.result;
}
if (op == "GfxEndCommands") {
  c.args(d, 0, 1);
  auto p = commands(c, 0);
  require(p->state == 0, "render pass still active");
  uint64_t ec_t0 = ax_diag_enabled() ? ax_diag_now_ns() : 0;
  nogfx_end_commands((nogfx_command_buffer*)p->ptr);
  if (ec_t0) {
    uint64_t ec_t1 = ax_diag_now_ns();
    ax_diag_emit_at(ec_t1, AX_DCAT_GPU, AX_DK_GFX_END_CMDS, AX_DPH_COMPLETE,
                    ec_t1 - ec_t0, 0, 0, 0);
  }
  p->state = 2;
  return c.result;
}
if (op == "GfxSubmit") {
  record(d, 2, 0);
  auto dev = c.handle(0, "Device");
  auto desc = get<nogfx_submit_desc>(c, at(d, 0));
  uint32_t queue = get<uint32_t>(c, at(d, 1));
  auto flight = prepare_submit(c, dev, desc, queue, false);
  nogfx_submit((nogfx_device*)dev->ptr, &desc, queue);
  if (flight.timeline)
    promote_unsubmitted_waits(flight.timeline, flight.value);
  if (ax_diag_enabled()) {
    uint64_t s_ns = ax_diag_now_ns();
    ax_diag_emit_at(s_ns, AX_DCAT_GPU, AX_DK_GFX_SUBMIT, AX_DPH_INSTANT,
                    flight.value, (uint64_t)flights.size() + 1u, 0, 0);
    if (flight.timeline)
      gpu_obs_enqueue(flight.timeline, flight.value, s_ns);
  }
  flights.push_back(std::move(flight));
  return c.result;
}
if (op == "GfxSubmitAndPresent") {
  record(d, 1, 0);
  auto dev = c.handle(0, "Device");
  auto desc = get<nogfx_submit_desc>(c, at(d, 0));
  uint32_t queue = 0;
  auto flight = prepare_submit(c, dev, desc, queue, true);
  nogfx_submit_and_present((nogfx_device*)dev->ptr, &desc);
  if (flight.timeline)
    promote_unsubmitted_waits(flight.timeline, flight.value);
  if (!g_replay_first_present.load(std::memory_order_relaxed)) {
    g_replay_first_present.store(true, std::memory_order_release);
    g_replay_cv.notify_all();
  }
  if (ax_diag_enabled()) {
    uint64_t s_ns = ax_diag_now_ns();
    ax_diag_emit_at(s_ns, AX_DCAT_GPU, AX_DK_GFX_SUBMIT, AX_DPH_INSTANT,
                    flight.value, (uint64_t)flights.size() + 1u, 1, 0);
    if (flight.timeline)
      gpu_obs_enqueue(flight.timeline, flight.value, s_ns);
  }
  flights.push_back(std::move(flight));
  return c.result;
}
if (op == "GfxAcquire") {
  c.args(d, 0, 1);
  auto p = commands(c, 0);
  require(p->state == 0 && p->value == 0 && !p->ready, "acquire state");
  sync_linux_window_extent(device(p));
  uint64_t acq_t0 = ax_diag_enabled() ? ax_diag_now_ns() : 0;
  auto f = nogfx_acquire((nogfx_command_buffer*)p->ptr);
  if (acq_t0) {
    uint64_t acq_t1 = ax_diag_now_ns();
    ax_diag_emit_at(acq_t1, AX_DCAT_GPU, AX_DK_GFX_ACQUIRE, AX_DPH_COMPLETE,
                    acq_t1 - acq_t0, (uint64_t)f.extent.x, (uint64_t)f.extent.y,
                    f.render_view ? 1u : 0u);
  }
  c.result = row({val(f.extent), absent()});
  if (f.render_view) {
    auto q = make("FrameView", f.render_view);
    q->parent = p;
    q->parent_generation = p->generation;
    depend(q, p->deps[0]);
    p->cmd_views.push_back(q);
    c.output(q);
    c.result.a[1] = some(num(0));
    p->ready = true;
    g_in_frame_count.fetch_add(1, std::memory_order_acq_rel);
  }
  return c.result;
}
if (op == "GfxSetTextureDescriptorHeap") {
  c.args(d, 0, 2);
  auto p = commands(c, 0), q = c.handle(1, "TextureDescriptors");
  same_device(p, q);
  nogfx_set_texture_descriptor_heap((nogfx_command_buffer*)p->ptr,
                                    (nogfx_texture_descriptor_heap*)q->ptr);
  depend(p, q);
  return c.result;
}
if (op == "GfxSetSamplerDescriptorHeap") {
  c.args(d, 0, 2);
  auto p = commands(c, 0), q = c.handle(1, "SamplerDescriptors");
  same_device(p, q);
  nogfx_set_sampler_descriptor_heap((nogfx_command_buffer*)p->ptr,
                                    (nogfx_sampler_descriptor_heap*)q->ptr);
  depend(p, q);
  return c.result;
}
if (op == "GfxInitializeTexture") {
  c.args(d, 0, 2);
  auto p = commands(c, 0), q = c.handle(1, "Texture");
  require(p->state == 0, "initialize in render pass");
  same_device(p, q);
  nogfx_initialize_texture((nogfx_command_buffer*)p->ptr,
                           (nogfx_texture*)q->ptr);
  depend(p, q);
  return c.result;
}
if (op == "GfxCopyMemory") {
  c.args(d, 0, 3);
  auto p = commands(c, 0);
  require(p->state == 0, "copy in render pass");
  auto s = range(c, 1), t = range(c, 2);
  require(s->size == t->size, "copy range sizes differ");
  same_device(p, s);
  same_device(p, t);
  nogfx_copy_memory((nogfx_command_buffer*)p->ptr, gpurange(s), gpurange(t));
  depend(p, s);
  depend(p, t);
  return c.result;
}
if (op == "GfxCopyMemoryToTexture") {
  c.args(d, 1, 3);
  auto p = commands(c, 0);
  require(p->state == 0, "copy in render pass");
  auto r = range(c, 1), t = c.handle(2, "Texture");
  same_device(p, r);
  same_device(p, t);
  auto desc = optional(c, at(d, 0), nogfx_default_texture_copy_desc());
  validate_copy(t, r, desc);
  nogfx_copy_memory_to_texture((nogfx_command_buffer*)p->ptr, gpurange(r),
                               (nogfx_texture*)t->ptr, &desc);
  depend(p, r);
  depend(p, t);
  return c.result;
}
if (op == "GfxCopyTextureToMemory") {
  c.args(d, 1, 3);
  auto p = commands(c, 0);
  require(p->state == 0, "copy in render pass");
  auto r = range(c, 2), t = c.handle(1, "Texture");
  same_device(p, r);
  same_device(p, t);
  auto desc = optional(c, at(d, 0), nogfx_default_texture_copy_desc());
  validate_copy(t, r, desc);
  nogfx_copy_texture_to_memory((nogfx_command_buffer*)p->ptr,
                               (nogfx_texture*)t->ptr, gpurange(r), &desc);
  depend(p, r);
  depend(p, t);
  return c.result;
}
if (op == "GfxBarrier") {
  c.args(d, 4, 1);
  auto p = commands(c, 0);
  constexpr uint64_t kStageMask = uint64_t(
      NOGFX_STAGE_INDIRECT | NOGFX_STAGE_INDEX_INPUT | NOGFX_STAGE_VERTEX |
      NOGFX_STAGE_TASK | NOGFX_STAGE_MESH | NOGFX_STAGE_DEPTH_STENCIL_TESTS |
      NOGFX_STAGE_FRAGMENT | NOGFX_STAGE_COLOR_OUTPUT | NOGFX_STAGE_COMPUTE |
      NOGFX_STAGE_TRANSFER | NOGFX_STAGE_HOST | NOGFX_STAGE_ALL_COMMANDS |
      NOGFX_STAGE_DISPATCH_INDIRECT);
  constexpr uint64_t kAccessMask =
      uint64_t(NOGFX_ACCESS_TRANSFER_READ | NOGFX_ACCESS_TRANSFER_WRITE |
               NOGFX_ACCESS_SHADER_READ | NOGFX_ACCESS_SHADER_WRITE |
               NOGFX_ACCESS_COLOR_READ | NOGFX_ACCESS_COLOR_WRITE |
               NOGFX_ACCESS_DEPTH_STENCIL_READ |
               NOGFX_ACCESS_DEPTH_STENCIL_WRITE | NOGFX_ACCESS_INDIRECT_READ |
               NOGFX_ACCESS_INDEX_READ | NOGFX_ACCESS_HOST_READ |
               NOGFX_ACCESS_DESCRIPTOR_READ | NOGFX_ACCESS_HOST_WRITE);
  auto s1 = get<nogfx_stage>(c, at(d, 0));
  auto a1 = get<nogfx_access>(c, at(d, 1));
  auto s2 = get<nogfx_stage>(c, at(d, 2));
  auto a2 = get<nogfx_access>(c, at(d, 3));
  require((uint64_t(s1) & ~kStageMask) == 0 &&
              (uint64_t(s2) & ~kStageMask) == 0,
          "invalid nogfx_stage");
  require((uint64_t(a1) & ~kAccessMask) == 0 &&
              (uint64_t(a2) & ~kAccessMask) == 0,
          "invalid nogfx_access");
  nogfx_barrier((nogfx_command_buffer*)p->ptr, s1, a1, s2, a2);
  return c.result;
}
if (op == "GfxWriteTimestamp") {
  c.args(d, 1, 1);
  auto p = commands(c, 0);
  constexpr uint64_t kStageMask = uint64_t(
      NOGFX_STAGE_INDIRECT | NOGFX_STAGE_INDEX_INPUT | NOGFX_STAGE_VERTEX |
      NOGFX_STAGE_TASK | NOGFX_STAGE_MESH | NOGFX_STAGE_DEPTH_STENCIL_TESTS |
      NOGFX_STAGE_FRAGMENT | NOGFX_STAGE_COLOR_OUTPUT | NOGFX_STAGE_COMPUTE |
      NOGFX_STAGE_TRANSFER | NOGFX_STAGE_HOST | NOGFX_STAGE_ALL_COMMANDS |
      NOGFX_STAGE_DISPATCH_INDIRECT);
  auto st = get<nogfx_stage>(c, at(d, 0));
  require((uint64_t(st) & ~kStageMask) == 0, "invalid nogfx_stage");
  auto pool = p->deps[0];
  auto q = plain("Timestamp");
  q->parent = pool;
  q->parent_generation = pool->generation;
  depend(q, device(pool));
  nogfx_write_timestamp((nogfx_command_buffer*)p->ptr, &q->value, st);
  pool->timestamps.push_back(q);
  depend(p, q);
  c.output(q);
  return c.result;
}
if (op == "GfxReadTimestamps") {
  c.args(d, 0, 1);
  auto p = c.handle(0, "CommandPool");
  require(!busy(p), "timestamps in flight");
  nogfx_read_timestamps((nogfx_command_pool*)p->ptr);
  for (auto& q : p->timestamps)
    if (q)
      q->ready = true;
  return c.result;
}
if (op == "GfxBeginRenderPass") {
  record(d, 2, 0);
  auto p = commands(c, 0);
  require(p->state == 0, "nested render pass");
  auto desc = get<nogfx_rendering_desc>(c, at(d, 0));
  require(desc.color_count <= 8, "color attachment limit");
  for (uint32_t k = 0; k < desc.color_count; ++k)
    require(desc.colors[k].render_view != nullptr,
            "missing color attachment render view");
  auto rflags = get<nogfx_rendering_flags>(c, at(d, 1));
  require((uint64_t(rflags) & ~uint64_t(NOGFX_RENDERING_FLAGS_SUSPENDING |
                                        NOGFX_RENDERING_FLAGS_RESUMING)) == 0,
          "invalid nogfx_rendering_flags");
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    if (q->kind == "FrameView")
      require(q->parent.lock() == p,
              "frame view belongs to another command buffer");
    same_device(p, q);
    depend(p, q);
  }
  nogfx_begin_render_pass((nogfx_command_buffer*)p->ptr, &desc, rflags);
  p->state = 1;
  return c.result;
}
if (op == "GfxEndRenderPass") {
  c.args(d, 0, 1);
  auto p = commands(c, 0);
  require(p->state == 1, "no render pass");
  nogfx_end_render_pass((nogfx_command_buffer*)p->ptr);
  p->state = 0;
  return c.result;
}
if (op == "GfxSetViewport") {
  c.args(d, 1, 1);
  auto p = commands(c, 0);
  auto desc = get<nogfx_viewport>(c, at(d, 0));
  nogfx_set_viewport((nogfx_command_buffer*)p->ptr, &desc);
  return c.result;
}
if (op == "GfxSetScissor") {
  c.args(d, 1, 1);
  auto p = commands(c, 0);
  auto desc = get<nogfx_scissor>(c, at(d, 0));
  nogfx_set_scissor((nogfx_command_buffer*)p->ptr, &desc);
  return c.result;
}
if (op == "GfxSetDepthStencil") {
  c.args(d, 1, 1);
  auto p = commands(c, 0);
  auto desc = get<nogfx_depth_stencil_state>(c, at(d, 0));
  nogfx_set_depth_stencil((nogfx_command_buffer*)p->ptr, &desc);
  return c.result;
}
if (op == "GfxBindPso") {
  c.args(d, 0, 2);
  auto p = commands(c, 0), q = c.handle(1, "Pso");
  same_device(p, q);
  require(q->state == (p->state == 1 ? 2u : 1u), "pipeline/pass mismatch");
  nogfx_bind_pso((nogfx_command_buffer*)p->ptr, (nogfx_pso*)q->ptr);
  p->serial = q->state;
  depend(p, q);
  return c.result;
}
if (op == "GfxDraw") {
  record(d, 5, 0);
  require(c.h.size() >= 1, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  nogfx_draw((nogfx_command_buffer*)p->ptr, root, get<uint32_t>(c, at(d, 1)),
             get<uint32_t>(c, at(d, 2)), get<uint32_t>(c, at(d, 3)),
             get<uint32_t>(c, at(d, 4)));
  return c.result;
}
if (op == "GfxDrawIndexed") {
  record(d, 7, 0);
  require(c.h.size() >= 2, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  auto type = get<nogfx_index_type>(c, at(d, 1));
  require(type <= NOGFX_INDEX_TYPE_UINT32, "index type");
  uint64_t width = type == NOGFX_INDEX_TYPE_UINT16 ? 2 : 4;
  uint64_t first = get<uint32_t>(c, at(d, 4)),
           count = get<uint32_t>(c, at(d, 2));
  require(range(c, 1)->offset % width == 0 &&
              (first + count) <= range(c, 1)->size / width,
          "index buffer bounds");
  nogfx_draw_indexed((nogfx_command_buffer*)p->ptr, root, gpurange(range(c, 1)),
                     get<nogfx_index_type>(c, at(d, 1)),
                     get<uint32_t>(c, at(d, 2)), get<uint32_t>(c, at(d, 3)),
                     get<uint32_t>(c, at(d, 4)), get<int32_t>(c, at(d, 5)),
                     get<uint32_t>(c, at(d, 6)));
  return c.result;
}
if (op == "GfxDrawIndirect") {
  record(d, 3, 0);
  require(c.h.size() >= 2, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  indirect_bounds(range(c, 1), uint(at(d, 1)), uint(at(d, 2)), 16);
  nogfx_draw_indirect((nogfx_command_buffer*)p->ptr, root,
                      gpurange(range(c, 1)), get<uint32_t>(c, at(d, 1)),
                      get<uint32_t>(c, at(d, 2)));
  return c.result;
}
if (op == "GfxDrawIndexedIndirect") {
  record(d, 4, 0);
  require(c.h.size() >= 3, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  auto itype = get<nogfx_index_type>(c, at(d, 1));
  require(itype <= NOGFX_INDEX_TYPE_UINT32, "index type");
  uint64_t iwidth = itype == NOGFX_INDEX_TYPE_UINT16 ? 2 : 4;
  require(range(c, 1)->offset % iwidth == 0, "index buffer alignment");
  indirect_bounds(range(c, 2), uint(at(d, 2)), uint(at(d, 3)), 20);
  nogfx_draw_indexed_indirect((nogfx_command_buffer*)p->ptr, root,
                              gpurange(range(c, 1)), itype,
                              gpurange(range(c, 2)), get<uint32_t>(c, at(d, 2)),
                              get<uint32_t>(c, at(d, 3)));
  return c.result;
}
if (op == "GfxDispatch") {
  record(d, 2, 0);
  require(c.h.size() >= 1, "handle count");
  auto p = commands(c, 0);
  require(p->state == 0 && p->serial == 1, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  nogfx_dispatch((nogfx_command_buffer*)p->ptr, root,
                 get<nogfx_uint32x3>(c, at(d, 1)));
  return c.result;
}
if (op == "GfxDispatchIndirect") {
  record(d, 1, 0);
  require(c.h.size() >= 2, "handle count");
  auto p = commands(c, 0);
  require(p->state == 0 && p->serial == 1, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  indirect_bounds(range(c, 1), 1, 12, 12);
  nogfx_dispatch_indirect((nogfx_command_buffer*)p->ptr, root,
                          gpurange(range(c, 1)));
  return c.result;
}
if (op == "GfxDrawMeshlets") {
  record(d, 2, 0);
  require(c.h.size() >= 1, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  nogfx_draw_meshlets((nogfx_command_buffer*)p->ptr, root,
                      get<nogfx_uint32x3>(c, at(d, 1)));
  return c.result;
}
if (op == "GfxDrawMeshletsIndirect") {
  record(d, 3, 0);
  require(c.h.size() >= 2, "handle count");
  auto p = commands(c, 0);
  require(p->state == 1 && p->serial == 2, "draw/dispatch state");
  const void* root = rootptr(c, at(d, 0));
  for (size_t i = 1; i < c.h.size(); i++) {
    auto q = c.handle(i);
    same_device(p, q);
    depend(p, q);
  }
  require(
      nogfx_get_device_caps((nogfx_device*)device(p)->ptr)->indirect_mesh_draw,
      "indirect mesh draw unsupported");
  indirect_bounds(range(c, 1), uint(at(d, 1)), uint(at(d, 2)), 12);
  nogfx_draw_meshlets_indirect(
      (nogfx_command_buffer*)p->ptr, root, gpurange(range(c, 1)),
      get<uint32_t>(c, at(d, 1)), get<uint32_t>(c, at(d, 2)));
  return c.result;
}
