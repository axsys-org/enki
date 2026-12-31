// FreeType expands strokes into filled contours. It never rasterizes glyphs.
V stroke_path(Ctx& c, const V& d) {
  c.args(d, 5, 0);
  auto path = get<sf_path>(c, at(d, 0));
  float width = get<float>(c, at(d, 1));
  unsigned join = get<unsigned>(c, at(d, 2));
  unsigned cap = get<unsigned>(c, at(d, 3));
  float miter = get<float>(c, at(d, 4));
  require(width > 0 && width <= 32767 && miter >= 1 && miter <= 10000 &&
              join <= 2 && cap <= 2,
          "invalid stroke style");
  struct ThreadStrokePool {
    FT_Library library = nullptr;
    FT_Stroker stroker = nullptr;
    bool ensure() {
      if (!library) {
        if (FT_Init_FreeType(&library) != 0) {
          library = nullptr;
          return false;
        }
      }
      if (!stroker) {
        if (FT_Stroker_New(library, &stroker) != 0) {
          stroker = nullptr;
          return false;
        }
      }
      return true;
    }
    ~ThreadStrokePool() {
      if (stroker)
        FT_Stroker_Done(stroker);
      if (library)
        FT_Done_FreeType(library);
    }
  };
  static thread_local ThreadStrokePool tl_pool;
  require(tl_pool.ensure(), "FreeType stroke failure");
  struct Stroke {
    FT_Library library = nullptr;
    FT_Stroker stroker = nullptr;
    FT_Outline outline{};
    ~Stroke() {
      if (outline.points)
        FT_Outline_Done(library, &outline);
      if (stroker)
        FT_Stroker_Rewind(stroker);
    }
  } state{tl_pool.library, tl_pool.stroker, {}};
  auto check = [](FT_Error error) {
    require(error == 0, "FreeType stroke failure");
  };
  FT_Stroker_Rewind(state.stroker);
  constexpr double units = 64.;
  FT_Stroker_LineJoin joins[] = {FT_STROKER_LINEJOIN_MITER_FIXED,
                                 FT_STROKER_LINEJOIN_ROUND,
                                 FT_STROKER_LINEJOIN_BEVEL};
  FT_Stroker_LineCap caps[] = {FT_STROKER_LINECAP_BUTT,
                               FT_STROKER_LINECAP_ROUND,
                               FT_STROKER_LINECAP_SQUARE};
  FT_Stroker_Set(state.stroker, FT_Fixed(std::llround(width * units / 2)),
                 caps[cap], joins[join],
                 FT_Fixed(std::llround(miter * 65536.)));
  auto point = [](sf_vec p) {
    require(std::isfinite(p.x) && std::isfinite(p.y) &&
                std::abs(p.x) <= 100000 && std::abs(p.y) <= 100000,
            "stroke coordinate range");
    return FT_Vector{FT_Pos(std::llround(p.x * units)),
                     FT_Pos(std::llround(p.y * units))};
  };
  bool active = false;
  bool empty = false;
  for (size_t i = 0; i < path.count; ++i) {
    const auto& s = path.segments[i];
    if (s.op == SF_MOVE) {
      if (active)
        check(FT_Stroker_EndSubPath(state.stroker));
      bool closed = false;
      bool drawable = false;
      auto p = point(s.p[0]);
      for (size_t j = i + 1; j < path.count && path.segments[j].op != SF_MOVE;
           ++j) {
        if (path.segments[j].op == SF_CLOSE) {
          closed = true;
          break;
        }
        const auto& next = path.segments[j];
        unsigned count = next.op == SF_LINE    ? 1
                         : next.op == SF_QUAD  ? 2
                         : next.op == SF_CUBIC ? 3
                                               : 0;
        require(count, "invalid stroke segment");
        for (unsigned k = 0; k < count; ++k) {
          auto q = point(next.p[k]);
          drawable |= q.x != p.x || q.y != p.y;
        }
      }
      // EndSubPath is unsafe when FreeType has never emitted a segment.
      // Include fixed-point rounding here: tiny contours can also collapse.
      empty = !drawable;
      active = false;
      if (empty)
        continue;
      check(FT_Stroker_BeginSubPath(state.stroker, &p, !closed));
      active = true;
    } else {
      if (empty) {
        if (s.op == SF_CLOSE)
          empty = false;
        continue;
      }
      require(active, "stroke contour must begin with Move");
      if (s.op == SF_LINE) {
        auto p = point(s.p[0]);
        check(FT_Stroker_LineTo(state.stroker, &p));
      } else if (s.op == SF_QUAD) {
        auto a = point(s.p[0]), b = point(s.p[1]);
        check(FT_Stroker_ConicTo(state.stroker, &a, &b));
      } else if (s.op == SF_CUBIC) {
        auto a = point(s.p[0]), b = point(s.p[1]), z = point(s.p[2]);
        check(FT_Stroker_CubicTo(state.stroker, &a, &b, &z));
      } else if (s.op == SF_CLOSE) {
        check(FT_Stroker_EndSubPath(state.stroker));
        active = false;
      } else
        throw Error("invalid stroke segment");
    }
  }
  if (active)
    check(FT_Stroker_EndSubPath(state.stroker));
  FT_UInt points = 0, contours = 0;
  check(FT_Stroker_GetCounts(state.stroker, &points, &contours));
  if (!points)
    return val(sf_path{nullptr, 0, SF_NONZERO});
  require(points <= 30000 && contours <= 30000, "stroke complexity limit");
  check(
      FT_Outline_New(state.library, points, FT_Int(contours), &state.outline));
  state.outline.n_points = 0;
  state.outline.n_contours = 0;
  FT_Stroker_Export(state.stroker, &state.outline);
  struct Output {
    std::vector<sf_segment> segments;
    static sf_vec p(const FT_Vector* p) {
      return {float(p->x / units), float(p->y / units)};
    }
    static int move(const FT_Vector* a, void* data) {
      try {
        auto& v = static_cast<Output*>(data)->segments;
        if (!v.empty())
          v.push_back({SF_CLOSE, {}});
        v.push_back({SF_MOVE, {p(a)}});
        return 0;
      } catch (...) {
        return FT_Err_Out_Of_Memory;
      }
    }
    static int line(const FT_Vector* a, void* data) {
      try {
        static_cast<Output*>(data)->segments.push_back({SF_LINE, {p(a)}});
        return 0;
      } catch (...) {
        return FT_Err_Out_Of_Memory;
      }
    }
    static int quad(const FT_Vector* a, const FT_Vector* b, void* data) {
      try {
        static_cast<Output*>(data)->segments.push_back({SF_QUAD, {p(a), p(b)}});
        return 0;
      } catch (...) {
        return FT_Err_Out_Of_Memory;
      }
    }
    static int cubic(const FT_Vector* a, const FT_Vector* b, const FT_Vector* z,
                     void* data) {
      try {
        static_cast<Output*>(data)->segments.push_back(
            {SF_CUBIC, {p(a), p(b), p(z)}});
        return 0;
      } catch (...) {
        return FT_Err_Out_Of_Memory;
      }
    }
  } out;
  FT_Outline_Funcs funcs{
      Output::move, Output::line, Output::quad, Output::cubic, 0, 0};
  check(FT_Outline_Decompose(&state.outline, &funcs, &out));
  if (!out.segments.empty())
    out.segments.push_back({SF_CLOSE, {}});
  sf_path result{out.segments.data(), out.segments.size(), SF_NONZERO};
  return val(result);
}
