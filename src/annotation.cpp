#include "annotation.hpp"

#include <random>

namespace rc {
namespace {

PointF Mix(PointF a, PointF b, float t) {
  return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)};
}

D2D1_COLOR_F Ink(ColorSetting color, float opacity) {
  return D2D1::ColorF(color.rgba >> 8, (color.rgba & 255) / 255.0f * opacity);
}

ComPtr<ID2D1StrokeStyle> RoundStyle(ID2D1Factory* factory, bool dashed = false) {
  ComPtr<ID2D1StrokeStyle> style;
  factory->CreateStrokeStyle(
      D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
          D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10,
          dashed ? D2D1_DASH_STYLE_DASH : D2D1_DASH_STYLE_SOLID), nullptr, 0, &style);
  return style;
}

}  // namespace

PointF ArrowPath::At(float t) const {
  const PointF mid = Mix(controlA, controlB, t);
  return Mix(Mix(Mix(start, controlA, t), mid, t), Mix(mid, Mix(controlB, end, t), t), t);
}

void InitializeArrow(ShapeCommand& shape, ArrowOptions options) {
  static thread_local std::mt19937 random(static_cast<unsigned>(GetTickCount64()));
  std::uniform_real_distribution<float> magnitude(.72f, 1.22f);
  const float side = (random() & 1) ? 1.0f : -1.0f;
  shape.arrow = options;
  shape.bendOffset = {};
  shape.bendA = side * magnitude(random);
  shape.bendB = -side * magnitude(random);
}

ArrowPath MakeArrowPath(const ShapeCommand& shape) {
  const auto start = shape.start, tip = shape.end;
  const float x = tip.x - start.x, y = tip.y - start.y;
  const float length = std::max(.001f, std::hypot(x, y));
  const float bend = shape.arrow.Curved() ? shape.arrow.curvature * std::min(length * .72f, 560.0f) : 0;
  // The two inner cubic weights sum to 3/4 at t=1/2. Offset both
  // controls together, preserving the original S-curve and its curvature slider.
  const PointF offset = shape.arrow.Curved() ? shape.bendOffset : PointF{};
  const float dx = (x * offset.x - y * offset.y) * (4.f / 3);
  const float dy = (y * offset.x + x * offset.y) * (4.f / 3);
  const auto control = [&](float t, float side) {
    return PointF{start.x + x * t - y / length * bend * side + dx,
                  start.y + y * t + x / length * bend * side + dy};
  };
  ArrowPath path{start, control(1.f / 3, shape.bendA), control(2.f / 3, shape.bendB), tip, tip};
  path.bendHandle = path.At(.5f);  // Before trimming the shaft for hollow heads.
  const float head = std::min(length * .42f, std::max(8.f, shape.style.stroke.width * 3.8f));
  const bool open = shape.arrow.kind == ArrowKind::Open || shape.arrow.kind == ArrowKind::Curve;
  // Trim the cubic at the head base so the dashed shaft cannot show through a hollow tip.
  float low = 0, high = 1;
  for (int i = 0; i < 14; ++i) {
    const float t = (low + high) * .5f;
    const auto p = path.At(t);
    if (std::hypot(tip.x - p.x, tip.y - p.y) > head) low = t;
    else high = t;
  }
  const PointF base = path.At(high);
  if (!open) {
    path.controlB = Mix(Mix(start, path.controlA, high), Mix(path.controlA, path.controlB, high), high);
    path.controlA = Mix(start, path.controlA, high);
    path.end = base;
  }
  const float nx = (base.y - tip.y) * .52f, ny = (tip.x - base.x) * .52f;
  path.left = {base.x + nx, base.y + ny};
  path.right = {base.x - nx, base.y - ny};
  return path;
}

