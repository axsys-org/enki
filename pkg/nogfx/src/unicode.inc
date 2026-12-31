// ICU supplies UAX #9, #14 and #29; shaping is a separate HarfBuzz operation.
void unicode_check(UErrorCode status) {
  if (U_FAILURE(status))
    throw Error(u_errorName(status), unsigned(status), "unicode");
}
V analyze_text(Ctx& c, const V& data) {
  c.args(data, 4, 0);
  auto utf8 = bytes(at(data, 0));
  auto locale = bytes(at(data, 1));
  auto direction = get<uint32_t>(c, at(data, 2));
  require(utf8.size() <= 262144 && locale.size() <= 128 && direction <= 2,
          "Unicode analysis limits/direction");
  require(std::find(locale.begin(), locale.end(), 0) == locale.end(),
          "locale contains NUL");
  locale.push_back(0);
  UErrorCode status = U_ZERO_ERROR;
  int32_t count = 0;
  u_strFromUTF8(nullptr, 0, &count, reinterpret_cast<const char*>(utf8.data()),
                int32_t(utf8.size()), &status);
  if (status == U_BUFFER_OVERFLOW_ERROR)
    status = U_ZERO_ERROR;
  unicode_check(status);
  std::vector<UChar> text(size_t(count) + 1);
  u_strFromUTF8(text.data(), count + 1, nullptr,
                reinterpret_cast<const char*>(utf8.data()),
                int32_t(utf8.size()), &status);
  unicode_check(status);
  std::vector<uint32_t> offsets(size_t(count) + 1);
  struct Script {
    uint32_t start, end;
    UScriptCode code;
  };
  std::vector<Script> scripts;
  for (int32_t byte = 0, unit = 0; byte < int32_t(utf8.size());) {
    int32_t start = byte;
    UChar32 cp;
    U8_NEXT(utf8.data(), byte, int32_t(utf8.size()), cp);
    require(cp >= 0, "invalid UTF-8");
    offsets[unit++] = uint32_t(start);
    if (U16_LENGTH(cp) == 2)
      offsets[unit++] = uint32_t(start);
    scripts.push_back(
        {uint32_t(start), uint32_t(byte), uscript_getScript(cp, &status)});
    unicode_check(status);
  }
  offsets[count] = uint32_t(utf8.size());
  auto boundaries = [&](UBreakIteratorType type) {
    UErrorCode error = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> iterator(
        ubrk_open(type, reinterpret_cast<const char*>(locale.data()),
                  text.data(), count, &error),
        ubrk_close);
    unicode_check(error);
    require(bool(iterator), "Unicode break iterator allocation failed");
    V result = row({});
    for (int32_t pos = ubrk_first(iterator.get()); pos != UBRK_DONE;
         pos = ubrk_next(iterator.get())) {
      if (type == UBRK_LINE)
        result.a.push_back(
            row({num(offsets[pos]),
                 num(ubrk_getRuleStatus(iterator.get()) >= UBRK_LINE_HARD)}));
      else
        result.a.push_back(num(offsets[pos]));
    }
    return result;
  };
  auto graphemes = boundaries(UBRK_CHARACTER);
  auto breaks = boundaries(UBRK_LINE);
  std::unique_ptr<UBiDi, decltype(&ubidi_close)> paragraph(ubidi_open(),
                                                           ubidi_close);
  std::unique_ptr<UBiDi, decltype(&ubidi_close)> line(ubidi_open(),
                                                      ubidi_close);
  require(paragraph && line, "Unicode bidi allocation failed");
  ubidi_setPara(paragraph.get(), text.data(), count,
                direction == 0 ? UBIDI_DEFAULT_LTR : (direction == 2 ? 1 : 0),
                nullptr, &status);
  unicode_check(status);
  UBiDi* selected = paragraph.get();
  int32_t base = 0;
  const auto& range = at(data, 3);
  length(range);
  if (!range.a.empty()) {
    record(range, 2, 0);
    auto begin = get<uint32_t>(c, at(range, 0));
    auto end = get<uint32_t>(c, at(range, 1));
    require(begin <= end && end <= utf8.size(), "Unicode line range bounds");
    auto is_boundary = [&](uint32_t byte) {
      return std::any_of(graphemes.a.begin(), graphemes.a.end(),
                         [&](const V& v) { return uint(v) == byte; });
    };
    require(is_boundary(begin) && is_boundary(end),
            "Unicode line splits grapheme");
    base = int32_t(std::find(offsets.begin(), offsets.end(), begin) -
                   offsets.begin());
    auto limit = int32_t(std::find(offsets.begin(), offsets.end(), end) -
                         offsets.begin());
    if (begin != end) {
      ubidi_setLine(paragraph.get(), base, limit, line.get(), &status);
      unicode_check(status);
      selected = line.get();
    } else {
      selected = nullptr;
    }
  }
  V runs = row({});
  if (selected) {
    int32_t run_count = ubidi_countRuns(selected, &status);
    unicode_check(status);
    for (int32_t i = 0; i < run_count; ++i) {
      int32_t start, length;
      auto dir = ubidi_getVisualRun(selected, i, &start, &length);
      runs.a.push_back(
          row({num(offsets[base + start]), num(offsets[base + start + length]),
               num(dir == UBIDI_RTL ? 2 : 1),
               num(ubidi_getLevelAt(selected, start))}));
    }
  }
  // Resolve Common/Inherited scripts to adjacent strong scripts for shaping.
  UScriptCode last = USCRIPT_COMMON;
  for (const auto& script : scripts)
    if (script.code != USCRIPT_COMMON && script.code != USCRIPT_INHERITED) {
      last = script.code;
      break;
    }
  for (auto& script : scripts) {
    if (script.code == USCRIPT_COMMON || script.code == USCRIPT_INHERITED)
      script.code = last;
    else
      last = script.code;
  }
  V script_runs = row({});
  for (size_t i = 0; i < scripts.size();) {
    size_t end = i + 1;
    while (end < scripts.size() && scripts[end].code == scripts[i].code)
      ++end;
    const char* name = uscript_getShortName(scripts[i].code);
    require(name && strlen(name) == 4, "Unicode script tag");
    uint32_t tag = 0;
    for (int j = 0; j < 4; ++j)
      tag = (tag << 8) | uint8_t(name[j]);
    script_runs.a.push_back(
        row({num(scripts[i].start), num(scripts[end - 1].end), num(tag)}));
    i = end;
  }
  UVersionInfo version;
  u_getUnicodeVersion(version);
  char version_text[U_MAX_VERSION_STRING_LENGTH];
  u_versionToString(version, version_text);
  return row({num(1), graphemes, breaks, runs, script_runs,
              bar(version_text, strlen(version_text))});
}