void SetArrowBendHandle(ShapeCommand& shape, PointF point) {
  if (shape.kind != ShapeKind::Arrow || !shape.arrow.Curved()) return;
  const float x = shape.end.x - shape.start.x, y = shape.end.y - shape.start.y;
  const float squared = x * x + y * y;
  if (squared < 1.f) return;
  const auto current = MakeArrowPath(shape).bendHandle;
  const float dx = point.x - current.x, dy = point.y - current.y;
  shape.bendOffset.x += (dx * x + dy * y) / squared;
  shape.bendOffset.y += (dy * x - dx * y) / squared;
}

float CornerRadius(const ShapeCommand& shape) {
  return std::min({shape.style.cornerRadius, std::abs(shape.end.x - shape.start.x) * .5f,
                   std::abs(shape.end.y - shape.start.y) * .5f});
}

LinePattern MakeLinePattern(const ShapeCommand& shape) {
  const float width = shape.style.stroke.width;
  const float length = std::hypot(shape.end.x - shape.start.x, shape.end.y - shape.start.y);
  const float density = std::clamp(shape.lineDensity, 0.f, 1.f);
  if (density >= 1 || length < 2 * width + 2) return {};
  // Account for two round caps in each gap. Fit a whole number of dashes
  // so both handles always terminate on ink, even after a resize.
  const float dash = std::max(5.f, width * 1.8f);
  const float space = std::max(24.f, width * 7.f) * (1 - density) * (1 - density);
  const float gap = width + space;
  const float count = std::max(2.f, std::round((length + gap) / (dash + gap)));
  const float scale = (length - (count - 1) * width) / (count * dash + (count - 1) * space);
  return {dash * scale, width + space * scale};
}

bool HitLine(const ShapeCommand& shape, PointF point, float tolerance) {
  if (DistanceToSegment(point, shape.start, shape.end) > tolerance) return false;
  const auto pattern = MakeLinePattern(shape);
  if (pattern.gap <= 0) return true;
  const float dx = shape.end.x - shape.start.x, dy = shape.end.y - shape.start.y;
  const float length = std::hypot(dx, dy);
  const float distance = ((point.x - shape.start.x) * dx + (point.y - shape.start.y) * dy) / length;
  const float period = pattern.dash + pattern.gap;
  const float from = std::floor(std::clamp(distance, 0.f, length) / period) * period;
  if (distance <= from + pattern.dash) return true;
  const float nearest = (distance - from - pattern.dash < from + period - distance) ?
      from + pattern.dash : std::min(length, from + period);
  const auto p = Mix(shape.start, shape.end, nearest / length);
  return std::hypot(point.x - p.x, point.y - p.y) <= tolerance;
}

void DrawShape(ID2D1RenderTarget* target, ID2D1Factory* factory, const ShapeCommand& shape,
               float dx, float dy, float minimumWidth) {
  const auto& style = shape.style;
  const float width = std::max(minimumWidth, style.stroke.width);
  ComPtr<ID2D1SolidColorBrush> stroke, fill;
  if (FAILED(target->CreateSolidColorBrush(Ink(style.stroke.color, style.stroke.opacity), &stroke))) return;
  if (style.fillOpacity > 0)
    target->CreateSolidColorBrush(Ink(style.fill, style.fillOpacity), &fill);
  const auto point = [=](PointF p) { return D2D1::Point2F(p.x + dx, p.y + dy); };
  const RectF r = NormalizeRect(shape.start, shape.end);
  if (shape.kind == ShapeKind::Rectangle) {
    const float radius = CornerRadius(shape);
    const auto box = D2D1::RoundedRect({r.left + dx, r.top + dy, r.right + dx, r.bottom + dy}, radius, radius);
    if (fill) target->FillRoundedRectangle(box, fill.Get());
    target->DrawRoundedRectangle(box, stroke.Get(), width);
  } else if (shape.kind == ShapeKind::Ellipse) {
    const auto ellipse = D2D1::Ellipse(point(Mix(shape.start, shape.end, .5f)),
                                       (r.right - r.left) * .5f, (r.bottom - r.top) * .5f);
    if (fill) target->FillEllipse(ellipse, fill.Get());
    target->DrawEllipse(ellipse, stroke.Get(), width);
  } else if (shape.kind == ShapeKind::Line) {
    const auto pattern = MakeLinePattern(shape);
    ComPtr<ID2D1StrokeStyle> line;
    if (pattern.gap > width) {
      const float dashes[] = {pattern.dash / width, pattern.gap / width};
      factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND,
          D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND,
          10, D2D1_DASH_STYLE_CUSTOM), dashes, 2, &line);
    }
    if (!line) line = RoundStyle(factory);
    target->DrawLine(point(shape.start), point(shape.end), stroke.Get(), width, line.Get());
  } else {
    const auto path = MakeArrowPath(shape);
    const bool filled = shape.arrow.kind == ArrowKind::Filled;
    const bool dashed = shape.arrow.kind == ArrowKind::Dashed || shape.arrow.kind == ArrowKind::DashedCurve;
    ComPtr<ID2D1PathGeometry> shaft, head;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&shaft)) || FAILED(shaft->Open(&sink))) return;
    sink->BeginFigure(point(path.start), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier({point(path.controlA), point(path.controlB), point(path.end)});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    target->DrawGeometry(shaft.Get(), stroke.Get(), width, RoundStyle(factory, dashed).Get());
    if (FAILED(factory->CreatePathGeometry(&head)) || FAILED(head->Open(sink.ReleaseAndGetAddressOf()))) return;
    sink->BeginFigure(point(path.left), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(point(path.tip));
    sink->AddLine(point(path.right));
    sink->EndFigure(filled || dashed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    if (filled) target->FillGeometry(head.Get(), stroke.Get());
    else target->DrawGeometry(head.Get(), stroke.Get(), width, RoundStyle(factory).Get());
  }
}

std::vector<PenSample> PenTrace(const PenCommand& pen) {
  std::vector<PenSample> samples;
  samples.reserve(pen.points.size());
  if (pen.points.size() < 3 || pen.stabilization <= 0) {
    for (size_t i = 0; i < pen.points.size(); ++i)
      samples.push_back({pen.points[i], PenPointWidth(pen, i)});
    return samples;
  }
  auto points = pen.points;
  // Zero-phase low-pass filter. Distance weighting makes the response independent
  // of mouse sampling rate. Keep the two actual contact points pinned.
  const float radius = 4.f * pen.stabilization + 20.f * pen.stabilization * pen.stabilization;
  const auto weight = [&](size_t i) {
    const auto a = pen.points[i - 1], b = pen.points[i];
    return std::exp(-std::hypot(a.x - b.x, a.y - b.y) / radius);
  };
  for (size_t i = 1; i + 1 < points.size(); ++i)
    points[i] = Mix(points[i], points[i - 1], weight(i));
  for (size_t i = points.size() - 1; i > 1; --i)
    points[i - 1] = Mix(points[i - 1], points[i], weight(i));
  // Round sparse corners with quadratic segments. Interpolate pressure along
  // the same subdivision, leaving a raw stroke entirely untouched at 0%.
  const float blend = std::min(.5f, pen.stabilization);
  samples.push_back({points.front(), PenPointWidth(pen, 0)});
  for (size_t i = 1; i + 1 < points.size(); ++i) {
    const PointF center = points[i];
    const float width = PenPointWidth(pen, i);
    const auto a = Mix(center, points[i - 1], blend);
    const auto b = Mix(center, points[i + 1], blend);
    const float deviation = DistanceToSegment(center, a, b);
    if (deviation < .35f) {
      samples.push_back({center, width});
      continue;
    }
    const float wa = std::lerp(width, PenPointWidth(pen, i - 1), blend);
    const float wb = std::lerp(width, PenPointWidth(pen, i + 1), blend);
    const int segments = std::clamp(static_cast<int>(std::ceil(std::sqrt(deviation * 2))), 2, 16);
    for (int j = 0; j <= segments; ++j) {
      const float t = static_cast<float>(j) / segments;
      samples.push_back({Mix(Mix(a, center, t), Mix(center, b, t), t),
                         std::lerp(std::lerp(wa, width, t), std::lerp(width, wb, t), t)});
    }
  }
  samples.push_back({points.back(), PenPointWidth(pen, points.size() - 1)});
  return samples;
}

void DrawPen(ID2D1RenderTarget* target, ID2D1Factory* factory, const PenCommand& pen,
             float dx, float dy, float minimumWidth) {
  if (pen.points.empty()) return;
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(target->CreateSolidColorBrush(Ink(pen.style.color, pen.style.opacity), &brush))) return;
  ComPtr<ID2D1PathGeometry> geometry;
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return;
  // One winding fill: overlapping round joins never build up alpha or leave seams.
  sink->SetFillMode(D2D1_FILL_MODE_WINDING);
  const auto samples = PenTrace(pen);
  PointF prev{};
  float prevRadius = 0;
  for (const auto& sample : samples) {
    const PointF p{sample.point.x + dx, sample.point.y + dy};
    const float radius = std::max(minimumWidth, sample.width) * .5f;
    const float x = p.x - prev.x, y = p.y - prev.y, length = std::hypot(x, y);
    if (prevRadius > 0 && length > .001f) {
      const float nx = -y / length, ny = x / length;
      sink->BeginFigure({prev.x - nx * prevRadius, prev.y - ny * prevRadius}, D2D1_FIGURE_BEGIN_FILLED);
      sink->AddLine({p.x - nx * radius, p.y - ny * radius});
      sink->AddLine({p.x + nx * radius, p.y + ny * radius});
      sink->AddLine({prev.x + nx * prevRadius, prev.y + ny * prevRadius});
      sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    }
    const auto size = D2D1::SizeF(radius, radius);
    sink->BeginFigure({p.x + radius, p.y}, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddArc({{p.x - radius, p.y}, size, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL});
    sink->AddArc({{p.x + radius, p.y}, size, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    prev = p;
    prevRadius = radius;
  }
  if (SUCCEEDED(sink->Close())) {
    const auto mode = target->GetAntialiasMode();
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target->FillGeometry(geometry.Get(), brush.Get());
    target->SetAntialiasMode(mode);
  }
}

namespace {

// DirectWrite supplies fully shaped runs, including font fallback and kerning.
// Stroke each glyph contour before drawing the foreground layout.
class OutlineRenderer final : public IDWriteTextRenderer {
 public:
  OutlineRenderer(ID2D1RenderTarget* target, ID2D1Factory* factory, ID2D1Brush* brush, float width)
      : target_(target), factory_(factory), brush_(brush), width_(width), style_(RoundStyle(factory)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown) && iid != __uuidof(IDWritePixelSnapping) &&
        iid != __uuidof(IDWriteTextRenderer)) return E_NOINTERFACE;
    *out = static_cast<IDWriteTextRenderer*>(this);
    AddRef();
    return S_OK;
  }
  // Scoped to a synchronous IDWriteTextLayout::Draw call.
  ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* disabled) override {
    *disabled = TRUE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* matrix) override {
    D2D1_MATRIX_3X2_F m;
    target_->GetTransform(&m);
    *matrix = {m._11, m._12, m._21, m._22, m._31, m._32};
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* pixels) override {
    float x, y;
    target_->GetDpi(&x, &y);
    *pixels = x / 96.0f;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE,
      const DWRITE_GLYPH_RUN* run, const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
    ComPtr<ID2D1PathGeometry> glyphs;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory_->CreatePathGeometry(&glyphs)) || FAILED(glyphs->Open(&sink))) return E_FAIL;
    const HRESULT hr = run->fontFace->GetGlyphRunOutline(run->fontEmSize, run->glyphIndices,
        run->glyphAdvances, run->glyphOffsets, run->glyphCount, run->isSideways, run->bidiLevel & 1, sink.Get());
    if (FAILED(hr) || FAILED(sink->Close())) return E_FAIL;
    D2D1::Matrix3x2F original;
    target_->GetTransform(&original);
    target_->SetTransform(D2D1::Matrix3x2F::Translation(x, y) * original);
    target_->DrawGeometry(glyphs.Get(), brush_, width_ * 2, style_.Get());
    target_->SetTransform(original);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) override {
    return S_OK;
  }

 private:
  ID2D1RenderTarget* target_;
  ID2D1Factory* factory_;
  ID2D1Brush* brush_;
  float width_;
  ComPtr<ID2D1StrokeStyle> style_;
};

}  // namespace

void DrawAnnotationText(ID2D1RenderTarget* target, ID2D1Factory* factory, IDWriteFactory* write,
                        const TextCommand& command, float dx, float dy) {
  if (!write || command.text.empty()) return;
  const auto& style = command.style;
  ComPtr<IDWriteTextFormat> format;
  if (FAILED(write->CreateTextFormat(AppTypeface(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, style.size, L"zh-CN", &format))) return;
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  const auto ink = Ink(style.color, style.opacity);
  ComPtr<ID2D1SolidColorBrush> foreground, border;
  if (FAILED(target->CreateSolidColorBrush(ink, &foreground))) return;
  if (style.outline) {
    const float luma = .2126f * ink.r + .7152f * ink.g + .0722f * ink.b;
    target->CreateSolidColorBrush(D2D1::ColorF(luma > .5f ? 0x111622u : 0xFFFFFFu, ink.a), &border);
  }
  const auto draw = [&](std::wstring_view text, float x, float y) {
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(write->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format.Get(),
                                        4096, 4096, &layout))) return;
    if (border) {
      OutlineRenderer renderer(target, factory, border.Get(), style.outlineWidth);
      layout->Draw(nullptr, &renderer, x, y);
    }
    target->DrawTextLayout({x, y}, layout.Get(), foreground.Get(), D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
  };
  float x = dx + command.origin.x, y = dy + command.origin.y;
  if (!style.vertical) return draw(command.text, x, y);
  const float advance = style.size * 1.16f;
  const std::wstring_view text(command.text);
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == L'\r') continue;
    if (text[i] == L'\n') { x += advance; y = dy + command.origin.y; continue; }
    const bool pair = IS_HIGH_SURROGATE(text[i]) && i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1]);
    draw(text.substr(i, pair ? 2 : 1), x, y);
    if (pair) ++i;
    y += advance;
  }
}

namespace {

RectF InkBounds(const EditCommand& command, float minimumWidth) {
  RectF rect{};
  float pad = 2;
  const auto include = [&](PointF p) {
    rect.left = std::min(rect.left, p.x);
    rect.top = std::min(rect.top, p.y);
    rect.right = std::max(rect.right, p.x);
    rect.bottom = std::max(rect.bottom, p.y);
  };
  if (const auto* pen = std::get_if<PenCommand>(&command)) {
    if (pen->points.empty()) return {};
    rect = NormalizeRect(pen->points.front(), pen->points.front());
    for (const auto& p : pen->points) include(p);
    pad += std::max(minimumWidth, PenMaximumWidth(*pen)) * .5f;
  } else if (const auto* shape = std::get_if<ShapeCommand>(&command)) {
    rect = NormalizeRect(shape->start, shape->end);
    pad += std::max(minimumWidth, shape->style.stroke.width) * .5f;
    if (shape->kind == ShapeKind::Arrow) {
      const auto path = MakeArrowPath(*shape);
      include(path.left);
      include(path.right);
      for (int i = 1; i <= 48; ++i) include(path.At(i / 48.f));
    }
  } else if (const auto* text = std::get_if<TextCommand>(&command)) {
    const auto& style = text->style;
    size_t lines = 1, length = 0, longest = 0;
    for (wchar_t ch : text->text) {
      if (ch == L'\n') { ++lines; length = 0; }
      else if (ch != L'\r') longest = std::max(longest, ++length);
    }
    const float w = style.size * (style.vertical ? lines * 1.16f : longest * 1.5f);
    const float h = style.size * (style.vertical ? longest * 1.16f : lines * 1.6f);
    rect = {text->origin.x, text->origin.y, text->origin.x + w, text->origin.y + h};
    pad += style.size * .5f + style.outlineWidth;
  }
  return {rect.left - pad, rect.top - pad, rect.right + pad, rect.bottom + pad};
}

}  // namespace

void AnnotationLayer::Draw(ID2D1RenderTarget* target, ID2D1Factory* factory, IDWriteFactory* write,
                           const EditCommand& command, float dx, float dy, float minimumWidth) {
  if (std::holds_alternative<MosaicCommand>(command)) return;
  const auto paint = [&](ID2D1RenderTarget* canvas) {
    canvas->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    canvas->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (const auto* pen = std::get_if<PenCommand>(&command))
      DrawPen(canvas, factory, *pen, dx, dy, minimumWidth);
    else if (const auto* shape = std::get_if<ShapeCommand>(&command))
      DrawShape(canvas, factory, *shape, dx, dy, minimumWidth);
    else if (const auto* text = std::get_if<TextCommand>(&command))
      DrawAnnotationText(canvas, factory, write, *text, dx, dy);
  };
  const auto fallback = [&] {
    const auto aa = target->GetAntialiasMode();
    const auto textAA = target->GetTextAntialiasMode();
    paint(target);
    target->SetAntialiasMode(aa);
    target->SetTextAntialiasMode(textAA);
  };

  D2D1::Matrix3x2F transform;
  target->GetTransform(&transform);
  const auto r = InkBounds(command, minimumWidth);
  const auto a = transform.TransformPoint({r.left + dx, r.top + dy});
  const auto b = transform.TransformPoint({r.right + dx, r.bottom + dy});
  const auto size = target->GetSize();
  const float left = std::max(0.f, std::floor(a.x) - 1), top = std::max(0.f, std::floor(a.y) - 1);
  const float right = std::min(size.width, std::ceil(b.x) + 1), bottom = std::min(size.height, std::ceil(b.y) + 1);
  if (left >= right || top >= bottom) return;

  // Render only the ink at twice device resolution. Each linear sample at
  // the exact center of four premultiplied texels is their box average.
  constexpr float edge = 512;
  if (!tile_ && FAILED(target->CreateCompatibleRenderTarget(D2D1::SizeF(edge * 2, edge * 2), &tile_)))
    return fallback();
  ComPtr<ID2D1Bitmap> bitmap;
  if (FAILED(tile_->GetBitmap(&bitmap))) return fallback();
  target->SetTransform(D2D1::Matrix3x2F::Identity());
  for (float y = top; y < bottom; y += edge) {
    for (float x = left; x < right; x += edge) {
      const float w = std::min(edge, right - x), h = std::min(edge, bottom - y);
      const D2D1_RECT_F source{0, 0, w * 2, h * 2};
      tile_->BeginDraw();
      tile_->SetTransform(D2D1::Matrix3x2F::Identity());
      tile_->PushAxisAlignedClip(source, D2D1_ANTIALIAS_MODE_ALIASED);
      tile_->Clear(D2D1::ColorF(0, 0, 0, 0));
      tile_->SetTransform(transform * D2D1::Matrix3x2F::Translation(-x, -y) * D2D1::Matrix3x2F::Scale(2, 2));
      paint(tile_.Get());
      tile_->PopAxisAlignedClip();
      if (FAILED(tile_->EndDraw())) {
        // Restrict the fallback to this tile so previous translucent ink
        // isn't composited a second time.
        target->PushAxisAlignedClip({x, y, x + w, y + h}, D2D1_ANTIALIAS_MODE_ALIASED);
        target->SetTransform(transform);
        fallback();
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->PopAxisAlignedClip();
      } else {
        target->DrawBitmap(bitmap.Get(), {x, y, x + w, y + h}, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, source);
      }
    }
  }
  target->SetTransform(transform);
}

}  // namespace rc
