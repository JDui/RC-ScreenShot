#include "overlay.hpp"

#include "annotation.hpp"
#include "slider.hpp"
#include "stitch.hpp"

#include <commdlg.h>
#include <commctrl.h>
#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <limits>
#include <string_view>
#include <utility>

namespace rc {
namespace {

bool IsDrawingModifier(WPARAM key) {
  return key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU;
}

bool DrawingModifierDown() {
  return ((GetKeyState(VK_SHIFT) | GetKeyState(VK_CONTROL) | GetKeyState(VK_MENU)) & 0x8000) != 0;
}

constexpr wchar_t kOverlayClass[] = L"RC-ScreenShot.Overlay";
constexpr UINT_PTR kUnitTimer = 1;
constexpr UINT_PTR kSettingPreviewTimer = 2;
constexpr UINT_PTR kSnapshotAnimationTimer = 3;
constexpr UINT_PTR kSnapshotDockTimer = 4;
constexpr UINT_PTR kSnapshotRestoreTimer = 5;
constexpr UINT_PTR kUiaDebounceTimer = 6;
constexpr UINT_PTR kUiaTimeoutTimer = 7;
constexpr UINT_PTR kHoverAnimationTimer = 8;
constexpr UINT_PTR kScrollTimer = 9;
constexpr UINT_PTR kLongPreviewTimer = 10;
constexpr UINT_PTR kTextCaretTimer = 11;
// Long-capture cadence: a 30 ms scheduler tick dispatches a capture+stitch
// step every kScrollStepMs, then wheels one notch so the page keeps moving.
constexpr UINT kScrollTickMs = 30;
constexpr auto kSubtitleInterval = std::chrono::milliseconds(90);
constexpr float kSubtitleGutter = 40.0f;
constexpr UINT kScrollStepMs = 120;
constexpr int kScrollMinFrameWidth = 64;
constexpr int kScrollMinFrameHeight = 120;
// A bounded settle period on every wheel. Never issue the next wheel
// until the current viewport is accounted for.
constexpr int kScrollMaxSettleWaits = 32;
constexpr int kScrollMaxStuckSteps = 7;
constexpr int kScrollMaxRows = 30000;
constexpr size_t kScrollMaxBytes = 192ull * 1024 * 1024;
// Vertical captures keep a rolling 2048-row window in the preview texture
// (tail for downward, head for upward) so captures may grow past the GPU's
// maximum bitmap size; rightward captures mirror the whole (capped) width.
constexpr int kScrollPreviewRows = 2048;
// Preview float window (post-capture) layout constants.
constexpr UINT kLongPreviewAnimMs = 260;        // entrance/transition duration
constexpr UINT kLongPreviewStageMs = 220;       // View/Crop/Annotate switch duration
// Backdrop dim behind the review float window.  The top/bottom edge feather
// fades to exactly this alpha so the image melts into the backdrop instead of
// ending on a hard border, so the two must stay in lockstep.
constexpr float kLongPreviewDimAlpha = 0.72f;
// Share of the screen height (the active monitor, not the image) taken by the
// feather at its top and bottom edge.
constexpr float kLongPreviewFeather = 0.01f;
// Post-capture review shows the stitched image at 100% (1 image pixel = 1 px)
// with a minimap on the right marking the visible window; drag to navigate.
constexpr float kLongPreviewWheelStep = 0.16f;  // viewport height scrolled per wheel notch
constexpr int kLongPreviewThumbMaxWidth = 140;  // minimap width
constexpr int kLongPreviewThumbMargin = 18;     // gap to the viewport edge
// Utility actions share the main row, separated from Save by a gutter.
constexpr int kUtilityButtonSize = 20;
constexpr int kUtilityButtonGap = 6;
constexpr int kUtilityEdge = 9;
constexpr int kUtilityWidth = kUtilityEdge + kUtilityButtonSize * 2 + kUtilityButtonGap + 10;
// Debounce for restoring the committed frame after hovering a thumbnail.
// A quick pass across the gaps between thumbnails stays on the previewed
// frame; only a genuine pause (or leaving the panel) snaps back.
constexpr UINT kSnapshotRestoreDelayMs = 180;
constexpr UINT kUiaDebounceDelayMs = 55;
constexpr UINT kUiaQueryTimeoutMs = 240;
constexpr float kHoverAnimationSeconds = 0.09f;
constexpr UINT kUnitDetectionFinishedMessage = WM_APP + 0x431;
constexpr UINT kWindowEnumerationFinishedMessage = WM_APP + 0x432;
constexpr UINT kUiaQueryFinishedMessage = WM_APP + 0x433;
constexpr int kSnapshotIconSize = 44;
constexpr int kSnapshotThumbWidth = 92;
constexpr int kSnapshotThumbHeight = 58;
constexpr int kSnapshotThumbGap = 7;
// Thumbnail reveal is intentionally staggered, but capped so a 30-frame burst
// still becomes visible within the single expand transition.
constexpr float kSnapshotStaggerProgress = 0.055f;
constexpr int kToolbarMargin = 6;
constexpr int kToolbarToolSize = 30;
constexpr int kToolbarToolGap = 6;
constexpr int kToolbarActionSize = 32;
constexpr int kToolbarSelectHeight = kToolbarToolSize + 2 * kToolbarMargin;
constexpr int kToolbarWidth = 532;
constexpr int kToolbarLongWidth = 320;
constexpr int kToolbarLongWide = 45;
constexpr int kToolbarLongFinish = 60;
constexpr int kToolbarSecondaryTop = kToolbarSelectHeight;
constexpr int kToolbarSecondaryHeight = slider::height;
constexpr int kToolbarPropertyTop = kToolbarSecondaryTop + kToolbarSecondaryHeight + kToolbarToolGap;
constexpr int kToolbarEditHeight = kToolbarPropertyTop + kToolbarSecondaryHeight + kToolbarMargin;
constexpr int kPropertyInset = 8;
constexpr int kPropertyMiddle = 204;
constexpr int kPropertyMiddleBurst = 184;
constexpr std::wstring_view kTextPlaceholder = L"输入文字";

float SnapshotAnimationEase(float rawProgress, bool expanding) {
  const float raw = std::clamp(rawProgress, 0.0f, 1.0f);
  if (!expanding) return raw * raw * raw;  // ease-in-cubic for a decisive collapse
  // Ease-out-back with a deliberately small overshoot.  Callers clamp the
  // reveal geometry to the panel bounds while the raw value remains useful
  // for the visual settle of the icon.
  constexpr float c1 = 1.25f;
  constexpr float c3 = c1 + 1.0f;
  const float x = raw - 1.0f;
  return 1.0f + c3 * x * x * x + c1 * x * x;
}

float SnapshotDockEase(float rawProgress) {
  const float raw = std::clamp(rawProgress, 0.0f, 1.0f);
  // Standard ease-out-back: it starts at the corner (0), settles at the
  // toolbar (1), and only overshoots by a few pixels near the end.
  constexpr float c1 = 1.15f;
  constexpr float c3 = c1 + 1.0f;
  const float x = raw - 1.0f;
  return std::clamp(1.0f + c3 * x * x * x + c1 * x * x, 0.0f, 1.035f);
}

float SnapshotRevealProgress(float progress) {
  return std::clamp(progress, 0.0f, 1.0f);
}

float SnapshotItemProgress(size_t index, size_t count, float revealProgress,
                           bool opensDownward = false) {
  if (count <= 1) return 1.0f;
  // Stagger from the edge attached to the icon so items follow the reveal.
  const size_t revealIndex = opensDownward ? std::min(index, count - 1)
                                           : count - 1 - std::min(index, count - 1);
  const float delay = std::min(0.35f, static_cast<float>(revealIndex) * kSnapshotStaggerProgress);
  const float span = std::max(0.01f, 1.0f - delay);
  return std::clamp((revealProgress - delay) / span, 0.0f, 1.0f);
}

RECT AnimatedSnapshotPanelRect(const RECT& panel, float revealProgress, bool opensDownward) {
  const float reveal = SnapshotRevealProgress(revealProgress);
  const float panelScale = 0.985f + 0.015f * reveal;
  const int panelHeight = std::max(0, static_cast<int>(panel.bottom - panel.top));
  const int scaledHeight = std::clamp(static_cast<int>(std::lround(
      panelHeight * panelScale * reveal)), 0, panelHeight);
  RECT animated = panel;
  if (opensDownward) animated.bottom = animated.top + scaledHeight;
  else animated.top = animated.bottom - scaledHeight;
  return animated;
}

constexpr std::array<uint32_t, 9> kPresetColors{{
    0xFF3B30FF, 0xFF9500FF, 0xFFCC00FF, 0x34C759FF, 0x32ADE6FF,
    0x007AFFFF, 0xAF52DEFF, 0xFFFFFFFF, 0x111111FF}};
constexpr std::array<const wchar_t*, 9> kPresetNames{{
    L"红色", L"橙色", L"黄色", L"绿色", L"青色", L"蓝色", L"紫色", L"白色", L"黑色"}};

enum ContextCommand : UINT {
  kContextToolBase = 5000,
  kContextColorBase = 5100,
  kContextMoreColor = 5199,
  kContextSizeBase = 5200,
  kContextOpacityBase = 5300,
  kContextFillOpacityBase = 5400,
  kContextMosaicPixel = 5500,
  kContextMosaicBlur,
  kContextMosaicCover,
  kContextTextHorizontal,
  kContextTextVertical,
  kContextTextOutline,
  kContextUndo = 5600,
  kContextRedo,
  kContextCopy,
  kContextSave,
  kContextCancel
};

constexpr std::array<Tool, 9> kContextTools{{
    Tool::Pen, Tool::Rectangle, Tool::Ellipse, Tool::Line, Tool::Arrow, Tool::Text,
    Tool::MosaicBrush, Tool::MosaicRectangle, Tool::Select}};
constexpr std::array<const wchar_t*, 9> kContextToolNames{{
    L"画笔", L"矩形", L"圆形", L"直线", L"箭头", L"文字",
    L"马赛克笔", L"框选马赛克", L"选择/调整选区"}};
constexpr std::array<float, 7> kContextSizes{{2, 4, 8, 16, 32, 64, 96}};
constexpr std::array<float, 4> kContextOpacities{{0.25f, 0.5f, 0.75f, 1.0f}};

D2D1_COLOR_F ColorFromSetting(const ColorSetting& setting, float opacity = 1.0f) {
  const uint32_t value = setting.rgba;
  return D2D1::ColorF(((value >> 24) & 255) / 255.0f, ((value >> 16) & 255) / 255.0f,
                      ((value >> 8) & 255) / 255.0f, (value & 255) / 255.0f * opacity);
}

RECT ToLocal(const RECT& rect, const RECT& virtualBounds) {
  RECT local = rect;
  OffsetRect(&local, -virtualBounds.left, -virtualBounds.top);
  return local;
}

D2D1_RECT_F ToD2D(const RECT& rect) {
  return D2D1::RectF(static_cast<float>(rect.left), static_cast<float>(rect.top),
                     static_cast<float>(rect.right), static_cast<float>(rect.bottom));
}

// Non-linear easings shared by the preview float window transitions.
float EaseOutCubic(float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  const float p = 1.0f - t;
  return 1.0f - p * p * p;
}

float EaseInOutCubic(float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) / 2.0f;
}

float Lerp(float a, float b, float t) { return a + (b - a) * t; }

D2D1_RECT_F LerpRect(const D2D1_RECT_F& from, const D2D1_RECT_F& to, float t) {
  return D2D1::RectF(Lerp(from.left, to.left, t), Lerp(from.top, to.top, t),
                     Lerp(from.right, to.right, t), Lerp(from.bottom, to.bottom, t));
}

bool HasArea(const RECT& rect, int minimum = 4) {
  return rect.right - rect.left >= minimum && rect.bottom - rect.top >= minimum;
}

RectF EmptyBounds() {
  return {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
          std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
}

void IncludePoint(RectF& bounds, PointF point) {
  bounds.left = std::min(bounds.left, point.x);
  bounds.top = std::min(bounds.top, point.y);
  bounds.right = std::max(bounds.right, point.x);
  bounds.bottom = std::max(bounds.bottom, point.y);
}

RectF Inflate(RectF bounds, float amount) {
  if (bounds.left > bounds.right || bounds.top > bounds.bottom) return {};
  return {bounds.left - amount, bounds.top - amount, bounds.right + amount, bounds.bottom + amount};
}

const ShapeCommand* EndpointShape(const EditCommand* command) {
  const auto* shape = command ? std::get_if<ShapeCommand>(command) : nullptr;
  return shape && (shape->kind == ShapeKind::Line || shape->kind == ShapeKind::Arrow)
             ? shape : nullptr;
}

RectF CommandBounds(const EditCommand& command) {
  if (const auto* pen = std::get_if<PenCommand>(&command)) {
    if (pen->points.empty()) return {};
    RectF bounds = EmptyBounds();
    for (const auto& sample : PenTrace(*pen)) IncludePoint(bounds, sample.point);
    return Inflate(bounds, std::max(4.0f, PenMaximumWidth(*pen) * 0.5f + 2.0f));
  }
  if (const auto* shape = std::get_if<ShapeCommand>(&command)) {
    RectF bounds = NormalizeRect(shape->start, shape->end);
    if (shape->kind == ShapeKind::Arrow) {
      const auto arrow = MakeArrowPath(*shape);
      IncludePoint(bounds, arrow.left);
      IncludePoint(bounds, arrow.right);
      for (int i = 1; i <= 48; ++i) IncludePoint(bounds, arrow.At(i / 48.f));
    }
    return Inflate(bounds, std::max(4.0f, shape->style.stroke.width * 0.5f + 2.0f));
  }
  if (const auto* mosaic = std::get_if<MosaicCommand>(&command)) {
    if (!mosaic->brush) return Inflate(mosaic->bounds, 2.0f);
    if (mosaic->points.empty()) return {};
    RectF bounds = EmptyBounds();
    for (const PointF point : mosaic->points) IncludePoint(bounds, point);
    return Inflate(bounds, std::max(4.0f, mosaic->brushSize * 0.5f));
  }
  const auto* text = std::get_if<TextCommand>(&command);
  if (!text || text->text.empty()) return {};
  const float advance = std::max(8.0f, text->style.size * 1.16f);
  float lineWidth = 0.0f;
  float maxLineWidth = 0.0f;
  int lines = 1;
  int currentColumnLength = 0;
  int maxColumnLength = 0;
  for (const wchar_t character : text->text) {
    if (character == L'\r') continue;
    if (character == L'\n') {
      maxLineWidth = std::max(maxLineWidth, lineWidth);
      lineWidth = 0.0f;
      ++lines;
      maxColumnLength = std::max(maxColumnLength, currentColumnLength);
      currentColumnLength = 0;
      continue;
    }
    if (IS_LOW_SURROGATE(character)) continue;
    lineWidth += text->style.size * (character >= 0x2E80 ? 1.0f : 0.62f);
    ++currentColumnLength;
  }
  maxLineWidth = std::max(maxLineWidth, lineWidth);
  maxColumnLength = std::max(maxColumnLength, currentColumnLength);
  if (text->style.vertical) {
    const RectF bounds{text->origin.x, text->origin.y,
                      text->origin.x + std::max(advance, static_cast<float>(lines) * advance),
                      text->origin.y + std::max(advance, static_cast<float>(maxColumnLength) * advance)};
    return text->style.outline ? Inflate(bounds, text->style.outlineWidth) : bounds;
  }
  const RectF bounds{text->origin.x, text->origin.y, text->origin.x + std::max(advance, maxLineWidth),
                     text->origin.y + std::max(advance, static_cast<float>(lines) * text->style.size * 1.25f)};
  return text->style.outline ? Inflate(bounds, text->style.outlineWidth) : bounds;
}

bool NearRect(const RectF& bounds, PointF point, float radius) {
  return point.x >= bounds.left - radius && point.x <= bounds.right + radius &&
         point.y >= bounds.top - radius && point.y <= bounds.bottom + radius;
}

bool HitCommandGeometry(const EditCommand& command, PointF point) {
  if (const auto* pen = std::get_if<PenCommand>(&command)) {
    const auto points = PenTrace(*pen);
    for (size_t i = 1; i < points.size(); ++i) {
      const float width = std::max(points[i - 1].width, points[i].width);
      if (DistanceToSegment(point, points[i - 1].point, points[i].point) <= std::max(5.f, width * .5f + 4)) return true;
    }
    return false;
  }
  if (const auto* shape = std::get_if<ShapeCommand>(&command)) {
    const float tolerance = std::max(5.0f, shape->style.stroke.width * 0.5f + 4.0f);
    if (shape->kind == ShapeKind::Line)
      return HitLine(*shape, point, tolerance);
    if (shape->kind == ShapeKind::Arrow) {
      const auto arrow = MakeArrowPath(*shape);
      PointF previous = arrow.start;
      for (int i = 1; i <= 48; ++i) {
        const auto next = arrow.At(i / 48.f);
        if (DistanceToSegment(point, previous, next) <= tolerance) return true;
        previous = next;
      }
      if (DistanceToSegment(point, arrow.left, arrow.tip) <= tolerance ||
          DistanceToSegment(point, arrow.right, arrow.tip) <= tolerance) return true;
      if (shape->arrow.kind == ArrowKind::Open || shape->arrow.kind == ArrowKind::Curve) return false;
      if (DistanceToSegment(point, arrow.left, arrow.right) <= tolerance) return true;
      if (shape->arrow.kind != ArrowKind::Filled) return false;
      const auto side = [&](PointF a, PointF b) {
        return (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x) > 0;
      };
      const bool inside = side(arrow.left, arrow.tip);
      return inside == side(arrow.tip, arrow.right) && inside == side(arrow.right, arrow.left);
    }
    const RectF bounds = NormalizeRect(shape->start, shape->end);
    if (!NearRect(bounds, point, tolerance)) return false;
    const float rx = std::max(.5f, (bounds.right - bounds.left) * .5f);
    const float ry = std::max(.5f, (bounds.bottom - bounds.top) * .5f);
    const float x = std::abs(point.x - (bounds.left + bounds.right) * .5f);
    const float y = std::abs(point.y - (bounds.top + bounds.bottom) * .5f);
    float distance;
    if (shape->kind == ShapeKind::Rectangle) {
      const float radius = CornerRadius(*shape), qx = x - rx + radius, qy = y - ry + radius;
      distance = std::hypot(std::max(0.f, qx), std::max(0.f, qy)) + std::min(0.f, std::max(qx, qy)) - radius;
    } else {
      distance = (std::hypot(x / rx, y / ry) - 1) * std::min(rx, ry);
    }
    return std::abs(distance) <= tolerance || (shape->style.fillOpacity > 0 && distance < 0);
  }
  if (const auto* mosaic = std::get_if<MosaicCommand>(&command)) {
    if (!mosaic->brush) return Contains(Inflate(mosaic->bounds, 2.0f), point);
    const float radius = std::max(5.0f, mosaic->brushSize * 0.5f + 2.0f);
    for (size_t i = 1; i < mosaic->points.size(); ++i) {
      if (DistanceToSegment(point, mosaic->points[i - 1], mosaic->points[i]) <= radius) return true;
    }
    return !mosaic->points.empty() &&
           std::hypot(point.x - mosaic->points.front().x, point.y - mosaic->points.front().y) <= radius;
  }
  return Contains(CommandBounds(command), point);
}

void TransformPoint(PointF& point, const RectF& before, const RectF& after) {
  const float width = std::max(1.0f, before.right - before.left);
  const float height = std::max(1.0f, before.bottom - before.top);
  point.x = after.left + (point.x - before.left) * (after.right - after.left) / width;
  point.y = after.top + (point.y - before.top) * (after.bottom - after.top) / height;
}

void TransformCommand(EditCommand& command, const RectF& before, const RectF& after) {
  if (auto* pen = std::get_if<PenCommand>(&command)) {
    for (PointF& point : pen->points) TransformPoint(point, before, after);
    const float scale = std::sqrt(std::abs((after.right - after.left) /
                                           std::max(1.0f, before.right - before.left)) *
                                  std::abs((after.bottom - after.top) /
                                           std::max(1.0f, before.bottom - before.top)));
    pen->style.width = std::clamp(pen->style.width * scale, 1.0f, 128.0f);
  } else if (auto* shape = std::get_if<ShapeCommand>(&command)) {
    TransformPoint(shape->start, before, after);
    TransformPoint(shape->end, before, after);
    shape->style.stroke.width = std::clamp(shape->style.stroke.width *
                                           std::sqrt(std::abs((after.right - after.left) /
                                                              std::max(1.0f, before.right - before.left)) *
                                                     std::abs((after.bottom - after.top) /
                                                              std::max(1.0f, before.bottom - before.top))),
                                           1.0f, 128.0f);
  } else if (auto* mosaic = std::get_if<MosaicCommand>(&command)) {
    for (PointF& point : mosaic->points) TransformPoint(point, before, after);
    PointF start{mosaic->bounds.left, mosaic->bounds.top};
    PointF end{mosaic->bounds.right, mosaic->bounds.bottom};
    TransformPoint(start, before, after);
    TransformPoint(end, before, after);
    mosaic->bounds = NormalizeRect(start, end);
    mosaic->brushSize = std::clamp(mosaic->brushSize *
                                   std::sqrt(std::abs((after.right - after.left) /
                                                      std::max(1.0f, before.right - before.left)) *
                                             std::abs((after.bottom - after.top) /
                                                      std::max(1.0f, before.bottom - before.top))),
                                   4.0f, 256.0f);
  } else if (auto* text = std::get_if<TextCommand>(&command)) {
    TransformPoint(text->origin, before, after);
    const float scale = std::sqrt(std::abs((after.right - after.left) /
                                           std::max(1.0f, before.right - before.left)) *
                                  std::abs((after.bottom - after.top) /
                                           std::max(1.0f, before.bottom - before.top)));
    text->style.size = std::clamp(text->style.size * scale, 8.0f, 256.0f);
  }
}

bool CommandMatchesTool(const EditCommand& command, Tool tool) {
  if (tool == Tool::Select) return true;
  if (tool == Tool::Pen) return std::holds_alternative<PenCommand>(command);
  if (tool == Tool::MosaicBrush) {
    const auto* mosaic = std::get_if<MosaicCommand>(&command);
    return mosaic && mosaic->brush;
  }
  if (tool == Tool::Text) return std::holds_alternative<TextCommand>(command);
  if (tool == Tool::MosaicRectangle) {
    const auto* mosaic = std::get_if<MosaicCommand>(&command);
    return mosaic && !mosaic->brush;
  }
  const auto* shape = std::get_if<ShapeCommand>(&command);
  if (!shape) return false;
  switch (tool) {
    case Tool::Rectangle: return shape->kind == ShapeKind::Rectangle;
    case Tool::Ellipse: return shape->kind == ShapeKind::Ellipse;
    case Tool::Line: return shape->kind == ShapeKind::Line;
    case Tool::Arrow: return shape->kind == ShapeKind::Arrow;
    default: return false;
  }
}

bool ChooseColorFor(HWND owner, ColorSetting& color) {
  static COLORREF custom[16]{};
  const uint32_t rgba = color.rgba;
  CHOOSECOLORW chooser{sizeof(chooser)};
  chooser.hwndOwner = owner; chooser.lpCustColors = custom;
  chooser.rgbResult = RGB((rgba >> 24) & 255, (rgba >> 16) & 255, (rgba >> 8) & 255);
  chooser.Flags = CC_FULLOPEN | CC_RGBINIT;
  if (!ChooseColorW(&chooser)) return false;
  color.rgba = (GetRValue(chooser.rgbResult) << 24) | (GetGValue(chooser.rgbResult) << 16) |
               (GetBValue(chooser.rgbResult) << 8) | (rgba & 255);
  return true;
}

D2D1_COLOR_F MosaicPreviewColor(MosaicStyle style, float opacity = .30f) {
  return style == MosaicStyle::Cover ? D2D1::ColorF(D2D1::ColorF::Black)
                                     : D2D1::ColorF(.2f, .75f, 1.f, opacity);
}

void DrawMosaicPreview(ID2D1RenderTarget* target, ID2D1Factory* factory, const MosaicCommand& mosaic,
                       float dx, float dy, float minimumWidth) {
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(target->CreateSolidColorBrush(MosaicPreviewColor(mosaic.style), &brush))) return;
  if (!mosaic.brush) {
    const auto& r = mosaic.bounds;
    target->FillRectangle(D2D1::RectF(dx + r.left, dy + r.top, dx + r.right, dy + r.bottom), brush.Get());
    return;
  }
  const auto& points = mosaic.points;
  if (points.empty()) return;
  // Direct2D centers antialiasing on the outline. Shift it outward by half
  // a pixel to match the opaque core and one-pixel rim in the raster mask.
  const float width = std::max(minimumWidth, mosaic.brushSize + (mosaic.style == MosaicStyle::Cover ? 1.f : 0.f));
  const D2D1_POINT_2F first{dx + points.front().x, dy + points.front().y};
  if (points.size() == 1) {
    target->FillEllipse({first, width * .5f, width * .5f}, brush.Get());
    return;
  }
  // Stroke the entire path once so overlapping caps cannot darken the joins.
  ComPtr<ID2D1PathGeometry> geometry;
  ComPtr<ID2D1GeometrySink> sink;
  if (FAILED(factory->CreatePathGeometry(&geometry)) || FAILED(geometry->Open(&sink))) return;
  sink->BeginFigure(first, D2D1_FIGURE_BEGIN_HOLLOW);
  for (size_t i = 1; i < points.size(); ++i) sink->AddLine({dx + points[i].x, dy + points[i].y});
  sink->EndFigure(D2D1_FIGURE_END_OPEN);
  if (FAILED(sink->Close())) return;
  ComPtr<ID2D1StrokeStyle> rounded;
  factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(
      D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
      nullptr, 0, &rounded);
  target->DrawGeometry(geometry.Get(), brush.Get(), width, rounded.Get());
}

uint64_t MosaicSignature(std::span<const EditCommand> commands, const RECT& selection) {
  uint64_t hash = 1469598103934665603ull;
  const auto mix = [&](uint64_t value) {
    hash ^= value;
    hash *= 1099511628211ull;
  };
  const auto mixFloat = [&](float value) {
    mix(static_cast<uint64_t>(std::llround(value * 1000.0f)));
  };
  mix(static_cast<uint64_t>(selection.left));
  mix(static_cast<uint64_t>(selection.top));
  mix(static_cast<uint64_t>(selection.right));
  mix(static_cast<uint64_t>(selection.bottom));
  size_t index = 0;
  for (const EditCommand& command : commands) {
    const auto* mosaic = std::get_if<MosaicCommand>(&command);
    if (!mosaic) continue;
    mix(0x4D4F53414943ull + static_cast<uint64_t>(index++));
    mix(mosaic->brush ? 1ull : 0ull);
    mix(static_cast<uint64_t>(mosaic->style));
    mix(mosaic->noiseSeed);
    mixFloat(mosaic->brushSize);
    mix(static_cast<uint64_t>(mosaic->pixelSize));
    mixFloat(mosaic->blurRadius);
    mixFloat(mosaic->feather);
    mixFloat(mosaic->bounds.left); mixFloat(mosaic->bounds.top);
    mixFloat(mosaic->bounds.right); mixFloat(mosaic->bounds.bottom);
    mix(static_cast<uint64_t>(mosaic->points.size()));
    for (const PointF point : mosaic->points) { mixFloat(point.x); mixFloat(point.y); }
  }
  return hash;
}

RECT LocalTargetWorkArea(const DesktopSnapshot& snapshot, std::optional<RECT> targetWorkArea) {
  const RECT full{0, 0, snapshot.width, snapshot.height};
  if (!targetWorkArea) return full;
  RECT local = *targetWorkArea;
  OffsetRect(&local, -snapshot.virtualBounds.left, -snapshot.virtualBounds.top);
  RECT clipped{};
  if (!IntersectRect(&clipped, &local, &full) || clipped.right <= clipped.left || clipped.bottom <= clipped.top)
    return full;
  return clipped;
}

}  // namespace

CaptureOverlay::CaptureOverlay(HINSTANCE instance, DesktopSnapshot snapshot, AppConfig& config,
                               CompletionCallback completion, ConfigChangedCallback configChanged,
                               std::optional<RECT> targetWorkArea)
    : instance_(instance), snapshot_(std::move(snapshot)), config_(config),
      completion_(std::move(completion)), configChanged_(std::move(configChanged)) {
  targetWorkArea_ = LocalTargetWorkArea(snapshot_, targetWorkArea);
}

CaptureOverlay::CaptureOverlay(HINSTANCE instance, std::vector<DesktopSnapshot> snapshots,
                               AppConfig& config, CompletionCallback completion,
                               ConfigChangedCallback configChanged,
                               std::optional<RECT> targetWorkArea)
    : instance_(instance), snapshots_(std::move(snapshots)), config_(config),
      completion_(std::move(completion)), configChanged_(std::move(configChanged)) {
  if (snapshots_.empty()) snapshots_.emplace_back();
  if (snapshots_.size() > 30) snapshots_.resize(30);
  snapshot_ = std::move(snapshots_.front());
  targetWorkArea_ = LocalTargetWorkArea(snapshot_, targetWorkArea);
}

const DesktopSnapshot& CaptureOverlay::ActiveSnapshot() const { return snapshot_; }
DesktopSnapshot& CaptureOverlay::ActiveSnapshot() { return snapshot_; }

const DesktopSnapshot& CaptureOverlay::SnapshotAt(size_t index) const {
  return index == activeSnapshot_ ? snapshot_ : snapshots_.at(index);
}

DesktopSnapshot& CaptureOverlay::SnapshotAt(size_t index) {
  return index == activeSnapshot_ ? snapshot_ : snapshots_.at(index);
}

CaptureOverlay::~CaptureOverlay() {
  KillTimer(hwnd_, kScrollTimer);
  KillTimer(hwnd_, kSnapshotAnimationTimer);
  KillTimer(hwnd_, kSnapshotDockTimer);
  KillTimer(hwnd_, kSnapshotRestoreTimer);
  KillTimer(hwnd_, kUnitTimer);
  KillTimer(hwnd_, kUiaDebounceTimer);
  KillTimer(hwnd_, kUiaTimeoutTimer);
  KillTimer(hwnd_, kHoverAnimationTimer);
  KillTimer(hwnd_, kSettingPreviewTimer);
  KillTimer(hwnd_, kTextCaretTimer);
  if (unitThread_.joinable()) unitThread_.request_stop();
  if (windowThread_.joinable()) windowThread_.request_stop();
  StopUiaQuery();
  CancelTextInput();
  if (hwnd_) DestroyWindow(hwnd_);
  if (textEditBrush_) { DeleteObject(textEditBrush_); textEditBrush_ = nullptr; }
  SetCursor(LoadCursorW(nullptr, IDC_ARROW));
}

bool CaptureOverlay::Show(std::wstring& error) {
  WNDCLASSEXW windowClass{sizeof(windowClass)};
  // CS_DBLCLKS is required for WM_LBUTTONDBLCLK, which re-opens text editing.
  windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
  windowClass.lpfnWndProc = WindowProc;
  windowClass.hInstance = instance_;
  windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  windowClass.hIcon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(102), IMAGE_ICON,
                                                    0, 0, LR_DEFAULTSIZE | LR_SHARED));
  windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(102), IMAGE_ICON,
                                                      16, 16, LR_SHARED));
  windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  windowClass.lpszClassName = kOverlayClass;
  RegisterClassExW(&windowClass);
  hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOverlayClass, L"RC-ScreenShot",
                          WS_POPUP, snapshot_.virtualBounds.left, snapshot_.virtualBounds.top,
                          snapshot_.width, snapshot_.height, nullptr, nullptr, instance_, this);
  if (!hwnd_) { error = L"创建截图覆盖层失败：" + HResultMessage(HRESULT_FROM_WIN32(GetLastError())); return false; }
  if (!CreateDeviceResources()) { error = L"初始化截图覆盖层图形资源失败。"; return false; }
  if (GetCursorPos(&currentPoint_)) ScreenToClient(hwnd_, &currentPoint_);
  ShowWindow(hwnd_, SW_SHOW);
  SetForegroundWindow(hwnd_);
  SetFocus(hwnd_);
  // Submit the frozen frame before the detector can start scanning those
  // same pixels. WM_PAINT otherwise waits behind the input queue.
  UpdateWindow(hwnd_);
  BeginWindowEnumeration();
  BeginUnitDetection();
  return true;
}

LRESULT CALLBACK CaptureOverlay::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  CaptureOverlay* self = reinterpret_cast<CaptureOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
    self = static_cast<CaptureOverlay*>(create->lpCreateParams);
    self->hwnd_ = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  }
  return self ? self->HandleMessage(message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CaptureOverlay::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
  switch (message) {
    case WM_ERASEBKGND: return 1;
    case WM_CTLCOLOREDIT:
      if (textEdit_ && reinterpret_cast<HWND>(lParam) == textEdit_) {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, RGB(16, 22, 32));
        SetBkMode(dc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
      }
      break;
    case WM_PAINT: Paint(); return 0;
    case WM_SIZE:
      if (renderTarget_ && renderTarget_->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam))) == D2DERR_RECREATE_TARGET)
        DiscardDeviceResources();
      InvalidateRect(hwnd_, nullptr, FALSE); return 0;
    case WM_COMMAND:
      if (textEdit_ && reinterpret_cast<HWND>(lParam) == textEdit_ &&
          HIWORD(wParam) == EN_CHANGE) {
        // Newline insertion lands here as well, so keep the IME popups on
        // the current caret line before the next composition starts.
        UpdateTextImePosition();
        ResetTextCaretBlink();
        if (longPreview_) {
          InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
          RECT dirty = selection_;
          InflateRect(&dirty, 8, 8);
          InvalidateRect(hwnd_, &dirty, FALSE);
        }
        return 0;
      }
      return 0;
    case WM_DISPLAYCHANGE: Cancel(); return 0;
    case WM_TIMER:
      if (wParam == kUiaDebounceTimer) BeginUiaQuery();
      else if (wParam == kUiaTimeoutTimer) {
        KillTimer(hwnd_, kUiaTimeoutTimer);
        if (uiaQueryRunning_.load(std::memory_order_acquire) && uiaThread_.joinable()) {
          uiaThread_.request_stop();
          const DWORD threadId = GetThreadId(uiaThread_.native_handle());
          if (threadId) CoCancelCall(threadId, 0);
        }
      }
      else if (wParam == kHoverAnimationTimer) AdvanceHoverAnimation();
      else if (wParam == kScrollTimer) ScrollTick();
      else if (wParam == kUnitTimer && unitReady_) { KillTimer(hwnd_, kUnitTimer); InvalidateRect(hwnd_, nullptr, FALSE); }
      else if (wParam == kSettingPreviewTimer) EndSettingPreview();
      else if (wParam == kTextCaretTimer) {
        if (textEdit_) {
          if (longPreview_) {
            InvalidateRect(hwnd_, nullptr, FALSE);
          } else {
            RECT dirty = selection_;
            InflateRect(&dirty, 8, 8);
            InvalidateRect(hwnd_, &dirty, FALSE);
          }
        } else KillTimer(hwnd_, kTextCaretTimer);
      }
      else if (wParam == kSnapshotRestoreTimer) {
        KillTimer(hwnd_, kSnapshotRestoreTimer);
        snapshotRestorePending_ = false;
        RestoreHoverSnapshot(true);
      }
      else if (wParam == kSnapshotAnimationTimer && snapshotsAnimating_) {
        const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - snapshotsAnimationStart_).count();
        const float duration = snapshotsExpanded_ ? 0.28f : 0.19f;
        const float t = std::clamp(elapsed / duration, 0.0f, 1.0f);
        const float eased = SnapshotAnimationEase(t, snapshotsExpanded_);
        const float target = snapshotsExpanded_ ? 1.0f : 0.0f;
        snapshotsAnimationProgress_ = snapshotsAnimationFromProgress_ +
            (target - snapshotsAnimationFromProgress_) * eased;
        if (t >= 1.0f) {
          snapshotsAnimating_ = false;
          snapshotsAnimationProgress_ = target;
          snapshotsAnimationFromProgress_ = target;
          KillTimer(hwnd_, kSnapshotAnimationTimer);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      else if (wParam == kLongPreviewTimer) AdvanceLongPreviewAnimation();
      else if (wParam == kSnapshotDockTimer && snapshotDockAnimating_) {
        const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - snapshotDockAnimationStart_).count();
        const float t = std::clamp(elapsed / 0.46f, 0.0f, 1.0f);
        // Keep the timer value linear; SnapshotIconRect applies the easing
        // exactly once so a reversed animation remains position-continuous.
        snapshotDockProgress_ = t;
        if (t >= 1.0f) {
          snapshotDockAnimating_ = false;
          snapshotDockProgress_ = 1.0f;
          snapshotDocked_ = true;
          KillTimer(hwnd_, kSnapshotDockTimer);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    case kUnitDetectionFinishedMessage:
      FinishUnitDetectionMessage();
      return 0;
    case kWindowEnumerationFinishedMessage:
      FinishWindowEnumerationMessage();
      return 0;
    case kUiaQueryFinishedMessage:
      FinishUiaQueryMessage();
      return 0;
    case WM_MOUSEMOVE: {
      POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      currentPoint_ = point;
      if (bandDrag_ != BandDrag::None) {
        DragSubtitleBand(point);
        return 0;
      }
      const bool pendingStroke = drawing_ && !dragStarted_;
      const auto repaintGesture = [&] {
        InvalidateRect(hwnd_, nullptr, FALSE);
        // WM_PAINT normally waits for queued mouse input to drain. Present
        // the first real stroke now and coalesce all subsequent moves.
        if (pendingStroke && previewCommand_) UpdateWindow(hwnd_);
      };
      if (scrollCapturing_) {
        // Live capture: only the capturing bar is interactive; the selection
        // itself is a hole in the window, so the page underneath receives the
        // rest of the input directly.
        if (toolbarDragging_) {
          toolbarPosition_.x = toolbarPositionStart_.x + point.x - toolbarDragStart_.x;
          toolbarPosition_.y = toolbarPositionStart_.y + point.y - toolbarDragStart_.y;
          if (subtitles_) ShowCaptureControls();
        } else {
          UpdateTooltip(point);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (longPreview_) {
        // The post-capture review now shares the normal editor property bar.
        if (toolbarDragging_) {
          toolbarPosition_.x = toolbarPositionStart_.x + point.x - toolbarDragStart_.x;
          toolbarPosition_.y = toolbarPositionStart_.y + point.y - toolbarDragStart_.y;
        } else if (longThumbDragging_) {
          LongThumbDrag(point);
        } else if (propertySliderDragging_) {
          UpdateSlider(point);
        } else {
          LongPreviewGestureMove(point);
        }
        UpdateTooltip(point);
        repaintGesture();
        return 0;
      }
      if (snapshots_.size() > 1 && GetCapture() != hwnd_) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&track);
        if (HitSnapshotIcon(point) || HitSnapshotPanel(point)) {
          if (const auto thumb = HitSnapshotThumbnail(point)) {
            if (snapshotRestorePending_) {
              KillTimer(hwnd_, kSnapshotRestoreTimer);
              snapshotRestorePending_ = false;
            }
            if (!hoverSnapshot_) hoverSnapshotPrevious_ = activeSnapshot_;
            hoverSnapshot_ = *thumb;
            SetActiveSnapshot(*thumb, false, false);
          } else if (hoverSnapshot_) {
            // In a gap between thumbnails: keep deferring the restore while
            // the pointer is still in motion so neither a quick slide nor a
            // slow sweep across the strip flashes back to the committed frame.
            // Only a stationary pause (or leaving the panel) snaps back, and
            // reaching another thumbnail cancels the pending restore entirely.
            snapshotRestorePending_ = true;
            SetTimer(hwnd_, kSnapshotRestoreTimer, kSnapshotRestoreDelayMs, nullptr);
          }
          InvalidateRect(hwnd_, nullptr, FALSE);
          return 0;
        }
        RestoreHoverSnapshot(true);
      }
      if (toolbarDragging_) {
        toolbarPosition_.x = toolbarPositionStart_.x + point.x - toolbarDragStart_.x;
        toolbarPosition_.y = toolbarPositionStart_.y + point.y - toolbarDragStart_.y;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (Contains(selection_, point) && (drawing_ || !editing_ || !Contains(ToolbarRect(), point))) {
        lastCanvasPoint_ = point;
        if (settingPreview_ && !selectedCommand_) settingPreviewPoint_ = point;
      }
      if (propertySliderDragging_) {
        UpdateSlider(point);
      } else if (selecting_) ContinueSelection(point);
      else if (drawing_) ContinueEditGesture(point);
      else UpdateHover(point);
      if (editing_ && !scrollCapturing_) UpdateTooltip(point);
      repaintGesture();
      return 0;
    }
    case WM_LBUTTONDOWN: {
        SetFocus(hwnd_);
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        toolbarClick_ = editing_ && Contains(ToolbarRect(), point);
        if (toolbarClick_) tooltipVisible_ = false;
        // The utility layer (gray back / red close) sits on top of every bar
        // and wins over any other bar interaction, including bar dragging.
        if (HitUtilityClose(point)) { Cancel(); return 0; }
        if (HitUtilityBack(point)) { UtilityBack(); return 0; }
      if (scrollCapturing_) {
        // Only the capturing bar (finish/cancel/drag) is interactive; the
        // selection hole passes clicks straight through to the live page.
        if (HitLongFinish(point)) { FinishScrollCapture(); return 0; }
        if (HitLongCancel(point)) { CancelScrollCapture(); return 0; }
        if (Contains(ToolbarRect(), point)) {
          const RECT toolbar = ToolbarRect();
          toolbarDragging_ = true;
          toolbarPositionSet_ = true;
          toolbarDragStart_ = point;
          toolbarPositionStart_ = {toolbar.left, toolbar.top};
          toolbarPosition_ = toolbarPositionStart_;
          SetCapture(hwnd_);
        }
        return 0;
      }
      if (longPreview_) {
        LongPreviewGestureStart(point);
        return 0;
      }
      if (snapshots_.size() > 1) {
        if (HitSnapshotIcon(point)) {
          if (snapshotRestorePending_) {
            KillTimer(hwnd_, kSnapshotRestoreTimer);
            snapshotRestorePending_ = false;
          }
          snapshotsAnimationFromProgress_ = std::clamp(snapshotsAnimationProgress_, 0.0f, 1.0f);
          snapshotsExpanded_ = !snapshotsExpanded_;
          snapshotsAnimating_ = true;
          snapshotsAnimationStart_ = std::chrono::steady_clock::now();
          SetTimer(hwnd_, kSnapshotAnimationTimer, 16, nullptr);
          return 0;
        }
        if (const auto thumb = HitSnapshotThumbnail(point)) {
          if (snapshotRestorePending_) {
            KillTimer(hwnd_, kSnapshotRestoreTimer);
            snapshotRestorePending_ = false;
          }
          hoverSnapshot_.reset();
          hoverSnapshotPrevious_.reset();
          SetActiveSnapshot(*thumb, true, true);
          return 0;
        }
        if (HitSnapshotPanel(point)) return 0;
      }
      if (editing_) {
        if (longCaptureMode_) {
          if (subtitleSelecting_) {
            for (bool play : {true, false}) {
              if (Contains(SubtitleStartRect(play), point)) {
                // Wait for release before cutting the live hole, so the
                // initiating mouse-up cannot fall through to the video.
                subtitleStartPressed_ = play;
                SetCapture(hwnd_);
                return 0;
              }
            }
            if (!toolbarClick_ && Contains(selection_, point)) {
              bandAnchor_ = point.y - selection_.top;
              bandBeforeTop_ = bandTop_;
              bandBeforeBottom_ = bandBottom_;
              const int nearTop = std::abs(bandTop_ - bandAnchor_);
              const int nearBottom = std::abs(bandBottom_ - bandAnchor_);
              if (std::min(nearTop, nearBottom) <= 6)
                bandDrag_ = nearTop < nearBottom ? BandDrag::Top : BandDrag::Bottom;
              else if (bandAnchor_ > bandTop_ && bandAnchor_ < bandBottom_)
                bandDrag_ = BandDrag::Move;
              else bandDrag_ = BandDrag::Draw;
              tooltipVisible_ = false;
              SetCapture(hwnd_);
              InvalidateRect(hwnd_, nullptr, FALSE);
              return 0;
            }
          } else if (Contains(ToolbarLongSubtitleRect(), point)) {
            SelectSubtitleBand();
            return 0;
          }
          if (HitLongDirection(ScrollDirection::Down, point)) {
            BeginScrollCapture(ScrollDirection::Down); return 0;
          }
          if (HitLongDirection(ScrollDirection::Up, point)) {
            BeginScrollCapture(ScrollDirection::Up); return 0;
          }
          if (HitLongDirection(ScrollDirection::Right, point)) {
            BeginScrollCapture(ScrollDirection::Right); return 0;
          }
          if (Contains(ToolbarRect(), point)) {
            const RECT toolbar = ToolbarRect();
            toolbarDragging_ = true;
            toolbarPositionSet_ = true;
            toolbarDragStart_ = point;
            toolbarPositionStart_ = {toolbar.left, toolbar.top};
            toolbarPosition_ = toolbarPositionStart_;
            SetCapture(hwnd_);
          }
          return 0;
        }
        if (textEdit_) {
          // A click inside the editing text repositions the caret; anywhere
          // else finishes editing first so toolbar/gesture hits keep working.
          if (TryPositionTextCaret(point)) return 0;
          CommitTextInput();
        }
        // Do not probe every palette cell and slider when starting on the canvas.
        if (!toolbarClick_) { BeginEditGesture(point); return 0; }
        if (BeginSlider(point)) return 0;
        if (HitTestToolbarMoreColor(point)) {
          ChooseActiveColor();
          BeginSettingPreview(lastCanvasPoint_, true);
          return 0;
        }
        if (auto fillPreset = HitTestFillColorPreset(point)) {
          SetActiveFillPresetColor(*fillPreset);
          BeginSettingPreview(lastCanvasPoint_, true);
          return 0;
        }
        if (HitTestToolbarFillMoreColor(point)) {
          ChooseFillColor();
          BeginSettingPreview(lastCanvasPoint_, true);
          return 0;
        }
        if (auto preset = HitTestColorPreset(point)) {
          SetActivePresetColor(*preset);
          BeginSettingPreview(lastCanvasPoint_, true);
          return 0;
        }
        if (HitCopy(point)) { Complete(CaptureCompletion::Copy); return 0; }
        if (HitSave(point)) { Complete(CaptureCompletion::Save); return 0; }
        if (HitLongEntry(point)) { EnterLongCaptureMode(); return 0; }
        if (auto hit = HitTestTool(point)) { SelectTool(*hit); return 0; }
        if (auto property = HitTestProperty(point)) {
          ActivateProperty(*property);
          BeginSettingPreview(lastCanvasPoint_, true);
          return 0;
        }
        const RECT toolbar = ToolbarRect();
        toolbarDragging_ = true;
        toolbarPositionSet_ = true;
        toolbarDragStart_ = point;
        toolbarPositionStart_ = {toolbar.left, toolbar.top};
        toolbarPosition_ = toolbarPositionStart_;
        SetCapture(hwnd_);
      } else BeginSelection(point);
      return 0;
    }
    case WM_LBUTTONUP: {
      POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      if (pressedSubtitleRow_) {
        const int index = *pressedSubtitleRow_;
        pressedSubtitleRow_.reset();
        if (GetCapture() == hwnd_) ReleaseCapture();
        if (HitSubtitleDelete(point) == index) DeleteSubtitleRow(index);
        return 0;
      }
      if (subtitleStartPressed_) {
        const bool play = *subtitleStartPressed_;
        subtitleStartPressed_.reset();
        if (GetCapture() == hwnd_) ReleaseCapture();
        if (Contains(SubtitleStartRect(play), point)) BeginSubtitleCapture(play);
        return 0;
      }
      if (bandDrag_ != BandDrag::None) {
        DragSubtitleBand(point);
        bandDrag_ = BandDrag::None;
        if (GetCapture() == hwnd_) ReleaseCapture();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (toolbarDragging_) {
        toolbarDragging_ = false;
        toolbarPosition_.x = toolbarPositionStart_.x + point.x - toolbarDragStart_.x;
        toolbarPosition_.y = toolbarPositionStart_.y + point.y - toolbarDragStart_.y;
        if (subtitles_) ShowCaptureControls();
        if (GetCapture() == hwnd_) ReleaseCapture();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (longThumbDragging_) {
        longThumbDragging_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (propertySliderDragging_) {
        UpdateSlider(point);
        FinishSlider();
        if (GetCapture() == hwnd_) ReleaseCapture();
        EndSettingPreview();
        if (longPreview_ && ActiveMosaic()) RebuildLongMosaicPixels();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
      }
      if (longPreview_) {
        LongPreviewGestureEnd(point);
        return 0;
      }
      if (selecting_) EndSelection(point);
      else if (drawing_) EndEditGesture(point);
      return 0;
    }
    case WM_CAPTURECHANGED:
      pressedSubtitleRow_.reset();
      subtitleStartPressed_.reset();
      bandDrag_ = BandDrag::None;
      if (drawing_) CancelEditGesture();
      if (toolbarDragging_) toolbarDragging_ = false;
      if (longThumbDragging_) longThumbDragging_ = false;
      longPreviewDrag_ = LongPreviewDrag::None;
      longCropOnThumb_ = false;
      if (propertySliderDragging_) {
        if (longPreview_ && ActiveMosaic()) RebuildLongMosaicPixels();
        FinishSlider();
        EndSettingPreview();
      }
      InvalidateRect(hwnd_, nullptr, FALSE); return 0;
    case WM_MOUSELEAVE:
      RestoreHoverSnapshot(true);
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_LBUTTONDBLCLK: {
      // Windows replaces a rapid second button-down with DBLCLK. Keep the
      // second drag available, but never click through a changing toolbar.
      const POINT down{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      if (!editing_ || toolbarClick_ || longCaptureMode_ || Contains(ToolbarRect(), down) ||
          HitSubtitleDelete(down)) return 0;
      if (!textEdit_ && tool_ != Tool::Text && tool_ != Tool::Select)
        return HandleMessage(WM_LBUTTONDOWN, wParam, lParam);
      // While text editing is live, double-click selects the word/cluster at
      // the pointer instead of re-opening a committed command.
      if (textEdit_) {
        TryPositionTextCaret({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, true);
        return 0;
      }
      if (editing_ && longPreview_ && longPreviewStage_ == LongPreviewStage::Annotate &&
          (tool_ == Tool::Select || tool_ == Tool::Text)) {
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto hit = HitLongCommand(LongPreviewToImage(point), Tool::Text);
        if (hit) {
          selectedCommand_ = *hit;
          textPlacementReleasePending_ = false;
          drawing_ = false;
          commandAdjustment_ = SelectionAdjustment::None;
          commandBeforeAdjust_.reset();
          if (GetCapture() == hwnd_) ReleaseCapture();
          BeginTextInput(point, *hit);
          InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
      }
      if (editing_ && !longPreview_ && (tool_ == Tool::Select || tool_ == Tool::Text)) {
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto hit = HitTestCommand(point, tool_ == Tool::Text ? std::optional<Tool>(Tool::Text)
                                                                    : std::nullopt);
        if (hit) {
          selectedCommand_ = *hit;
          drawing_ = false;
          commandAdjustment_ = SelectionAdjustment::None;
          commandBeforeAdjust_.reset();
          ReleaseCapture();
          if (const auto* text = document_.At(*hit)) {
            if (std::holds_alternative<TextCommand>(*text)) BeginTextInput(point, *hit);
          }
          InvalidateRect(hwnd_, nullptr, FALSE);
        }
      }
      return 0;
    }
    case WM_RBUTTONUP:
      if (drawing_ || toolbarDragging_ || propertySliderDragging_) return 0;
      if (config_.quickCancel && !selecting_ && !editing_ && !longPreview_ && !longCaptureMode_) {
        Cancel();
        return 0;
      }
      if (editing_ && !longPreview_ && !subtitleSelecting_ && !subtitles_) {
        ShowEditorContextMenu({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
      }
      return 0;
    case WM_MOUSEWHEEL: {
      if (drawing_ || propertySliderDragging_ || toolbarDragging_ || longCaptureMode_) return 0;
      POINT mouse{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(hwnd_, &mouse);
      if (StepSlider(mouse, GET_WHEEL_DELTA_WPARAM(wParam))) return 0;
      if (longPreview_) {
        // Wheel scrolls the stitched image at 100% zoom.  Direction follows
        // the image-viewer convention (wheel down reveals the lower part of
        // the image) so the long preview feels like a single tall picture
        // rather than a web page.
        if (longCaptureResult_) {
          // Wheel down (negative delta) reveals the lower part of the image,
          // matching both the web convention and the PageDown/ArrowDown keys
          // below -- longPreviewScroll_ counts image rows hidden above the
          // viewport, so a downward wheel has to increase it.
          const float notches =
              -static_cast<short>(GET_WHEEL_DELTA_WPARAM(wParam)) / static_cast<float>(WHEEL_DELTA);
          const D2D1_RECT_F viewport = LongPreviewViewportRect();
          const float scale = LongPreviewScale();
          longPreviewScroll_ +=
              notches * (viewport.bottom - viewport.top) * kLongPreviewWheelStep / scale;
          ClampLongPreviewScroll();
          InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
      }
      if (!editing_ && mode_ == SelectionMode::Unit && !hoverUnitRects_.empty()) {
        if (GET_WHEEL_DELTA_WPARAM(wParam) > 0) hoverUnitIndex_ = std::min(hoverUnitIndex_ + 1, hoverUnitRects_.size() - 1);
        else if (hoverUnitIndex_) --hoverUnitIndex_;
        unitLevelPinned_ = hoverUnitIndex_ != 0;
        SetHoverTarget(hoverUnitRects_[hoverUnitIndex_]);
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    }
    case WM_KEYDOWN: {
      const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      if (IsDrawingModifier(wParam)) { RefreshShapeConstraint(); return 0; }
      if (wParam == VK_ESCAPE) { HandleEscape(); return 0; }
      if (drawing_ || propertySliderDragging_ || toolbarDragging_ || pressedSubtitleRow_) return 0;
      if (scrollCapturing_) {
        if (wParam == VK_RETURN && !(lParam & (1LL << 30))) FinishScrollCapture();
        else if (wParam == VK_SPACE && subtitles_ && !(lParam & (1LL << 30)))
          subtitleManual_ = true;
        return 0;
      }
      if (subtitleSelecting_) {
        if (wParam == VK_RETURN && !(lParam & (1LL << 30)) && bandDrag_ == BandDrag::None)
          BeginSubtitleCapture(true);
        return 0;
      }
      if (longPreview_) {
        // Float preview window: Enter/Esc act on the current stage only.
        if (wParam == VK_RETURN) {
          if (longPreviewStage_ == LongPreviewStage::Crop) ApplyLongCrop();
          else if (longPreviewStage_ == LongPreviewStage::Annotate) {
            previewCommand_.reset();
            BeginLongPreviewStage(LongPreviewStage::View);
          } else {
            Complete(config_.defaultAction == DefaultAction::Save ? CaptureCompletion::Save
                                                                  : CaptureCompletion::Copy);
          }
        }
        // Keyboard navigation: Page Up/Down jumps by a viewport, the arrow
        // keys step by ~one row, and Home/End snap to the top and bottom of
        // the stitched image.  Direction matches the wheel: Down/Right
        // reveals lower rows.
        if (longCaptureResult_) {
          const D2D1_RECT_F viewport = LongPreviewViewportRect();
          const float viewportH = (viewport.bottom - viewport.top) / LongPreviewScale();
          const float maxScroll = std::max(0.0f,
              static_cast<float>(longCaptureResult_->height) - viewportH);
          float delta = 0.0f;
          if (wParam == VK_NEXT) delta = viewportH;             // PageDown
          else if (wParam == VK_PRIOR) delta = -viewportH;      // PageUp
          else if (wParam == VK_DOWN) delta = viewportH * kLongPreviewWheelStep;
          else if (wParam == VK_UP) delta = -viewportH * kLongPreviewWheelStep;
          else if (wParam == VK_HOME) longPreviewScroll_ = 0.0f;
          else if (wParam == VK_END) longPreviewScroll_ = maxScroll;
          if (delta != 0.0f) {
            longPreviewScroll_ = std::clamp(longPreviewScroll_ + delta, 0.0f, maxScroll);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
          }
          if (wParam == VK_HOME || wParam == VK_END) {
            ClampLongPreviewScroll();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
          }
        }
        if (control && longPreviewStage_ == LongPreviewStage::View) {
          if (wParam == 'Z' && !subtitleUndo_.empty()) {
            UndoSubtitleDelete();
            return 0;
          }
          if (wParam == 'Y' && !subtitleRedo_.empty()) {
            DeleteSubtitleRow(subtitleRedo_.back(), true);
            return 0;
          }
        }
        if (control && wParam == 'Z') {
          document_.Undo();
          if (selectedCommand_ && !document_.At(*selectedCommand_)) selectedCommand_.reset();
          RebuildLongMosaicPixels();
          InvalidateRect(hwnd_, nullptr, FALSE); return 0;
        }
        if (control && wParam == 'Y') {
          document_.Redo();
          if (selectedCommand_ && !document_.At(*selectedCommand_)) selectedCommand_.reset();
          RebuildLongMosaicPixels();
          InvalidateRect(hwnd_, nullptr, FALSE); return 0;
        }
        if ((wParam == VK_DELETE || wParam == VK_BACK) && selectedCommand_) {
          if (document_.Remove(*selectedCommand_)) {
            selectedCommand_.reset();
            RebuildLongMosaicPixels();
            InvalidateRect(hwnd_, nullptr, FALSE);
          }
          return 0;
        }
        return 0;
      }
      if (wParam == VK_SPACE && !editing_) { CycleMode(); return 0; }
      if (control && wParam == 'Z') {
        document_.Undo();
        if (selectedCommand_ && !document_.At(*selectedCommand_)) selectedCommand_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE); return 0;
      }
      if (control && wParam == 'Y') {
        document_.Redo();
        if (selectedCommand_ && !document_.At(*selectedCommand_)) selectedCommand_.reset();
        InvalidateRect(hwnd_, nullptr, FALSE); return 0;
      }
      if (editing_ && !longCaptureMode_ && (wParam == VK_DELETE || wParam == VK_BACK) && selectedCommand_) {
        if (document_.Remove(*selectedCommand_)) {
          selectedCommand_.reset();
          InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
      }
      if (editing_ && control && wParam == 'C') { Complete(CaptureCompletion::Copy); return 0; }
      if (editing_ && control && wParam == 'S') { Complete(CaptureCompletion::Save); return 0; }
      if (editing_ && wParam == VK_RETURN) {
        Complete(config_.defaultAction == DefaultAction::Save ? CaptureCompletion::Save : CaptureCompletion::Copy); return 0;
      }
      if (editing_ && !longCaptureMode_) {
        switch (wParam) {
          case 'P': SelectTool(Tool::Pen); break;
          case 'R': SelectTool(Tool::Rectangle); break;
          case 'E': SelectTool(Tool::Ellipse); break;
          case 'L': SelectTool(Tool::Line); break;
          case 'A': SelectTool(Tool::Arrow); break;
          case 'T': SelectTool(Tool::Text); break;
          case 'M': SelectTool(shift ? Tool::MosaicRectangle : Tool::MosaicBrush); break;
          case 'V': SelectTool(Tool::Select); break;
          case 'C': ChooseActiveColor(); break;
          case 'O': CycleActiveOpacity(); break;
          case VK_OEM_4: AdjustActiveSize(-1.0f); break;
          case VK_OEM_6: AdjustActiveSize(1.0f); break;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    }
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
      // Alt arrives as a system key. Leave Alt+Tab, Alt+F4 and other
      // non-modifier keys to the normal Windows message handler.
      if (!IsDrawingModifier(wParam)) break;
      [[fallthrough]];
    case WM_KEYUP:
      if (IsDrawingModifier(wParam)) RefreshShapeConstraint();
      return 0;
    case WM_DESTROY: hwnd_ = nullptr; return 0;
  }
  return DefWindowProcW(hwnd_, message, wParam, lParam);
}

bool CaptureOverlay::CreateDeviceResources() {
  if (!snapshot_.IsValid()) return false;
  if (!d2dFactory_ && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2dFactory_)))) return false;
  if (!dwriteFactory_ && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                                    reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) return false;
  if (!renderTarget_) {
    // Use the current client size: after a device loss during scroll capture
    // the overlay window is the shrunken preview strip, not the desktop.
    RECT client{};
    GetClientRect(hwnd_, &client);
    const UINT targetWidth = std::max<UINT>(1, static_cast<UINT>(client.right - client.left));
    const UINT targetHeight = std::max<UINT>(1, static_cast<UINT>(client.bottom - client.top));
    const auto properties = D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(targetWidth, targetHeight),
                                                             D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    if (FAILED(d2dFactory_->CreateHwndRenderTarget(
        D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                     D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                       D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96),
        properties, &renderTarget_))) return false;
    renderTarget_->SetDpi(96.0f, 96.0f);
  }
  if (!desktopBitmap_) {
    const auto bitmapProperties = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(snapshot_.width),
                                                       static_cast<UINT32>(snapshot_.height)),
                                           snapshot_.bgra.data(), static_cast<UINT32>(snapshot_.bgraStride),
                                           bitmapProperties, &desktopBitmap_))) return false;
  }
  EnsureSnapshotThumbnails();
  return true;
}

void CaptureOverlay::DiscardDeviceResources() {
  mosaicPreviewBitmap_.Reset();
  mosaicPreviewPixels_.clear();
  mosaicPreviewSignature_ = 0;
  scrollPreviewBitmap_.Reset();
  scrollPreviewWidth_ = 0;
  scrollPreviewHeight_ = 0;
  scrollPreviewOffset_ = 0;
  toolbarBackdropBitmap_.Reset();
  toolbarBackdropPixels_.clear();
  toolbarBackdropValid_ = false;
  textBackdropBitmap_.Reset();
  textBackdropValid_ = false;
  desktopBitmap_.Reset();
  DiscardSnapshotThumbnails();
  annotationLayer_.Reset();
  renderTarget_.Reset();
}

void CaptureOverlay::DiscardSnapshotThumbnails() {
  snapshotThumbnails_.clear();
}

void CaptureOverlay::EnsureSnapshotThumbnails() {
  if (!renderTarget_ || snapshots_.size() <= 1 || snapshotThumbnails_.size() == snapshots_.size()) return;
  snapshotThumbnails_.clear();
  snapshotThumbnails_.resize(snapshots_.size());
  const SnapshotLayout layout = SnapshotLayoutFor();
  const auto properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  for (size_t index = 0; index < snapshots_.size(); ++index) {
    const DesktopSnapshot& source = SnapshotAt(index);
    if (!source.IsValid()) continue;
    const float scale = std::min(static_cast<float>(layout.thumbWidth) / source.width,
                                 static_cast<float>(layout.thumbHeight) / source.height);
    const int width = std::max(1, static_cast<int>(std::lround(source.width * scale)));
    const int height = std::max(1, static_cast<int>(std::lround(source.height * scale)));
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0);
    for (int y = 0; y < height; ++y) {
      const int sourceY = std::clamp(static_cast<int>((y + 0.5f) * source.height / height), 0, source.height - 1);
      for (int x = 0; x < width; ++x) {
        const int sourceX = std::clamp(static_cast<int>((x + 0.5f) * source.width / width), 0, source.width - 1);
        const uint8_t* input = source.bgra.data() + static_cast<size_t>(sourceY * source.bgraStride + sourceX * 4);
        uint8_t* output = pixels.data() + static_cast<size_t>((y * width + x) * 4);
        std::memcpy(output, input, 4); output[3] = 255;
      }
    }
    auto& thumbnail = snapshotThumbnails_[index];
    thumbnail.width = width; thumbnail.height = height;
    renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)),
                                pixels.data(), static_cast<UINT32>(width * 4), properties,
                                &thumbnail.bitmap);
  }
}

void CaptureOverlay::EnsureToolbarBackdrop() {
  if (!renderTarget_ || !snapshot_.IsValid()) return;
  const RECT toolbar = ToolbarRect();
  if (toolbarBackdropValid_ && EqualRect(&toolbar, &toolbarBackdropRect_) &&
      toolbarBackdropBitmap_) return;
  toolbarBackdropBitmap_.Reset();
  toolbarBackdropValid_ = false;
  const int width = toolbar.right - toolbar.left;
  const int height = toolbar.bottom - toolbar.top;
  if (width <= 0 || height <= 0) return;
  constexpr int edgeExpansion = 3;
  const int cropLeft = std::max(0, static_cast<int>(toolbar.left) - edgeExpansion);
  const int cropTop = std::max(0, static_cast<int>(toolbar.top) - edgeExpansion);
  const int cropRight = std::min(snapshot_.width, static_cast<int>(toolbar.right) + edgeExpansion);
  const int cropBottom = std::min(snapshot_.height, static_cast<int>(toolbar.bottom) + edgeExpansion);
  int mipWidth = std::max(1, cropRight - cropLeft);
  int mipHeight = std::max(1, cropBottom - cropTop);
  std::vector<uint8_t> mip(static_cast<size_t>(mipWidth) * mipHeight * 4);
  for (int y = 0; y < mipHeight; ++y) {
    const uint8_t* source = snapshot_.bgra.data() +
        static_cast<size_t>(cropTop + y) * snapshot_.bgraStride + cropLeft * 4;
    std::memcpy(mip.data() + static_cast<size_t>(y) * mipWidth * 4,
                source, static_cast<size_t>(mipWidth) * 4);
  }
  // Build a short mip chain with 2x2 box reductions. This removes high-frequency
  // detail at a fraction of the cost of a per-pixel convolution while retaining
  // enough context for the toolbar's translucent backdrop.
  for (int level = 0; level < 4 && (mipWidth > 1 || mipHeight > 1); ++level) {
    const int nextWidth = std::max(1, (mipWidth + 1) / 2);
    const int nextHeight = std::max(1, (mipHeight + 1) / 2);
    std::vector<uint8_t> next(static_cast<size_t>(nextWidth) * nextHeight * 4);
    for (int y = 0; y < nextHeight; ++y) {
      for (int x = 0; x < nextWidth; ++x) {
        uint32_t sums[4]{};
        int samples = 0;
        for (int sy = 0; sy < 2; ++sy) {
          const int sourceY = y * 2 + sy;
          if (sourceY >= mipHeight) continue;
          for (int sx = 0; sx < 2; ++sx) {
            const int sourceX = x * 2 + sx;
            if (sourceX >= mipWidth) continue;
            const uint8_t* pixel = mip.data() +
                (static_cast<size_t>(sourceY) * mipWidth + sourceX) * 4;
            for (int channel = 0; channel < 4; ++channel) sums[channel] += pixel[channel];
            ++samples;
          }
        }
        uint8_t* output = next.data() +
            (static_cast<size_t>(y) * nextWidth + x) * 4;
        for (int channel = 0; channel < 4; ++channel)
          output[channel] = static_cast<uint8_t>(sums[channel] / std::max(1, samples));
      }
    }
    mip.swap(next);
    mipWidth = nextWidth;
    mipHeight = nextHeight;
  }
  // Finish the low-resolution mip with one separable [1,2,1] smoothing pass
  // before bilinear enlargement.  This avoids a high-resolution convolution
  // while keeping the translucent toolbar backdrop pleasantly soft.
  std::vector<uint8_t> horizontal(mip.size());
  for (int y = 0; y < mipHeight; ++y) {
    for (int x = 0; x < mipWidth; ++x) {
      uint8_t* output = horizontal.data() +
          (static_cast<size_t>(y) * mipWidth + x) * 4;
      const int left = std::max(0, x - 1);
      const int right = std::min(mipWidth - 1, x + 1);
      const uint8_t* a = mip.data() + (static_cast<size_t>(y) * mipWidth + left) * 4;
      const uint8_t* b = mip.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const uint8_t* c = mip.data() + (static_cast<size_t>(y) * mipWidth + right) * 4;
      for (int channel = 0; channel < 4; ++channel)
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      output[3] = 255;
    }
  }
  for (int y = 0; y < mipHeight; ++y) {
    for (int x = 0; x < mipWidth; ++x) {
      uint8_t* output = mip.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const int top = std::max(0, y - 1);
      const int bottom = std::min(mipHeight - 1, y + 1);
      const uint8_t* a = horizontal.data() + (static_cast<size_t>(top) * mipWidth + x) * 4;
      const uint8_t* b = horizontal.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const uint8_t* c = horizontal.data() + (static_cast<size_t>(bottom) * mipWidth + x) * 4;
      for (int channel = 0; channel < 4; ++channel)
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      output[3] = 255;
    }
  }
  toolbarBackdropPixels_.assign(static_cast<size_t>(width) * height * 4, 0);
  for (int y = 0; y < height; ++y) {
    const float sourceY = (y + 0.5f) * mipHeight / static_cast<float>(height) - 0.5f;
    const int y0 = std::clamp(static_cast<int>(std::floor(sourceY)), 0, mipHeight - 1);
    const int y1 = std::clamp(y0 + 1, 0, mipHeight - 1);
    const float fy = std::clamp(sourceY - std::floor(sourceY), 0.0f, 1.0f);
    for (int x = 0; x < width; ++x) {
      const float sourceX = (x + 0.5f) * mipWidth / static_cast<float>(width) - 0.5f;
      const int x0 = std::clamp(static_cast<int>(std::floor(sourceX)), 0, mipWidth - 1);
      const int x1 = std::clamp(x0 + 1, 0, mipWidth - 1);
      const float fx = std::clamp(sourceX - std::floor(sourceX), 0.0f, 1.0f);
      uint8_t* output = toolbarBackdropPixels_.data() +
          (static_cast<size_t>(y) * width + x) * 4;
      for (int channel = 0; channel < 4; ++channel) {
        const auto sample = [&](int sampleX, int sampleY) -> float {
          return static_cast<float>(mip[(static_cast<size_t>(sampleY) * mipWidth + sampleX) * 4 + channel]);
        };
        const float top = sample(x0, y0) * (1.0f - fx) + sample(x1, y0) * fx;
        const float bottom = sample(x0, y1) * (1.0f - fx) + sample(x1, y1) * fx;
        output[channel] = static_cast<uint8_t>(std::clamp(std::lround(top * (1.0f - fy) + bottom * fy), 0l, 255l));
      }
      output[3] = 0xFF;
    }
  }
  const auto properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)),
                                          toolbarBackdropPixels_.data(), static_cast<UINT32>(width * 4),
                                          properties, &toolbarBackdropBitmap_))) {
    toolbarBackdropPixels_.clear();
    return;
  }
  toolbarBackdropRect_ = toolbar;
  toolbarBackdropValid_ = true;
}

// Temporary frame diagnostics: append one line to %TEMP%\rc-overlay-debug.log
// so a missed toolbar can be attributed to a failed EndDraw (with the D2D tag
// of the offending primitive) or to a geometry/state problem.
void CaptureOverlay::LogFrameState(const char* event) const {
  wchar_t path[MAX_PATH]{};
  if (!GetTempPathW(MAX_PATH, path)) return;
  const std::wstring file = std::wstring(path) + L"rc-overlay-debug.log";
  HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return;
  char line[320];
  const RECT toolbar = ToolbarRect();
  const int length = std::snprintf(
      line, sizeof(line),
      "%s editing=%d selecting=%d longPreview=%d longCapture=%d toolbar=(%ld,%ld)-(%ld,%ld)\r\n",
      event, editing_ ? 1 : 0, selecting_ ? 1 : 0, longPreview_ ? 1 : 0,
      longCaptureMode_ ? 1 : 0, static_cast<long>(toolbar.left), static_cast<long>(toolbar.top),
      static_cast<long>(toolbar.right), static_cast<long>(toolbar.bottom));
  DWORD written = 0;
  if (length > 0) WriteFile(handle, line, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(handle);
}

void CaptureOverlay::LogFrameErrorAt(HRESULT hr, UINT64 stage, UINT64 tag1, UINT64 tag2) const {
  // Sticky D2D error state makes every later Flush report the same failure;
  // remember seen (hr,stage) pairs so the log keeps only first occurrences and
  // the earliest stage line identifies the offending sub-stage.
  static std::array<HRESULT, 64> seenHr{};
  static std::array<UINT64, 64> seenStage{};
  static size_t seenCount = 0;
  for (size_t index = 0; index < seenCount; ++index) {
    if (seenHr[index] == hr && seenStage[index] == stage) return;
  }
  if (seenCount < seenHr.size()) {
    seenHr[seenCount] = hr; seenStage[seenCount] = stage; ++seenCount;
  }
  wchar_t path[MAX_PATH]{};
  if (!GetTempPathW(MAX_PATH, path)) return;
  const std::wstring file = std::wstring(path) + L"rc-overlay-debug.log";
  HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return;
  char line[256];
  const int length = std::snprintf(
      line, sizeof(line), "frame error hr=0x%08lX stage=0x%llX tags=0x%llX/0x%llX\r\n",
      static_cast<unsigned long>(hr), static_cast<unsigned long long>(stage),
      static_cast<unsigned long long>(tag1), static_cast<unsigned long long>(tag2));
  DWORD written = 0;
  if (length > 0) WriteFile(handle, line, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(handle);
}

void CaptureOverlay::LogFrameError(HRESULT hr) const {
  UINT64 tag1 = 0, tag2 = 0;
  if (renderTarget_) renderTarget_->GetTags(&tag1, &tag2);
  LogFrameErrorAt(hr, 0, tag1, tag2);
}

void CaptureOverlay::FlushCheck(UINT64 stage) {
  if (!renderTarget_) return;
  const HRESULT flushed = renderTarget_->Flush();
  if (FAILED(flushed)) {
    UINT64 tag1 = 0, tag2 = 0;
    renderTarget_->GetTags(&tag1, &tag2);
    LogFrameErrorAt(flushed, stage, tag1, tag2);
  }
}

void CaptureOverlay::Paint() {
  PAINTSTRUCT paint{};
  BeginPaint(hwnd_, &paint);
  ScopeExit end{[&] { EndPaint(hwnd_, &paint); }};
  if (!CreateDeviceResources()) return;
  renderTarget_->BeginDraw();
  renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
  renderTarget_->DrawBitmap(desktopBitmap_.Get(), D2D1::RectF(0, 0, static_cast<float>(snapshot_.width),
                                                              static_cast<float>(snapshot_.height)));
  ComPtr<ID2D1SolidColorBrush> dim;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.48f), &dim);
  RECT active = editing_ || selecting_ ? selection_ : hoverRect_;
  if (!HasArea(active)) renderTarget_->FillRectangle(D2D1::RectF(0, 0, static_cast<float>(snapshot_.width), static_cast<float>(snapshot_.height)), dim.Get());
  else {
    renderTarget_->FillRectangle(D2D1::RectF(0, 0, static_cast<float>(snapshot_.width), static_cast<float>(active.top)), dim.Get());
    renderTarget_->FillRectangle(D2D1::RectF(0, static_cast<float>(active.bottom), static_cast<float>(snapshot_.width), static_cast<float>(snapshot_.height)), dim.Get());
    renderTarget_->FillRectangle(D2D1::RectF(0, static_cast<float>(active.top), static_cast<float>(active.left), static_cast<float>(active.bottom)), dim.Get());
    renderTarget_->FillRectangle(D2D1::RectF(static_cast<float>(active.right), static_cast<float>(active.top), static_cast<float>(snapshot_.width), static_cast<float>(active.bottom)), dim.Get());
    ComPtr<ID2D1SolidColorBrush> border;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.1f, 0.65f, 1.0f, 1.0f), &border);
    renderTarget_->DrawRectangle(ToD2D(active), border.Get(), 2.0f);
    DrawUnitLevelBoxes();
  }
  if (scrollCapturing_) {
    // Live scroll capture: the selection is a hole in the overlay window, so
    // the real page shows through and scrolls; only the capturing bar, the
    // thumbnail preview beside the selection and tooltips are drawn on top.
    DrawToolbar();
    DrawScrollPreviewPanel();
    DrawTooltip();
    HRESULT early = renderTarget_->EndDraw();
    if (early == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
    else if (FAILED(early)) LogFrameError(early);
    return;
  }
  if (longPreview_) {
    // Post-capture float window owns the whole frame while it is open; the
    // tooltip rides on top like it does on the normal editing bar.
    // The viewport and minimap share one rasterization per frame.
    liveMosaicBitmap_.Reset();
    DrawLongPreview();
    if (!RangeDragging()) DrawTooltip();
    liveMosaicBitmap_.Reset();
    HRESULT early = renderTarget_->EndDraw();
    if (early == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
    else if (FAILED(early)) LogFrameError(early);
    return;
  }
  if (editing_) {
    if (subtitleSelecting_) DrawSubtitleBand();
    else DrawDocument();
    if (!RangeDragging()) {
      DrawSettingPreview();
      DrawToolbar();
      DrawTooltip();
    }
  }
  if (!RangeDragging()) DrawSnapshotSwitcher();
  // Space changes modes only before selection. Leave the crop and the
  // editor unobstructed during drags and after the selection is committed.
  if (!selecting_ && !editing_) DrawModeHint();
  HRESULT hr = renderTarget_->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
  else if (FAILED(hr)) LogFrameError(hr);
}

bool CaptureOverlay::RangeDragging() const {
  return bandDrag_ != BandDrag::None ||
         (drawing_ && dragStarted_ && selectionAdjustment_ != SelectionAdjustment::None) ||
         (longPreview_ && longPreviewStage_ == LongPreviewStage::Crop &&
          longPreviewDrag_ != LongPreviewDrag::None);
}

void CaptureOverlay::DrawModeHint() {
  const RECT monitor = ActiveMonitorLocalRect();
  constexpr LONG margin = 12;
  const LONG available = monitor.right - monitor.left - 2 * margin;
  const LONG room = monitor.bottom - monitor.top - 2 * margin;
  if (available < 156 || room < 58) return;
  // Keep three identical cells and equal outer insets, even on narrow screens.
  const LONG cell = std::min(76L, (available - 24) / 3);
  const LONG width = cell * 3 + 24;
  std::wstring detail;
  if (mode_ == SelectionMode::Unit && room >= 80) {
    if (!unitReady_) detail = L"正在分析区域…";
    else if (!hoverUnitRects_.empty()) {
      detail = L"层级 " + std::to_wstring(hoverUnitIndex_ + 1) + L"/" +
               std::to_wstring(hoverUnitRects_.size());
      if (width >= 236) detail += L"  ·  滚轮切换或点选边框";
      else detail += L"  ·  滚轮切换";
    }
  }
  const LONG height = detail.empty() ? 58 : 80;
  const LONG left = monitor.left + margin, right = monitor.right - margin - width;
  const LONG top = monitor.top + margin, bottom = monitor.bottom - margin - height;
  const RECT icon = snapshots_.size() > 1 ? SnapshotIconRect() : RECT{};
  const RECT panel = snapshots_.size() > 1 && (snapshotsExpanded_ || snapshotsAnimationProgress_ > .01f)
                         ? SnapshotPanelRect() : RECT{};
  RECT statusRect{}, fallback{};
  for (const POINT corner : {POINT{left, top}, POINT{right, top}, POINT{left, bottom}, POINT{right, bottom}}) {
    const RECT candidate{corner.x, corner.y, corner.x + width, corner.y + height};
    RECT safe = candidate, overlap{};
    InflateRect(&safe, 28, 24);
    if (Contains(safe, currentPoint_)) continue;
    safe = candidate;
    InflateRect(&safe, 8, 8);
    if (IntersectRect(&overlap, &safe, &icon) || IntersectRect(&overlap, &safe, &panel)) continue;
    // A maximized window may occupy all four corners. In that case prefer
    // the corner away from the cursor and keep the mode feedback visible.
    if (!HasArea(fallback)) fallback = candidate;
    if (IntersectRect(&overlap, &safe, &hoverTargetRect_) || IntersectRect(&overlap, &safe, &hoverRect_)) continue;
    statusRect = candidate;
    break;
  }
  if (!HasArea(statusRect)) statusRect = fallback;
  if (!HasArea(statusRect)) return;
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, .30f), &brush))) return;
  RECT shadow = statusRect;
  OffsetRect(&shadow, 0, 2);
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(shadow), 10, 10), brush.Get());
  const auto panelShape = D2D1::RoundedRect(ToD2D(statusRect), 10, 10);
  brush->SetColor(D2D1::ColorF(0x141b27, .97f));
  renderTarget_->FillRoundedRectangle(panelShape, brush.Get());
  brush->SetColor(D2D1::ColorF(0x415069, .9f));
  renderTarget_->DrawRoundedRectangle(panelShape, brush.Get(), 1);
  constexpr SelectionMode modes[]{SelectionMode::Normal, SelectionMode::Window, SelectionMode::Unit};
  constexpr const wchar_t* names[]{L"普通", L"窗口", L"单元"};
  for (LONG i = 0; i < 3; ++i) {
    const LONG x = statusRect.left + 6 + i * (cell + 6);
    const RECT item{x, statusRect.top + 6, x + cell, statusRect.top + 32};
    const bool active = modes[i] == mode_;
    brush->SetColor(D2D1::ColorF(active ? 0x246fd4 : 0x222c3b));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(item), 6, 6), brush.Get());
    DrawText(names[i], ToD2D(item), 13, D2D1::ColorF(active ? 0xffffff : 0xb7c4d7),
             DWRITE_TEXT_ALIGNMENT_CENTER, active ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_MEDIUM);
  }
  RECT caption{statusRect.left, statusRect.top + 33, statusRect.right, statusRect.top + 56};
  const auto ink = D2D1::ColorF(0xc4d2e5);
  DrawText(L"按空格切换模式", ToD2D(caption), 12, ink);
  if (!detail.empty()) {
    OffsetRect(&caption, 0, 20);
    DrawText(detail, ToD2D(caption), 12, D2D1::ColorF(0x93c9ff));
  }
}

RECT CaptureOverlay::SnapshotIconRect() const {
  const RECT target = SnapshotTargetRect();
  const int targetLeft = static_cast<int>(target.left);
  const int targetTop = static_cast<int>(target.top);
  const int targetRight = static_cast<int>(target.right);
  const int targetBottom = static_cast<int>(target.bottom);
  const int targetWidth = std::max(1, targetRight - targetLeft);
  const int targetHeight = std::max(1, targetBottom - targetTop);
  const int iconSize = std::max(1, std::min(kSnapshotIconSize, std::min(targetWidth, targetHeight)));
  const int maxLeft = std::max(targetLeft, targetRight - iconSize);
  const int maxTop = std::max(targetTop, targetBottom - iconSize);
  const int cornerLeft = std::clamp(targetRight - iconSize - 14, targetLeft, maxLeft);
  const int cornerTop = std::clamp(targetBottom - iconSize - 14, targetTop, maxTop);
  RECT corner{cornerLeft, cornerTop, cornerLeft + iconSize, cornerTop + iconSize};
  if (!snapshotDocked_ && !snapshotDockAnimating_) return corner;
  RECT dock = SnapshotDockTargetRect();
  const float progress = snapshotDockAnimating_ ? SnapshotDockEase(snapshotDockProgress_) : 1.0f;
  const int left = static_cast<int>(std::lround(corner.left + (dock.left - corner.left) * progress));
  const int top = static_cast<int>(std::lround(corner.top + (dock.top - corner.top) * progress));
  const int rightDock = left + iconSize;
  const int bottomDock = top + iconSize;
  return {left, top, rightDock, bottomDock};
}

RECT CaptureOverlay::SnapshotDockTargetRect() const {
  const RECT work = ToolbarWorkArea();
  const RECT toolbar = ToolbarRect();
  const int workLeft = static_cast<int>(work.left);
  const int workTop = static_cast<int>(work.top);
  const int workRight = static_cast<int>(work.right);
  const int workBottom = static_cast<int>(work.bottom);
  const int workWidth = std::max(1, workRight - workLeft);
  const int workHeight = std::max(1, workBottom - workTop);
  const int size = std::max(1, std::min(kSnapshotIconSize, std::min(workWidth, workHeight)));
  const int maxLeft = std::max(workLeft, workRight - size);
  const int maxTop = std::max(workTop, workBottom - size);
  const int centerY = toolbar.top + kToolbarSelectHeight / 2;
  const int rightCandidate = toolbar.right + 8;
  const int leftCandidate = toolbar.left - 8 - size;
  int left = rightCandidate;
  if (left + size > workRight) left = leftCandidate;
  left = std::clamp(left, workLeft, maxLeft);
  const int top = std::clamp(centerY - size / 2, workTop, maxTop);
  return {left, top, left + size, top + size};
}

void CaptureOverlay::BeginSnapshotDockAnimation() {
  if (snapshots_.size() <= 1 || !HasArea(selection_)) return;
  snapshotDocked_ = false;
  snapshotDockAnimating_ = true;
  snapshotDockProgress_ = 0.0f;
  snapshotDockAnimationStart_ = std::chrono::steady_clock::now();
  SetTimer(hwnd_, kSnapshotDockTimer, 16, nullptr);
}

RECT CaptureOverlay::SnapshotPanelRect() const {
  return SnapshotLayoutFor().panel;
}

RECT CaptureOverlay::SnapshotThumbnailRect(size_t index) const {
  const SnapshotLayout layout = SnapshotLayoutFor();
  if (layout.panel.right <= layout.panel.left || layout.panel.bottom <= layout.panel.top ||
      layout.columns <= 0) return {};
  constexpr int padding = 9;
  const int column = static_cast<int>(index % static_cast<size_t>(layout.columns));
  const int row = static_cast<int>(index / static_cast<size_t>(layout.columns));
  const int panelLeft = static_cast<int>(layout.panel.left);
  const int panelTop = static_cast<int>(layout.panel.top);
  const int panelRight = static_cast<int>(layout.panel.right);
  const int panelBottom = static_cast<int>(layout.panel.bottom);
  const int x = panelLeft + padding + column * (layout.thumbWidth + layout.gap);
  const int y = panelTop + padding + row * (layout.thumbHeight + layout.gap);
  return {x, y, std::min(panelRight, x + layout.thumbWidth),
          std::min(panelBottom, y + layout.thumbHeight)};
}

CaptureOverlay::SnapshotLayout CaptureOverlay::SnapshotLayoutFor() const {
  SnapshotLayout result{};
  const size_t count = snapshots_.size();
  if (count <= 1) return result;

  const RECT target = SnapshotTargetRect();
  const int targetLeft = static_cast<int>(target.left);
  const int targetTop = static_cast<int>(target.top);
  const int targetRight = static_cast<int>(target.right);
  const int targetBottom = static_cast<int>(target.bottom);
  const RECT icon = SnapshotIconRect();
  constexpr int padding = 9;
  constexpr int minThumbWidth = 24;
  constexpr int minThumbHeight = 18;
  constexpr int iconGap = 8;
  const int preferredColumns = std::max(1, static_cast<int>(std::ceil(std::sqrt(
      static_cast<double>(count)))));

  struct LayoutCandidate {
    int columns = 1;
    int rows = 1;
    int thumbWidth = 1;
    int thumbHeight = 1;
    int area = 1;
    int columnDistance = std::numeric_limits<int>::max();
    int availableWidth = 1;
    int availableHeight = 1;
    bool preservesMinimum = false;
    bool opensRight = false;
    bool opensDownward = false;
  };

  const auto makeCandidate = [&](int availableWidth, int availableHeight,
                                 bool opensRight, bool opensDownward) {
    LayoutCandidate candidate{};
    candidate.availableWidth = std::max(1, availableWidth);
    candidate.availableHeight = std::max(1, availableHeight);
    candidate.opensRight = opensRight;
    candidate.opensDownward = opensDownward;
    for (size_t columnsValue = 1; columnsValue <= count; ++columnsValue) {
      const int columns = static_cast<int>(columnsValue);
      const int rows = static_cast<int>((count + columnsValue - 1) / columnsValue);
      const int innerWidth = candidate.availableWidth - 2 * padding -
                             (columns - 1) * kSnapshotThumbGap;
      const int innerHeight = candidate.availableHeight - 2 * padding -
                              (rows - 1) * kSnapshotThumbGap;
      if (innerWidth <= 0 || innerHeight <= 0) continue;
      const int thumbWidth = std::min(kSnapshotThumbWidth, std::max(1, innerWidth / columns));
      const int thumbHeight = std::min(kSnapshotThumbHeight, std::max(1, innerHeight / rows));
      if (thumbWidth < minThumbWidth || thumbHeight < minThumbHeight) continue;
      const int area = thumbWidth * thumbHeight;
      const int distance = std::abs(columns - preferredColumns);
      if (!candidate.preservesMinimum || area > candidate.area ||
          (area == candidate.area && distance < candidate.columnDistance)) {
        candidate.preservesMinimum = true;
        candidate.columns = columns;
        candidate.rows = rows;
        candidate.thumbWidth = thumbWidth;
        candidate.thumbHeight = thumbHeight;
        candidate.area = area;
        candidate.columnDistance = distance;
      }
    }
    if (!candidate.preservesMinimum) {
      candidate.columns = std::max(1, std::min(static_cast<int>(count),
          candidate.availableWidth / (minThumbWidth + kSnapshotThumbGap)));
      candidate.rows = static_cast<int>((count + static_cast<size_t>(candidate.columns) - 1) /
                                        static_cast<size_t>(candidate.columns));
      candidate.thumbWidth = std::max(1, (candidate.availableWidth - 2 * padding -
          (candidate.columns - 1) * kSnapshotThumbGap) / candidate.columns);
      candidate.thumbHeight = std::max(1, (candidate.availableHeight - 2 * padding -
          (candidate.rows - 1) * kSnapshotThumbGap) / candidate.rows);
      candidate.area = candidate.thumbWidth * candidate.thumbHeight;
      candidate.columnDistance = std::abs(candidate.columns - preferredColumns);
    }
    return candidate;
  };

  const int iconLeft = std::clamp(static_cast<int>(icon.left), targetLeft, targetRight);
  const int iconRight = std::clamp(static_cast<int>(icon.right), targetLeft, targetRight);
  const int iconTop = std::clamp(static_cast<int>(icon.top), targetTop, targetBottom);
  const int iconBottom = std::clamp(static_cast<int>(icon.bottom), targetTop, targetBottom);
  const int leftWidth = std::max(1, iconRight - targetLeft);
  const int rightWidth = std::max(1, targetRight - iconLeft);
  const int aboveHeight = std::max(1, iconTop - iconGap - targetTop);
  const int belowHeight = std::max(1, targetBottom - (iconBottom + iconGap));
  std::array<LayoutCandidate, 4> candidates{{
      makeCandidate(leftWidth, aboveHeight, false, false),
      makeCandidate(rightWidth, aboveHeight, true, false),
      makeCandidate(leftWidth, belowHeight, false, true),
      makeCandidate(rightWidth, belowHeight, true, true),
  }};
  const auto better = [](const LayoutCandidate& value, const LayoutCandidate& current) {
    if (value.preservesMinimum != current.preservesMinimum) return value.preservesMinimum;
    if (value.area != current.area) return value.area > current.area;
    if (value.columnDistance != current.columnDistance)
      return value.columnDistance < current.columnDistance;
    // Preserve the familiar up-and-left expansion whenever geometry is tied.
    if (value.opensDownward != current.opensDownward) return !value.opensDownward;
    if (value.opensRight != current.opensRight) return !value.opensRight;
    return false;
  };
  LayoutCandidate best = candidates.front();
  for (size_t index = 1; index < candidates.size(); ++index)
    if (better(candidates[index], best)) best = candidates[index];

  const int panelWidth = std::min(best.availableWidth, 2 * padding + best.columns * best.thumbWidth +
                                  (best.columns - 1) * kSnapshotThumbGap);
  const int panelHeight = std::min(best.availableHeight, 2 * padding + best.rows * best.thumbHeight +
                                   (best.rows - 1) * kSnapshotThumbGap);
  const int panelLeft = best.opensRight ? iconLeft : iconRight - panelWidth;
  const int panelRight = panelLeft + panelWidth;
  const int panelTop = best.opensDownward ? iconBottom + iconGap : iconTop - iconGap - panelHeight;
  const int panelBottom = panelTop + panelHeight;
  result.panel = {panelLeft, panelTop, panelRight, panelBottom};
  result.columns = best.columns;
  result.rows = best.rows;
  result.thumbWidth = best.thumbWidth;
  result.thumbHeight = best.thumbHeight;
  result.gap = kSnapshotThumbGap;
  result.opensDownward = best.opensDownward;
  return result;
}

RECT CaptureOverlay::SnapshotTargetRect() const {
  if (targetWorkArea_.right > targetWorkArea_.left && targetWorkArea_.bottom > targetWorkArea_.top)
    return targetWorkArea_;
  return {0, 0, snapshot_.width, snapshot_.height};
}

bool CaptureOverlay::HitSnapshotIcon(POINT point) const {
  return snapshots_.size() > 1 && Contains(SnapshotIconRect(), point);
}

bool CaptureOverlay::HitSnapshotPanel(POINT point) const {
  if (snapshots_.size() <= 1 || snapshotsAnimationProgress_ <= 0.01f) return false;
  const SnapshotLayout layout = SnapshotLayoutFor();
  RECT panel = layout.panel;
  if (panel.right <= panel.left || panel.bottom <= panel.top) return false;
  const float reveal = SnapshotRevealProgress(snapshotsAnimationProgress_);
  panel = AnimatedSnapshotPanelRect(panel, reveal, layout.opensDownward);
  return Contains(panel, point);
}

std::optional<size_t> CaptureOverlay::HitSnapshotThumbnail(POINT point) const {
  if (!HitSnapshotPanel(point)) return std::nullopt;
  const SnapshotLayout layout = SnapshotLayoutFor();
  const RECT panel = layout.panel;
  const float reveal = SnapshotRevealProgress(snapshotsAnimationProgress_);
  const RECT animatedPanel = AnimatedSnapshotPanelRect(panel, reveal, layout.opensDownward);
  const int animatedTop = animatedPanel.top;
  const int animatedBottom = animatedPanel.bottom;
  for (size_t index = 0; index < snapshots_.size(); ++index) {
    const RECT thumb = SnapshotThumbnailRect(index);
    const float itemProgress = SnapshotItemProgress(index, snapshots_.size(), reveal,
                                                    layout.opensDownward);
    if (thumb.top < animatedTop || thumb.bottom > animatedBottom || itemProgress < 0.55f) continue;
    const float itemScale = 0.96f + 0.04f * itemProgress;
    const int centerX = (thumb.left + thumb.right) / 2;
    const int centerY = (thumb.top + thumb.bottom) / 2;
    const int animatedWidth = std::max(1, static_cast<int>(std::lround((thumb.right - thumb.left) * itemScale)));
    const int animatedHeight = std::max(1, static_cast<int>(std::lround((thumb.bottom - thumb.top) * itemScale)));
    const int lift = static_cast<int>(std::lround((1.0f - itemProgress) * 8.0f));
    const RECT animatedRect{centerX - animatedWidth / 2, centerY - animatedHeight / 2 - lift,
                            centerX + (animatedWidth + 1) / 2, centerY + (animatedHeight + 1) / 2 - lift};
    RECT clippedThumb{};
    if (!IntersectRect(&clippedThumb, &animatedRect, &animatedPanel)) continue;
    if (Contains(clippedThumb, point)) return index;
  }
  return std::nullopt;
}

void CaptureOverlay::StopUnitDetection() {
  KillTimer(hwnd_, kUnitTimer);
  StopUiaQuery();
  if (unitThread_.joinable()) {
    unitThread_.request_stop();
    // Detection is cancellable at scan boundaries. Its completion message
    // performs the join so input messages never wait for a full image pass.
    if (unitDetectionFinished_.load(std::memory_order_acquire)) {
      unitThread_.join();
      unitDetectionRunning_.store(false, std::memory_order_release);
    }
  }
}

void CaptureOverlay::ResetUnitDetection() {
  unitReady_ = false;
  std::scoped_lock lock(unitMutex_);
  unitCandidates_.clear();
  uiaCandidates_.clear();
  pendingUiaCandidates_.clear();
  requestedUiaPoint_.reset();
  ++uiaRequestGeneration_;
  uiaReady_ = false;
  uiaRestartPending_ = false;
  hoverUnitRects_.clear(); unitLevelPinned_ = false;
  hoverUnitIndex_ = 0;
  hoverRect_ = {};
  hoverTargetRect_ = {};
  hoverAnimating_ = false;
  KillTimer(hwnd_, kHoverAnimationTimer);
}

void CaptureOverlay::SuppressUnitDetection() {
  unitDetectionSuppressed_ = true;
  // Preserve a queued collapse=true switch: it represents an explicit
  // thumbnail click and must not be lost if the user starts selecting before
  // the detector's completion message is dispatched.  Only transient hover
  // previews are discarded when a selection starts.
  if (pendingSnapshotSwitch_ && !pendingSnapshotSwitch_->collapse)
    pendingSnapshotSwitch_.reset();
  unitReady_.store(false, std::memory_order_release);
  StopUnitDetection();
}

void CaptureOverlay::FinishUnitDetectionMessage() {
  // The worker marks itself finished before posting this message, so joining
  // here is bounded.
  if (unitThread_.joinable() && unitDetectionFinished_.load(std::memory_order_acquire)) {
    unitThread_.join();
    unitDetectionRunning_.store(false, std::memory_order_release);
  }
  if (hwnd_) {
    KillTimer(hwnd_, kUnitTimer);
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
  // Re-evaluate even if the mouse has stopped since entering unit mode.
  if (mode_ == SelectionMode::Unit && unitReady_ && !unitDetectionSuppressed_ &&
      !pendingSnapshotSwitch_ && !pendingCompletion_) UpdateHover(currentPoint_);
  if (pendingSnapshotSwitch_) {
    const PendingSnapshotSwitch request = *pendingSnapshotSwitch_;
    pendingSnapshotSwitch_.reset();
    SetActiveSnapshot(request.index, request.collapse, request.refreshDetection);
  }
  if (restartUnitDetectionPending_ && !pendingCompletion_ && !editing_ &&
      !unitDetectionSuppressed_) {
    restartUnitDetectionPending_ = false;
    BeginUnitDetection();
  }
  if (pendingCompletion_) {
    const CaptureCompletion completion = *pendingCompletion_;
    pendingCompletion_.reset();
    Complete(completion);
  }
}

void CaptureOverlay::SetActiveSnapshot(size_t index, bool collapse, bool refreshDetection) {
  if (index >= snapshots_.size()) return;
  if (index == activeSnapshot_ && !collapse && !refreshDetection) {
    pendingSnapshotSwitch_.reset();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (index == activeSnapshot_ && !refreshDetection) {
    if (collapse) {
      snapshotsAnimationFromProgress_ = std::clamp(snapshotsAnimationProgress_, 0.0f, 1.0f);
      snapshotsExpanded_ = false;
      snapshotsAnimating_ = true;
      snapshotsAnimationStart_ = std::chrono::steady_clock::now();
      SetTimer(hwnd_, kSnapshotAnimationTimer, 16, nullptr);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (unitDetectionRunning_.load(std::memory_order_acquire)) {
    pendingSnapshotSwitch_ = PendingSnapshotSwitch{index, collapse, refreshDetection};
    unitThread_.request_stop();
    return;
  }
  StopUnitDetection();
  ResetUnitDetection();
  if (index != activeSnapshot_) {
    // Keep ownership of the full-resolution frame in exactly one place.  The
    // vector slot for the active frame is intentionally moved-from, so a
    // preview or commit never duplicates a potentially multi-gigabyte buffer.
    const bool sameGeometry = snapshot_.width == snapshots_[index].width &&
                              snapshot_.height == snapshots_[index].height &&
                              snapshot_.virtualBounds.left == snapshots_[index].virtualBounds.left &&
                              snapshot_.virtualBounds.top == snapshots_[index].virtualBounds.top &&
                              snapshot_.virtualBounds.right == snapshots_[index].virtualBounds.right &&
                              snapshot_.virtualBounds.bottom == snapshots_[index].virtualBounds.bottom;
    std::swap(snapshot_, snapshots_[activeSnapshot_]);
    std::swap(snapshot_, snapshots_[index]);
    activeSnapshot_ = index;
    if (!sameGeometry) {
      DiscardDeviceResources();
    } else {
      // Keep thumbnail bitmaps on the existing render target.  Only resources
      // derived from the active full-resolution frame need rebuilding during a
      // hover preview or committed frame switch.
      mosaicPreviewBitmap_.Reset();
      mosaicPreviewPixels_.clear();
      mosaicPreviewSignature_ = 0;
      toolbarBackdropBitmap_.Reset();
      toolbarBackdropPixels_.clear();
      toolbarBackdropValid_ = false;
      desktopBitmap_.Reset();
    }
    CreateDeviceResources();
  }
  if (refreshDetection && hwnd_ && !unitDetectionSuppressed_ && !editing_) BeginUnitDetection();
  if (collapse) {
    snapshotsAnimationFromProgress_ = std::clamp(snapshotsAnimationProgress_, 0.0f, 1.0f);
    snapshotsExpanded_ = false;
    snapshotsAnimating_ = true;
    snapshotsAnimationStart_ = std::chrono::steady_clock::now();
    SetTimer(hwnd_, kSnapshotAnimationTimer, 16, nullptr);
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::RestoreHoverSnapshot(bool refreshDetection) {
  if (!hoverSnapshot_) return;
  if (snapshotRestorePending_) {
    snapshotRestorePending_ = false;
    if (hwnd_) KillTimer(hwnd_, kSnapshotRestoreTimer);
  }
  const std::optional<size_t> previous = hoverSnapshotPrevious_;
  hoverSnapshot_.reset();
  hoverSnapshotPrevious_.reset();
  // Leaving the panel cancels an in-flight preview request.  The committed
  // frame is still active until the deferred worker completion is processed.
  pendingSnapshotSwitch_.reset();
  if (previous && *previous < snapshots_.size())
    SetActiveSnapshot(*previous, false, refreshDetection);
}

// Rounded-cap, rounded-join stroke style shared by EVERY icon in the app
// (toolbar tools, actions, properties, snapshot chevrons and the long-capture
// glyphs) so the whole icon set speaks one stroke language.
static ComPtr<ID2D1StrokeStyle> RoundCapStyle(ID2D1Factory* factory) {
  ComPtr<ID2D1StrokeStyle> style;
  if (factory) {
    factory->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
                                    D2D1_DASH_STYLE_SOLID, 0.0f),
        nullptr, 0, &style);
  }
  return style;
}

// Unified icon canvas: every bar glyph is authored on a 24x24 design grid and
// centered in its target rect.  One grid plus one round-cap stroke (see
// GlyphPen) keeps the whole icon family -- tools, actions, properties, the
// long-capture glyphs and the utility buttons -- at a single optical weight.
struct IconGrid {
  float unit = 0;
  float ox = 0;
  float oy = 0;
  static IconGrid Toolbar(const D2D1_RECT_F& rect) {
    const float x = (rect.left + rect.right) * .5f, y = (rect.top + rect.bottom) * .5f;
    return For({x - 12, y - 12, x + 12, y + 12});
  }
  static IconGrid For(const D2D1_RECT_F& rect) {
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    const float unit = std::min(width, height) / 24.0f;
    return {unit, rect.left + (width - 24.0f * unit) * 0.5f,
            rect.top + (height - 24.0f * unit) * 0.5f};
  }
  D2D1_POINT_2F P(float x, float y) const { return {ox + x * unit, oy + y * unit}; }
};

struct GlyphPen {
  ID2D1RenderTarget* rt = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  ID2D1StrokeStyle* style = nullptr;
  ID2D1Factory* factory = nullptr;
  IconGrid grid;
  float Weight(float units) const { return units * grid.unit; }
  void Line(float x1, float y1, float x2, float y2, float weight = 1.7f) const {
    rt->DrawLine(grid.P(x1, y1), grid.P(x2, y2), brush, Weight(weight), style);
  }
  void RoundedRect(float left, float top, float right, float bottom, float radius,
                   float weight = 1.7f) const {
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(grid.ox + left * grid.unit, grid.oy + top * grid.unit,
                                      grid.ox + right * grid.unit, grid.oy + bottom * grid.unit),
                          Weight(radius), Weight(radius)),
        brush, Weight(weight), style);
  }
  void FillRoundedRect(float left, float top, float right, float bottom, float radius) const {
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(grid.ox + left * grid.unit, grid.oy + top * grid.unit,
                                      grid.ox + right * grid.unit, grid.oy + bottom * grid.unit),
                          Weight(radius), Weight(radius)),
        brush);
  }
  void Circle(float cx, float cy, float radius, float weight = 1.7f) const {
    D2D1_ELLIPSE ellipse{grid.P(cx, cy), Weight(radius), Weight(radius)};
    rt->DrawEllipse(ellipse, brush, Weight(weight), style);
  }
  void Dot(float cx, float cy, float radius) const {
    D2D1_ELLIPSE ellipse{grid.P(cx, cy), Weight(radius), Weight(radius)};
    rt->FillEllipse(ellipse, brush);
  }
  // Closed/open polygon through design-grid points; this is the primitive the
  // sharper Lucide-style glyphs (pencil, pointer, eye, folded document) use.
  void Poly(std::initializer_list<D2D1_POINT_2F> points, float weight = 1.7f,
            bool closed = false) const {
    if (!factory || points.size() < 2) return;
    ComPtr<ID2D1PathGeometry> geometry;
    if (FAILED(factory->CreatePathGeometry(&geometry))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink))) return;
    auto it = points.begin();
    sink->BeginFigure(grid.P(it->x, it->y), D2D1_FIGURE_BEGIN_HOLLOW);
    for (++it; it != points.end(); ++it) sink->AddLine(grid.P(it->x, it->y));
    sink->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
    sink->Close();
    rt->DrawGeometry(geometry.Get(), brush, Weight(weight), style);
  }
};

void CaptureOverlay::DrawSnapshotSwitcher() {
  if (!renderTarget_ || snapshots_.size() <= 1) return;
  const RECT icon = SnapshotIconRect();
  const auto brush = [&](D2D1_COLOR_F color) {
    ComPtr<ID2D1SolidColorBrush> value;
    renderTarget_->CreateSolidColorBrush(color, &value);
    return value;
  };
  if (snapshotsAnimationProgress_ > 0.01f) {
    const SnapshotLayout layout = SnapshotLayoutFor();
    const RECT panel = layout.panel;
    const int panelLeft = static_cast<int>(panel.left);
    const int panelRight = static_cast<int>(panel.right);
    const float reveal = SnapshotRevealProgress(snapshotsAnimationProgress_);
    const RECT animatedPanel = AnimatedSnapshotPanelRect(panel, reveal, layout.opensDownward);
    const int animatedTop = animatedPanel.top;
    const auto panelBrush = brush(D2D1::ColorF(0.035f, 0.07f, 0.12f, 0.94f));
    const auto panelBorder = brush(D2D1::ColorF(0.35f, 0.55f, 0.84f, 0.9f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(static_cast<float>(panelLeft), static_cast<float>(animatedTop),
                    static_cast<float>(panelRight), static_cast<float>(animatedPanel.bottom)), 10, 10), panelBrush.Get());
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(static_cast<float>(panelLeft), static_cast<float>(animatedTop),
                    static_cast<float>(panelRight), static_cast<float>(animatedPanel.bottom)), 10, 10), panelBorder.Get(), 1.0f);
    renderTarget_->PushAxisAlignedClip(
        D2D1::RectF(static_cast<float>(animatedPanel.left), static_cast<float>(animatedPanel.top),
                    static_cast<float>(animatedPanel.right), static_cast<float>(animatedPanel.bottom)),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const auto activeBorder = brush(D2D1::ColorF(0.25f, 0.7f, 1.0f, 1.0f));
    const auto hoverBorder = brush(D2D1::ColorF(0.45f, 0.85f, 1.0f, 0.98f));
    const auto inactiveBorder = brush(D2D1::ColorF(0.55f, 0.65f, 0.78f, 0.65f));
    const auto thumbnailTextBrush = brush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
    ComPtr<IDWriteTextFormat> thumbnailTextFormat;
    if (dwriteFactory_) {
      dwriteFactory_->CreateTextFormat(AppTypeface(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f, L"zh-CN", &thumbnailTextFormat);
      if (thumbnailTextFormat) {
        thumbnailTextFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        thumbnailTextFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      }
    }
    for (size_t index = 0; index < snapshots_.size(); ++index) {
      const RECT rect = SnapshotThumbnailRect(index);
      const float itemProgress = SnapshotItemProgress(index, snapshots_.size(), reveal,
                                                      layout.opensDownward);
      if (rect.top < animatedTop || rect.bottom > animatedPanel.bottom || itemProgress <= 0.01f) continue;
      const float itemOpacity = 0.48f + 0.52f * itemProgress;
      const float itemScale = 0.96f + 0.04f * itemProgress;
      const int centerX = (rect.left + rect.right) / 2;
      const int centerY = (rect.top + rect.bottom) / 2;
      const int animatedWidth = std::max(1, static_cast<int>(std::lround((rect.right - rect.left) * itemScale)));
      const int animatedHeight = std::max(1, static_cast<int>(std::lround((rect.bottom - rect.top) * itemScale)));
      const int lift = static_cast<int>(std::lround((1.0f - itemProgress) * 8.0f));
      const RECT animatedRect{centerX - animatedWidth / 2, centerY - animatedHeight / 2 - lift,
                              centerX + (animatedWidth + 1) / 2, centerY + (animatedHeight + 1) / 2 - lift};
      const auto& thumbnail = snapshotThumbnails_[index];
      if (thumbnail.bitmap) {
        const int baseWidth = std::max(1, static_cast<int>(rect.right - rect.left));
        const int baseHeight = std::max(1, static_cast<int>(rect.bottom - rect.top));
        const float destinationWidth = (animatedRect.right - animatedRect.left) *
            static_cast<float>(thumbnail.width) / static_cast<float>(baseWidth);
        const float destinationHeight = (animatedRect.bottom - animatedRect.top) *
            static_cast<float>(thumbnail.height) / static_cast<float>(baseHeight);
        const float x = animatedRect.left + (animatedRect.right - animatedRect.left - destinationWidth) * 0.5f;
        const float y = animatedRect.top + (animatedRect.bottom - animatedRect.top - destinationHeight) * 0.5f;
        renderTarget_->DrawBitmap(thumbnail.bitmap.Get(), D2D1::RectF(x, y, x + destinationWidth, y + destinationHeight),
                                  itemOpacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      }
      const bool active = index == activeSnapshot_;
      const bool hovered = hoverSnapshot_ && *hoverSnapshot_ == index;
      ID2D1SolidColorBrush* border = hovered ? hoverBorder.Get() :
          (active ? activeBorder.Get() : inactiveBorder.Get());
      renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(
          D2D1::RectF(static_cast<float>(animatedRect.left), static_cast<float>(animatedRect.top),
                      static_cast<float>(animatedRect.right), static_cast<float>(animatedRect.bottom)), 5, 5), border,
          (active || hovered) ? 2.0f : 1.0f);
      if (thumbnailTextFormat) {
        const std::wstring label = std::to_wstring(index + 1);
        const D2D1_RECT_F labelRect = D2D1::RectF(static_cast<float>(animatedRect.left + 3),
                                                  static_cast<float>(animatedRect.top + 2),
                                                  static_cast<float>(animatedRect.left + 24),
                                                  static_cast<float>(animatedRect.top + 22));
        renderTarget_->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()),
                                 thumbnailTextFormat.Get(), labelRect, thumbnailTextBrush.Get(),
                                 D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_NATURAL);
      }
    }
    renderTarget_->PopAxisAlignedClip();
  }
  const auto shadow = brush(D2D1::ColorF(0, 0, 0, 0.48f));
  const auto cardBack = brush(D2D1::ColorF(0.15f, 0.22f, 0.32f, 0.96f));
  const auto cardFront = brush(D2D1::ColorF(0.25f, 0.55f, 0.92f, 0.98f));
  const int canvasWidth = std::max(1, static_cast<int>(snapshot_.width));
  const int canvasHeight = std::max(1, static_cast<int>(snapshot_.height));
  const int iconLeft = static_cast<int>(icon.left);
  const int iconTop = static_cast<int>(icon.top);
  const int iconRight = static_cast<int>(icon.right);
  const int iconBottom = static_cast<int>(icon.bottom);
  for (int offset = 10; offset >= 0; offset -= 5) {
    const RECT card{std::clamp(iconLeft + offset, 0, canvasWidth),
                    std::clamp(iconTop + offset, 0, canvasHeight),
                    std::clamp(iconRight + offset, 0, canvasWidth),
                    std::clamp(iconBottom + offset, 0, canvasHeight)};
    if (card.right <= card.left || card.bottom <= card.top) continue;
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(static_cast<float>(card.left), static_cast<float>(card.top),
                    static_cast<float>(card.right), static_cast<float>(card.bottom)), 8, 8), offset ? cardBack.Get() : cardFront.Get());
  }
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(
      D2D1::RectF(static_cast<float>(icon.left), static_cast<float>(icon.top),
                  static_cast<float>(icon.right), static_cast<float>(icon.bottom)), 8, 8), shadow.Get(), 1.0f);
  const auto glyph = brush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.86f));
  // Three compact offset cards communicate that this is a frame group even
  // when the count badge is small.  They are drawn once per frame from the
  // already-created brush, avoiding thumbnail-sized brush churn.
  for (int index = 0; index < 3; ++index) {
    const float x = static_cast<float>(iconLeft + 9 + index * 3);
    const float y = static_cast<float>(iconTop + 15 - index * 2);
    renderTarget_->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x, y, x + 17.0f, y + 13.0f), 2.5f, 2.5f),
        glyph.Get(), index == 2 ? 1.8f : 1.1f);
  }
  const auto badge = brush(D2D1::ColorF(0.04f, 0.10f, 0.18f, 0.92f));
  const D2D1_RECT_F badgeRect = D2D1::RectF(static_cast<float>(iconRight - 21),
                                             static_cast<float>(iconTop + 3),
                                             static_cast<float>(iconRight - 3),
                                             static_cast<float>(iconTop + 20));
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(badgeRect, 6.0f, 6.0f), badge.Get());
  DrawText(std::to_wstring(snapshots_.size()), badgeRect, 11,
           D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
  const float chevronY = static_cast<float>(iconBottom - 9);
  const float chevronX = static_cast<float>(iconRight - 14);
  const bool expanded = snapshotsExpanded_ || snapshotsAnimationProgress_ > 0.55f;
  const float chevronDirection = expanded ? -1.0f : 1.0f;
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  renderTarget_->DrawLine(D2D1::Point2F(chevronX, chevronY),
                          D2D1::Point2F(chevronX + 4.0f, chevronY + chevronDirection * 4.0f),
                          glyph.Get(), 1.6f, rounded.Get());
  renderTarget_->DrawLine(D2D1::Point2F(chevronX + 4.0f, chevronY + chevronDirection * 4.0f),
                          D2D1::Point2F(chevronX + 8.0f, chevronY), glyph.Get(), 1.6f, rounded.Get());
}

void CaptureOverlay::BeginSettingPreview(POINT point, bool timed) {
  if (selectedCommand_ || drawing_ || textEdit_ || tool_ == Tool::Select || !HasArea(selection_)) return;
  settingPreviewPoint_ = point;
  if (!Contains(selection_, point) || Contains(ToolbarRect(), point)) settingPreviewPoint_ = lastCanvasPoint_;
  if (!Contains(selection_, settingPreviewPoint_) || Contains(ToolbarRect(), settingPreviewPoint_))
    settingPreviewPoint_ = {(selection_.left + selection_.right) / 2, (selection_.top + selection_.bottom) / 2};
  settingPreviewPoint_.x = std::clamp(settingPreviewPoint_.x, selection_.left, selection_.right - 1);
  settingPreviewPoint_.y = std::clamp(settingPreviewPoint_.y, selection_.top, selection_.bottom - 1);
  settingPreview_ = true;
  if (timed) SetTimer(hwnd_, kSettingPreviewTimer, 800, nullptr);
  else KillTimer(hwnd_, kSettingPreviewTimer);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::EndSettingPreview() {
  settingPreview_ = false;
  KillTimer(hwnd_, kSettingPreviewTimer);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::DrawSettingPreview() {
  if (!settingPreview_ || selectedCommand_ || drawing_ || textEdit_ || tool_ == Tool::Select ||
      !HasArea(selection_)) return;
  POINT point = settingPreviewPoint_;
  point.x = std::clamp(point.x, selection_.left, selection_.right - 1);
  point.y = std::clamp(point.y, selection_.top, selection_.bottom - 1);
  const float x = static_cast<float>(point.x);
  const float y = static_cast<float>(point.y);
  const float size = std::max(1.0f, ActiveSize());
  ComPtr<ID2D1SolidColorBrush> brush;
  ComPtr<ID2D1SolidColorBrush> outline;
  if (tool_ == Tool::Pen) {
    if (propertySliderDragging_ == PropertyAction::Stabilization) {
      PenCommand sample{{}, config_.pen, {}, config_.penStabilization};
      for (int i = -15; i <= 15; ++i)
        sample.points.push_back({x + i * 3.f, y + 10 * std::sin(i * .22f) + (i % 2 ? 2.f : -2.f)});
      annotationLayer_.Draw(renderTarget_.Get(), d2dFactory_.Get(), dwriteFactory_.Get(), sample);
      return;
    }
    renderTarget_->CreateSolidColorBrush(ColorFromSetting(config_.pen.color, config_.pen.opacity * .20f), &brush);
    renderTarget_->CreateSolidColorBrush(ColorFromSetting(config_.pen.color,
                                                          std::min(1.0f, config_.pen.opacity + .2f)), &outline);
    const float radius = std::max(3.0f, size * .5f);
    renderTarget_->FillEllipse({{x, y}, radius, radius}, brush.Get());
    renderTarget_->DrawEllipse({{x, y}, radius, radius}, outline.Get(), 1.5f);
    return;
  }
  if (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle) {
    DrawMosaicSample(ToSelectionPoint(point));
    return;
  }
  if (tool_ == Tool::Text) {
    TextCommand sample{{static_cast<float>(point.x - selection_.left),
                        static_cast<float>(point.y - selection_.top)}, L"Aa", config_.text};
    DrawTextCommand(sample);
    return;
  }
  const ShapeSetting shapeStyle = tool_ == Tool::Rectangle ? config_.rectangle
                               : tool_ == Tool::Ellipse ? config_.ellipse
                               : ShapeSetting{tool_ == Tool::Line ? config_.line : config_.arrow, {}, 0.0f};
  const float width = std::min(86.f + size, static_cast<float>(selection_.right - selection_.left));
  const float height = std::min(52.f + size, static_cast<float>(selection_.bottom - selection_.top));
  const float left = std::clamp(x - width * .5f, static_cast<float>(selection_.left), selection_.right - width);
  const float top = std::clamp(y - height * .5f, static_cast<float>(selection_.top), selection_.bottom - height);
  const auto kind = tool_ == Tool::Rectangle ? ShapeKind::Rectangle : tool_ == Tool::Ellipse ? ShapeKind::Ellipse
                  : tool_ == Tool::Line ? ShapeKind::Line : ShapeKind::Arrow;
  ShapeCommand sample{kind, {left, top}, {left + width, top + height}, shapeStyle, config_.arrowOptions};
  sample.lineDensity = config_.lineDensity;
  if (kind == ShapeKind::Line || kind == ShapeKind::Arrow) sample.start.y = sample.end.y = top + height * .5f;
  annotationLayer_.Draw(renderTarget_.Get(), d2dFactory_.Get(), dwriteFactory_.Get(), sample);
}

void CaptureOverlay::BeginWindowEnumeration() {
  if (!hwnd_ || windowThread_.joinable()) return;
  windowEnumerationFinished_.store(false, std::memory_order_release);
  windowReady_.store(false, std::memory_order_release);
  const HWND detectionWindow = hwnd_;
  const RECT virtualBounds = snapshot_.virtualBounds;
  windowThread_ = std::jthread([this, detectionWindow, virtualBounds](std::stop_token token) {
    DesktopSnapshot windowSnapshot;
    windowSnapshot.virtualBounds = virtualBounds;
    if (!token.stop_requested()) EnumerateWindows(windowSnapshot);
    if (!token.stop_requested()) {
      std::scoped_lock lock(unitMutex_);
      windowCandidates_ = std::move(windowSnapshot.windows);
      windowReady_.store(true, std::memory_order_release);
    }
    windowEnumerationFinished_.store(true, std::memory_order_release);
    if (detectionWindow) PostMessageW(detectionWindow, kWindowEnumerationFinishedMessage, 0, 0);
  });
}

void CaptureOverlay::FinishWindowEnumerationMessage() {
  if (windowThread_.joinable() &&
      windowEnumerationFinished_.load(std::memory_order_acquire)) windowThread_.join();
  if (mode_ == SelectionMode::Unit && !editing_) {
    if (requestedUiaPoint_) BeginUiaQuery();
    UpdateHover(currentPoint_);
  } else if (mode_ == SelectionMode::Window && !editing_) {
    UpdateHover(currentPoint_);
  }
  if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::BeginUnitDetection() {
  if (unitDetectionSuppressed_ || editing_ || !hwnd_) return;
  if (unitDetectionRunning_.load(std::memory_order_acquire)) {
    restartUnitDetectionPending_ = true;
    if (unitThread_.joinable()) unitThread_.request_stop();
    return;
  }
  restartUnitDetectionPending_ = false;
  StopUnitDetection();
  ResetUnitDetection();
  unitDetectionFinished_.store(false, std::memory_order_release);
  unitDetectionRunning_.store(true, std::memory_order_release);
  SetTimer(hwnd_, kUnitTimer, 50, nullptr);
  const HWND detectionWindow = hwnd_;
  unitThread_ = std::jthread([this, detectionWindow](std::stop_token token) {
    UnitDetector detector;
    auto candidates = token.stop_requested()
        ? std::vector<UnitCandidate>{}
        : detector.Detect(snapshot_.bgra, snapshot_.width, snapshot_.height,
                          snapshot_.bgraStride, token);
    if (!token.stop_requested()) {
      std::scoped_lock lock(unitMutex_);
      unitCandidates_ = std::move(candidates);
      unitReady_.store(true, std::memory_order_release);
    }
    unitDetectionFinished_.store(true, std::memory_order_release);
    if (detectionWindow) PostMessageW(detectionWindow, kUnitDetectionFinishedMessage, 0, 0);
  });
}

void CaptureOverlay::StopUiaQuery() {
  KillTimer(hwnd_, kUiaDebounceTimer);
  KillTimer(hwnd_, kUiaTimeoutTimer);
  ++uiaRequestGeneration_;
  requestedUiaPoint_.reset();
  uiaReady_ = false;
  uiaRestartPending_ = false;
  if (uiaThread_.joinable()) {
    uiaThread_.request_stop();
    if (uiaQueryRunning_.load(std::memory_order_acquire)) {
      const DWORD threadId = GetThreadId(uiaThread_.native_handle());
      if (threadId) CoCancelCall(threadId, 0);
    }
  }
}

void CaptureOverlay::ScheduleUiaQuery(POINT point) {
  if (unitDetectionSuppressed_ || editing_ || selecting_ ||
      mode_ != SelectionMode::Unit || !hwnd_) return;
  if (requestedUiaPoint_ && std::abs(requestedUiaPoint_->x - point.x) <= 2 &&
      std::abs(requestedUiaPoint_->y - point.y) <= 2) return;
  {
    // Reuse the completed semantic branch while the pointer remains inside its
    // deepest element. This prevents visual fallback from replacing UIA on
    // every tiny mouse movement.
    std::scoped_lock lock(unitMutex_);
    if (uiaReady_ && uiaCandidates_.size() > 1) {
      const RECT leaf = uiaCandidates_.front().bounds;
      // A pane may cover an entire page. Refresh when crossing its children.
      if (Contains(leaf, point) && std::abs(uiaResultPoint_.x - point.x) < 12 &&
          std::abs(uiaResultPoint_.y - point.y) < 12) return;
    }
  }
  requestedUiaPoint_ = point;
  ++uiaRequestGeneration_;
  SetTimer(hwnd_, kUiaDebounceTimer, kUiaDebounceDelayMs, nullptr);
}

void CaptureOverlay::BeginUiaQuery() {
  KillTimer(hwnd_, kUiaDebounceTimer);
  if (!requestedUiaPoint_ || mode_ != SelectionMode::Unit || editing_ ||
      unitDetectionSuppressed_) return;
  if (uiaQueryRunning_.load(std::memory_order_acquire)) {
    if (uiaThread_.joinable()) uiaThread_.request_stop();
    uiaRestartPending_ = true;
    return;
  }
  if (!windowReady_.load(std::memory_order_acquire)) return;
  if (uiaThread_.joinable()) uiaThread_.join();

  const POINT localPoint = *requestedUiaPoint_;
  const POINT screenPoint{localPoint.x + snapshot_.virtualBounds.left,
                          localPoint.y + snapshot_.virtualBounds.top};
  HWND rootWindow = nullptr;
  {
    std::scoped_lock lock(unitMutex_);
    for (const WindowCandidate& window : windowCandidates_) {
      if (Contains(window.bounds, screenPoint)) {
        rootWindow = window.hwnd;
        break;
      }
    }
    if (!rootWindow) {
      uiaCandidates_.clear();
      uiaResultPoint_ = localPoint;
      uiaReady_ = true;
    }
  }
  if (!rootWindow) {
    UpdateHover(currentPoint_);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }

  const HWND detectionWindow = hwnd_;
  const RECT virtualBounds = snapshot_.virtualBounds;
  const uint64_t generation = uiaRequestGeneration_;
  uiaQueryFinished_.store(false, std::memory_order_release);
  uiaQueryRunning_.store(true, std::memory_order_release);
  SetTimer(hwnd_, kUiaTimeoutTimer, kUiaQueryTimeoutMs, nullptr);
  uiaThread_ = std::jthread(
      [this, detectionWindow, rootWindow, screenPoint, localPoint, virtualBounds,
       generation](std::stop_token token) {
        UiaDetector detector;
        auto candidates = detector.Detect(rootWindow, screenPoint, virtualBounds, token);
        if (!token.stop_requested()) {
          std::scoped_lock lock(unitMutex_);
          pendingUiaCandidates_ = std::move(candidates);
          pendingUiaPoint_ = localPoint;
          pendingUiaGeneration_ = generation;
        }
        uiaQueryFinished_.store(true, std::memory_order_release);
        if (detectionWindow) PostMessageW(detectionWindow, kUiaQueryFinishedMessage, 0, 0);
      });
}

void CaptureOverlay::FinishUiaQueryMessage() {
  KillTimer(hwnd_, kUiaTimeoutTimer);
  if (uiaThread_.joinable() && uiaQueryFinished_.load(std::memory_order_acquire))
    uiaThread_.join();
  uiaQueryRunning_.store(false, std::memory_order_release);
  {
    std::scoped_lock lock(unitMutex_);
    if (pendingUiaGeneration_ == uiaRequestGeneration_ && requestedUiaPoint_ &&
        pendingUiaPoint_.x == requestedUiaPoint_->x &&
        pendingUiaPoint_.y == requestedUiaPoint_->y) {
      uiaCandidates_ = std::move(pendingUiaCandidates_);
      uiaResultPoint_ = pendingUiaPoint_;
      uiaReady_ = true;
    }
    pendingUiaCandidates_.clear();
  }
  const bool restart = std::exchange(uiaRestartPending_, false);
  if (restart && mode_ == SelectionMode::Unit && !editing_ && !unitDetectionSuppressed_)
    BeginUiaQuery();
  UpdateHover(currentPoint_);
  if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::SetHoverTarget(RECT target, bool immediate) {
  const auto same = [](const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top &&
           a.right == b.right && a.bottom == b.bottom;
  };
  if (same(target, hoverTargetRect_) && !immediate) return;
  hoverTargetRect_ = target;
  if (!HasArea(target)) {
    hoverRect_ = {};
    hoverAnimating_ = false;
    KillTimer(hwnd_, kHoverAnimationTimer);
    return;
  }
  if (immediate || !hwnd_) {
    hoverRect_ = target;
    hoverAnimating_ = false;
    KillTimer(hwnd_, kHoverAnimationTimer);
    return;
  }
  hoverAnimationFromRect_ = hoverRect_;
  if (!HasArea(hoverAnimationFromRect_)) {
    hoverAnimationFromRect_ = target;
    const LONG insetX = std::min(12L, std::max(1L, (target.right - target.left) / 10));
    const LONG insetY = std::min(12L, std::max(1L, (target.bottom - target.top) / 10));
    InflateRect(&hoverAnimationFromRect_, -insetX, -insetY);
    if (!HasArea(hoverAnimationFromRect_)) hoverAnimationFromRect_ = target;
  }
  hoverRect_ = hoverAnimationFromRect_;
  hoverAnimationStart_ = std::chrono::steady_clock::now();
  hoverAnimating_ = true;
  SetTimer(hwnd_, kHoverAnimationTimer, 16, nullptr);
}

void CaptureOverlay::AdvanceHoverAnimation() {
  if (!hoverAnimating_) {
    KillTimer(hwnd_, kHoverAnimationTimer);
    return;
  }
  const float elapsed = std::chrono::duration<float>(
      std::chrono::steady_clock::now() - hoverAnimationStart_).count();
  const float t = std::clamp(elapsed / kHoverAnimationSeconds, 0.0f, 1.0f);
  const float eased = 1.0f - std::pow(1.0f - t, 3.0f);
  const auto interpolate = [&](LONG from, LONG to) {
    return static_cast<LONG>(std::lround(from + (to - from) * eased));
  };
  hoverRect_ = {interpolate(hoverAnimationFromRect_.left, hoverTargetRect_.left),
                interpolate(hoverAnimationFromRect_.top, hoverTargetRect_.top),
                interpolate(hoverAnimationFromRect_.right, hoverTargetRect_.right),
                interpolate(hoverAnimationFromRect_.bottom, hoverTargetRect_.bottom)};
  if (t >= 1.0f) {
    hoverRect_ = hoverTargetRect_;
    hoverAnimating_ = false;
    KillTimer(hwnd_, kHoverAnimationTimer);
  }
  if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

// Unit mode reveals every selectable level under the cursor as a translucent
// box with a small level badge, so the hierarchy can be read at a glance and
// picked directly by clicking its outline.  The active level keeps the strong
// dim hole and blue border drawn by Paint().
void CaptureOverlay::DrawUnitLevelBoxes() {
  if (mode_ != SelectionMode::Unit || editing_ || selecting_ || hoverUnitRects_.empty()) return;
  ComPtr<ID2D1SolidColorBrush> fill, stroke, badge;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.25f, .70f, 1.0f, .08f), &fill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.45f, .82f, 1.0f, .36f), &stroke);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.02f, .06f, .11f, .60f), &badge);
  if (!fill || !stroke || !badge) return;
  const auto same = [](const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
  };
  for (size_t index = 0; index < hoverUnitRects_.size(); ++index) {
    const RECT& level = hoverUnitRects_[index];
    if (same(level, hoverTargetRect_)) continue;  // active level keeps the strong outline
    renderTarget_->FillRectangle(ToD2D(level), fill.Get());
    renderTarget_->DrawRectangle(ToD2D(level), stroke.Get(), 1.2f);
    // Level badge: the wheel index, so a level can be chosen deliberately.
    const LONG width = level.right - level.left;
    const LONG height = level.bottom - level.top;
    if (width < 40 || height < 24) continue;
    const std::wstring label = std::to_wstring(index + 1);
    const D2D1_RECT_F tag{static_cast<float>(level.left + 4), static_cast<float>(level.top + 4),
                          static_cast<float>(level.left + 20), static_cast<float>(level.top + 20)};
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(tag, 5, 5), badge.Get());
    DrawText(label, tag, 10.5f, D2D1::ColorF(1, 1, 1, .85f));
  }
}

// Returns the innermost level whose outline passes within the pick band of
// point, so clicking a visible level box directly selects that level.
std::optional<size_t> CaptureOverlay::HitUnitLevelBorder(POINT point) const {
  constexpr int kBand = 4;  // pixels on each side of the outline
  std::optional<size_t> found;
  for (size_t index = 0; index < hoverUnitRects_.size(); ++index) {
    const RECT& level = hoverUnitRects_[index];
    RECT outer = level, inner = level;
    InflateRect(&outer, kBand, kBand);
    InflateRect(&inner, -kBand, -kBand);
    if (!Contains(outer, point) || Contains(inner, point)) continue;
    const auto area = [](const RECT& rect) {
      return static_cast<int64_t>(rect.right - rect.left) * (rect.bottom - rect.top);
    };
    if (!found || area(level) < area(hoverUnitRects_[*found])) found = index;
  }
  return found;
}

void CaptureOverlay::UpdateHover(POINT point) {
  if (editing_ || selecting_) return;
  RECT target{};
  if (mode_ == SelectionMode::Window) {
    std::scoped_lock lock(unitMutex_);
    for (const auto& window : windowCandidates_) {
      RECT local = ToLocal(window.bounds, snapshot_.virtualBounds);
      if (Contains(local, point)) { target = local; break; }
    }
  } else if (mode_ == SelectionMode::Unit) {
    ScheduleUiaQuery(point);
    UnitDetector detector;
    {
      std::scoped_lock lock(unitMutex_);
      const auto appendAtPoint = [&](std::vector<RECT>& chain,
                                     const std::vector<UnitCandidate>& source,
                                     std::span<const size_t> indices) {
        for (size_t index : indices) {
          const RECT bounds = source[index].bounds;
          const bool duplicate = std::any_of(
              chain.begin(), chain.end(), [&](const RECT& existing) {
                return std::abs(existing.left - bounds.left) <= 3 &&
                       std::abs(existing.top - bounds.top) <= 3 &&
                       std::abs(existing.right - bounds.right) <= 3 &&
                       std::abs(existing.bottom - bounds.bottom) <= 3;
              });
          if (!duplicate) chain.push_back(bounds);
        }
      };
      // Prefer the UIA bounds for matching edges, and keep the pixel
      // detector's desktop fallback from eclipsing the foreground window.
      std::vector<RECT> chain;
      if (uiaReady_)
        appendAtPoint(chain, uiaCandidates_, detector.CandidatesAt(uiaCandidates_, point));
      const RECT desktop{0, 0, snapshot_.width, snapshot_.height};
      RECT windowBounds{};
      for (const auto& window : windowCandidates_) {
        const RECT local = ToLocal(window.bounds, snapshot_.virtualBounds);
        if (Contains(local, point)) { IntersectRect(&windowBounds, &local, &desktop); break; }
      }
      if (unitReady_.load(std::memory_order_acquire)) {
        auto indices = detector.CandidatesAt(unitCandidates_, point);
        std::erase_if(indices, [&](size_t index) {
          const RECT r = unitCandidates_[index].bounds;
          if (EqualRect(&r, &desktop)) return true;
          return HasArea(windowBounds) && (r.left < windowBounds.left - 4 || r.top < windowBounds.top - 4 ||
              r.right > windowBounds.right + 4 || r.bottom > windowBounds.bottom + 4);
        });
        appendAtPoint(chain, unitCandidates_, indices);
      }
      if (HasArea(windowBounds)) {
        const auto close = [&](RECT r) {
          return std::abs(r.left - windowBounds.left) <= 3 && std::abs(r.right - windowBounds.right) <= 3 &&
                 std::abs(r.top - windowBounds.top) <= 3 && std::abs(r.bottom - windowBounds.bottom) <= 3;
        };
        if (std::none_of(chain.begin(), chain.end(), close)) chain.push_back(windowBounds);
      } else if (unitReady_ && chain.empty()) chain.push_back(desktop);
      const auto area = [](const RECT& rect) {
        return static_cast<int64_t>(rect.right - rect.left) * (rect.bottom - rect.top);
      };
      std::stable_sort(chain.begin(), chain.end(),
                [&](const RECT& a, const RECT& b) { return area(a) < area(b); });
      // A wheel step must expand the selection, never jump to a sibling.
      size_t kept = 0;
      for (const RECT r : chain) {
        if (kept) {
          const RECT inner = chain[kept - 1];
          if (r.left > inner.left + 3 || r.top > inner.top + 3 ||
              r.right < inner.right - 3 || r.bottom < inner.bottom - 3) continue;
        }
        chain[kept++] = r;
      }
      chain.resize(kept);
      // Anchor the wheel-selected level to the same box: when a small pointer
      // move grows or shrinks the chain, re-find the previous rect instead of
      // keeping the previous slot index (which may now be a different level).
      if (unitLevelPinned_ && hoverUnitIndex_ < hoverUnitRects_.size()) {
        const RECT anchor = hoverUnitRects_[hoverUnitIndex_];
        const auto found = std::find_if(chain.begin(), chain.end(), [&](const RECT& candidate) {
          return std::abs(candidate.left - anchor.left) <= 3 &&
                 std::abs(candidate.top - anchor.top) <= 3 &&
                 std::abs(candidate.right - anchor.right) <= 3 &&
                 std::abs(candidate.bottom - anchor.bottom) <= 3;
        });
        unitLevelPinned_ = found != chain.end();
        hoverUnitIndex_ = found == chain.end()
                              ? size_t{0}
                              : static_cast<size_t>(found - chain.begin());
      } else {
        hoverUnitIndex_ = 0;
      }
      hoverUnitRects_ = std::move(chain);
      if (!hoverUnitRects_.empty()) target = hoverUnitRects_[hoverUnitIndex_];
    }
  }
  SetHoverTarget(target);
}

void CaptureOverlay::CycleMode() {
  mode_ = mode_ == SelectionMode::Normal ? SelectionMode::Window
         : mode_ == SelectionMode::Window ? SelectionMode::Unit : SelectionMode::Normal;
  if (mode_ != SelectionMode::Unit) StopUiaQuery();
  hoverRect_ = {}; hoverTargetRect_ = {}; hoverAnimating_ = false;
  KillTimer(hwnd_, kHoverAnimationTimer);
  hoverUnitRects_.clear(); unitLevelPinned_ = false; hoverUnitIndex_ = 0;
  UpdateHover(currentPoint_); InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::BeginSelection(POINT point) {
  if (mode_ == SelectionMode::Unit && !hoverUnitRects_.empty()) {
    // Direct level picking: clicking a visible outline commits exactly that
    // level, without wheeling to it first.
    if (const std::optional<size_t> border = HitUnitLevelBorder(point)) {
      hoverUnitIndex_ = *border;
      SetHoverTarget(hoverUnitRects_[*border], true);
    }
  }
  if ((mode_ == SelectionMode::Window || mode_ == SelectionMode::Unit) &&
      HasArea(hoverTargetRect_)) {
    selection_ = hoverTargetRect_;
    SetHoverTarget(hoverTargetRect_, true);
    editing_ = true;
    SuppressUnitDetection();
    BeginSnapshotDockAnimation();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  dragStart_ = point; currentPoint_ = point; selection_ = NormalizeRect(point, point);
  selecting_ = true; SetCapture(hwnd_);
}

void CaptureOverlay::ContinueSelection(POINT point) {
  selection_ = NormalizeRect(dragStart_, point);
  selection_.left = std::clamp(selection_.left, 0L, static_cast<LONG>(snapshot_.width));
  selection_.right = std::clamp(selection_.right, 0L, static_cast<LONG>(snapshot_.width));
  selection_.top = std::clamp(selection_.top, 0L, static_cast<LONG>(snapshot_.height));
  selection_.bottom = std::clamp(selection_.bottom, 0L, static_cast<LONG>(snapshot_.height));
}

void CaptureOverlay::EndSelection(POINT point) {
  ContinueSelection(point); selecting_ = false; ReleaseCapture();
  if (HasArea(selection_)) {
    editing_ = true;
    SuppressUnitDetection();
    BeginSnapshotDockAnimation();
  }
  else selection_ = {};
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::BeginEditGesture(POINT point) {
  if (settingPreview_) EndSettingPreview();
  const PointF local = longPreview_ ? LongPreviewToImage(point) : ToSelectionPoint(point);
  const bool inside = longPreview_
      ? Contains(RectF{0, 0, static_cast<float>(longCaptureResult_->width),
                             static_cast<float>(longCaptureResult_->height)}, local)
      : Contains(selection_, point);
  const auto adjustment = longPreview_ ? HitLongCommandAdjustment(local) : HitTestCommandAdjustment(point);
  std::optional<size_t> hit;
  if (inside && (tool_ == Tool::Select || tool_ == Tool::Text))
    hit = longPreview_ ? HitLongCommand(local, tool_) : HitTestCommand(point, tool_);
  // Drawing tools may only grab an already selected object. Select is the
  // explicit direct-manipulation mode, including moving the capture area.
  commandAdjustment_ = adjustment;
  if (tool_ == Tool::Select && adjustment == SelectionAdjustment::None && hit) {
    selectedCommand_ = hit;
    commandAdjustment_ = HitCommandAdjustment(local, longPreview_ ? LongPreviewScale() : 1.0f);
    if (commandAdjustment_ == SelectionAdjustment::None) commandAdjustment_ = SelectionAdjustment::Move;
  }
  if (commandAdjustment_ != SelectionAdjustment::None) {
    const auto* command = document_.At(*selectedCommand_);
    commandBeforeAdjust_ = *command;
    selectedCommandBeforeBounds_ = CommandBounds(*command);
  } else {
    if (!longPreview_) {
      selectionAdjustment_ = tool_ == Tool::Select ? HitTestSelectionAdjustment(point)
                                                   : HitTestSelectionHandle(point);
    }
    if (selectionAdjustment_ != SelectionAdjustment::None) {
      selectionBeforeAdjust_ = selection_;
    } else if (!inside || tool_ == Tool::Frame || tool_ == Tool::Select) {
      selectedCommand_.reset();
      InvalidateRect(hwnd_, nullptr, FALSE);
      return;
    } else if (tool_ == Tool::Text) {
      selectedCommand_ = hit;
      if (!hit && !textPlacementReleasePending_) BeginTextInput(point);
      textPlacementReleasePending_ = false;
      InvalidateRect(hwnd_, nullptr, FALSE);
      return;
    }
  }
  if (longPreview_) {
    longPreviewDrag_ = LongPreviewDrag::Annotate;
    longPreviewDragStart_ = local;
  }
  drawing_ = true;
  dragStarted_ = false;
  dragStart_ = currentPoint_ = point;
  SetCapture(hwnd_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

PointF CaptureOverlay::SnapPenToCanvas(PointF cursor, PointF movement, std::optional<PointF> previous) const {
  if (longPreview_ && longCaptureResult_) {
    const auto& image = *longCaptureResult_;
    return SnapPenPoint(image.bgra, image.width, image.height, image.stride, cursor, movement, previous);
  }
  if (selection_.left < 0 || selection_.top < 0 || selection_.right > snapshot_.width ||
      selection_.bottom > snapshot_.height || !HasArea(selection_)) return cursor;
  const size_t offset = static_cast<size_t>(selection_.top) * snapshot_.bgraStride + selection_.left * 4;
  return SnapPenPoint(std::span<const uint8_t>(snapshot_.bgra).subspan(offset),
                      selection_.right - selection_.left, selection_.bottom - selection_.top,
                      snapshot_.bgraStride, cursor, movement, previous);
}

void CaptureOverlay::StartDrawing(PointF local) {
  if (tool_ == Tool::Pen) {
    penLastSampleTime_ = std::chrono::steady_clock::now();
    penWidthScale_ = 1.0f;
    penInput_ = local;
    penSnapping_ = false;
    previewCommand_ = PenCommand{{local}, config_.pen, {penWidthScale_}, config_.penStabilization};
  }
  else if (tool_ == Tool::MosaicBrush) previewCommand_ = MosaicCommand{true, {local}, {}, config_.mosaicStyle,
      config_.mosaicBrushSize, config_.mosaicPixelSize, config_.mosaicBlurRadius, 0.0f};
  else if (tool_ == Tool::MosaicRectangle) previewCommand_ = MosaicCommand{false, {}, {local.x, local.y, local.x, local.y},
      config_.mosaicStyle, config_.mosaicBrushSize, config_.mosaicPixelSize, config_.mosaicBlurRadius,
      config_.mosaicFeather >= 0.0f
          ? config_.mosaicFeather
          : RectMosaicFeather(config_.mosaicStyle, config_.mosaicPixelSize, config_.mosaicBlurRadius)};
  else {
    ShapeKind kind = tool_ == Tool::Rectangle ? ShapeKind::Rectangle : tool_ == Tool::Ellipse ? ShapeKind::Ellipse
                     : tool_ == Tool::Line ? ShapeKind::Line : ShapeKind::Arrow;
    ShapeSetting style = kind == ShapeKind::Rectangle ? config_.rectangle : kind == ShapeKind::Ellipse ? config_.ellipse
                         : ShapeSetting{kind == ShapeKind::Line ? config_.line : config_.arrow, {}, 0};
    ShapeCommand shape{kind, local, local, style};
    if (kind == ShapeKind::Arrow) InitializeArrow(shape, config_.arrowOptions);
    if (kind == ShapeKind::Line) shape.lineDensity = config_.lineDensity;
    previewCommand_ = shape;
  }
}

void CaptureOverlay::ContinueEditGesture(POINT point) {
  currentPoint_ = point;
  const PointF start = longPreview_ ? longPreviewDragStart_ : ToSelectionPoint(dragStart_);
  if (!dragStarted_) {
    // Delay even the preview so a click can never flash a dot or change history.
    if (std::abs(point.x - dragStart_.x) < std::max(3, GetSystemMetrics(SM_CXDRAG)) &&
        std::abs(point.y - dragStart_.y) < std::max(3, GetSystemMetrics(SM_CYDRAG))) return;
    dragStarted_ = true;
    if (commandAdjustment_ == SelectionAdjustment::None) {
      selectedCommand_.reset();
      if (selectionAdjustment_ == SelectionAdjustment::None) StartDrawing(start);
    }
  }
  if (commandAdjustment_ != SelectionAdjustment::None) {
    ContinueCommandAdjustment(point);
    return;
  }
  if (selectionAdjustment_ != SelectionAdjustment::None) {
    ContinueSelectionAdjustment(point);
    return;
  }
  if (!previewCommand_) return;
  PointF local = longPreview_ ? LongPreviewToImage(point) : ToSelectionPoint(point);
  const RectF canvas{0, 0,
      static_cast<float>(longPreview_ ? longCaptureResult_->width : selection_.right - selection_.left),
      static_cast<float>(longPreview_ ? longCaptureResult_->height : selection_.bottom - selection_.top)};
  local.x = std::clamp(local.x, 0.0f, canvas.right);
  local.y = std::clamp(local.y, 0.0f, canvas.bottom);
  if (auto* pen = std::get_if<PenCommand>(&*previewCommand_)) {
    const PointF delta{local.x - penInput_.x, local.y - penInput_.y};
    const float distance = std::hypot(delta.x, delta.y);
    if (distance < 1.25f) return;
    const bool snap = DrawingModifierDown();
    const auto now = std::chrono::steady_clock::now();
    const float elapsed = std::clamp(std::chrono::duration<float>(now - penLastSampleTime_).count(),
                                     0.004f, 0.12f);
    const float targetScale = PenWidthScaleForSpeed(distance / elapsed);
    const float scale = std::lerp(penWidthScale_, targetScale, std::clamp(elapsed * 18.f, .16f, .55f));
    if (snap && pen->points.size() == 1 && !penSnapping_)
      pen->points.front() = SnapPenToCanvas(penInput_, delta, {});
    // Sample between coalesced mouse events so fast drags follow a bend.
    // Pressure follows actual hand speed, independent of the snap distance.
    const int steps = snap ? std::clamp(static_cast<int>(std::ceil(distance / 3.f)), 1, 96) : 1;
    for (int i = 1; i <= steps; ++i) {
      const float t = static_cast<float>(i) / steps;
      PointF p{std::lerp(penInput_.x, local.x, t), std::lerp(penInput_.y, local.y, t)};
      const auto last = pen->points.back();
      if (snap) p = SnapPenToCanvas(p, delta, penSnapping_ || i > 1 ? std::optional{last} : std::nullopt);
      if (std::hypot(p.x - last.x, p.y - last.y) < 1.f) continue;
      pen->points.push_back(p);
      pen->widthScales.push_back(std::lerp(penWidthScale_, scale, t));
    }
    penInput_ = local;
    penSnapping_ = snap;
    penWidthScale_ = scale;
    penLastSampleTime_ = now;
  } else if (auto* shape = std::get_if<ShapeCommand>(&*previewCommand_)) {
    shape->end = ConstrainShapeEnd(shape->kind, shape->start, local, canvas, DrawingModifierDown());
  } else if (auto* mosaic = std::get_if<MosaicCommand>(&*previewCommand_)) {
    if (mosaic->brush) {
      const PointF last = mosaic->points.back();
      if (last.x != local.x || last.y != local.y) mosaic->points.push_back(local);
    } else mosaic->bounds = NormalizeRect(start, local);
  }
}

static bool HasDrawingExtent(const EditCommand& command) {
  if (const auto* shape = std::get_if<ShapeCommand>(&command)) {
    const float dx = std::abs(shape->start.x - shape->end.x);
    const float dy = std::abs(shape->start.y - shape->end.y);
    return EndpointShape(&command) ? std::hypot(dx, dy) >= 2 : dx >= 2 && dy >= 2;
  }
  if (const auto* pen = std::get_if<PenCommand>(&command)) return pen->points.size() > 1;
  if (const auto* mosaic = std::get_if<MosaicCommand>(&command)) {
    if (mosaic->brush) return mosaic->points.size() > 1;
    return mosaic->bounds.right - mosaic->bounds.left >= 2 &&
           mosaic->bounds.bottom - mosaic->bounds.top >= 2;
  }
  return false;
}

void CaptureOverlay::EndEditGesture(POINT point) {
  ContinueEditGesture(point);
  if (!dragStarted_) {
    // Clicks pick actual ink, not the empty interior of a hollow bounding box.
    const auto hit = longPreview_ ? HitLongCommand(longPreviewDragStart_, tool_)
                                  : HitTestCommand(dragStart_, tool_);
    if (hit || commandAdjustment_ == SelectionAdjustment::None ||
        commandAdjustment_ == SelectionAdjustment::Move) selectedCommand_ = hit;
  } else if (previewCommand_ && HasDrawingExtent(*previewCommand_)) {
    auto* mosaic = std::get_if<MosaicCommand>(&*previewCommand_);
    if (longPreview_ && mosaic) CommitLongMosaic(*mosaic);
    else document_.Add(std::move(*previewCommand_));
  } else if (longPreview_ && commandBeforeAdjust_ &&
             std::holds_alternative<MosaicCommand>(*commandBeforeAdjust_)) {
    RebuildLongMosaicPixels();
  }
  drawing_ = false;
  longPreviewDrag_ = LongPreviewDrag::None;
  commandAdjustment_ = selectionAdjustment_ = SelectionAdjustment::None;
  commandBeforeAdjust_.reset();
  previewCommand_.reset();
  if (GetCapture() == hwnd_) ReleaseCapture();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::CancelEditGesture() {
  if (commandBeforeAdjust_ && selectedCommand_) document_.Replace(*selectedCommand_, *commandBeforeAdjust_);
  if (selectionAdjustment_ != SelectionAdjustment::None) SetAdjustedSelection(selectionBeforeAdjust_);
  drawing_ = false;
  longPreviewDrag_ = LongPreviewDrag::None;
  previewCommand_.reset();
  commandAdjustment_ = selectionAdjustment_ = SelectionAdjustment::None;
  commandBeforeAdjust_.reset();
  if (GetCapture() == hwnd_) ReleaseCapture();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::RefreshShapeConstraint() {
  if (!drawing_) return;
  const bool shapePreview = previewCommand_ && std::holds_alternative<ShapeCommand>(*previewCommand_);
  if (!shapePreview && commandAdjustment_ != SelectionAdjustment::StartPoint &&
      commandAdjustment_ != SelectionAdjustment::EndPoint) return;
  if (longPreview_) LongPreviewGestureMove(currentPoint_);
  else ContinueEditGesture(currentPoint_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::SelectTool(Tool tool) {
  if (textEdit_) CommitTextInput();
  EndSettingPreview();
  textPlacementReleasePending_ = false;
  tooltipVisible_ = false;
  tool_ = tool;
  wheelSlider_.reset();
  if (tool_ != Tool::Select) selectedCommand_.reset();
  commandAdjustment_ = SelectionAdjustment::None;
  commandBeforeAdjust_.reset();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::HandleEscape() {
  if (bandDrag_ != BandDrag::None || subtitleStartPressed_ || pressedSubtitleRow_) {
    pressedSubtitleRow_.reset();
    if (bandDrag_ != BandDrag::None) {
      bandTop_ = bandBeforeTop_;
      bandBottom_ = bandBeforeBottom_;
      bandDrag_ = BandDrag::None;
    }
    subtitleStartPressed_.reset();
    if (GetCapture() == hwnd_) ReleaseCapture();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (drawing_) { CancelEditGesture(); return; }
  if (longPreview_ && (longThumbDragging_ || longPreviewDrag_ != LongPreviewDrag::None)) {
    if (longPreviewStage_ == LongPreviewStage::Crop) longCrop_ = longCropBefore_;
    longThumbDragging_ = longCropOnThumb_ = false;
    longPreviewDrag_ = LongPreviewDrag::None;
    if (GetCapture() == hwnd_) ReleaseCapture();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (toolbarDragging_ || propertySliderDragging_) {
    if (toolbarDragging_) {
      toolbarPosition_ = toolbarPositionStart_;
      if (subtitles_) ShowCaptureControls();
    }
    toolbarDragging_ = false;
    if (propertySliderDragging_ && longPreview_ && ActiveMosaic()) RebuildLongMosaicPixels();
    FinishSlider();
    EndSettingPreview();
    if (GetCapture() == hwnd_) ReleaseCapture();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (scrollCapturing_) {
    CancelScrollCapture();
    return;
  }
  if (longCaptureMode_) {
    ExitLongCaptureMode();
    return;
  }
  if (textEdit_) {
    CancelTextInput();
    return;
  }
  if (longPreview_) {
    // Preview float window: ESC mirrors the highlighted action of the stage —
    // Crop/Annotate step back to the view, view exits to the direction bar.
    if (longPreviewStage_ == LongPreviewStage::Crop ||
        longPreviewStage_ == LongPreviewStage::Annotate) {
      previewCommand_.reset();
      longPreviewDrag_ = LongPreviewDrag::None;
      BeginLongPreviewStage(LongPreviewStage::View);
    } else {
      ExitLongPreviewToBar();
    }
    return;
  }
  if (selecting_) {
    selecting_ = false;
    selection_ = {};
    if (GetCapture() == hwnd_) ReleaseCapture();
    UpdateHover(currentPoint_);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (settingPreview_) {
    EndSettingPreview();
    return;
  }
  if (snapshotsExpanded_ || snapshotsAnimationProgress_ > 0.01f) {
    RestoreHoverSnapshot(true);
    snapshotsAnimationFromProgress_ = std::clamp(snapshotsAnimationProgress_, 0.0f, 1.0f);
    snapshotsExpanded_ = false;
    snapshotsAnimating_ = true;
    snapshotsAnimationStart_ = std::chrono::steady_clock::now();
    SetTimer(hwnd_, kSnapshotAnimationTimer, 16, nullptr);
    return;
  }
  if (selectedCommand_) {
    selectedCommand_.reset();
    commandAdjustment_ = SelectionAdjustment::None;
    commandBeforeAdjust_.reset();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (editing_) {
    ReturnToSelection();
    return;
  }
  Cancel();
}

void CaptureOverlay::ReturnToSelection() {
  EndSettingPreview();
  CancelTextInput();
  if (GetCapture() == hwnd_) ReleaseCapture();
  drawing_ = false;
  selecting_ = false;
  toolbarDragging_ = false;
  FinishSlider();
  previewCommand_.reset();
  selectedCommand_.reset();
  textEditingCommand_.reset();
  commandAdjustment_ = SelectionAdjustment::None;
  commandBeforeAdjust_.reset();
  selectionAdjustment_ = SelectionAdjustment::None;
  document_.Clear();
  mosaicPreviewBitmap_.Reset();
  mosaicPreviewPixels_.clear();
  mosaicPreviewSignature_ = 0;
  editing_ = false;
  toolbarPositionSet_ = false;
  selection_ = {};

  KillTimer(hwnd_, kSnapshotDockTimer);
  snapshotDockAnimating_ = false;
  snapshotDocked_ = false;
  snapshotDockProgress_ = 0.0f;
  unitDetectionSuppressed_ = false;
  SetHoverTarget({}, true);
  BeginUnitDetection();
  UpdateHover(currentPoint_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::Complete(CaptureCompletion completion) {
  if (unitDetectionRunning_.load(std::memory_order_acquire)) {
    // A committed thumbnail click must win over any in-flight hover request.
    // Defer completion until the detector posts its finished message so the
    // full-resolution frame can be swapped without joining on the UI path.
    if (pendingSnapshotSwitch_ && !pendingSnapshotSwitch_->collapse) {
      pendingSnapshotSwitch_ = PendingSnapshotSwitch{activeSnapshot_, false, false};
    }
    pendingCompletion_ = completion;
    return;
  }
  // A thumbnail hover is only a preview.  Restore the last committed frame
  // before producing the export result so keyboard shortcuts cannot silently
  // change the document's source snapshot.
  RestoreHoverSnapshot(false);
  if (textEdit_) CommitTextInput();
  OverlayResult result;
  result.completion = completion;
  if (longCaptureResult_) {
    // Long screenshot: the selection covers the whole stitched image and the
    // exporter renders against the stitched buffer instead of the frozen
    // desktop snapshot.  Mosaics are already baked into those pixels, so only
    // the vector commands travel with the document.
    EditorDocument exportDocument;
    int exportLeft = 0;
    int exportTop = 0;
    int exportWidth = longCaptureResult_->width;
    int exportHeight = longCaptureResult_->height;
    // Honor the soft crop on the way out: trim the stitched buffer to the
    // committed rectangle and translate annotations so they land in the
    // exported image.  A soft crop covering the whole image (the common case
    // when the user never crops) is a no-op.
    if (longCropAppliedValid_ && longCropApplied_.right > longCropApplied_.left &&
        longCropApplied_.bottom > longCropApplied_.top) {
      const int left = std::clamp(static_cast<int>(std::lround(longCropApplied_.left)),
                                  0, longCaptureResult_->width - 1);
      const int top = std::clamp(static_cast<int>(std::lround(longCropApplied_.top)),
                                 0, longCaptureResult_->height - 1);
      const int right = std::clamp(static_cast<int>(std::lround(longCropApplied_.right)),
                                   left + 1, longCaptureResult_->width);
      const int bottom = std::clamp(static_cast<int>(std::lround(longCropApplied_.bottom)),
                                    top + 1, longCaptureResult_->height);
      const bool isIdentity = (left == 0 && top == 0 &&
                               right == longCaptureResult_->width &&
                               bottom == longCaptureResult_->height);
      if (!isIdentity) {
        CroppedImage cropped = CropStitchedPixels(longCaptureResult_->bgra.data(),
                                                  longCaptureResult_->width,
                                                  longCaptureResult_->height,
                                                  longCaptureResult_->stride,
                                                  left, top, right, bottom);
        if (!cropped.bgra.empty()) {
          longCaptureResult_->width = cropped.width;
          longCaptureResult_->height = cropped.height;
          longCaptureResult_->stride = cropped.stride;
          longCaptureResult_->bgra = std::move(cropped.bgra);
          exportLeft = left;
          exportTop = top;
          exportWidth = longCaptureResult_->width;
          exportHeight = longCaptureResult_->height;
        }
      }
    }
    for (size_t index = 0; index < document_.Size(); ++index) {
      const EditCommand* command = document_.At(index);
      if (command && !std::holds_alternative<MosaicCommand>(*command)) exportDocument.Add(*command);
    }
    // Vector annotations are stored against the pre-crop image; shift them
    // into the exported buffer's coordinate space so they line up correctly.
    if (exportLeft != 0 || exportTop != 0) {
      exportDocument.Translate(-static_cast<float>(exportLeft),
                               -static_cast<float>(exportTop));
    }
    result.document = std::move(exportDocument);
    result.selection = {0, 0, static_cast<LONG>(exportWidth),
                        static_cast<LONG>(exportHeight)};
    result.longImage = std::move(longCaptureResult_);
  } else {
    result.document = std::move(document_);
    result.selection = selection_;
    OffsetRect(&result.selection, snapshot_.virtualBounds.left, snapshot_.virtualBounds.top);
  }
  ShowWindow(hwnd_, SW_HIDE);
  SetCursor(LoadCursorW(nullptr, IDC_ARROW));
  if (completion_) completion_(std::move(result));
}

void CaptureOverlay::Cancel() {
  if (scrollCapturing_) {
    KillTimer(hwnd_, kScrollTimer);
    scrollCapturing_ = false;
    EndSubtitleCapture();
    ResetScrollCaptureRegion();
  }
  SuppressUnitDetection();
  CancelTextInput();
  OverlayResult result; result.completion = CaptureCompletion::Cancel;
  ShowWindow(hwnd_, SW_HIDE);
  SetCursor(LoadCursorW(nullptr, IDC_ARROW));
  if (completion_) completion_(std::move(result));
}

void CaptureOverlay::DrawDocument() {
  std::wstring liveText;
  if (textEdit_) {
    const int length = GetWindowTextLengthW(textEdit_);
    if (length > 0) {
      std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1);
      GetWindowTextW(textEdit_, buffer.data(), length + 1);
      liveText.assign(buffer.data(), static_cast<size_t>(length));
    }
    if (textImeComposing_) {
      if (HIMC context = ImmGetContext(textEdit_)) {
        const LONG bytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        if (bytes > 0) {
          std::wstring composition(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
          ImmGetCompositionStringW(context, GCS_COMPSTR, composition.data(), bytes);
          if (liveText.size() < composition.size() ||
              liveText.compare(liveText.size() - composition.size(), composition.size(), composition) != 0) {
            liveText += composition;
          }
        }
        ImmReleaseContext(textEdit_, context);
      }
    }
  }
  // Faint hint shown at the text origin while the edit box is still empty.
  const auto placeholderCommand = [&] {
    TextSetting style = textInputStyle_;
    style.opacity *= 0.35f;
    style.outline = false;
    return TextCommand{textOrigin_, std::wstring(kTextPlaceholder), style};
  };
  // Read committed commands in place. Copying pen paths on every movement
  // delayed the first preview after changing a tool on a busy canvas.
  const auto commands = document_.Commands();
  std::optional<EditCommand> editingCommand;
  if (textEdit_) {
    if (liveText.empty()) editingCommand = placeholderCommand();
    else editingCommand = TextCommand{textOrigin_, std::move(liveText), textInputStyle_};
  }
  const size_t editIndex = textEditingCommand_.value_or(commands.size());
  const size_t committedCount = commands.size() + (editingCommand && editIndex == commands.size());
  renderTarget_->PushAxisAlignedClip(ToD2D(selection_), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  const bool mosaicLayerDrawn = DrawMosaicLayer(commands);
  const auto* live = previewCommand_ ? std::get_if<MosaicCommand>(&*previewCommand_) : nullptr;
  if (live) DrawLiveMosaic(*live);
  const size_t count = committedCount + (previewCommand_.has_value() && !live);
  for (size_t commandIndex = 0; commandIndex < count; ++commandIndex) {
    const bool editing = editingCommand && commandIndex == editIndex;
    const EditCommand& command = editing ? *editingCommand :
        commandIndex == committedCount ? *previewCommand_ : commands[commandIndex];
    if (!std::holds_alternative<MosaicCommand>(command)) {
      const auto* text = std::get_if<TextCommand>(&command);
      if (editing) DrawTextEditBackdrop(*text);
      annotationLayer_.Draw(renderTarget_.Get(), d2dFactory_.Get(), dwriteFactory_.Get(), command,
                            static_cast<float>(selection_.left), static_cast<float>(selection_.top));
      if (editing) DrawTextCaret(*text);
    } else if (const auto* mosaic = std::get_if<MosaicCommand>(&command)) {
      if (!mosaicLayerDrawn)
        DrawMosaicPreview(renderTarget_.Get(), d2dFactory_.Get(), *mosaic,
                          static_cast<float>(selection_.left), static_cast<float>(selection_.top), 0);
    }
  }
  renderTarget_->PopAxisAlignedClip();
  // The selected command's move handles would overlap the frosted text panel;
  // the crop border itself stays visible while editing.
  if (selectedCommand_ && !textEdit_) DrawCommandHandles();
  else DrawSelectionHandles();
}

void CaptureOverlay::DrawMosaicSample(PointF center) {
  const bool round = tool_ == Tool::MosaicBrush;
  const float imageWidth = float(longPreview_ ? longCaptureResult_->width : selection_.right - selection_.left);
  const float imageHeight = float(longPreview_ ? longCaptureResult_->height : selection_.bottom - selection_.top);
  const float size = std::min(64.f, ActiveMosaicStrength());
  const float width = std::min(88.f + size * 2.f, imageWidth);
  const float height = std::min(52.f + size, imageHeight);
  const float left = std::clamp(center.x - width * .5f, 0.f, imageWidth - width);
  const float top = std::clamp(center.y - height * .5f, 0.f, imageHeight - height);
  MosaicCommand sample{round, {center}, {left, top, left + width, top + height}, config_.mosaicStyle,
      config_.mosaicBrushSize, config_.mosaicPixelSize, config_.mosaicBlurRadius,
      config_.mosaicFeather >= 0 ? config_.mosaicFeather :
          RectMosaicFeather(config_.mosaicStyle, config_.mosaicPixelSize, config_.mosaicBlurRadius),
      0x1ab47d35u};
  DrawLiveMosaic(sample);
  ComPtr<ID2D1SolidColorBrush> outline;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.48f, .88f, 1.0f, .92f), &outline);
  const float dx = longPreview_ ? 0.f : float(selection_.left);
  const float dy = longPreview_ ? 0.f : float(selection_.top);
  if (round) {
    const float radius = sample.brushSize * .5f;
    renderTarget_->DrawEllipse({{dx + center.x, dy + center.y}, radius, radius}, outline.Get(), 1.5f);
  } else {
    renderTarget_->DrawRectangle({dx + left, dy + top, dx + left + width, dy + top + height},
                                 outline.Get(), 1.5f);
  }
}

void CaptureOverlay::DrawLiveMosaic(const MosaicCommand& mosaic) {
  const float dx = longPreview_ ? 0.f : static_cast<float>(selection_.left);
  const float dy = longPreview_ ? 0.f : static_cast<float>(selection_.top);
  if (!liveMosaicBitmap_) {
    const int width = longPreview_ ? longCaptureResult_->width : selection_.right - selection_.left;
    const int height = longPreview_ ? longCaptureResult_->height : selection_.bottom - selection_.top;
    const bool baked = mosaicPreviewBitmap_ && mosaicPreviewPixels_.size() == size_t(width) * height * 4;
    const int stride = longPreview_ ? longCaptureResult_->stride : baked ? width * 4 : snapshot_.bgraStride;
    const uint8_t* pixels = longPreview_ ? longCaptureResult_->bgra.data() :
        baked ? mosaicPreviewPixels_.data() :
        snapshot_.bgra.data() + size_t(selection_.top) * stride + selection_.left * 4;
    const auto patch = BuildMosaicPreview(pixels, width, height, stride, mosaic);
    if (patch.bgra.empty()) return;
    liveMosaicRect_ = {dx + patch.left, dy + patch.top,
                       dx + patch.left + patch.width, dy + patch.top + patch.height};
    const auto props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(patch.width, patch.height),
                                         patch.bgra.data(), patch.width * 4, props, &liveMosaicBitmap_))) {
      DrawMosaicPreview(renderTarget_.Get(), d2dFactory_.Get(), mosaic, dx, dy, 0);
      return;
    }
  }
  renderTarget_->DrawBitmap(liveMosaicBitmap_.Get(), liveMosaicRect_, 1.f,
      longPreview_ ? D2D1_BITMAP_INTERPOLATION_MODE_LINEAR : D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  if (!longPreview_) liveMosaicBitmap_.Reset();
}

bool CaptureOverlay::DrawMosaicLayer(std::span<const EditCommand> commands) {
  if (!HasArea(selection_)) return false;
  bool hasMosaic = false;
  for (const EditCommand& command : commands) {
    if (std::holds_alternative<MosaicCommand>(command)) {
      hasMosaic = true;
      break;
    }
  }
  if (!hasMosaic) {
    mosaicPreviewBitmap_.Reset();
    mosaicPreviewPixels_.clear();
    mosaicPreviewSignature_ = 0;
    return false;
  }

  const uint64_t signature = MosaicSignature(commands, selection_);

  const LONG left = std::clamp(selection_.left, 0L, static_cast<LONG>(snapshot_.width));
  const LONG top = std::clamp(selection_.top, 0L, static_cast<LONG>(snapshot_.height));
  const LONG right = std::clamp(selection_.right, left, static_cast<LONG>(snapshot_.width));
  const LONG bottom = std::clamp(selection_.bottom, top, static_cast<LONG>(snapshot_.height));
  const int width = right - left;
  const int height = bottom - top;
  if (width <= 0 || height <= 0) return false;

  const auto drawCached = [&] {
    renderTarget_->DrawBitmap(mosaicPreviewBitmap_.Get(),
                              D2D1::RectF(static_cast<float>(left), static_cast<float>(top),
                                          static_cast<float>(right), static_cast<float>(bottom)),
                              1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  };
  if (mosaicPreviewBitmap_ && mosaicPreviewSignature_ == signature) {
    drawCached();
    return true;
  }

  std::vector<uint8_t> pixels(static_cast<size_t>(width * height * 4));
  for (int y = 0; y < height; ++y) {
    memcpy(pixels.data() + static_cast<size_t>(y * width * 4),
           snapshot_.bgra.data() + static_cast<size_t>((top + y) * snapshot_.bgraStride + left * 4),
           static_cast<size_t>(width * 4));
  }
  ApplyMosaics(pixels, width, height, width * 4, commands);

  const auto bitmapProperties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)),
                                          pixels.data(), static_cast<UINT32>(width * 4),
                                          bitmapProperties, &mosaicPreviewBitmap_))) {
    mosaicPreviewBitmap_.Reset();
    mosaicPreviewPixels_.clear();
    mosaicPreviewSignature_ = 0;
    return false;
  }
  mosaicPreviewPixels_ = std::move(pixels);
  mosaicPreviewSignature_ = signature;
  drawCached();
  return true;
}

void CaptureOverlay::DrawTextCommand(const TextCommand& command) {
  annotationLayer_.Draw(renderTarget_.Get(), d2dFactory_.Get(), dwriteFactory_.Get(), command,
                     longPreview_ ? 0.f : static_cast<float>(selection_.left),
                     longPreview_ ? 0.f : static_cast<float>(selection_.top));
}

void CaptureOverlay::EnsureTextEditBackdrop(const RECT& panel) {
  if (!renderTarget_ || !snapshot_.IsValid()) return;
  if (textBackdropValid_ && EqualRect(&panel, &textBackdropRect_) && textBackdropBitmap_) return;
  textBackdropBitmap_.Reset();
  textBackdropValid_ = false;
  const int width = panel.right - panel.left;
  const int height = panel.bottom - panel.top;
  if (width <= 0 || height <= 0) return;
  const int cropLeft = std::clamp(static_cast<int>(panel.left), 0, snapshot_.width);
  const int cropTop = std::clamp(static_cast<int>(panel.top), 0, snapshot_.height);
  const int cropRight = std::clamp(static_cast<int>(panel.right), cropLeft, snapshot_.width);
  const int cropBottom = std::clamp(static_cast<int>(panel.bottom), cropTop, snapshot_.height);
  int mipWidth = std::max(1, cropRight - cropLeft);
  int mipHeight = std::max(1, cropBottom - cropTop);
  std::vector<uint8_t> mip(static_cast<size_t>(mipWidth) * mipHeight * 4);
  for (int y = 0; y < mipHeight; ++y) {
    std::memcpy(mip.data() + static_cast<size_t>(y) * mipWidth * 4,
                snapshot_.bgra.data() +
                    static_cast<size_t>((cropTop + y) * snapshot_.bgraStride + cropLeft * 4),
                static_cast<size_t>(mipWidth) * 4);
  }
  // Same short mip chain as the toolbar backdrop: box reductions plus a
  // separable [1,2,1] pass yield a soft frost cheaply enough to rebuild while
  // typing.  Three levels blur a small text panel without washing it out.
  for (int level = 0; level < 3 && (mipWidth > 1 || mipHeight > 1); ++level) {
    const int nextWidth = std::max(1, (mipWidth + 1) / 2);
    const int nextHeight = std::max(1, (mipHeight + 1) / 2);
    std::vector<uint8_t> next(static_cast<size_t>(nextWidth) * nextHeight * 4);
    for (int y = 0; y < nextHeight; ++y) {
      for (int x = 0; x < nextWidth; ++x) {
        uint32_t sums[4]{};
        int samples = 0;
        for (int sy = 0; sy < 2; ++sy) {
          const int sourceY = y * 2 + sy;
          if (sourceY >= mipHeight) continue;
          for (int sx = 0; sx < 2; ++sx) {
            const int sourceX = x * 2 + sx;
            if (sourceX >= mipWidth) continue;
            const uint8_t* pixel = mip.data() +
                (static_cast<size_t>(sourceY) * mipWidth + sourceX) * 4;
            for (int channel = 0; channel < 4; ++channel) sums[channel] += pixel[channel];
            ++samples;
          }
        }
        uint8_t* output = next.data() + (static_cast<size_t>(y) * nextWidth + x) * 4;
        for (int channel = 0; channel < 4; ++channel)
          output[channel] = static_cast<uint8_t>(sums[channel] / std::max(1, samples));
      }
    }
    mip.swap(next);
    mipWidth = nextWidth;
    mipHeight = nextHeight;
  }
  std::vector<uint8_t> horizontal(mip.size());
  for (int y = 0; y < mipHeight; ++y) {
    for (int x = 0; x < mipWidth; ++x) {
      uint8_t* output = horizontal.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const int left = std::max(0, x - 1);
      const int right = std::min(mipWidth - 1, x + 1);
      const uint8_t* a = mip.data() + (static_cast<size_t>(y) * mipWidth + left) * 4;
      const uint8_t* b = mip.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const uint8_t* c = mip.data() + (static_cast<size_t>(y) * mipWidth + right) * 4;
      for (int channel = 0; channel < 4; ++channel)
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      output[3] = 255;
    }
  }
  for (int y = 0; y < mipHeight; ++y) {
    for (int x = 0; x < mipWidth; ++x) {
      uint8_t* output = mip.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const int top = std::max(0, y - 1);
      const int bottom = std::min(mipHeight - 1, y + 1);
      const uint8_t* a = horizontal.data() + (static_cast<size_t>(top) * mipWidth + x) * 4;
      const uint8_t* b = horizontal.data() + (static_cast<size_t>(y) * mipWidth + x) * 4;
      const uint8_t* c = horizontal.data() + (static_cast<size_t>(bottom) * mipWidth + x) * 4;
      for (int channel = 0; channel < 4; ++channel)
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      output[3] = 255;
    }
  }
  std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
  for (int y = 0; y < height; ++y) {
    const float sourceY = (y + 0.5f) * mipHeight / static_cast<float>(height) - 0.5f;
    const int y0 = std::clamp(static_cast<int>(std::floor(sourceY)), 0, mipHeight - 1);
    const int y1 = std::clamp(y0 + 1, 0, mipHeight - 1);
    const float fy = std::clamp(sourceY - std::floor(sourceY), 0.0f, 1.0f);
    for (int x = 0; x < width; ++x) {
      const float sourceX = (x + 0.5f) * mipWidth / static_cast<float>(width) - 0.5f;
      const int x0 = std::clamp(static_cast<int>(std::floor(sourceX)), 0, mipWidth - 1);
      const int x1 = std::clamp(x0 + 1, 0, mipWidth - 1);
      const float fx = std::clamp(sourceX - std::floor(sourceX), 0.0f, 1.0f);
      uint8_t* output = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
      for (int channel = 0; channel < 3; ++channel) {
        const auto sample = [&](int sampleX, int sampleY) -> float {
          return static_cast<float>(mip[(static_cast<size_t>(sampleY) * mipWidth + sampleX) * 4 + channel]);
        };
        const float top = sample(x0, y0) * (1.0f - fx) + sample(x1, y0) * fx;
        const float bottom = sample(x0, y1) * (1.0f - fx) + sample(x1, y1) * fx;
        output[channel] = static_cast<uint8_t>(
            std::clamp(std::lround(top * (1.0f - fy) + bottom * fy), 0l, 255l));
      }
      output[3] = 255;
    }
  }
  const auto properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)),
                                        pixels.data(), static_cast<UINT32>(width * 4),
                                        properties, &textBackdropBitmap_))) {
    textBackdropBitmap_.Reset();
    return;
  }
  textBackdropRect_ = panel;
  textBackdropValid_ = true;
}

void CaptureOverlay::DrawTextEditBackdrop(const TextCommand& command) {
  if (!renderTarget_ || !d2dFactory_) return;
  const RectF bounds = CommandBounds(command);
  if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return;
  const float padX = std::clamp(command.style.size * 0.35f, 8.0f, 22.0f);
  const float padY = std::clamp(command.style.size * 0.22f, 5.0f, 14.0f);
  const float radius = std::clamp(command.style.size * 0.25f, 6.0f, 14.0f);
  if (longPreview_) {
    const D2D1_RECT_F panel{
        bounds.left - padX, bounds.top - padY,
        bounds.right + padX, bounds.bottom + padY};
    ComPtr<ID2D1SolidColorBrush> fill, border;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.04f, .07f, .11f, .10f), &fill);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, .08f), &border);
    const D2D1_ROUNDED_RECT rounded{
        panel, std::min(radius, (panel.right - panel.left) * 0.5f),
        std::min(radius, (panel.bottom - panel.top) * 0.5f)};
    renderTarget_->FillRoundedRectangle(rounded, fill.Get());
    renderTarget_->DrawRoundedRectangle(rounded, border.Get(), 1.0f);
    return;
  }
  RECT panel{
      static_cast<LONG>(std::floor(selection_.left + bounds.left - padX)),
      static_cast<LONG>(std::floor(selection_.top + bounds.top - padY)),
      static_cast<LONG>(std::ceil(selection_.left + bounds.right + padX)),
      static_cast<LONG>(std::ceil(selection_.top + bounds.bottom + padY))};
  // Never bleed past the captured region.
  panel.left = std::clamp(panel.left, selection_.left, selection_.right);
  panel.top = std::clamp(panel.top, selection_.top, selection_.bottom);
  panel.right = std::clamp(panel.right, panel.left, selection_.right);
  panel.bottom = std::clamp(panel.bottom, panel.top, selection_.bottom);
  EnsureTextEditBackdrop(panel);
  if (!textBackdropBitmap_) return;
  const D2D1_RECT_F panelRect = ToD2D(panel);
  const D2D1_ROUNDED_RECT rounded{
      panelRect, std::min(radius, (panelRect.right - panelRect.left) * 0.5f),
      std::min(radius, (panelRect.bottom - panelRect.top) * 0.5f)};
  ComPtr<ID2D1RoundedRectangleGeometry> geometry;
  if (FAILED(d2dFactory_->CreateRoundedRectangleGeometry(rounded, &geometry))) return;
  // The frosted panel is deliberately a whisper: 5% blurred cover over the
  // wallpaper plus an equally faint edge.
  constexpr float kTextBackdropOpacity = 0.05f;
  renderTarget_->PushLayer(D2D1::LayerParameters(panelRect, geometry.Get()), nullptr);
  renderTarget_->DrawBitmap(textBackdropBitmap_.Get(), panelRect, kTextBackdropOpacity,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  renderTarget_->PopLayer();
  ComPtr<ID2D1SolidColorBrush> border;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &border);
  renderTarget_->DrawRoundedRectangle(rounded, border.Get(), 1.0f);
}

void CaptureOverlay::DrawTextCaret(const TextCommand& command) {
  if (!renderTarget_ || !dwriteFactory_ || !textEdit_) return;
  UINT blink = GetCaretBlinkTime();
  if (blink != 0 && blink != INFINITE) {
    const bool visible = ((GetTickCount64() - textCaretBlinkStart_) / blink) % 2 == 0;
    if (!visible) return;
  }
  DWORD selStart = 0, selEnd = 0;
  SendMessageW(textEdit_, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart),
               reinterpret_cast<LPARAM>(&selEnd));
  (void)selEnd;
  const float originX = (longPreview_ ? 0.0f : static_cast<float>(selection_.left)) + command.origin.x;
  const float originY = (longPreview_ ? 0.0f : static_cast<float>(selection_.top)) + command.origin.y;
  const float barWidth = std::clamp(command.style.size * 0.07f, 1.5f, 3.0f);
  const D2D1_COLOR_F caretColor = ColorFromSetting(command.style.color, 1.0f);
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(renderTarget_->CreateSolidColorBrush(caretColor, &brush))) return;
  if (command.style.vertical) {
    // Mirror the vertical glyph walk in DrawTextCommand: map the raw EDIT
    // index (CRLF included) to a column/row cell.
    const float advance = command.style.size * 1.16f;
    UINT32 column = 0;
    float row = 0.0f;
    const UINT32 target = std::min<UINT32>(selStart, static_cast<UINT32>(command.text.size()));
    for (UINT32 i = 0; i < target; ++i) {
      const wchar_t ch = command.text[i];
      if (ch == L'\r' || IS_LOW_SURROGATE(ch)) continue;
      if (ch == L'\n') { ++column; row = 0.0f; continue; }
      row += 1.0f;
    }
    const float x = originX + column * advance;
    const float y = originY + row * advance;
    renderTarget_->DrawLine({x + barWidth, y}, {x + advance - barWidth, y},
                            brush.Get(), barWidth);
    return;
  }
  ComPtr<IDWriteTextFormat> format;
  if (FAILED(dwriteFactory_->CreateTextFormat(AppTypeface(), nullptr,
      DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
      command.style.size, L"zh-CN", &format))) return;
  format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  ComPtr<IDWriteTextLayout> layout;
  if (FAILED(dwriteFactory_->CreateTextLayout(command.text.c_str(),
      static_cast<UINT32>(command.text.size()), format.Get(), 4096.0f, 4096.0f, &layout))) return;
  const UINT32 position = std::min<UINT32>(selStart, static_cast<UINT32>(command.text.size()));
  FLOAT pointX = 0.0f, pointY = 0.0f;
  DWRITE_HIT_TEST_METRICS metrics{};
  // Leading-edge hit for the insertion index; at end-of-text it resolves to
  // the point right after the final cluster.
  if (FAILED(layout->HitTestTextPosition(position, FALSE, &pointX, &pointY, &metrics))) return;
  const float x = std::floor(originX + pointX) + 0.5f;
  const D2D1_RECT_F bar{x - barWidth * 0.5f, originY + pointY,
                        x + barWidth * 0.5f, originY + pointY + metrics.height};
  renderTarget_->FillRectangle(bar, brush.Get());
}

bool CaptureOverlay::TryPositionTextCaret(POINT point, bool selectWord) {
  if (!textEdit_ || !dwriteFactory_) return false;
  const int length = GetWindowTextLengthW(textEdit_);
  std::wstring live;
  if (length > 0) {
    std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1);
    GetWindowTextW(textEdit_, buffer.data(), length + 1);
    live.assign(buffer.data(), static_cast<size_t>(length));
  }

  const TextCommand measure{
      textOrigin_, live.empty() ? std::wstring(kTextPlaceholder) : live, textInputStyle_};
  const RectF bounds = CommandBounds(measure);
  const float padX = std::clamp(textInputStyle_.size * 0.35f, 8.0f, 22.0f);
  const float padY = std::clamp(textInputStyle_.size * 0.22f, 5.0f, 14.0f);
  const bool longText = longPreview_ && longCaptureResult_;
  const float scale = longText ? LongPreviewScale() : 1.0f;
  const D2D1_POINT_2F base = longText
      ? LongPreviewImageOrigin()
      : D2D1::Point2F(static_cast<float>(selection_.left), static_cast<float>(selection_.top));
  const RECT panel{
      static_cast<LONG>(std::floor(base.x + (bounds.left - padX) * scale)),
      static_cast<LONG>(std::floor(base.y + (bounds.top - padY) * scale)),
      static_cast<LONG>(std::ceil(base.x + (bounds.right + padX) * scale)),
      static_cast<LONG>(std::ceil(base.y + (bounds.bottom + padY) * scale))};
  if (!Contains(panel, point)) return false;

  const float textScreenX = base.x + textOrigin_.x * scale;
  const float textScreenY = base.y + textOrigin_.y * scale;
  UINT32 anchor = 0;
  UINT32 caret = 0;
  if (textInputStyle_.vertical) {
    const float advance = textInputStyle_.size * 1.16f * scale;
    const int targetColumn = std::clamp(
        static_cast<int>(std::floor((point.x - textScreenX) / std::max(0.001f, advance))),
        0, 32);
    const int targetRow = std::clamp(
        static_cast<int>(std::floor((point.y - textScreenY) / std::max(0.001f, advance))),
        0, 64);
    UINT32 column = 0, row = 0;
    bool resolved = false;
    for (UINT32 i = 0; i < live.size(); ++i) {
      const wchar_t ch = live[i];
      if (ch == L'\r' || IS_LOW_SURROGATE(ch)) continue;
      if (ch == L'\n') {
        if (column == static_cast<UINT32>(targetColumn)) {
          caret = i;
          resolved = true;
          break;
        }
        ++column;
        row = 0;
        continue;
      }
      if (column == static_cast<UINT32>(targetColumn) &&
          row == static_cast<UINT32>(targetRow)) {
        caret = i;
        resolved = true;
        break;
      }
      ++row;
    }
    if (!resolved) caret = static_cast<UINT32>(live.size());
    anchor = caret;
  } else {
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwriteFactory_->CreateTextFormat(AppTypeface(), nullptr,
        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        textInputStyle_.size, L"zh-CN", &format))) return false;
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(
        live.c_str(), static_cast<UINT32>(live.size()), format.Get(), 4096.0f, 4096.0f, &layout))) {
      return false;
    }
    const FLOAT x = (point.x - textScreenX) / std::max(0.001f, scale);
    const FLOAT y = (point.y - textScreenY) / std::max(0.001f, scale);
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS metrics{};
    if (FAILED(layout->HitTestPoint(x, y, &trailing, &inside, &metrics))) return false;
    caret = metrics.textPosition + (trailing ? 1u : 0u);
    anchor = caret;
    if (selectWord) {
      const auto isWordChar = [](wchar_t ch) { return iswalnum(ch) || ch == L'_'; };
      anchor = metrics.textPosition;
      caret = metrics.textPosition + metrics.length;
      if (anchor < live.size() && isWordChar(live[anchor])) {
        while (anchor > 0 && isWordChar(live[anchor - 1])) --anchor;
        while (caret < live.size() && isWordChar(live[caret])) ++caret;
      }
    }
  }

  SendMessageW(textEdit_, EM_SETSEL, anchor, caret);
  SendMessageW(textEdit_, EM_SCROLLCARET, 0, 0);
  SetFocus(textEdit_);
  ResetTextCaretBlink();
  UpdateTextImePosition();
  if (longText) {
    InvalidateRect(hwnd_, nullptr, FALSE);
  } else {
    RECT dirty = selection_;
    InflateRect(&dirty, 8, 8);
    InvalidateRect(hwnd_, &dirty, FALSE);
  }
  return true;
}

CaptureOverlay::SelectionAdjustment CaptureOverlay::HitTestSelectionAdjustment(POINT point) const {
  constexpr int radius = 9;
  const auto isNear = [&](int x, int y) {
    return std::abs(point.x - x) <= radius && std::abs(point.y - y) <= radius;
  };
  if (isNear(selection_.left, selection_.top)) return SelectionAdjustment::TopLeft;
  if (isNear(selection_.right, selection_.top)) return SelectionAdjustment::TopRight;
  if (isNear(selection_.left, selection_.bottom)) return SelectionAdjustment::BottomLeft;
  if (isNear(selection_.right, selection_.bottom)) return SelectionAdjustment::BottomRight;
  if (std::abs(point.x - selection_.left) <= radius && point.y >= selection_.top && point.y <= selection_.bottom)
    return SelectionAdjustment::Left;
  if (std::abs(point.x - selection_.right) <= radius && point.y >= selection_.top && point.y <= selection_.bottom)
    return SelectionAdjustment::Right;
  if (std::abs(point.y - selection_.top) <= radius && point.x >= selection_.left && point.x <= selection_.right)
    return SelectionAdjustment::Top;
  if (std::abs(point.y - selection_.bottom) <= radius && point.x >= selection_.left && point.x <= selection_.right)
    return SelectionAdjustment::Bottom;
  return Contains(selection_, point) ? SelectionAdjustment::Move : SelectionAdjustment::None;
}

CaptureOverlay::SelectionAdjustment CaptureOverlay::HitTestSelectionHandle(POINT point) const {
  // Drawing owns the inside edge, except for the eight visible 8px handles.
  // The outside of the frame is still draggable along its full length.
  if (!Contains(selection_, point)) return HitTestSelectionAdjustment(point);
  const LONG midX = (selection_.left + selection_.right) / 2;
  const LONG midY = (selection_.top + selection_.bottom) / 2;
  const bool xEdge = point.x - selection_.left <= 4 || selection_.right - point.x <= 4;
  const bool yEdge = point.y - selection_.top <= 4 || selection_.bottom - point.y <= 4;
  if ((xEdge && yEdge) || (xEdge && std::abs(point.y - midY) <= 4) ||
      (yEdge && std::abs(point.x - midX) <= 4)) return HitTestSelectionAdjustment(point);
  return SelectionAdjustment::None;
}

std::optional<size_t> CaptureOverlay::HitTestCommand(POINT point,
                                                     std::optional<Tool> toolFilter) const {
  if (!Contains(selection_, point)) return std::nullopt;
  const PointF local = ToSelectionPoint(point);
  for (size_t index = document_.Size(); index > 0; --index) {
    const EditCommand* command = document_.At(index - 1);
    if (!command) continue;
    if (toolFilter && !CommandMatchesTool(*command, *toolFilter)) continue;
    const RectF bounds = CommandBounds(*command);
    if (NearRect(bounds, local, 8.0f) && HitCommandGeometry(*command, local)) return index - 1;
  }
  return std::nullopt;
}

RectF CaptureOverlay::SelectedCommandBounds() const {
  if (!selectedCommand_) return {};
  const EditCommand* command = document_.At(*selectedCommand_);
  return command ? CommandBounds(*command) : RectF{};
}

CaptureOverlay::SelectionAdjustment CaptureOverlay::HitTestCommandAdjustment(POINT point) const {
  return HitCommandAdjustment(ToSelectionPoint(point), 1.0f);
}

CaptureOverlay::SelectionAdjustment CaptureOverlay::HitCommandAdjustment(PointF local, float scale) const {
  if (!selectedCommand_) return SelectionAdjustment::None;
  const EditCommand* command = document_.At(*selectedCommand_);
  if (const auto* shape = EndpointShape(command)) {
    const float radius = 9.0f / std::max(0.001f, scale);
    const float startDistance = std::hypot(local.x - shape->start.x, local.y - shape->start.y);
    const float endDistance = std::hypot(local.x - shape->end.x, local.y - shape->end.y);
    if (std::min(startDistance, endDistance) <= radius)
      return startDistance <= endDistance ? SelectionAdjustment::StartPoint : SelectionAdjustment::EndPoint;
    if (shape->kind == ShapeKind::Arrow && shape->arrow.Curved()) {
      const PointF handle = MakeArrowPath(*shape).bendHandle;
      if (std::hypot(local.x - handle.x, local.y - handle.y) <= radius)
        return SelectionAdjustment::BendPoint;
    }
    return HitCommandGeometry(*command, local)
               ? SelectionAdjustment::Move : SelectionAdjustment::None;
  }
  const RectF bounds = SelectedCommandBounds();
  if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return SelectionAdjustment::None;
  // Corners keep a generous grab area, but edge bands stay tight (and shrink
  // with small annotations) so most of the interior still starts a move
  // instead of an accidental resize.
  const float minimum = std::min(bounds.right - bounds.left, bounds.bottom - bounds.top);
  const float cornerRadius = std::clamp(minimum * 0.28f, 2.5f, 9.0f);
  const float edgeRadius = std::clamp(minimum * 0.16f, 2.0f, 4.0f);
  const auto isNearCommand = [&](float x, float y, float radius) {
    return std::abs(local.x - x) <= radius && std::abs(local.y - y) <= radius;
  };
  if (isNearCommand(bounds.left, bounds.top, cornerRadius)) return SelectionAdjustment::TopLeft;
  if (isNearCommand(bounds.right, bounds.top, cornerRadius)) return SelectionAdjustment::TopRight;
  if (isNearCommand(bounds.left, bounds.bottom, cornerRadius)) return SelectionAdjustment::BottomLeft;
  if (isNearCommand(bounds.right, bounds.bottom, cornerRadius)) return SelectionAdjustment::BottomRight;
  if (std::abs(local.x - bounds.left) <= edgeRadius && local.y >= bounds.top && local.y <= bounds.bottom)
    return SelectionAdjustment::Left;
  if (std::abs(local.x - bounds.right) <= edgeRadius && local.y >= bounds.top && local.y <= bounds.bottom)
    return SelectionAdjustment::Right;
  if (std::abs(local.y - bounds.top) <= edgeRadius && local.x >= bounds.left && local.x <= bounds.right)
    return SelectionAdjustment::Top;
  if (std::abs(local.y - bounds.bottom) <= edgeRadius && local.x >= bounds.left && local.x <= bounds.right)
    return SelectionAdjustment::Bottom;
  return Contains(bounds, local) ? SelectionAdjustment::Move : SelectionAdjustment::None;
}

bool CaptureOverlay::ContinueLineAdjustment(PointF delta, const RectF& canvas) {
  if (!selectedCommand_ || !commandBeforeAdjust_ || !EndpointShape(&*commandBeforeAdjust_)) return false;
  EditCommand updated = *commandBeforeAdjust_;
  auto& shape = std::get<ShapeCommand>(updated);
  if (commandAdjustment_ == SelectionAdjustment::Move) {
    // Clamp the endpoints themselves: stroke padding can make the bounding
    // box wider than the canvas for an edge-to-edge line.
    const RectF bounds = NormalizeRect(shape.start, shape.end);
    delta.x = std::clamp(delta.x, canvas.left - bounds.left, canvas.right - bounds.right);
    delta.y = std::clamp(delta.y, canvas.top - bounds.top, canvas.bottom - bounds.bottom);
    shape.start.x += delta.x; shape.start.y += delta.y;
    shape.end.x += delta.x; shape.end.y += delta.y;
  } else if (commandAdjustment_ == SelectionAdjustment::BendPoint) {
    const PointF handle = MakeArrowPath(shape).bendHandle;
    SetArrowBendHandle(shape, {std::clamp(handle.x + delta.x, canvas.left, canvas.right),
                               std::clamp(handle.y + delta.y, canvas.top, canvas.bottom)});
  } else if (commandAdjustment_ == SelectionAdjustment::StartPoint ||
             commandAdjustment_ == SelectionAdjustment::EndPoint) {
    const bool atStart = commandAdjustment_ == SelectionAdjustment::StartPoint;
    PointF& moving = atStart ? shape.start : shape.end;
    const PointF fixed = atStart ? shape.end : shape.start;
    moving = ConstrainShapeEnd(shape.kind, fixed, {moving.x + delta.x, moving.y + delta.y},
                              canvas, DrawingModifierDown());
  } else return false;
  document_.Replace(*selectedCommand_, std::move(updated));
  return true;
}

void CaptureOverlay::ContinueCommandAdjustment(POINT point) {
  if (!selectedCommand_ || !commandBeforeAdjust_) return;
  const PointF local = longPreview_ ? LongPreviewToImage(point) : ToSelectionPoint(point);
  const PointF start = longPreview_ ? longPreviewDragStart_ : ToSelectionPoint(dragStart_);
  const PointF delta{local.x - start.x, local.y - start.y};
  RectF next = selectedCommandBeforeBounds_;
  // After a crop an object may straddle the canvas. Allow its existing
  // overhang, so grabbing it cannot snap it inward or invert clamp limits.
  const auto* line = EndpointShape(&*commandBeforeAdjust_);
  const RectF extent = line ? NormalizeRect(line->start, line->end) : next;
  const RectF canvas{
      std::min(0.0f, extent.left), std::min(0.0f, extent.top),
      std::max(extent.right, static_cast<float>(longPreview_ ? longCaptureResult_->width
                                                            : selection_.right - selection_.left)),
      std::max(extent.bottom, static_cast<float>(longPreview_ ? longCaptureResult_->height
                                                             : selection_.bottom - selection_.top))};
  if (ContinueLineAdjustment(delta, canvas)) return;
  const bool left = commandAdjustment_ == SelectionAdjustment::Left ||
                    commandAdjustment_ == SelectionAdjustment::TopLeft ||
                    commandAdjustment_ == SelectionAdjustment::BottomLeft;
  const bool right = commandAdjustment_ == SelectionAdjustment::Right ||
                     commandAdjustment_ == SelectionAdjustment::TopRight ||
                     commandAdjustment_ == SelectionAdjustment::BottomRight;
  const bool top = commandAdjustment_ == SelectionAdjustment::Top ||
                   commandAdjustment_ == SelectionAdjustment::TopLeft ||
                   commandAdjustment_ == SelectionAdjustment::TopRight;
  const bool bottom = commandAdjustment_ == SelectionAdjustment::Bottom ||
                      commandAdjustment_ == SelectionAdjustment::BottomLeft ||
                      commandAdjustment_ == SelectionAdjustment::BottomRight;
  if (commandAdjustment_ == SelectionAdjustment::Move) {
    const float dx = std::clamp(delta.x, canvas.left - next.left, canvas.right - next.right);
    const float dy = std::clamp(delta.y, canvas.top - next.top, canvas.bottom - next.bottom);
    next.left += dx; next.right += dx;
    next.top += dy; next.bottom += dy;
  } else {
    if (left) next.left = std::clamp(next.left + delta.x, canvas.left, next.right - 4.0f);
    if (right) next.right = std::clamp(next.right + delta.x, next.left + 4.0f, canvas.right);
    if (top) next.top = std::clamp(next.top + delta.y, canvas.top, next.bottom - 4.0f);
    if (bottom) next.bottom = std::clamp(next.bottom + delta.y, next.top + 4.0f, canvas.bottom);
  }
  EditCommand updated = *commandBeforeAdjust_;
  TransformCommand(updated, selectedCommandBeforeBounds_, next);
  document_.Replace(*selectedCommand_, std::move(updated));
}

void CaptureOverlay::ContinueSelectionAdjustment(POINT point) {
  const int dx = point.x - dragStart_.x, dy = point.y - dragStart_.y;
  RECT next = selectionBeforeAdjust_;
  const bool left = selectionAdjustment_ == SelectionAdjustment::Left ||
                    selectionAdjustment_ == SelectionAdjustment::TopLeft ||
                    selectionAdjustment_ == SelectionAdjustment::BottomLeft;
  const bool right = selectionAdjustment_ == SelectionAdjustment::Right ||
                     selectionAdjustment_ == SelectionAdjustment::TopRight ||
                     selectionAdjustment_ == SelectionAdjustment::BottomRight;
  const bool top = selectionAdjustment_ == SelectionAdjustment::Top ||
                   selectionAdjustment_ == SelectionAdjustment::TopLeft ||
                   selectionAdjustment_ == SelectionAdjustment::TopRight;
  const bool bottom = selectionAdjustment_ == SelectionAdjustment::Bottom ||
                      selectionAdjustment_ == SelectionAdjustment::BottomLeft ||
                      selectionAdjustment_ == SelectionAdjustment::BottomRight;
  if (selectionAdjustment_ == SelectionAdjustment::Move) {
    const int width = next.right - next.left, height = next.bottom - next.top;
    next.left = std::clamp(selectionBeforeAdjust_.left + dx, 0L,
                           static_cast<LONG>(snapshot_.width - width));
    next.top = std::clamp(selectionBeforeAdjust_.top + dy, 0L,
                          static_cast<LONG>(snapshot_.height - height));
    next.right = next.left + width; next.bottom = next.top + height;
  } else {
    if (left) next.left = std::clamp(selectionBeforeAdjust_.left + dx, 0L, next.right - 4);
    if (right) next.right = std::clamp(selectionBeforeAdjust_.right + dx, next.left + 4,
                                       static_cast<LONG>(snapshot_.width));
    if (top) next.top = std::clamp(selectionBeforeAdjust_.top + dy, 0L, next.bottom - 4);
    if (bottom) next.bottom = std::clamp(selectionBeforeAdjust_.bottom + dy, next.top + 4,
                                         static_cast<LONG>(snapshot_.height));
  }
  SetAdjustedSelection(next);
}

void CaptureOverlay::SetAdjustedSelection(const RECT& next) {
  // Commands are exported relative to the crop. Rebase by the actual clamped
  // origin delta, including on Escape, keeping the same desktop pixels marked.
  document_.Translate(static_cast<float>(selection_.left - next.left),
                      static_cast<float>(selection_.top - next.top));
  selection_ = next;
}

void CaptureOverlay::DrawSelectionHandles() {
  ComPtr<ID2D1SolidColorBrush> fill, border;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &fill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.1f, .55f, 1.0f, 1), &border);
  const std::array<POINT, 8> points{{
      {selection_.left, selection_.top}, {(selection_.left + selection_.right) / 2, selection_.top},
      {selection_.right, selection_.top}, {selection_.right, (selection_.top + selection_.bottom) / 2},
      {selection_.right, selection_.bottom}, {(selection_.left + selection_.right) / 2, selection_.bottom},
      {selection_.left, selection_.bottom}, {selection_.left, (selection_.top + selection_.bottom) / 2}}};
  for (POINT point : points) {
    const D2D1_RECT_F handle = D2D1::RectF(static_cast<float>(point.x - 4), static_cast<float>(point.y - 4),
                                           static_cast<float>(point.x + 4), static_cast<float>(point.y + 4));
    renderTarget_->FillRectangle(handle, fill.Get()); renderTarget_->DrawRectangle(handle, border.Get(), 1.0f);
  }
}

void CaptureOverlay::DrawCommandHandles() {
  DrawCommandHandlesTransformed(
      {static_cast<float>(selection_.left), static_cast<float>(selection_.top)}, 1.0f);
}

void CaptureOverlay::DrawCommandHandlesTransformed(D2D1_POINT_2F origin, float scale) {
  const RectF bounds = SelectedCommandBounds();
  if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return;
  const D2D1_RECT_F screenBounds{
      origin.x + bounds.left * scale, origin.y + bounds.top * scale,
      origin.x + bounds.right * scale, origin.y + bounds.bottom * scale};
  ComPtr<ID2D1SolidColorBrush> border, fill;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.20f, .75f, 1.0f, .95f), &border);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.95f, .98f, 1.0f, 1.0f), &fill);
  const auto drawHandle = [&](D2D1_POINT_2F point) {
    const D2D1_RECT_F handle = D2D1::RectF(point.x - 4.0f, point.y - 4.0f,
                                         point.x + 4.0f, point.y + 4.0f);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(handle, 2, 2), fill.Get());
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(handle, 2, 2), border.Get(), 1.0f);
  };
  if (selectedCommand_) {
    if (const auto* shape = EndpointShape(document_.At(*selectedCommand_))) {
      if (shape->kind == ShapeKind::Arrow && shape->arrow.Curved()) {
        const PointF handle = MakeArrowPath(*shape).bendHandle;
        const D2D1_ELLIPSE circle{{origin.x + handle.x * scale, origin.y + handle.y * scale}, 5, 5};
        renderTarget_->FillEllipse(circle, border.Get());
        renderTarget_->DrawEllipse(circle, fill.Get(), 1.5f);
      }
      drawHandle({origin.x + shape->start.x * scale, origin.y + shape->start.y * scale});
      drawHandle({origin.x + shape->end.x * scale, origin.y + shape->end.y * scale});
      return;
    }
  }
  ComPtr<ID2D1StrokeStyle> dashed;
  if (d2dFactory_) {
    d2dFactory_->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                    D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_MITER,
                                    10.0f, D2D1_DASH_STYLE_DASH, 0.0f), nullptr, 0, &dashed);
  }
  renderTarget_->DrawRectangle(screenBounds, border.Get(), 1.5f, dashed.Get());
  const std::array<D2D1_POINT_2F, 8> points{{
      {screenBounds.left, screenBounds.top},
      {(screenBounds.left + screenBounds.right) / 2, screenBounds.top},
      {screenBounds.right, screenBounds.top},
      {screenBounds.right, (screenBounds.top + screenBounds.bottom) / 2},
      {screenBounds.right, screenBounds.bottom},
      {(screenBounds.left + screenBounds.right) / 2, screenBounds.bottom},
      {screenBounds.left, screenBounds.bottom},
      {screenBounds.left, (screenBounds.top + screenBounds.bottom) / 2}}};
  for (const D2D1_POINT_2F point : points) drawHandle(point);
}

void CaptureOverlay::DrawToolIcon(Tool tool, const RECT& rect, bool active) {
  const auto ink = active ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(.92f, .95f, 1, 1);
  const auto accent = active ? D2D1::ColorF(.65f, .93f, 1, 1) : D2D1::ColorF(.47f, .83f, 1, 1);
  ComPtr<ID2D1SolidColorBrush> brush;
  renderTarget_->CreateSolidColorBrush(ink, &brush);
  const auto rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), brush.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::Toolbar(ToD2D(rect))};
  // Optical 24-unit redraw of assets/toolbar-icons-source.png.
  switch (tool) {
    case Tool::Pen:
      pen.Poly({{6,17}, {7,12.5f}, {16,3.5f}, {18,3.5f}, {20.5f,6}, {20.5f,8},
                {11.5f,17}, {6,18}}, 1.7f, true);
      pen.Line(7.5f,12.5f,11.5f,16.5f,1.4f);
      brush->SetColor(accent);
      pen.Line(14.5f,6,18,9.5f);
      pen.Poly({{3,21}, {5,20.3f}, {7,20.4f}, {11,21.2f}, {13,21}, {15,20}}, 1.5f);
      break;
    case Tool::Rectangle:
      pen.RoundedRect(3, 5.5f, 21, 18.5f, 2.5f);
      break;
    case Tool::Ellipse:
      renderTarget_->DrawEllipse({pen.grid.P(12, 12), pen.Weight(9), pen.Weight(6.75f)},
                                  brush.Get(), pen.Weight(1.7f));
      break;
    case Tool::Line:
      pen.Line(6, 18, 18, 6);
      for (const auto p : {PointF{5,19}, PointF{19,5}}) {
        pen.Dot(p.x, p.y, 2.75f);
        brush->SetColor(accent);
        pen.Dot(p.x, p.y, 1.55f);
        brush->SetColor(ink);
      }
      break;
    case Tool::Arrow:
      pen.Line(5, 19, 19, 5, 2);
      pen.Poly({{10,5}, {19,5}, {19,14}}, 2);
      break;
    case Tool::Text:
      pen.Poly({{3.5f,8}, {3.5f,5}, {15.5f,5}, {15.5f,8}}, 1.8f);
      pen.Line(9.5f, 5, 9.5f, 19, 2.5f);
      pen.Line(6.5f, 19, 12.5f, 19, 1.8f);
      brush->SetColor(accent);
      pen.Line(19.5f, 4, 19.5f, 20, 1.5f);
      pen.Line(18, 4, 21, 4, 1.5f);
      pen.Line(18, 20, 21, 20, 1.5f);
      break;
    case Tool::MosaicBrush:
      pen.Poly({{8,13}, {9,10.5f}, {17,3}, {19,3}, {20.5f,4.5f}, {20.5f,6},
                {13,14}, {10.5f,15}}, 1.6f, true);
      pen.Line(9, 10.5f, 13, 14, 1.4f);
      pen.Poly({{8,13}, {6,13.5f}, {4.5f,15.5f}, {4,18}, {2.5f,20}, {6,20.5f},
                {9,19.5f}, {10.5f,17.5f}, {10.5f,15}}, 1.5f);
      brush->SetColor(accent);
      pen.Line(6,18.5f,8.5f,16,2.4f);
      for (int i = 0; i < 3; ++i) {
        const float x = 12.5f + i * 3.5f, y = 18.5f - i * 3;
        pen.FillRoundedRect(x, y, x + 2.6f, y + 2.6f, .4f);
      }
      break;
    case Tool::MosaicRectangle:
      pen.Poly({{3.5f,8}, {3.5f,4}, {7.5f,4}});
      pen.Poly({{16.5f,4}, {20.5f,4}, {20.5f,8}});
      pen.Poly({{20.5f,16}, {20.5f,20}, {16.5f,20}});
      pen.Poly({{7.5f,20}, {3.5f,20}, {3.5f,16}});
      brush->SetColor(accent);
      for (float x : {7.0f,13.0f})
        for (float y : {7.0f,13.0f}) pen.FillRoundedRect(x,y,x+4,y+4,.5f);
      break;
    case Tool::Select:
      pen.Poly({{6,3}, {18.5f,13}, {13.5f,13.5f}, {16,19.5f}, {12.5f,21},
                {10,15.5f}, {6,19}}, 1.7f, true);
      break;
    case Tool::Frame:
      // Open corner brackets read as a framing tool instead of another box.
      pen.Line(5.5f, 9.5f, 5.5f, 5.5f, 1.9f); pen.Line(5.5f, 5.5f, 9.5f, 5.5f, 1.9f);
      pen.Line(14.5f, 5.5f, 18.5f, 5.5f, 1.9f); pen.Line(18.5f, 5.5f, 18.5f, 9.5f, 1.9f);
      pen.Line(5.5f, 14.5f, 5.5f, 18.5f, 1.9f); pen.Line(5.5f, 18.5f, 9.5f, 18.5f, 1.9f);
      pen.Line(14.5f, 18.5f, 18.5f, 18.5f, 1.9f); pen.Line(18.5f, 18.5f, 18.5f, 14.5f, 1.9f);
      pen.Line(9.5f, 12, 14.5f, 12, 1.05f);
      break;
  }
}

void CaptureOverlay::DrawActionIcon(bool save, const RECT& rect) {
  ComPtr<ID2D1SolidColorBrush> brush;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.94f, .98f, 1.0f, 1.0f), &brush);
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), brush.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::Toolbar(ToD2D(rect))};
  if (!save) {
    pen.RoundedRect(3.5f, 7, 15.5f, 21, 2);
    brush->SetColor(D2D1::ColorF(.54f, .92f, 1, 1));
    pen.Poly({{8,5}, {8,4}, {9,3}, {19,3}, {20.5f,4.5f}, {20.5f,15},
              {19,16.5f}, {18,16.5f}});
    return;
  }
  pen.Line(12, 3.5f, 12, 14, 1.9f);
  pen.Poly({{8,10}, {12,14}, {16,10}}, 1.9f);
  pen.Poly({{4,14}, {4,19}, {5,20}, {19,20}, {20,19}, {20,14}}, 1.9f);
}

void CaptureOverlay::DrawPropertyIcon(PropertyAction action, const RECT& rect) {
  ComPtr<ID2D1SolidColorBrush> brush;
  bool enabled = false;
  if (action == PropertyAction::TextOutline) enabled = ActiveTextStyle()->outline;
  else if (action == PropertyAction::FrameToggle) enabled = config_.frameEnabled;
  else if (action == PropertyAction::FillToggle) {
    const ShapeSetting* shape = ActiveShape();
    enabled = shape && shape->fillOpacity > 0.0f;
  }
  const D2D1_COLOR_F iconColor = enabled ? D2D1::ColorF(.48f, .78f, 1.0f, 1.0f)
                                         : D2D1::ColorF(.76f, .84f, .96f, .98f);
  renderTarget_->CreateSolidColorBrush(iconColor, &brush);
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), brush.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::For(ToD2D(rect))};
  switch (action) {
    case PropertyAction::Size: break;  // DrawSlider owns the two size glyphs.
    case PropertyAction::Color:
      // Palette disc with three wells and a thumb notch.
      pen.Circle(12, 12, 7.4f, 1.6f);
      pen.Dot(9, 9.3f, 1.05f);
      pen.Dot(12.0f, 8.2f, 1.05f);
      pen.Dot(15, 9.6f, 1.05f);
      pen.Dot(8.6f, 14.6f, 1.7f);
      break;
    case PropertyAction::Opacity:
      // Divided disc suggests translucency (contrast circle).
      pen.Circle(12, 12, 7.3f, 1.6f);
      pen.Line(12, 4.7f, 12, 19.3f, 1.5f);
      pen.Dot(9.3f, 9.3f, 0.9f);
      break;
    case PropertyAction::FillColor:
      // Paint bucket with a drop beside it.
      pen.Line(7.2f, 11.5f, 16.2f, 11.5f, 1.7f);
      pen.Line(7.2f, 11.5f, 8.6f, 18.3f, 1.7f);
      pen.Line(16.2f, 11.5f, 14.8f, 18.3f, 1.7f);
      pen.Line(8.6f, 18.3f, 14.8f, 18.3f, 1.7f);
      pen.Line(6.2f, 10.3f, 17.2f, 10.3f, 1.7f);
      pen.Line(8.8f, 9.7f, 11.7f, 6.8f, 1.5f);
      pen.Line(11.7f, 6.8f, 14.6f, 9.7f, 1.5f);
      pen.Dot(18.6f, 7.2f, 1.2f);
      break;
    case PropertyAction::FillOpacity:
      // Rounded square crossed by a diagonal, dots in the two empty corners.
      pen.RoundedRect(5.5f, 5.5f, 18.5f, 18.5f, 2.2f, 1.55f);
      pen.Line(7.3f, 16.7f, 16.7f, 7.3f, 1.5f);
      pen.Dot(8.5f, 8.5f, .7f); pen.Dot(15.5f, 15.5f, .7f);
      break;
    case PropertyAction::FillToggle:
      // Eye: one smooth polygon outline plus an iris.
      pen.Poly({{4.5f, 12}, {7.5f, 8.6f}, {12, 7.1f}, {16.5f, 8.6f}, {19.5f, 12},
                {16.5f, 15.4f}, {12, 16.9f}, {7.5f, 15.4f}}, 1.5f, true);
      pen.Circle(12, 12, 2.6f, 1.5f);
      break;
    case PropertyAction::MosaicPixel:
    case PropertyAction::MosaicBlur:
    case PropertyAction::MosaicCover:
      // Three pixel cells and a solid cell.
      pen.RoundedRect(5.3f, 5.3f, 10.5f, 10.5f, 1.0f, 1.3f);
      pen.RoundedRect(13.5f, 5.3f, 18.7f, 10.5f, 1.0f, 1.3f);
      pen.RoundedRect(5.3f, 13.5f, 10.5f, 18.7f, 1.0f, 1.3f);
      pen.Dot(16.1f, 16.1f, 2.2f);
      break;
    case PropertyAction::MosaicStrength:
      // Concentric signal rings with a solid core.
      pen.Circle(12, 12, 7.2f, 1.3f);
      pen.Circle(12, 12, 4.3f, 1.2f);
      pen.Dot(12, 12, 1.5f);
      break;
    case PropertyAction::MosaicFeather:
      // Solid core inside a soft-edge band (kept two-tone so it stays legible
      // even in the 16px slider-leading slot).
      pen.RoundedRect(4.8f, 4.8f, 19.2f, 19.2f, 2.1f, 1.15f);
      pen.FillRoundedRect(9.8f, 9.8f, 14.2f, 14.2f, 1.2f);
      break;
    case PropertyAction::FrameToggle:
      // Document card with three text rules.
      pen.RoundedRect(5, 5.5f, 19, 18.5f, 2.1f, 1.5f);
      pen.Line(8, 8.7f, 16, 8.7f, 1.1f);
      pen.Line(8, 12, 16, 12, 1.1f);
      pen.Line(8, 15.3f, 13, 15.3f, 1.1f);
      break;
    case PropertyAction::TextHorizontal:
    case PropertyAction::TextVertical:
      // T and a small two-headed rotate cue on the right.
      pen.Line(5.3f, 6.2f, 15.8f, 6.2f, 1.7f);
      pen.Line(10.5f, 6.2f, 10.5f, 17.8f, 1.7f);
      pen.Line(7.7f, 17.8f, 13.3f, 17.8f, 1.3f);
      pen.Line(18, 8, 18, 16, 1.3f);
      pen.Line(16, 10, 18, 8, 1.3f); pen.Line(18, 8, 20, 10, 1.3f);
      pen.Line(16, 14, 18, 16, 1.3f); pen.Line(18, 16, 20, 14, 1.3f);
      break;
    case PropertyAction::TextOutline:
      pen.Line(5, 5, 19, 5); pen.Line(19, 5, 19, 9);
      pen.Line(19, 9, 14, 9); pen.Line(14, 9, 14, 19);
      pen.Line(14, 19, 10, 19); pen.Line(10, 19, 10, 9);
      pen.Line(10, 9, 5, 9); pen.Line(5, 9, 5, 5);
      break;
    default: break;
  }
}

// Burst sessions drop the long-capture entry, so the normal bar shrinks by
// exactly one tool slot; every consumer derives from this single width.
int CaptureOverlay::ToolbarNormalWidth() const {
  return kToolbarWidth - (IsBurstSession() ? kToolbarToolGap + kToolbarToolSize : 0);
}

// The editor and stitched-image review share the same tool row.
int CaptureOverlay::ToolbarCurrentWidth() const {
  return longCaptureMode_ ? kToolbarLongWidth : ToolbarNormalWidth();
}

RECT CaptureOverlay::ToolbarRect() const {
  // Compute the anchor with the expanded footprint. Switching tools changes
  // only the bottom edge, even above the selection or next to the taskbar.
  const RECT work = ToolbarWorkArea();
  const LONG width = std::min<LONG>(ToolbarCurrentWidth(), work.right - work.left);
  const LONG reserved = std::min<LONG>(longCaptureMode_ ? kToolbarSelectHeight : kToolbarEditHeight,
                                       work.bottom - work.top);
  const bool extraRow = ThreeSliders() || tool_ == Tool::Rectangle || tool_ == Tool::Ellipse;
  const bool compact = tool_ == Tool::Select || (longPreview_ && longPreviewStage_ == LongPreviewStage::Crop);
  const LONG height = std::min<LONG>(reserved, compact ? kToolbarSelectHeight :
                                     extraRow ? kToolbarEditHeight : kToolbarPropertyTop);
  const auto place = [&](LONG x, LONG y) {
    x = std::clamp(x, work.left, work.right - width);
    y = std::clamp(y, work.top, work.bottom - reserved);
    return RECT{x, y, x + width, y + height};
  };
  if (toolbarPositionSet_) return place(toolbarPosition_.x, toolbarPosition_.y);
  const RECT anchor = selectionAdjustment_ != SelectionAdjustment::None ? selectionBeforeAdjust_ : selection_;
  constexpr int gap = 8;
  // Clamp along the free axis before changing sides near a monitor edge.
  if (anchor.bottom + gap + reserved <= work.bottom) return place(anchor.left, anchor.bottom + gap);
  if (anchor.top - gap - reserved >= work.top) return place(anchor.left, anchor.top - gap - reserved);
  if (anchor.right + gap + width <= work.right) return place(anchor.right + gap, anchor.top);
  if (anchor.left - gap - width >= work.left) return place(anchor.left - gap - width, anchor.top);
  return place(anchor.left, anchor.bottom + gap);
}

void CaptureOverlay::SaveToolbar(ToolbarState& state) {
  state = {toolbarPositionSet_, toolbarPosition_, tool_};
  tooltipVisible_ = false;
  EndSettingPreview();
}

void CaptureOverlay::RestoreToolbar(const ToolbarState& state) {
  toolbarPositionSet_ = state.positioned;
  toolbarPosition_ = state.position;
  tool_ = state.tool;
  tooltipVisible_ = false;
  selectedCommand_.reset();
  textPlacementReleasePending_ = false;
}

RECT CaptureOverlay::ToolbarWorkArea() const {
  POINT anchor{};
  if (toolbarPositionSet_) {
    anchor = {toolbarPosition_.x + ToolbarCurrentWidth() / 2,
              toolbarPosition_.y + kToolbarSelectHeight / 2};
  } else if (HasArea(selection_)) {
    anchor = {(selection_.left + selection_.right) / 2, (selection_.top + selection_.bottom) / 2};
  } else {
    anchor = {snapshot_.width / 2, snapshot_.height / 2};
  }
  POINT screen{anchor.x + snapshot_.virtualBounds.left, anchor.y + snapshot_.virtualBounds.top};
  HMONITOR monitor = MonitorFromPoint(screen, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info{sizeof(info)};
  RECT work{0, 0, snapshot_.width, snapshot_.height};
  if (monitor && GetMonitorInfoW(monitor, &info)) {
    work = info.rcWork;
    OffsetRect(&work, -snapshot_.virtualBounds.left, -snapshot_.virtualBounds.top);
    work.left = std::clamp(work.left, 0L, static_cast<LONG>(snapshot_.width));
    work.top = std::clamp(work.top, 0L, static_cast<LONG>(snapshot_.height));
    work.right = std::clamp(work.right, work.left + 1L, static_cast<LONG>(snapshot_.width));
    work.bottom = std::clamp(work.bottom, work.top + 1L, static_cast<LONG>(snapshot_.height));
  }
  return work;
}

RECT CaptureOverlay::ToolbarToolRect(size_t index) const {
  const RECT toolbar = ToolbarRect();
  // Space tool targets evenly, leaving the same group gap before the
  // long-capture/copy group in single and burst sessions.
  const LONG first = toolbar.left + 20;
  const LONG end = (IsBurstSession() ? ToolbarCopyRect() : ToolbarLongEntryRect()).left - 14;
  const LONG width = std::min<LONG>(32, (end - first) / static_cast<LONG>(toolButtons_.size()));
  const LONG x = first + static_cast<LONG>(index) * (end - first - width) /
                         static_cast<LONG>(toolButtons_.size() - 1);
  const LONG y = toolbar.top + kToolbarMargin;
  return {x, y, x + width, y + kToolbarToolSize};
}

RECT CaptureOverlay::ToolbarCopyRect() const {
  const RECT toolbar = ToolbarRect();
  const int x = toolbar.right - kUtilityWidth - kToolbarActionSize * 2 - kToolbarToolGap;
  return {x, toolbar.top + kToolbarMargin, x + kToolbarActionSize,
          toolbar.top + kToolbarMargin + kToolbarToolSize};
}

RECT CaptureOverlay::ToolbarSaveRect() const {
  const RECT copy = ToolbarCopyRect();
  return {copy.right + kToolbarToolGap, copy.top,
          copy.right + kToolbarToolGap + kToolbarActionSize, copy.bottom};
}

// --- Utility buttons (gray back / red close) --------------------------------
RECT CaptureOverlay::UtilityCloseRect() const {
  const RECT toolbar = ToolbarRect();
  const LONG top = toolbar.top + (kToolbarSelectHeight - kUtilityButtonSize) / 2;
  return {toolbar.right - kUtilityEdge - kUtilityButtonSize, top,
          toolbar.right - kUtilityEdge, top + kUtilityButtonSize};
}

RECT CaptureOverlay::UtilityBackRect() const {
  const RECT close = UtilityCloseRect();
  return {close.left - kUtilityButtonGap - kUtilityButtonSize, close.top,
          close.left - kUtilityButtonGap, close.top + kUtilityButtonSize};
}

// The capturing bar keeps its own finish/cancel pair and never shows the
// generic utility buttons; the pre-selection stage has no bar at all.
bool CaptureOverlay::UtilityButtonsVisible() const {
  return !scrollCapturing_ && (editing_ || longPreview_ || longCaptureMode_);
}

bool CaptureOverlay::HitUtilityBack(POINT point) const {
  return UtilityButtonsVisible() && Contains(UtilityBackRect(), point);
}

bool CaptureOverlay::HitUtilityClose(POINT point) const {
  return UtilityButtonsVisible() && Contains(UtilityCloseRect(), point);
}

// "Back" mirrors the Escape ladder of the visible bar: the review window
// steps back to the view / direction bar, the direction bar returns to the
// editing bar and the editing bar returns to region selection.
void CaptureOverlay::UtilityBack() {
  if (longPreview_) {
    if (longPreviewStage_ == LongPreviewStage::Crop ||
        longPreviewStage_ == LongPreviewStage::Annotate) {
      previewCommand_.reset();
      longPreviewDrag_ = LongPreviewDrag::None;
      BeginLongPreviewStage(LongPreviewStage::View);
    } else {
      ExitLongPreviewToBar();
    }
    return;
  }
  if (longCaptureMode_) {
    ExitLongCaptureMode();
    return;
  }
  if (editing_) ReturnToSelection();
}

void CaptureOverlay::DrawBarUtilityButtons(float alpha) {
  if (!UtilityButtonsVisible()) return;
  const RECT back = UtilityBackRect();
  const RECT close = UtilityCloseRect();
  POINT cursor{};
  GetCursorPos(&cursor);
  ScreenToClient(hwnd_, &cursor);
  const bool backHover = PtInRect(&back, cursor) != FALSE;
  const bool closeHover = PtInRect(&close, cursor) != FALSE;
  ComPtr<ID2D1SolidColorBrush> grayDisc, redDisc, glyph;
  renderTarget_->CreateSolidColorBrush(
      D2D1::ColorF(backHover ? .55f : .42f, backHover ? .61f : .48f,
                   backHover ? .72f : .58f, .96f * alpha),
      &grayDisc);
  renderTarget_->CreateSolidColorBrush(
      D2D1::ColorF(closeHover ? .95f : .87f, closeHover ? .38f : .30f,
                   closeHover ? .40f : .32f, .96f * alpha),
      &redDisc);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, .96f * alpha), &glyph);
  if (!grayDisc || !redDisc || !glyph) return;
  const auto drawDisc = [&](const RECT& rect, ID2D1SolidColorBrush* fill) {
    const D2D1_POINT_2F center{(rect.left + rect.right) * 0.5f, (rect.top + rect.bottom) * 0.5f};
    renderTarget_->FillEllipse({center, kUtilityButtonSize * 0.5f, kUtilityButtonSize * 0.5f}, fill);
  };
  const auto drawGlyph = [&](const RECT& rect, bool closeIcon) {
    const IconGrid grid = IconGrid::For(ToD2D(rect));
    // The stroke style must outlive the deferred DrawLine calls, so it is a
    // named local here -- a temporary ComPtr would be destroyed right after
    // the pen is built, leaving a dangling style pointer.
    const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
    const GlyphPen pen{renderTarget_.Get(), glyph.Get(), rounded.Get(), d2dFactory_.Get(), grid};
    if (closeIcon) {
      pen.Line(7.5f, 7.5f, 16.5f, 16.5f, 2.0f);
      pen.Line(16.5f, 7.5f, 7.5f, 16.5f, 2.0f);
    } else {
      pen.Line(16.5f, 12, 7.5f, 12, 2.0f);
      pen.Line(11.5f, 7, 7.5f, 12, 2.0f);
      pen.Line(7.5f, 12, 11.5f, 17, 2.0f);
    }
  };
  drawDisc(back, grayDisc.Get());
  drawGlyph(back, false);
  drawDisc(close, redDisc.Get());
  drawGlyph(close, true);
}

bool CaptureOverlay::ThreeSliders() const {
  return tool_ == Tool::Text || tool_ == Tool::Arrow || tool_ == Tool::Line || tool_ == Tool::Pen;
}

// Every slider has the same travel within a given toolbar. Tools with three
// sliders keep the entire first row for them, and modes and colors below.
CaptureOverlay::PropertyRow CaptureOverlay::PropertyLayout(bool extra) const {
  const RECT toolbar = ToolbarRect();
  const LONG top = toolbar.top + (extra ? kToolbarPropertyTop : kToolbarSecondaryTop);
  const LONG bottom = top + kToolbarSecondaryHeight;
  const LONG left = toolbar.left + kPropertyInset, right = toolbar.right - kPropertyInset;
  const LONG middle = IsBurstSession() ? kPropertyMiddleBurst : kPropertyMiddle;
  const LONG width = (right - left - middle - 2 * kToolbarToolGap) / 2;
  if (ThreeSliders()) {
    if (extra) {
      const LONG split = right - middle;
      return {{left, top, split - kToolbarToolGap, bottom}, {}, {split, top, right, bottom}};
    }
    const LONG center = (left + right - width) / 2;
    return {{left, top, left + width, bottom}, {center, top, center + width, bottom},
            {right - width, top, right, bottom}};
  }
  return {{left, top, left + width, bottom},
          {left + width + kToolbarToolGap, top, right - width - kToolbarToolGap, bottom},
          {right - width, top, right, bottom}};
}

RECT CaptureOverlay::PaletteCell(size_t index, bool fill) const {
  const RECT band = ThreeSliders() ? PropertyLayout(true).right : PropertyLayout(fill).middle;
  const LONG count = static_cast<LONG>(kPresetColors.size()) + (fill ? 2 : 1);
  const auto edge = [&](size_t i) { return band.left + static_cast<LONG>(i) * (band.right - band.left) / count; };
  return {edge(index), band.top + 3, edge(index + 1), band.bottom - 3};
}

RECT CaptureOverlay::ToolbarMoreColorRect() const { return PaletteCell(0, false); }
RECT CaptureOverlay::ToolbarPresetRect(size_t index) const { return PaletteCell(index + 1, false); }
RECT CaptureOverlay::ToolbarFillPresetRect(size_t index) const { return PaletteCell(index + 2, true); }
RECT CaptureOverlay::ToolbarFillMoreColorRect() const {
  return HasSizeControl() && ActiveShape() ? PaletteCell(1, true) : RECT{};
}

bool CaptureOverlay::HitTestToolbarMoreColor(POINT point) const {
  return const_cast<CaptureOverlay*>(this)->ActiveColor() && HasSizeControl() &&
         Contains(ToolbarMoreColorRect(), point);
}

bool CaptureOverlay::HitTestToolbarFillMoreColor(POINT point) const {
  const RECT rect = ToolbarFillMoreColorRect();
  return HasArea(rect, 1) && Contains(rect, point);
}

// The same endpoints drive painting and input. Logarithmic size controls
// spend most of their travel on common values without losing the old maxima.
float CaptureOverlay::SliderRange::ToRatio(float value) const {
  value = std::clamp(value, min, max);
  if (knee > min) {
    if (value <= knee) return kneeRatio * (value - min) / (knee - min);
    return kneeRatio + (1 - kneeRatio) * std::log(value / knee) / std::log(max / knee);
  }
  return logarithmic ? std::log(value / min) / std::log(max / min) : (value - min) / (max - min);
}

float CaptureOverlay::SliderRange::FromRatio(float ratio) const {
  ratio = std::clamp(ratio, 0.0f, 1.0f);
  if (knee > min) {
    if (ratio <= kneeRatio) return std::round(std::lerp(min, knee, ratio / kneeRatio));
    return std::round(knee * std::pow(max / knee, (ratio - kneeRatio) / (1 - kneeRatio)));
  }
  const float value = logarithmic ? min * std::pow(max / min, ratio) : std::lerp(min, max, ratio);
  return max == 1 ? std::round(value * 100) / 100 : std::round(value);
}

CaptureOverlay::SliderRange CaptureOverlay::RangeFor(PropertyAction action) const {
  if (action == PropertyAction::Size) {
    if (tool_ == Tool::Text) return {8, 256, true, 48, .65f};
    if (tool_ == Tool::MosaicBrush) return {4, 256, true};
    return {1, 128, true};
  }
  if (action == PropertyAction::MosaicStrength) {
    const auto* mosaic = ActiveMosaic();
    return (mosaic ? mosaic->style : config_.mosaicStyle) == MosaicStyle::Blur
               ? SliderRange{1, 64, true} : SliderRange{2, 128, true};
  }
  if (action == PropertyAction::MosaicFeather) return {0, 32, false};
  if (action == PropertyAction::CornerRadius) return {0, 128, true, 32, .60f};
  if (action == PropertyAction::OutlineWidth) return {1, 12, false};
  return {0, 1, false};
}

bool CaptureOverlay::SliderDisabled(PropertyAction action) const {
  return (action == PropertyAction::Curvature && !ActiveArrow().Curved()) ||
         (action == PropertyAction::OutlineWidth && !ActiveTextStyle()->outline);
}

bool CaptureOverlay::BeginSlider(POINT point) {
  const auto begin = [&](PropertyAction action, const RECT& bounds) {
    const RECT hit = slider::HitArea(bounds);
    if (!Contains(bounds, point)) return false;
    if (!Contains(hit, point)) return true;
    if (SliderDisabled(action)) return true;
    propertySliderDragging_ = action;
    sliderBounds_ = bounds;
    if (!longPreview_) BeginSettingPreview(point);
    SetCapture(hwnd_);
    UpdateSlider(point);
    return true;
  };
  if (HasSizeControl() && begin(PropertyAction::Size, PropertyLayout(false).left)) return true;
  for (const auto& button : PropertyButtons()) {
    if (button.slider && begin(button.action, button.rect)) return true;
  }
  return false;
}

void CaptureOverlay::UpdateSlider(POINT point) {
  const auto action = *propertySliderDragging_;
  const float ratio = slider::Ratio(sliderBounds_, point.x);
  SetSliderValue(action, RangeFor(action).FromRatio(ratio));
}

void CaptureOverlay::FinishSlider() {
  if (!propertySliderDragging_) return;
  propertySliderDragging_.reset();
  if (!selectedCommand_ && configChanged_) configChanged_();
}

void CaptureOverlay::SetSliderValue(PropertyAction action, float value) {
  switch (action) {
    case PropertyAction::CornerRadius: ActiveShape()->cornerRadius = value; break;
    case PropertyAction::Curvature: ActiveArrow().curvature = value; break;
    case PropertyAction::LineDensity: ActiveLineDensity() = value; break;
    case PropertyAction::Stabilization: ActiveStabilization() = value; break;
    case PropertyAction::OutlineWidth: ActiveTextStyle()->outlineWidth = value; break;
    case PropertyAction::Size: SetActiveSize(value); return;
    case PropertyAction::Opacity: SetActiveOpacity(value); return;
    case PropertyAction::FillOpacity: SetActiveFillOpacity(value); return;
    case PropertyAction::MosaicStrength: SetActiveMosaicStrength(value); return;
    case PropertyAction::MosaicFeather: SetActiveMosaicFeather(value); return;
    default: return;
  }
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

float CaptureOverlay::SliderValue(PropertyAction action) {
  switch (action) {
    case PropertyAction::CornerRadius: return ActiveShape()->cornerRadius;
    case PropertyAction::Curvature: return ActiveArrow().curvature;
    case PropertyAction::LineDensity: return ActiveLineDensity();
    case PropertyAction::Stabilization: return ActiveStabilization();
    case PropertyAction::OutlineWidth: return ActiveTextStyle()->outlineWidth;
    case PropertyAction::Size: return ActiveSize();
    case PropertyAction::Opacity: return ActiveOpacity();
    case PropertyAction::FillOpacity: return ActiveFillOpacity();
    case PropertyAction::MosaicStrength: return ActiveMosaicStrength();
    case PropertyAction::MosaicFeather: return ActiveMosaicFeather();
    default: return 0;
  }
}

bool CaptureOverlay::StepSlider(POINT point, int delta) {
  if (!editing_ || longCaptureMode_ || !Contains(ToolbarRect(), point)) return false;
  std::optional<PropertyAction> hit;
  if (HasSizeControl() && Contains(PropertyLayout(false).left, point)) hit = PropertyAction::Size;
  for (const auto& button : PropertyButtons())
    if (button.slider && Contains(button.rect, point)) hit = button.action;
  if (!hit) return false;
  if (SliderDisabled(*hit)) return true;
  if (wheelSlider_ != hit) sliderWheelDelta_ = 0;
  wheelSlider_ = hit;
  const int steps = slider::WheelSteps(sliderWheelDelta_, delta);
  if (steps) {
    const auto range = RangeFor(*hit);
    const float scale = range.max == 1 ? 100.f : 1.f;
    const float value = (std::round(SliderValue(*hit) * scale) + steps) / scale;
    SetSliderValue(*hit, std::clamp(value, range.min, range.max));
    if (longPreview_ && ActiveMosaic()) RebuildLongMosaicPixels();
    else if (!longPreview_ && (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle))
      BeginSettingPreview(lastCanvasPoint_, true);
  }
  return true;
}

void CaptureOverlay::DrawSlider(PropertyAction action, const RECT& rect) {
  const RECT track = slider::Track(rect);
  const float y = (rect.top + rect.bottom) * .5f;
  const float left = static_cast<float>(track.left);
  const float right = static_cast<float>(track.right);
  const bool percent = action == PropertyAction::LineDensity || action == PropertyAction::Opacity || action == PropertyAction::FillOpacity ||
                       action == PropertyAction::Stabilization || action == PropertyAction::Curvature;
  const bool disabled = SliderDisabled(action);
  const float value = SliderValue(action);
  const float x = std::lerp(left, right, RangeFor(action).ToRatio(value));
  const bool dragging = propertySliderDragging_ == action;
  const auto ink = D2D1::ColorF(.85f, .91f, .99f, disabled ? .45f : 1.f);
  const auto accent = disabled ? D2D1::ColorF(.36f, .43f, .51f, 1) : D2D1::ColorF(.43f, .80f, 1.0f, 1);
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.07f, .10f, .15f, .65f), &brush))) return;
  const auto row = D2D1::RoundedRect(ToD2D(rect), 7, 7);
  renderTarget_->FillRoundedRectangle(row, brush.Get());
  brush->SetColor(D2D1::ColorF(.29f, .35f, .43f, 1));
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect({left, y - 2, right, y + 2}, 2, 2), brush.Get());
  brush->SetColor(accent);
  if (x > left) renderTarget_->FillRoundedRectangle(D2D1::RoundedRect({left, y - 2, x, y + 2}, 2, 2), brush.Get());
  if (dragging) renderTarget_->DrawRoundedRectangle(row, brush.Get(), 1);
  brush->SetColor(ink);
  constexpr float thumb = slider::thumbRadius - .5f;
  renderTarget_->FillEllipse({{x, y}, thumb, thumb}, brush.Get());
  for (bool high : {false, true}) {
    const float cx = high ? right + 11 : left - 11;
    brush->SetColor(high ? accent : ink);
    if (action == PropertyAction::LineDensity) {
      if (high) renderTarget_->DrawLine({cx - 6, y}, {cx + 6, y}, brush.Get(), 2.f);
      else for (float offset : {-6.f, -1.f, 4.f})
        renderTarget_->DrawLine({cx + offset, y}, {cx + offset + 2, y}, brush.Get(), 2.f);
    } else if (action == PropertyAction::Curvature || action == PropertyAction::Stabilization) {
      PointF last{cx - 6, y};
      for (int i = 1; i <= 12; ++i) {
        const float wave = action == PropertyAction::Curvature ? (high ? 4.f : 0.f) * std::sin(i * .524f)
                          : high ? 2.f * std::sin(i * .524f) : (i % 4 == 1 ? -3.f : i % 4 == 3 ? 3.f : 0.f);
        PointF next{cx - 6 + i, y + wave};
        renderTarget_->DrawLine({last.x, last.y}, {next.x, next.y}, brush.Get(), 1.5f);
        last = next;
      }
    } else if (action == PropertyAction::CornerRadius) {
      const float r = high ? 5.f : 0.f;
      renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect({cx - 5, y - 5, cx + 5, y + 5}, r, r),
                                           brush.Get(), 1.5f);
    } else if (action == PropertyAction::Opacity || action == PropertyAction::FillOpacity) {
      const bool fill = action == PropertyAction::FillOpacity;
      const auto box = D2D1::RoundedRect({cx - 5, y - 5, cx + 5, y + 5}, 1.5f, 1.5f);
      const D2D1_ELLIPSE disc{{cx, y}, 5, 5};
      if (!high) {
        if (fill) renderTarget_->DrawRoundedRectangle(box, brush.Get(), 1.2f);
        else renderTarget_->DrawEllipse(disc, brush.Get(), 1.2f);
        renderTarget_->PushAxisAlignedClip({cx, y - 6, cx + 6, y + 6}, D2D1_ANTIALIAS_MODE_ALIASED);
        brush->SetOpacity(.55f);
      }
      if (fill) renderTarget_->FillRoundedRectangle(box, brush.Get());
      else renderTarget_->FillEllipse(disc, brush.Get());
      if (!high) {
        renderTarget_->PopAxisAlignedClip();
        brush->SetOpacity(1);
      }
    } else if (action == PropertyAction::OutlineWidth) {
      const float w = high ? 2.6f : 1.f;
      renderTarget_->DrawLine({cx - 5,y + 5}, {cx,y - 5}, brush.Get(), w);
      renderTarget_->DrawLine({cx,y - 5}, {cx + 5,y + 5}, brush.Get(), w);
      renderTarget_->DrawLine({cx - 3,y + 1}, {cx + 3,y + 1}, brush.Get(), w);
    } else if (action == PropertyAction::Size && tool_ == Tool::Text) {
      DrawText(L"A", {cx - 9, y - 12, cx + 9, y + 12}, high ? 17.0f : 11.0f,
               high ? accent : ink, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    } else if (action == PropertyAction::MosaicStrength || action == PropertyAction::MosaicFeather) {
      const int n = action == PropertyAction::MosaicStrength && high ? 2 : 3;
      const float cell = 12.0f / n;
      for (int col = 0; col < n; ++col) {
        if (action == PropertyAction::MosaicFeather && high) brush->SetOpacity(1 - col * .4f);
        for (int rowIndex = 0; rowIndex < n; ++rowIndex) {
          const float x0 = cx - 6 + col * cell, y0 = y - 6 + rowIndex * cell;
          renderTarget_->FillRectangle({x0, y0, x0 + cell - 1, y0 + cell - 1}, brush.Get());
        }
      }
      brush->SetOpacity(1);
    } else if (tool_ == Tool::MosaicBrush) {
      const float r = high ? 6.0f : 2.5f;
      renderTarget_->FillEllipse({{cx, y}, r, r}, brush.Get());
    } else {
      const float r = high ? 2.8f : .8f;
      renderTarget_->FillRoundedRectangle(D2D1::RoundedRect({cx - 6, y - r, cx + 6, y + r}, r, r), brush.Get());
    }
  }
  const auto label = std::to_wstring(std::lround(value * (percent ? 100 : 1))) + (percent ? L"%" : L"");
  DrawText(label, ToD2D(slider::ValueRect(rect)),
           11, ink, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_FONT_WEIGHT_MEDIUM);
}

void CaptureOverlay::DrawToolbar() {
  const RECT toolbar = ToolbarRect();
  EnsureToolbarBackdrop();
  ComPtr<ID2D1SolidColorBrush> shadow, background;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, .30f), &shadow);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.055f, .075f, .11f, toolbarBackdropBitmap_ ? .82f : .97f), &background);
  RECT shadowRect = toolbar;
  OffsetRect(&shadowRect, 0, 4);
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(shadowRect), 12, 12), shadow.Get());
  ComPtr<ID2D1RoundedRectangleGeometry> toolbarMask;
  ComPtr<ID2D1Layer> toolbarLayer;
  const bool useToolbarMask =
      SUCCEEDED(d2dFactory_->CreateRoundedRectangleGeometry(
          D2D1::RoundedRect(ToD2D(toolbar), 12, 12), &toolbarMask)) &&
      SUCCEEDED(renderTarget_->CreateLayer(nullptr, &toolbarLayer));
  if (useToolbarMask) {
    renderTarget_->PushLayer(D2D1::LayerParameters(ToD2D(toolbar), toolbarMask.Get()), toolbarLayer.Get());
  }
  if (toolbarBackdropBitmap_) {
    renderTarget_->DrawBitmap(toolbarBackdropBitmap_.Get(), ToD2D(toolbar), 1.0f,
                              D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(toolbar), 12, 12), background.Get());
  if (useToolbarMask) renderTarget_->PopLayer();
  background->SetColor(D2D1::ColorF(.70f, .81f, .96f, .31f));
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(toolbar), 12, 12), background.Get(), 1);
  if (!longCaptureMode_) {
    background->SetColor(D2D1::ColorF(.70f, .81f, .96f, .57f));
    for (float dx : {8.5f, 13.5f}) for (float dy : {-5.f, 0.f, 5.f})
      renderTarget_->FillEllipse({{toolbar.left + dx, toolbar.top + kToolbarSelectHeight * .5f + dy},
                                   1.25f, 1.25f}, background.Get());
  }
  if (longCaptureMode_) {
    if (scrollCapturing_) DrawCapturingBar(toolbar);
    else {
      DrawLongCaptureBar(toolbar);
      DrawBarUtilityButtons();
    }
    return;
  }
  const auto drawPalette = [&](const ColorSetting& current, bool fill) {
    // Match the sample to its meaning: ink outlines, solid fills and text.
    // Use the same shape and hit box for the custom color and all presets.
    const bool hollow = !fill && tool_ != Tool::Text;
    const bool square = tool_ == Tool::Rectangle;
    ComPtr<ID2D1SolidColorBrush> swatch, outline;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.9f, .95f, 1, 1), &outline);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &swatch);
    if (!swatch || !outline) return;
    const auto sample = [&](const RECT& rect, ID2D1Brush* color, bool selected, bool dark) {
      const float x = (rect.left + rect.right) * .5f, y = (rect.top + rect.bottom) * .5f;
      const auto box = [&](float r) {
        return D2D1::RoundedRect({x - r, y - r, x + r, y + r}, r * .36f, r * .36f);
      };
      const auto ring = [&](ID2D1Brush* brush, float r, float weight) {
        if (square) renderTarget_->DrawRoundedRectangle(box(r), brush, weight);
        else renderTarget_->DrawEllipse({{x,y}, r,r}, brush, weight);
      };
      const float r = std::min(7.f, (rect.right - rect.left) * .5f - 3.f);
      if (hollow) ring(color, r - 1.25f, 2.5f);
      else if (square) renderTarget_->FillRoundedRectangle(box(r), color);
      else renderTarget_->FillEllipse({{x,y}, r,r}, color);
      if (dark) {
        outline->SetOpacity(.45f);
        ring(outline.Get(), r + .25f, 1);
        if (hollow) ring(outline.Get(), r - 2.75f, 1);
        outline->SetOpacity(1);
      }
      if (selected && (!fill || ActiveFillOpacity() > 0)) ring(outline.Get(), r + 2, 1.25f);
    };
    bool presetSelected = false;
    for (size_t i = 0; i < kPresetColors.size(); ++i) {
      const bool selected = (current.rgba >> 8) == (kPresetColors[i] >> 8);
      presetSelected |= selected;
      swatch->SetColor(ColorFromSetting(ColorSetting{kPresetColors[i]}));
      sample(fill ? ToolbarFillPresetRect(i) : ToolbarPresetRect(i), swatch.Get(),
             selected, kPresetColors[i] == 0x111111FF);
    }
    const RECT more = fill ? ToolbarFillMoreColorRect() : ToolbarMoreColorRect();
    const D2D1_GRADIENT_STOP colors[] = {
        {0, D2D1::ColorF(0xFF5A5F)}, {.25f, D2D1::ColorF(0xFFCA28)},
        {.5f, D2D1::ColorF(0x42DC82)}, {.75f, D2D1::ColorF(0x4CB8FF)},
        {1, D2D1::ColorF(0xBD77FF)}};
    ComPtr<ID2D1GradientStopCollection> stops;
    ComPtr<ID2D1LinearGradientBrush> spectrum;
    const float y = (more.top + more.bottom) * .5f;
    if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(colors, ARRAYSIZE(colors), &stops)) &&
        SUCCEEDED(renderTarget_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({more.left + 3.0f, y}, {more.right - 3.0f, y}),
            stops.Get(), &spectrum))) {
      sample(more, spectrum.Get(), !presetSelected, false);
    } else {
      swatch->SetColor(ColorFromSetting(current));
      sample(more, swatch.Get(), !presetSelected, false);
    }
  };

  ComPtr<ID2D1SolidColorBrush> tileFill;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.11f, .14f, .19f, .95f), &tileFill);
  const auto drawFlatTile = [&](const RECT& rect, D2D1_COLOR_F fill, float radius) {
    const D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(ToD2D(rect), radius, radius);
    tileFill->SetColor(fill);
    renderTarget_->FillRoundedRectangle(tile, tileFill.Get());
  };

  for (size_t index = 0; index < toolButtons_.size(); ++index) {
    const auto& button = toolButtons_[index];
    const RECT item = ToolbarToolRect(index);
    const bool selected = button.tool == tool_ && !(longPreview_ && longPreviewStage_ == LongPreviewStage::Crop);
    const bool hover = !drawing_ && !toolbarDragging_ && Contains(item, currentPoint_);
    if (selected || hover) {
      drawFlatTile(item, selected ? D2D1::ColorF(.12f, .36f, .60f, 1)
                                 : D2D1::ColorF(.27f, .36f, .48f, .64f), 8);
      if (selected) {
        tileFill->SetColor(D2D1::ColorF(.43f, .80f, 1, .85f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(item), 8, 8), tileFill.Get(), 1);
      }
    }
    DrawToolIcon(button.tool, item, selected);
  }
  const RECT copy = ToolbarCopyRect();
  const RECT save = ToolbarSaveRect();
  ComPtr<ID2D1SolidColorBrush> separator;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.27f, .34f, .45f, .85f), &separator);
  const float divider = (IsBurstSession() ? copy : ToolbarLongEntryRect()).left - 7.f;
  renderTarget_->DrawLine({divider, copy.top + 4.f}, {divider, copy.bottom - 4.f}, separator.Get(), 1);
  if (longPreview_ && longPreviewStage_ == LongPreviewStage::Crop) {
    ComPtr<ID2D1SolidColorBrush> neutral;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.11f, .14f, .19f, .98f), &neutral);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(copy), 9, 9), neutral.Get());
    const D2D1_RECT_F copyArea = ToD2D(copy);
    const D2D1_RECT_F saveArea = ToD2D(save);
    DrawLongPreviewGlyph(2, {copyArea.left + 8.0f, copyArea.top + 8.0f,
                             copyArea.right - 8.0f, copyArea.bottom - 8.0f});
    DrawAccentPanel(saveArea, 9.0f);
    DrawLongPreviewGlyph(1, {saveArea.left + 8.0f, saveArea.top + 8.0f,
                             saveArea.right - 8.0f, saveArea.bottom - 8.0f});
  } else {
    ComPtr<ID2D1SolidColorBrush> copyBackground, saveBackground;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.10f, .33f, .25f, .98f), &copyBackground);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.10f, .28f, .48f, .98f), &saveBackground);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(copy), 9, 9), copyBackground.Get());
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(save), 9, 9), saveBackground.Get());
    DrawActionIcon(false, copy);
    DrawActionIcon(true, save);
  }
  if (longPreview_) {
    const RECT crop = ToolbarLongEntryRect();
    drawFlatTile(crop, longPreviewStage_ == LongPreviewStage::Crop
                           ? D2D1::ColorF(.12f, .55f, .95f, .95f)
                           : D2D1::ColorF(.11f, .14f, .19f, .95f), 9.0f);
    const D2D1_RECT_F cropArea = ToD2D(crop);
    DrawLongPreviewGlyph(0, {cropArea.left + 7.0f, cropArea.top + 7.0f,
                             cropArea.right - 7.0f, cropArea.bottom - 7.0f});
  } else if (!IsBurstSession()) {
    // Burst captures never show the long-capture entry (see HitLongEntry).
    const RECT longEntry = ToolbarLongEntryRect();
    DrawLongEntryPanel(ToD2D(longEntry), 9.0f);
    DrawLongCaptureGlyph(ToD2D(longEntry));
  }

  if (HasSizeControl()) {
    DrawSlider(PropertyAction::Size, PropertyLayout(false).left);
    if (const auto* color = ActiveColor()) drawPalette(*color, false);
    const auto row = PropertyLayout(true);
    const float y = (row.left.top + row.left.bottom) * .5f;
    const auto ink = D2D1::ColorF(.80f, .86f, .94f, 1);
    const auto caption = [&](const RECT& cell, std::wstring_view label) {
      DrawText(label, ToD2D(cell), 12, ink, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_FONT_WEIGHT_MEDIUM);
    };
    if (tool_ == Tool::Line) {
      RECT title = row.left;
      title.right = title.left + 72;
      caption(title, ActiveLineDensity() >= 1 ? L"实线" : L"虚线密度");
      ShapeCommand sample{ShapeKind::Line, {title.right + 8.f, y}, {row.left.right - 8.f, y}};
      sample.style.stroke = *ActiveStroke();
      sample.style.stroke.width = std::clamp(sample.style.stroke.width, 1.5f, 8.f);
      sample.style.stroke.opacity = std::max(.4f, sample.style.stroke.opacity);
      sample.lineDensity = ActiveLineDensity();
      DrawShape(renderTarget_.Get(), d2dFactory_.Get(), sample);
    } else if (tool_ == Tool::Pen) {
      RECT title = row.left;
      title.right = title.left + 72;
      caption(title, L"画笔防抖");
      PenCommand sample{{}, *ActiveStroke(), {}, ActiveStabilization()};
      sample.style.width = std::clamp(sample.style.width * .55f, 1.5f, 6.f);
      sample.style.opacity = std::max(.4f, sample.style.opacity);
      for (int i = 0; i <= 60; ++i) {
        const float x = std::lerp(title.right + 8.f, row.left.right - 8.f, i / 60.f);
        sample.points.push_back({x, y + std::sin(i * .21f) * 6 + std::sin(i * 2.1f) * 2.5f});
      }
      DrawPen(renderTarget_.Get(), d2dFactory_.Get(), sample);
    } else if (tool_ == Tool::Ellipse) {
      caption(row.left, L"椭圆填充");
    }
  }

  if ((tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle) &&
      (ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle) == MosaicStyle::Cover) {
    const auto row = PropertyLayout(false);
    const auto ink = D2D1::ColorF(0xb7c4d7);
    if (tool_ == Tool::MosaicRectangle) DrawText(L"矩形遮挡", ToD2D(row.left), 12, ink);
    DrawText(L"纯黑 · 不透明", ToD2D(row.right), 12, ink);
  }
  for (const PropertyButton& button : PropertyButtons()) {
    if (button.action == PropertyAction::FillToggle) {
      const auto& cell = button.rect;
      const float x = (cell.left + cell.right) * .5f, y = (cell.top + cell.bottom) * .5f;
      tileFill->SetColor(ActiveFillOpacity() > 0 ? D2D1::ColorF(.62f, .68f, .76f, 1)
                                                : D2D1::ColorF(.43f, .80f, 1, 1));
      renderTarget_->DrawEllipse({{x, y}, 6, 6}, tileFill.Get(), 1.4f);
      renderTarget_->DrawLine({x - 4, y + 4}, {x + 4, y - 4}, tileFill.Get(), 1.5f);
      continue;
    }
    if (button.action == PropertyAction::FillColor) {
      if (const auto* shape = ActiveShape()) drawPalette(shape->fill, true);
      continue;
    }
    if (const auto kind = ArrowChoice(button.action)) {
      const auto rect = button.rect;
      if (*kind == ArrowKind::Filled) {
        RECT group = PropertyLayout(true).left;
        drawFlatTile(group, D2D1::ColorF(.07f, .10f, .15f, .85f), 14);
      }
      const bool active = ActiveArrow().kind == *kind;
      RECT tile = rect;
      InflateRect(&tile, -2, -2);
      if (active) drawFlatTile(tile, D2D1::ColorF(.12f, .55f, .95f, .98f), 12);
      const float y = (rect.top + rect.bottom) * .5f;
      const float cx = (rect.left + rect.right) * .5f;
      ShapeCommand icon{ShapeKind::Arrow, {cx - 17.f, y}, {cx + 17.f, y}};
      icon.style.stroke = {{active ? 0xFFFFFFFFu : 0xC4D3E8FFu}, 1.65f, 1};
      icon.arrow = {*kind, .85f};
      DrawShape(renderTarget_.Get(), d2dFactory_.Get(), icon);
      continue;
    }
    if (button.slider) {
      DrawSlider(button.action, button.rect);
      continue;
    }
    bool enabled = false;
    const bool mosaic = button.action == PropertyAction::MosaicPixel ||
                        button.action == PropertyAction::MosaicBlur || button.action == PropertyAction::MosaicCover;
    const bool direction = button.action == PropertyAction::TextHorizontal || button.action == PropertyAction::TextVertical;
    if (mosaic || direction) {
      const auto style = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
      const bool active = mosaic ? button.action == (style == MosaicStyle::Cover ? PropertyAction::MosaicCover :
          style == MosaicStyle::Blur ? PropertyAction::MosaicBlur : PropertyAction::MosaicPixel)
          : ActiveTextStyle()->vertical == (button.action == PropertyAction::TextVertical);
      if (button.action == PropertyAction::MosaicPixel || button.action == PropertyAction::TextHorizontal) {
        RECT group = mosaic ? PropertyLayout(false).middle : PropertyLayout(true).left;
        if (direction) group.right = group.left + 2 * (group.right - group.left) / 3;
        drawFlatTile(group, D2D1::ColorF(.07f, .10f, .15f, .85f), 14);
      }
      RECT cell = button.rect;
      InflateRect(&cell, -2, -2);
      if (active) drawFlatTile(cell, D2D1::ColorF(.12f, .55f, .95f, .98f), 12);
      DrawText(button.label, ToD2D(cell), 12, D2D1::ColorF(.92f, .96f, 1, 1));
      continue;
    }
    if (button.action == PropertyAction::TextOutline)
      enabled = ActiveTextStyle()->outline;
    else if (button.action == PropertyAction::FrameToggle)
      enabled = config_.frameEnabled;
    else if (button.action == PropertyAction::FillToggle) {
      const ShapeSetting* shape = ActiveShape(); enabled = shape && shape->fillOpacity > 0.0f;
    }

    const float radius = 8.0f;
    if (button.pill) {
      drawFlatTile(button.rect, enabled ? D2D1::ColorF(.12f, .55f, .95f, .98f)
                                        : D2D1::ColorF(.11f, .14f, .19f, .98f), radius);
      if (!enabled) {
        ComPtr<ID2D1SolidColorBrush> outline;
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.29f, .35f, .44f, 1.0f), &outline);
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(button.rect), radius, radius), outline.Get(), 1.0f);
      }
      DrawText(button.label, ToD2D(button.rect), 12,
               enabled ? D2D1::ColorF(.98f, .99f, 1.0f, 1.0f)
                       : D2D1::ColorF(.77f, .83f, .92f, 1.0f));
    } else {
      drawFlatTile(button.rect, D2D1::ColorF(.11f, .14f, .19f, .98f), radius);
      DrawPropertyIcon(button.action, button.rect);
    }
  }
  // Utility layer last: nothing in the bar may cover the back/close pair.
  DrawBarUtilityButtons();
}

RECT CaptureOverlay::ToolbarLongEntryRect() const {
  const RECT copy = ToolbarCopyRect();
  const int x = copy.left - kToolbarToolGap - kToolbarToolSize;
  return {x, copy.top, x + kToolbarToolSize, copy.bottom};
}

RECT CaptureOverlay::ToolbarLongUpRect() const {
  const RECT toolbar = ToolbarRect();
  return {toolbar.left + kToolbarMargin, toolbar.top + kToolbarMargin,
          toolbar.left + kToolbarMargin + kToolbarToolSize,
          toolbar.top + kToolbarMargin + kToolbarToolSize};
}

RECT CaptureOverlay::ToolbarLongRightRect() const {
  const RECT up = ToolbarLongUpRect();
  return {up.right + 10, up.top, up.right + 10 + kToolbarToolSize, up.bottom};
}

RECT CaptureOverlay::ToolbarLongDownRect() const {
  const RECT right = ToolbarLongRightRect();
  return {right.right + 10, right.top, right.right + 10 + kToolbarLongWide, right.bottom};
}

RECT CaptureOverlay::ToolbarLongSubtitleRect() const {
  const RECT down = ToolbarLongDownRect();
  const RECT back = UtilityBackRect();
  return {down.right + 16, down.top, back.left - 12, down.bottom};
}

RECT CaptureOverlay::SubtitleStartRect(bool play) const {
  const RECT up = ToolbarLongUpRect();
  const LONG x = up.left + (play ? 0 : 94);
  return {x, up.top, x + (play ? 88 : 76), up.bottom};
}

RECT CaptureOverlay::ToolbarLongFinishRect() const {
  const RECT toolbar = ToolbarRect();
  return {toolbar.left + kToolbarMargin, toolbar.top + kToolbarMargin,
          toolbar.left + kToolbarMargin + kToolbarLongFinish,
          toolbar.top + kToolbarMargin + kToolbarToolSize};
}

RECT CaptureOverlay::ToolbarLongCancelRect() const {
  const RECT finish = ToolbarLongFinishRect();
  return {finish.right + 10, finish.top, finish.right + 10 + kToolbarToolSize, finish.bottom};
}

bool CaptureOverlay::HitLongEntry(POINT point) const {
  return !longPreview_ && !longCaptureMode_ && !IsBurstSession() &&
         Contains(ToolbarLongEntryRect(), point);
}

// Burst captures hold several frames: stitching the visible frame alone would
// silently drop the others, so the long-capture entry is removed entirely.
bool CaptureOverlay::IsBurstSession() const { return snapshots_.size() > 1; }

bool CaptureOverlay::HitLongDirection(ScrollDirection direction, POINT point) const {
  if (!longCaptureMode_ || scrollCapturing_ || subtitleSelecting_) return false;
  switch (direction) {
    case ScrollDirection::Up: return Contains(ToolbarLongUpRect(), point);
    case ScrollDirection::Right: return Contains(ToolbarLongRightRect(), point);
    case ScrollDirection::Down: return Contains(ToolbarLongDownRect(), point);
  }
  return false;
}

bool CaptureOverlay::HitLongFinish(POINT point) const {
  return longCaptureMode_ && scrollCapturing_ && Contains(ToolbarLongFinishRect(), point);
}

bool CaptureOverlay::HitLongCancel(POINT point) const {
  return longCaptureMode_ && scrollCapturing_ && Contains(ToolbarLongCancelRect(), point);
}

void CaptureOverlay::EnterLongCaptureMode() {
  if (scrollCapturing_ || IsBurstSession()) return;
  if (textEdit_) CommitTextInput();
  SaveToolbar(editorToolbar_);
  const RECT source = ToolbarRect();
  longCaptureMode_ = true;
  // Keep the back/close buttons anchored while the direction bar contracts.
  toolbarPositionSet_ = true;
  toolbarPosition_ = {source.right - kToolbarLongWidth, source.top};
  RECT collision{};
  const RECT compact = ToolbarRect();
  if (IntersectRect(&collision, &compact, &selection_)) toolbarPositionSet_ = false;
  selectedCommand_.reset();
  previewCommand_.reset();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::ExitLongCaptureMode() {
  if (scrollCapturing_) return;
  if (subtitleSelecting_) {
    subtitleSelecting_ = false;
    tooltipVisible_ = false;
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (longResumePending_) {
    document_.Clear();
    longResumePending_ = false;
    scrollPrevious_ = {};
    scrollImage_ = {};
  }
  longCaptureMode_ = false;
  RestoreToolbar(editorToolbar_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// Flat graphite panel for the long-capture entry, matching the original bar.
void CaptureOverlay::DrawLongEntryPanel(const D2D1_RECT_F& rect, float radius) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> fill, outline;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.11f, .14f, .19f, .96f), &fill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.29f, .36f, .46f, .80f), &outline);
  if (!fill || !outline) return;
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), fill.Get());
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), outline.Get(), 1.0f);
}

// Flat action panel for long-capture controls (the classic graphite treatment).
void CaptureOverlay::DrawAccentPanel(const D2D1_RECT_F& rect, float radius) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> fill, outline;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.11f, .14f, .19f, .96f), &fill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.29f, .36f, .46f, .80f), &outline);
  if (!fill || !outline) return;
  if (subtitleSelecting_ || subtitles_) {
    fill->SetColor(D2D1::ColorF(.10f, .39f, .76f, 1));
    outline->SetColor(D2D1::ColorF(.29f, .59f, .98f, .9f));
  }
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), fill.Get());
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), outline.Get(), 1.0f);
}

// Matte neutral companion for secondary long-capture controls.
void CaptureOverlay::DrawNeutralPanel(const D2D1_RECT_F& rect, float radius) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> fill, outline;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.11f, .14f, .19f, .96f), &fill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.29f, .36f, .46f, .80f), &outline);
  if (!fill || !outline) return;
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), fill.Get());
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), outline.Get(), 1.0f);
}

// White glyph shared by the long-capture toolbar entry and the primary capture
// buttons.  It mirrors assets/scroll-capture-icon.svg on a 24x24 grid: a tall
// content sheet and a simple down cue for continuing the capture while scrolling.
void CaptureOverlay::DrawLongCaptureGlyph(const D2D1_RECT_F& rect) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> white;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white))) return;
  // The stroke style must outlive the deferred draw calls below, so it is a
  // named local: a temporary ComPtr would leave the pen holding a freed style.
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), white.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::Toolbar(rect)};
  pen.Poly({{8,21}, {6,21}, {5,20}, {5,4}, {6,3}, {15,3}, {19,7}, {19,20},
            {18,21}, {16,21}}, 1.6f);
  pen.Poly({{15,3}, {15,7}, {19,7}}, 1.5f);
  pen.Line(12, 16, 12, 21);
  pen.Poly({{9.5f,18.5f}, {12,21}, {14.5f,18.5f}});
  white->SetColor(D2D1::ColorF(.47f, .83f, 1, 1));
  for (float y : {8.5f,11.0f,13.5f}) pen.Line(8.5f, y, 15.5f, y, 1.35f);
}

// Direction chevrons for the three scroll buttons: a bold open ">"-style
// wedge without a shaft, centered on the shared 24x24 design grid.
void CaptureOverlay::DrawScrollDirectionGlyph(ScrollDirection direction, const D2D1_RECT_F& rect) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> white;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white))) return;
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), white.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::For(rect)};
  switch (direction) {
    case ScrollDirection::Up:
      pen.Line(12, 18.5f, 12, 6.2f, 2.0f);
      pen.Line(7.5f, 10.8f, 12, 6.2f, 2.0f);
      pen.Line(12, 6.2f, 16.5f, 10.8f, 2.0f);
      break;
    case ScrollDirection::Right:
      pen.Line(5.5f, 12, 18, 12, 2.0f);
      pen.Line(13.4f, 7.5f, 18, 12, 2.0f);
      pen.Line(18, 12, 13.4f, 16.5f, 2.0f);
      break;
    case ScrollDirection::Down:
      pen.Line(12, 5.5f, 12, 17.8f, 2.0f);
      pen.Line(7.5f, 13.2f, 12, 17.8f, 2.0f);
      pen.Line(12, 17.8f, 16.5f, 13.2f, 2.0f);
      break;
  }
}

// Glyphs for the capturing bar: a bold rounded checkmark (finish) and a bold
// rounded cross (cancel) on the shared grid.
void CaptureOverlay::DrawLongActionGlyph(bool finish, const D2D1_RECT_F& rect) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> white;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white))) return;
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), white.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::For(rect)};
  if (finish) {
    pen.Line(6.75f, 12.75f, 10.25f, 16.25f, 2.2f);
    pen.Line(10.25f, 16.25f, 17.5f, 7.75f, 2.2f);
  } else {
    pen.Line(8, 8, 16, 16, 2.2f);
    pen.Line(16, 8, 8, 16, 2.2f);
  }
}

// Small white glyphs for the long-review bar, on the same 24x24 grid and
// stroke language as the capture bar.  Kind: 0 crop, 1 check, 2 cross.
void CaptureOverlay::DrawLongPreviewGlyph(int kind, const D2D1_RECT_F& rect) {
  const float width = rect.right - rect.left;
  const float height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return;
  ComPtr<ID2D1SolidColorBrush> white;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &white))) return;
  const ComPtr<ID2D1StrokeStyle> rounded = RoundCapStyle(d2dFactory_.Get());
  const GlyphPen pen{renderTarget_.Get(), white.Get(), rounded.Get(), d2dFactory_.Get(),
                     IconGrid::For(rect)};
  switch (kind) {
    case 0:  // crop: two overlapping L-guides
      pen.Line(6, 3, 6, 16, 1.8f);
      pen.Line(6, 16, 21, 16, 1.8f);
      pen.Line(18, 21, 18, 8, 1.8f);
      pen.Line(3, 8, 18, 8, 1.8f);
      break;
    case 1:  // check
      pen.Line(7, 12.5f, 10.5f, 16, 2.2f);
      pen.Line(10.5f, 16, 17.25f, 7.75f, 2.2f);
      break;
    default:  // cross
      pen.Line(8.25f, 8.25f, 15.75f, 15.75f, 2.2f);
      pen.Line(15.75f, 8.25f, 8.25f, 15.75f, 2.2f);
      break;
  }
}

void CaptureOverlay::DrawLongCaptureBar(const RECT& toolbar) {
  if (subtitleSelecting_) {
    const auto play = SubtitleStartRect(true), live = SubtitleStartRect(false);
    DrawAccentPanel(ToD2D(play), 8.f);
    DrawNeutralPanel(ToD2D(live), 8.f);
    DrawText(L"播放并采集", ToD2D(play), 13, D2D1::ColorF(1, 1, 1, 1));
    DrawText(L"已在播放", ToD2D(live), 13, D2D1::ColorF(.93f, .96f, 1, 1));
    DrawText(L"拖选字幕", D2D1::RectF(float(live.right + 4), float(live.top),
             float(toolbar.right - kUtilityWidth), float(live.bottom)),
             12, D2D1::ColorF(.73f, .81f, .92f, 1));
    return;
  }
  // The subtitle mode sits beside the three scroll directions.
  const RECT up = ToolbarLongUpRect();
  const RECT right = ToolbarLongRightRect();
  const RECT down = ToolbarLongDownRect();
  DrawNeutralPanel(ToD2D(up), 9.0f);
  DrawNeutralPanel(ToD2D(right), 9.0f);
  DrawAccentPanel(ToD2D(down), 9.0f);
  DrawScrollDirectionGlyph(ScrollDirection::Up, ToD2D(up));
  DrawScrollDirectionGlyph(ScrollDirection::Right, ToD2D(right));
  DrawScrollDirectionGlyph(ScrollDirection::Down, ToD2D(down));
  const RECT sub = ToolbarLongSubtitleRect();
  DrawNeutralPanel(ToD2D(sub), 9.f);
  ComPtr<ID2D1SolidColorBrush> ink;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.68f, .84f, 1, 1), &ink);
  const float x = (sub.left + sub.right) * .5f - 24, y = (sub.top + sub.bottom) * .5f;
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect({x, y - 6, x + 17, y + 6}, 2, 2), ink.Get(), 1.4f);
  renderTarget_->DrawLine({x + 3, y}, {x + 8, y}, ink.Get(), 1.4f);
  renderTarget_->DrawLine({x + 10, y}, {x + 14, y}, ink.Get(), 1.4f);
  renderTarget_->DrawLine({x + 3, y + 3}, {x + 14, y + 3}, ink.Get(), 1.4f);
  DrawText(L"字幕", {x + 21, float(sub.top), x + 51, float(sub.bottom)}, 13,
           D2D1::ColorF(.93f, .96f, 1, 1));
}

void CaptureOverlay::DrawCapturingBar(const RECT& toolbar) {
  // While capturing: a 2x-wide accent finish pill plus a square cancel.
  const RECT finish = ToolbarLongFinishRect();
  const RECT cancel = ToolbarLongCancelRect();
  DrawNeutralPanel(ToD2D(cancel), 9.0f);
  DrawAccentPanel(ToD2D(finish), 9.0f);
  DrawLongActionGlyph(true, ToD2D(finish));
  DrawLongActionGlyph(false, ToD2D(cancel));
  std::wstring hint = ScrollStatus();
  if (subtitles_ && scrollStop_ == ScrollStop::None && !scrollFinishPending_) {
    hint = subtitles_->Count() ? std::to_wstring(subtitles_->Count()) + L" 条" : L"等待字幕";
    hint += L" · 空格补录 · Enter 完成";
  }
  DrawText(hint,
           D2D1::RectF(static_cast<float>(cancel.right + 10), static_cast<float>(cancel.top),
                       static_cast<float>(toolbar.right - 10), static_cast<float>(cancel.bottom)),
           12.0f, D2D1::ColorF(.62f, .68f, .78f, 1), DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void CaptureOverlay::SelectSubtitleBand() {
  const int height = selection_.bottom - selection_.top;
  if (selection_.right - selection_.left < 32 || height < 16) return;
  subtitleSelecting_ = true;
  tooltipVisible_ = false;
  bandBottom_ = height - height / 24;
  bandTop_ = std::max(0, bandBottom_ - std::max(12, height / 5));
  RECT overlap{};
  const RECT toolbar = ToolbarRect();
  if (IntersectRect(&overlap, &toolbar, &selection_)) {
    toolbarPositionSet_ = true;
    toolbarPosition_ = {toolbar.left, selection_.top + 8};
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::DragSubtitleBand(POINT point) {
  const int height = selection_.bottom - selection_.top;
  const int y = std::clamp<int>(point.y - selection_.top, 0, height);
  constexpr int minimum = 8;
  switch (bandDrag_) {
    case BandDrag::Top: bandTop_ = std::min(y, bandBottom_ - minimum); break;
    case BandDrag::Bottom: bandBottom_ = std::max(y, bandTop_ + minimum); break;
    case BandDrag::Move: {
      const int shift = std::clamp(y - bandAnchor_, -bandBeforeTop_, height - bandBeforeBottom_);
      bandTop_ = bandBeforeTop_ + shift;
      bandBottom_ = bandBeforeBottom_ + shift;
      break;
    }
    case BandDrag::Draw:
      bandTop_ = std::min({y, bandAnchor_, height - minimum});
      bandBottom_ = std::max({y, bandAnchor_, bandTop_ + minimum});
      break;
    default: return;
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::DrawSubtitleBand() {
  const auto video = ToD2D(selection_);
  const float top = video.top + bandTop_, bottom = video.top + bandBottom_;
  const float mid = (video.left + video.right) * .5f;
  ComPtr<ID2D1SolidColorBrush> ink;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.02f, .04f, .09f, .56f), &ink);
  renderTarget_->FillRectangle({video.left, video.top, video.right, top}, ink.Get());
  renderTarget_->FillRectangle({video.left, bottom, video.right, video.bottom}, ink.Get());
  for (const float y : {top, bottom}) {
    ink->SetColor(D2D1::ColorF(.21f, .69f, 1.f, 1.f));
    renderTarget_->DrawLine({video.left, y}, {video.right, y}, ink.Get(), 2.f);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect({mid - 15, y - 3, mid + 15, y + 3}, 3, 3), ink.Get());
    ink->SetColor(D2D1::ColorF(1, 1, 1, 1));
    renderTarget_->DrawLine({mid - 10, y}, {mid + 10, y}, ink.Get(), 1.5f);
  }
  if (video.right - video.left < 80 || std::max(top - video.top, video.bottom - bottom) < 38) return;
  const float y = top - video.top >= 38 ? top - 34 : bottom + 8;
  const bool detailed = video.right - video.left >= 340 && !RangeDragging();
  const float half = detailed ? 162.f : 38.f;
  const D2D1_RECT_F badge{mid - half, y, mid + half, y + 24};
  ink->SetColor(D2D1::ColorF(.05f, .08f, .13f, .94f));
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(badge, 7, 7), ink.Get());
  std::wstring hint = std::to_wstring(bandBottom_ - bandTop_) + L" px";
  if (detailed) hint += L"    拖动边线调高度 · 拖动中间移动字幕区";
  DrawText(hint, badge, 12, D2D1::ColorF(.9f, .95f, 1, 1));
}

void CaptureOverlay::BeginSubtitleCapture(bool play) {
  if (!subtitleSelecting_ || scrollCapturing_ || bandDrag_ != BandDrag::None) return;
  subtitleSelecting_ = false;
  subtitles_.emplace(bandTop_, bandBottom_);
  subtitleManual_ = false;
  scrollRegion_ = selection_;
  OffsetRect(&scrollRegion_, snapshot_.virtualBounds.left, snapshot_.virtualBounds.top);
  scrollMaxRows_ = static_cast<int>(std::min<size_t>(kScrollMaxRows,
      kScrollMaxBytes / (4 * (scrollRegion_.right - scrollRegion_.left))));
  if (longResumePending_) document_.Clear();
  longResumePending_ = false;
  scrollImage_ = {};
  scrollPrevious_ = {};
  scrollProbe_ = {};
  scrollDirection_ = ScrollDirection::Down;
  scrollStop_ = ScrollStop::None;
  scrollStuckCount_ = 0;
  scrollFinishPending_ = false;
  tooltipVisible_ = false;
  scrollCapturing_ = true;
  RECT overlap{};
  const RECT toolbar = ToolbarRect();
  if (IntersectRect(&overlap, &toolbar, &selection_)) toolbarPositionSet_ = false;
  if (!ApplyScrollCaptureRegion() || !SetTimer(hwnd_, kScrollTimer, kScrollTickMs, nullptr)) {
    StopScrolling(ScrollStop::CaptureFailed);
    return;
  }
  subtitlePlayback_.reset();
  if (play) {
    // One opt-in client click, delivered only to the visible window at
    // the centre of the video. Never move the pointer or retry a toggle.
    POINT point{(scrollRegion_.left + scrollRegion_.right) / 2,
                (scrollRegion_.top + scrollRegion_.bottom) / 2};
    const POINT screen = point;
    const HWND target = WindowFromPoint(point);
    const HWND root = target ? GetAncestor(target, GA_ROOT) : nullptr;
    DWORD pid = 0;
    const DWORD thread = target ? GetWindowThreadProcessId(target, &pid) : 0;
    RECT client{};
    if (thread && pid != GetCurrentProcessId() && root &&
        target != GetDesktopWindow() && root != GetShellWindow() &&
        IsWindowEnabled(target) && ScreenToClient(target, &point) &&
        GetClientRect(target, &client) && PtInRect(&client, point)) {
      const auto position = MAKELPARAM(point.x, point.y);
      if (PostMessageW(target, WM_LBUTTONDOWN, MK_LBUTTON, position) &&
          PostMessageW(target, WM_LBUTTONUP, 0, position))
        subtitlePlayback_ = SubtitlePlayback{target, root, pid, thread, screen, point};
    }
  }
  SetFocus(hwnd_);
  scrollLastStep_ = std::chrono::steady_clock::now() - kSubtitleInterval;
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::SubtitleTick() {
  using namespace std::chrono_literals;
  if (subtitleFrame_.valid()) {
    if (subtitleFrame_.wait_for(0ms) != std::future_status::ready) return;
    auto frame = subtitleFrame_.get();
    if (frame.bgra.empty()) {
      if (scrollFinishPending_ || ++scrollStuckCount_ >= kScrollMaxStuckSteps)
        StopScrolling(ScrollStop::CaptureFailed);
      return;
    }
    scrollStuckCount_ = 0;
    ObserveSubtitleMotion(frame);
    const int oldHeight = scrollImage_.height;
    // If the toolbar must sit over fullscreen video, keep the unobscured
    // opening shot and refresh only its subtitle band until the first line.
    if (!oldHeight) {
      if (frame.height == bandBottom_) scrollProbe_ = std::move(frame);
      else if (scrollProbe_.height == bandBottom_ && scrollProbe_.stride == frame.stride)
        std::memcpy(scrollProbe_.bgra.data() + size_t(bandTop_) * frame.stride,
                    frame.bgra.data(), size_t(frame.height) * frame.stride);
      else return;
    }
    const auto update = subtitles_->Push(oldHeight ? frame : scrollProbe_, scrollImage_,
                                          scrollMaxRows_, subtitleManual_);
    subtitleManual_ = false;
    if (update == SubtitleUpdate::Limit) { StopScrolling(ScrollStop::Limit); return; }
    if (update == SubtitleUpdate::Added) {
      scrollProbe_ = {};
      RefreshScrollPreview(oldHeight);
      InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (scrollFinishPending_) { CommitScrollCapture(); return; }
    if (!oldHeight && !subtitleControlsInside_) {
      const RECT bar = ToolbarRect();
      RECT overlap{};
      if (IntersectRect(&overlap, &bar, &selection_)) ShowCaptureControls();
    }
  }
  const auto now = std::chrono::steady_clock::now();
  if (!subtitleManual_ && now - scrollLastStep_ < kSubtitleInterval) return;
  scrollLastStep_ = now;
  RECT region = scrollRegion_;
  region.bottom = region.top + bandBottom_;
  if (subtitles_->Count() || subtitleControlsInside_) region.top += bandTop_;
  // One outstanding read at most. HDR conversion can take longer than a
  // sample interval and must not stall input or build up a queue of frames.
  subtitleFrame_ = std::async(std::launch::async, [region] {
    DesktopSnapshot pixels;
    std::wstring error;
    if (!CaptureScreenRegion(region, pixels, error) ||
        pixels.width != region.right - region.left || pixels.height != region.bottom - region.top)
      return CroppedImage{};
    return CroppedImage{pixels.width, pixels.height, pixels.bgraStride, std::move(pixels.bgra)};
  });
}

// A player may ignore a posted click or the user may pause it manually.
// Only toggle back after observing recent motion in the same video band.
void CaptureOverlay::ObserveSubtitleMotion(const CroppedImage& frame) {
  if (!subtitlePlayback_) return;
  const int height = bandBottom_ - bandTop_;
  if (height <= 0 || frame.height < height || frame.width <= 0 ||
      frame.stride < frame.width * 4 || frame.bgra.size() < size_t(frame.height) * frame.stride) return;
  auto& playback = *subtitlePlayback_;
  int changed = 0;
  for (int y = 0; y < 12; ++y) {
    const int row = frame.height - height + (2 * y + 1) * height / 24;
    for (int x = 0; x < 64; ++x) {
      const int col = (2 * x + 1) * frame.width / 128;
      const auto* p = frame.bgra.data() + size_t(row) * frame.stride + 4 * col;
      const uint8_t luma = static_cast<uint8_t>((p[0] + 2 * p[1] + p[2]) / 4);
      auto& sample = playback.samples[y * 64 + x];
      if (std::abs(sample - luma) > 6) ++changed;
      sample = luma;
    }
  }
  if (playback.sampled && changed >= 8) playback.motion = std::chrono::steady_clock::now();
  playback.sampled = true;
}

void CaptureOverlay::PauseSubtitlePlayback() {
  const auto playback = std::exchange(subtitlePlayback_, std::nullopt);
  if (!playback || playback->motion == std::chrono::steady_clock::time_point{} ||
      std::chrono::steady_clock::now() - playback->motion > std::chrono::milliseconds(1200)) return;
  // Never send a system media key or follow a different window under the
  // mouse. Revalidate both the identity and the original client position.
  const HWND target = playback->target;
  DWORD pid = 0;
  RECT client{};
  POINT point = playback->screen;
  if (WindowFromPoint(point) != target || GetAncestor(target, GA_ROOT) != playback->root ||
      GetWindowThreadProcessId(target, &pid) != playback->thread || pid != playback->process ||
      !IsWindowVisible(target) || !IsWindowEnabled(target) || !ScreenToClient(target, &point) ||
      point.x != playback->client.x || point.y != playback->client.y ||
      !GetClientRect(target, &client) || !PtInRect(&client, point)) return;
  const auto position = MAKELPARAM(point.x, point.y);
  if (PostMessageW(target, WM_LBUTTONDOWN, MK_LBUTTON, position))
    PostMessageW(target, WM_LBUTTONUP, 0, position);
}

void CaptureOverlay::EndSubtitleCapture() {
  PauseSubtitlePlayback();
  subtitles_.reset();
  subtitleFrame_ = {};
  subtitleControlsInside_ = false;
  subtitleManual_ = false;
}

void CaptureOverlay::ShowCaptureControls() {
  // Wait for a clean opening shot before placing controls over fullscreen video.
  if (!subtitles_ || (!subtitles_->Count() && scrollProbe_.bgra.empty() &&
                      scrollStop_ == ScrollStop::None)) return;
  const RECT bar = ToolbarRect();
  RECT overlap{};
  if (IntersectRect(&overlap, &bar, &selection_)) {
    const LONG height = bar.bottom - bar.top;
    const LONG top = selection_.top + bandTop_, bottom = selection_.top + bandBottom_;
    if (bar.bottom > top && bar.top < bottom) {
      toolbarPositionSet_ = true;
      toolbarPosition_ = {bar.left, bandTop_ >= height + 4 ? top - height - 4 : bottom + 4};
    }
  }
  subtitleControlsInside_ = true;
  ApplyScrollCaptureRegion();
}

void CaptureOverlay::BeginScrollCapture(ScrollDirection direction) {
  if (scrollCapturing_ || !HasArea(selection_)) return;
  const int frameWidth = selection_.right - selection_.left;
  const int frameHeight = selection_.bottom - selection_.top;
  if (frameWidth < kScrollMinFrameWidth || frameHeight < kScrollMinFrameHeight) return;
  if (textEdit_) CommitTextInput();
  selectedCommand_.reset();
  previewCommand_.reset();

  const RECT region{selection_.left + snapshot_.virtualBounds.left,
                    selection_.top + snapshot_.virtualBounds.top,
                    selection_.right + snapshot_.virtualBounds.left,
                    selection_.bottom + snapshot_.virtualBounds.top};
  // A horizontal panorama is wider than its viewport. Resume against the
  // original viewport, not the growing output dimensions.
  const bool resume = longResumePending_ && direction == scrollDirection_ &&
                      EqualRect(&region, &scrollRegion_) && !scrollImage_.bgra.empty() &&
                      scrollPrevious_.width == frameWidth && scrollPrevious_.height == frameHeight;
  if (!resume) {
    if (longResumePending_) document_.Clear();
    scrollPrevious_ = {};
    scrollLastShift_ = 0;
    scrollImage_ = CropStitchedPixels(snapshot_.bgra.data(), snapshot_.width, snapshot_.height,
                                      snapshot_.bgraStride, selection_.left, selection_.top,
                                      selection_.right, selection_.bottom);
  }
  longResumePending_ = resume;
  scrollDirection_ = direction;
  scrollRegion_ = region;
  scrollTarget_ = nullptr;
  scrollFirstStep_ = true;
  scrollFinishPending_ = false;
  scrollStop_ = ScrollStop::None;
  scrollStuckCount_ = scrollSettleWaits_ = 0;
  scrollProbe_ = {};
  const int bytesPerUnit = (direction == ScrollDirection::Right ? frameHeight : frameWidth) * 4;
  scrollMaxRows_ = static_cast<int>(std::min<long long>(
      kScrollMaxRows, static_cast<long long>(kScrollMaxBytes / std::max(1, bytesPerUnit))));
  RefreshScrollPreview();

  // Keep the bar out of the live capture area: everything inside the selection
  // becomes a hole in the overlay window (see ApplyScrollCaptureRegion), so a
  // toolbar parked over the selection would vanish and be stitched into the
  // image.  Reset to automatic placement when it overlaps.
  RECT overlap{};
  const RECT toolbarRect = ToolbarRect();
  if (IntersectRect(&overlap, &toolbarRect, &selection_)) toolbarPositionSet_ = false;

  // The overlay keeps its fullscreen shape and never touches the mouse: the
  // selection is cut out of the window region so the live page shows through,
  // stays directly clickable/scrollable by the user, and can be captured via
  // BitBlt; the bar stays visible and a thumbnail preview grows beside the
  // selection.
  scrollCapturing_ = true;
  if (!ApplyScrollCaptureRegion() || !SetTimer(hwnd_, kScrollTimer, kScrollTickMs, nullptr)) {
    StopScrolling(ScrollStop::CaptureFailed);
    return;
  }
  SetFocus(hwnd_);
  scrollLastStep_ = std::chrono::steady_clock::now();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// Cut the selection out of the overlay window: the live page beneath shows
// through the hole, receives real mouse input, and CaptureScreenRegion grabs
// it instead of the frozen snapshot painted elsewhere.
bool CaptureOverlay::ApplyScrollCaptureRegion() {
  if (!hwnd_ || !HasArea(selection_)) return false;
  HRGN whole = CreateRectRgn(0, 0, snapshot_.width, snapshot_.height);
  HRGN hole = CreateRectRgn(selection_.left, selection_.top, selection_.right, selection_.bottom);
  const bool cut = whole && hole && CombineRgn(whole, whole, hole, RGN_DIFF) != ERROR;
  if (hole) DeleteObject(hole);
  if (cut && subtitleControlsInside_) {
    const RECT bar = ToolbarRect();
    RECT band{selection_.left, selection_.top + bandTop_, selection_.right, selection_.top + bandBottom_};
    RECT overlap{};
    if (!IntersectRect(&overlap, &bar, &band)) {
      if (HRGN controls = CreateRoundRectRgn(bar.left, bar.top, bar.right + 1, bar.bottom + 1, 20, 20)) {
        CombineRgn(whole, whole, controls, RGN_OR);
        DeleteObject(controls);
      }
    }
  }
  if (cut && SetWindowRgn(hwnd_, whole, TRUE)) return true;  // window owns the region
  if (whole) DeleteObject(whole);
  return false;
}

void CaptureOverlay::ResetScrollCaptureRegion() {
  if (hwnd_) SetWindowRgn(hwnd_, nullptr, TRUE);
}

const wchar_t* CaptureOverlay::ScrollStatus() const {
  switch (scrollStop_) {
    case ScrollStop::Stationary: return L"页面已停 · Enter 完成";
    case ScrollStop::Alignment: return L"未能对齐 · Enter 保留已截部分";
    case ScrollStop::Limit: return L"已达上限 · Enter 完成";
    case ScrollStop::CaptureFailed: return L"采集中断 · Enter 保留已截部分";
    default: return scrollFinishPending_ ? L"正在完成拼接…" : L"Enter 完成 · Esc 取消";
  }
}

void CaptureOverlay::StopScrolling(ScrollStop reason) {
  scrollStop_ = reason;
  KillTimer(hwnd_, kScrollTimer);
  scrollProbe_ = {};
  if (subtitles_) {
    PauseSubtitlePlayback();
    ShowCaptureControls();
  }
  if (scrollFinishPending_) CommitScrollCapture();
  else InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::ScrollTick() {
  if (!scrollCapturing_ || scrollStop_ != ScrollStop::None) return;
  if (subtitles_) { SubtitleTick(); return; }
  const auto now = std::chrono::steady_clock::now();
  const float speed = std::clamp(config_.scrollSpeed, .1f, 4.f);
  const auto delay = std::chrono::milliseconds(static_cast<int>(kScrollStepMs / speed));
  if (!scrollFirstStep_ && now - scrollLastStep_ < delay) return;

  DesktopSnapshot captured;
  std::wstring error;
  if (!CaptureScreenRegion(scrollRegion_, captured, error) ||
      captured.width != scrollRegion_.right - scrollRegion_.left ||
      captured.height != scrollRegion_.bottom - scrollRegion_.top) {
    if (++scrollStuckCount_ >= kScrollMaxStuckSteps) StopScrolling(ScrollStop::CaptureFailed);
    return;
  }
  CroppedImage frame{captured.width, captured.height, captured.bgraStride, std::move(captured.bgra)};
  // Probe on consecutive ticks, never Sleep on the overlay thread. Restart
  // the stability check on every wheel, including pages with animated areas.
  if (scrollProbe_.bgra.empty()) {
    scrollProbe_ = std::move(frame);
    return;
  }
  if (FramesDiffer(scrollProbe_.bgra.data(), scrollProbe_.stride, frame.bgra.data(),
                   frame.stride, frame.width, frame.height)) {
    scrollProbe_ = std::move(frame);
    if (++scrollSettleWaits_ >= kScrollMaxSettleWaits) StopScrolling(ScrollStop::Alignment);
    return;
  }

  if (scrollPrevious_.bgra.empty()) {
    // Use the live, settled page after cutting out the overlay. The frozen
    // desktop may be several seconds old, especially after switching directions.
    scrollImage_ = frame;
    scrollPrevious_ = std::move(frame);
    RefreshScrollPreview();
  } else {
    const int dirtyFrom = std::max(0, scrollImage_.height - frame.height);
    const auto match = StitchScrollFrame(scrollImage_, scrollPrevious_, frame, scrollDirection_,
                                         {scrollLastShift_}, scrollMaxRows_);
    if (match.limitReached) { StopScrolling(ScrollStop::Limit); return; }
    if (match.confident) {
      if (longResumePending_ && scrollDirection_ == ScrollDirection::Up)
        document_.Translate(0, static_cast<float>(match.shift));
      scrollLastShift_ = match.shift;
      scrollPrevious_ = std::move(frame);
      RefreshScrollPreview(dirtyFrom);
    } else if (!(scrollFirstStep_ && match.identical)) {
      // Keep the last trusted viewport and retry without sending another
      // wheel. Otherwise an ambiguous step can skip an entire page.
      scrollProbe_ = std::move(frame);
      if (++scrollStuckCount_ >= kScrollMaxStuckSteps)
        StopScrolling(match.identical ? ScrollStop::Stationary : ScrollStop::Alignment);
      return;
    }
  }
  scrollFirstStep_ = false;
  scrollProbe_ = {};
  scrollStuckCount_ = scrollSettleWaits_ = 0;
  if (scrollFinishPending_) { CommitScrollCapture(); return; }
  if (!SendScrollWheel()) { StopScrolling(ScrollStop::CaptureFailed); return; }
  scrollLastStep_ = std::chrono::steady_clock::now();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::RefreshScrollPreview(int dirtyFrom) {
  switch (scrollDirection_) {
    case ScrollDirection::Down: UpdateScrollPreviewTail(dirtyFrom); break;
    case ScrollDirection::Up: UpdateScrollPreviewHead(); break;
    case ScrollDirection::Right: UpdateScrollPreviewFull(); break;
  }
}

ComPtr<ID2D1Bitmap> CaptureOverlay::EnsureScrollPreviewBitmap(int width, int height) {
  if (width <= 0 || height <= 0 || !renderTarget_) return nullptr;
  if (scrollPreviewBitmap_ && scrollPreviewWidth_ == width && scrollPreviewHeight_ == height)
    return scrollPreviewBitmap_;
  const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  ComPtr<ID2D1Bitmap> bitmap;
  if (FAILED(renderTarget_->CreateBitmap(D2D1::SizeU(static_cast<UINT>(width),
                                                     static_cast<UINT>(height)),
                                         nullptr, 0, properties, &bitmap))) {
    return nullptr;
  }
  scrollPreviewBitmap_ = std::move(bitmap);
  scrollPreviewWidth_ = width;
  scrollPreviewHeight_ = height;
  return scrollPreviewBitmap_;
}

void CaptureOverlay::UpdateScrollPreviewTail(int appendedFrom) {
  if (!renderTarget_ || scrollImage_.width <= 0 || scrollImage_.height <= 0) return;
  // Downward captures: the texture holds a fixed tail window of the stitched
  // image so the capture can grow past the GPU's maximum bitmap size.
  const int capacity = std::clamp<int>(static_cast<int>(renderTarget_->GetMaximumBitmapSize()),
                                       1, kScrollPreviewRows);
  if (!EnsureScrollPreviewBitmap(scrollImage_.width, capacity)) return;
  const int rows = std::min(scrollImage_.height, capacity);
  const int offset = scrollImage_.height - rows;
  // When the window slides forward the whole texture is stale, not just the
  // newly appended rows.
  const int copyFrom = offset != scrollPreviewOffset_ ? offset
                                                      : std::max(offset, appendedFrom);
  scrollPreviewOffset_ = offset;
  if (copyFrom >= scrollImage_.height) return;
  D2D1_RECT_U destination{0, static_cast<UINT>(copyFrom - offset), static_cast<UINT>(scrollImage_.width),
                          static_cast<UINT>(rows)};
  scrollPreviewBitmap_->CopyFromMemory(&destination,
                                       scrollImage_.bgra.data() +
                                           static_cast<size_t>(scrollImage_.stride) * copyFrom,
                                       scrollImage_.stride);
}

void CaptureOverlay::UpdateScrollPreviewHead() {
  if (!renderTarget_ || scrollImage_.width <= 0 || scrollImage_.height <= 0) return;
  // Upward captures grow at the head: the texture keeps the leading rows.
  const int capacity = std::clamp<int>(static_cast<int>(renderTarget_->GetMaximumBitmapSize()),
                                       1, kScrollPreviewRows);
  if (!EnsureScrollPreviewBitmap(scrollImage_.width, capacity)) return;
  const int rows = std::min(scrollImage_.height, capacity);
  scrollPreviewOffset_ = 0;
  D2D1_RECT_U destination{0, 0, static_cast<UINT>(scrollImage_.width), static_cast<UINT>(rows)};
  scrollPreviewBitmap_->CopyFromMemory(&destination, scrollImage_.bgra.data(), scrollImage_.stride);
}

void CaptureOverlay::UpdateScrollPreviewFull() {
  if (!renderTarget_ || scrollImage_.width <= 0 || scrollImage_.height <= 0) return;
  // Rightward captures: the image grows horizontally, so the texture mirrors
  // the whole stitched area, keeping only the trailing columns when the width
  // would exceed the GPU's maximum bitmap size.
  const int maxWidth = static_cast<int>(renderTarget_->GetMaximumBitmapSize());
  const int width = std::min(scrollImage_.width, maxWidth);
  if (!EnsureScrollPreviewBitmap(width, scrollImage_.height)) return;
  const int columnOffset = scrollImage_.width - width;
  scrollPreviewOffset_ = columnOffset;
  D2D1_RECT_U destination{0, 0, static_cast<UINT>(width), static_cast<UINT>(scrollImage_.height)};
  scrollPreviewBitmap_->CopyFromMemory(&destination,
                                       scrollImage_.bgra.data() +
                                           static_cast<size_t>(columnOffset) * 4,
                                       scrollImage_.stride);
}

// The window below the selection center receives the wheel.  The overlay is a
// hole there, so WindowFromPoint normally returns the live page directly; the
// EnumWindows fallback covers windows whose region still covers the anchor
// (e.g. after the user dragged the bar back over the selection).
HWND CaptureOverlay::FindScrollTarget(POINT point) const {
  HWND found = WindowFromPoint(point);
  if (found && GetAncestor(found, GA_ROOT) != hwnd_) return found;
  struct Context {
    POINT point;
    HWND self;
    HWND result;
  } context{point, hwnd_, nullptr};
  EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
    auto* context = reinterpret_cast<Context*>(parameter);
    if (window == context->self || !IsWindowVisible(window)) return TRUE;
    RECT bounds{};
    if (!GetWindowRect(window, &bounds)) return TRUE;
    if (!PtInRect(&bounds, context->point)) return TRUE;
    context->result = window;
    return FALSE;  // first hit wins: EnumWindows walks top-to-bottom
  }, reinterpret_cast<LPARAM>(&context));
  return context.result;
}

bool CaptureOverlay::SendScrollWheel() {
  // Post the wheel straight to the window under the capture anchor; the
  // overlay keeps keyboard focus (Enter/Esc), so delivery must not depend on
  // the OS "scroll inactive windows" setting, which would otherwise route
  // SendInput wheels to the focused overlay itself.  The mouse is never moved
  // or captured — the user stays in full control.
  const POINT anchor{(scrollRegion_.left + scrollRegion_.right) / 2,
                     (scrollRegion_.top + scrollRegion_.bottom) / 2};
  UINT message = WM_MOUSEWHEEL;
  SHORT delta = -WHEEL_DELTA;  // scroll content up => reveal lower content
  if (scrollDirection_ == ScrollDirection::Up) {
    delta = WHEEL_DELTA;
  } else if (scrollDirection_ == ScrollDirection::Right) {
    message = WM_MOUSEHWHEEL;
    delta = WHEEL_DELTA;
  }
  HWND target = FindScrollTarget(anchor);
  if (!target) return false;
  const HWND root = GetAncestor(target, GA_ROOT);
  if (!root || (scrollTarget_ && scrollTarget_ != root)) return false;
  scrollTarget_ = root;
  return PostMessageW(target, message, MAKEWPARAM(0, static_cast<WORD>(delta)),
                      MAKELPARAM(anchor.x, anchor.y)) != FALSE;
}

void CaptureOverlay::FinishScrollCapture() {
  if (!scrollCapturing_) return;
  if (subtitles_) {
    if (scrollStop_ == ScrollStop::None && (subtitleFrame_.valid() || subtitleManual_)) {
      scrollFinishPending_ = true;
      InvalidateRect(hwnd_, nullptr, FALSE);
      return;
    }
    // Finishing never forces an unverified frame into the output. Space
    // is the explicit escape hatch for stylized text the detector missed.
    CommitScrollCapture();
    return;
  }
  if (scrollStop_ != ScrollStop::None) { CommitScrollCapture(); return; }
  // Finish the outstanding step before opening the editor. No new wheel
  // is issued after Enter, even when the target is still smooth-scrolling.
  scrollFinishPending_ = true;
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::CommitScrollCapture() {
  scrollFinishPending_ = false;
  scrollProbe_ = {};
  KillTimer(hwnd_, kScrollTimer);
  if (scrollImage_.height <= 0 || scrollImage_.width <= 0 || scrollImage_.bgra.empty()) {
    // Nothing stitchable: restore the window and stay on the direction bar.
    CancelScrollCapture();
    return;
  }
  scrollCapturing_ = false;
  subtitleRowCount_ = subtitles_ ? subtitles_->Count() : 0;
  EndSubtitleCapture();
  ResetScrollCaptureRegion();
  longCaptureResult_ = std::make_shared<LongCaptureImage>(std::move(scrollImage_));
  scrollImage_ = {};
  scrollPreviewBitmap_.Reset();
  scrollPreviewWidth_ = 0;
  scrollPreviewHeight_ = 0;
  scrollPreviewOffset_ = 0;
  SaveToolbar(captureToolbar_);
  const RECT source = ToolbarRect();
  longCaptureMode_ = false;
  toolbarPositionSet_ = true;
  toolbarPosition_ = {source.right - ToolbarNormalWidth(), source.top};
  // Ending the capture only closes the stitching session: the result is
  // presented in a preview float window where it can be cropped, annotated,
  // decorated and either exported or sent back for another pass.
  EnterLongPreview();
}

void CaptureOverlay::CancelScrollCapture() {
  if (!scrollCapturing_) return;
  KillTimer(hwnd_, kScrollTimer);
  scrollCapturing_ = false;
  subtitleSelecting_ = subtitles_.has_value();
  EndSubtitleCapture();
  scrollStop_ = ScrollStop::None;
  scrollFinishPending_ = false;
  scrollProbe_ = {};
  scrollPrevious_ = {};
  scrollImage_ = {};
  if (longResumePending_) document_.Clear();
  longResumePending_ = false;
  scrollPreviewBitmap_.Reset();
  scrollPreviewWidth_ = 0;
  scrollPreviewHeight_ = 0;
  scrollPreviewOffset_ = 0;
  ResetScrollCaptureRegion();
  // Return to the previous step, retaining the selected subtitle band.
  longCaptureMode_ = true;
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// ---------- Post-capture long-screenshot review (bar stays the bar) ----------

void CaptureOverlay::EnterLongPreview() {
  if (!longCaptureResult_) return;
  ResetScrollCaptureRegion();
  // A fresh capture starts from a clean sheet; only a pass resumed after
  // "back to bar" keeps the annotations recorded against the parked image.
  if (!longResumePending_) document_.Clear();
  selectedCommand_.reset();
  commandAdjustment_ = SelectionAdjustment::None;
  commandBeforeAdjust_.reset();
  longMosaicBase_.clear();
  if (longResumePending_ && (document_.CanRedo() ||
      std::any_of(document_.Commands().begin(), document_.Commands().end(),
          [](const EditCommand& item) { return std::holds_alternative<MosaicCommand>(item); }))) {
    longMosaicBase_ = longCaptureResult_->bgra;
    ApplyMosaics(longCaptureResult_->bgra, longCaptureResult_->width, longCaptureResult_->height,
                 longCaptureResult_->stride, document_.Commands());
  }
  // Lock the preview viewport to the monitor the user is looking at right now
  // (the cursor was over the capturing region when finish was hit).  Tracking
  // it every frame would let a wandering cursor drag the preview off-screen.
  longPreviewViewport_ = ResolveLongPreviewMonitorRect();
  longPreview_ = true;
  longPreviewStage_ = LongPreviewStage::View;
  longPreviewScroll_ = 0.0f;
  longThumbDragging_ = false;
  longThumbGrabOffset_ = 0.0f;
  tool_ = Tool::Pen;
  textPlacementReleasePending_ = false;
  longPreviewDrag_ = LongPreviewDrag::None;
  longCropChanged_ = false;
  longResumePending_ = false;
  longCrop_ = {0.0f, 0.0f, static_cast<float>(longCaptureResult_->width),
               static_cast<float>(longCaptureResult_->height)};
  // No crop applied yet: every pixel of the stitched image is "active".
  longCropApplied_ = longCrop_;
  longCropAppliedValid_ = true;
  longPreviewTiles_.clear();
  EnsureLongPreviewTiles();
  longPreviewProgress_ = 0.0f;
  longPreviewAnimating_ = true;
  longPreviewAnimStart_ = std::chrono::steady_clock::now();
  longPreviewStageProgress_ = 0.0f;
  longPreviewStageAnimStart_ = longPreviewAnimStart_;
  // Preserve the source anchor unless it would cover the delete gutter.
  if (subtitleRowCount_) {
    const auto first = SubtitleDeleteRect(0);
    const auto toolbar = ToolbarRect();
    const LONG width = toolbar.right - toolbar.left;
    if (first.right > toolbar.left && first.left < toolbar.right &&
        first.left - width - 8 >= longPreviewViewport_.left) {
      toolbarPosition_ = {first.left - width - 8, toolbar.top};
      toolbarPositionSet_ = true;
    }
  }
  SetTimer(hwnd_, kLongPreviewTimer, 16, nullptr);
  SetFocus(hwnd_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// Single driver for both easings: the window entrance and the active stage
// transition share one 16 ms timer that stops itself once both complete.
void CaptureOverlay::AdvanceLongPreviewAnimation() {
  if (!longPreview_) { KillTimer(hwnd_, kLongPreviewTimer); return; }
  const auto now = std::chrono::steady_clock::now();
  const float windowT = std::clamp(
      std::chrono::duration<float>(now - longPreviewAnimStart_).count() /
          (kLongPreviewAnimMs / 1000.0f), 0.0f, 1.0f);
  longPreviewProgress_ = windowT;
  const float stageT = std::clamp(
      std::chrono::duration<float>(now - longPreviewStageAnimStart_).count() /
          (kLongPreviewStageMs / 1000.0f), 0.0f, 1.0f);
  longPreviewStageProgress_ = stageT;
  if (windowT >= 1.0f && stageT >= 1.0f) {
    longPreviewAnimating_ = false;
    KillTimer(hwnd_, kLongPreviewTimer);
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// Every stage switch funnels through here so View/Crop/Annotate changes get
// the same non-linear ease as the window entrance.
void CaptureOverlay::BeginLongPreviewStage(LongPreviewStage stage) {
  if (!longPreview_ || longPreviewStage_ == stage) return;
  if (textEdit_) CommitTextInput();
  selectedCommand_.reset();
  tooltipVisible_ = false;
  // A new crop or drawing session establishes a different edit history.
  subtitleUndo_.clear();
  subtitleRedo_.clear();
  longPreviewStage_ = stage;
  longPreviewDrag_ = LongPreviewDrag::None;
  longPreviewStageProgress_ = 0.0f;
  longPreviewStageAnimStart_ = std::chrono::steady_clock::now();
  SetTimer(hwnd_, kLongPreviewTimer, 16, nullptr);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// "Back" closes the float window and parks the stitched pixels so the
// direction bar can start another pass that appends to the same buffer.
// A committed crop never blocks this: the crop is soft (the pixel buffer
// keeps the full stitched image), so the parked data still matches the
// viewport and the resumed pass aligns normally.  The crop itself is dropped
// -- recapturing from the full image is the expected way to undo it.
void CaptureOverlay::ExitLongPreviewToBar() {
  if (!longPreview_) return;
  // Resume with the unmarked panorama, then reapply the editor commands
  // after merging. Otherwise overlap repair can expose a redacted pixel.
  subtitleRowCount_ = 0;
  pressedSubtitleRow_.reset();
  subtitleUndo_.clear();
  subtitleRedo_.clear();
  auto image = std::move(longCaptureResult_);
  if (image && !longMosaicBase_.empty()) image->bgra = std::move(longMosaicBase_);
  longPreview_ = false;
  longPreviewStage_ = LongPreviewStage::View;
  longPreviewTiles_.clear();
  longPreviewTileRows_ = 0;
  longCrop_ = {};
  longCropApplied_ = {};
  longCropAppliedValid_ = false;
  longCropChanged_ = false;
  if (image) scrollImage_ = std::move(*image);
  longResumePending_ = true;
  longCaptureMode_ = true;
  RestoreToolbar(captureToolbar_);
  scrollStop_ = ScrollStop::None;
  InvalidateRect(hwnd_, nullptr, FALSE);
}

D2D1_RECT_F CaptureOverlay::LongPreviewViewportRect() const {
  // The viewport is locked when the preview opens: the review stays on the
  // monitor the user was looking at when the capture finished, even if the
  // cursor later drifts to another display.  Falls back to the full snapshot
  // bounds when no monitor information is available.
  RECT work = longPreviewViewport_;
  if (work.right <= work.left || work.bottom <= work.top) {
    work = {0, 0, static_cast<LONG>(snapshot_.width), static_cast<LONG>(snapshot_.height)};
  }
  return D2D1::RectF(static_cast<float>(work.left), static_cast<float>(work.top),
                     static_cast<float>(work.right), static_cast<float>(work.bottom));
}

// Resolves the bounds of the monitor the cursor currently sits on, in
// snapshot-local coordinates.  The capture overlay's window covers the entire
// virtual desktop, so the monitor rect from MONITORINFO needs to be shifted
// into the snapshot's coordinate system before it can be used for layout.
// The FULL monitor rectangle (rcMonitor) is used -- not the work area -- so
// the preview centers on the physical middle of the display and the edge
// feather runs right at the screen's top/bottom borders regardless of taskbar
// placement.
RECT CaptureOverlay::ResolveLongPreviewMonitorRect() const {
  return ActiveMonitorLocalRect();
}

// Bounds of the monitor under the cursor, in snapshot-local coordinates,
// clamped to the snapshot.  Shared by anything that must appear on "the
// screen the user is looking at" rather than at a fixed virtual-desktop
// offset (which lands on the wrong display on multi-monitor setups).
RECT CaptureOverlay::ActiveMonitorLocalRect() const {
  POINT cursor{};
  GetCursorPos(&cursor);
  HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
  RECT monitorRect{};
  if (monitor) {
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(monitor, &info)) monitorRect = info.rcMonitor;
  }
  if (monitorRect.right <= monitorRect.left || monitorRect.bottom <= monitorRect.top) {
    monitorRect = {0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
  }
  OffsetRect(&monitorRect, -snapshot_.virtualBounds.left, -snapshot_.virtualBounds.top);
  monitorRect.left = std::clamp(monitorRect.left, 0L, static_cast<LONG>(snapshot_.width));
  monitorRect.top = std::clamp(monitorRect.top, 0L, static_cast<LONG>(snapshot_.height));
  monitorRect.right = std::clamp(monitorRect.right, monitorRect.left + 1L,
                                 static_cast<LONG>(snapshot_.width));
  monitorRect.bottom = std::clamp(monitorRect.bottom, monitorRect.top + 1L,
                                  static_cast<LONG>(snapshot_.height));
  return monitorRect;
}

// Leave a small gutter for subtitle controls even on fullscreen video.
// Only the preview can shrink. Captured pixels always retain their native size.
float CaptureOverlay::LongPreviewScale() const {
  if (!longCaptureResult_ || !subtitleRowCount_) return 1.f;
  const auto view = LongPreviewViewportRect();
  return std::clamp((view.right - view.left - kSubtitleGutter) /
                    std::max(1, longCaptureResult_->width), .01f, 1.f);
}

// Screen-space top-left of the image: vertically centered when it fits,
// otherwise shifted up by the scroll offset under the viewport clip.
D2D1_POINT_2F CaptureOverlay::LongPreviewImageOrigin() const {
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  if (!longCaptureResult_) return {viewport.left, viewport.top};
  const float scale = LongPreviewScale();
  const float imageWidth = longCaptureResult_->width * scale;
  const float imageHeight = longCaptureResult_->height * scale;
  const float gutter = subtitleRowCount_ ? kSubtitleGutter : 0.f;
  const float originX = viewport.left +
      std::max(0.0f, (viewport.right - viewport.left - imageWidth - gutter) / 2.0f);
  float originY = viewport.top;
  if (imageHeight <= viewport.bottom - viewport.top) {
    originY += (viewport.bottom - viewport.top - imageHeight) / 2.0f;
  } else {
    originY -= longPreviewScroll_ * scale;
  }
  return {originX, originY};
}

void CaptureOverlay::ClampLongPreviewScroll() {
  if (!longCaptureResult_) { longPreviewScroll_ = 0.0f; return; }
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  const float scale = LongPreviewScale();
  const float overflowRows =
      static_cast<float>(longCaptureResult_->height) - (viewport.bottom - viewport.top) / scale;
  longPreviewScroll_ = std::clamp(longPreviewScroll_, 0.0f, std::max(0.0f, overflowRows));
}

void CaptureOverlay::EnsureLongPreviewTiles() {
  if (!renderTarget_ || !longCaptureResult_ || !longPreviewTiles_.empty()) return;
  const LongCaptureImage& image = *longCaptureResult_;
  const int maxRows = std::max(1, static_cast<int>(renderTarget_->GetMaximumBitmapSize()));
  const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
  for (int top = 0; top < image.height; top += maxRows) {
    const int rows = std::min(maxRows, image.height - top);
    ComPtr<ID2D1Bitmap> tile;
    if (FAILED(renderTarget_->CreateBitmap(
            D2D1::SizeU(static_cast<UINT>(image.width), static_cast<UINT>(rows)),
            nullptr, 0, properties, &tile))) {
      return;
    }
    const D2D1_RECT_U destination{0, 0, static_cast<UINT>(image.width), static_cast<UINT>(rows)};
    tile->CopyFromMemory(&destination,
                         image.bgra.data() + static_cast<size_t>(image.stride) * top,
                         image.stride);
    longPreviewTiles_.push_back(std::move(tile));
  }
  longPreviewTileRows_ = maxRows;
}

void CaptureOverlay::DrawLongPreview() {
  const D2D1_RECT_F fullscreen = D2D1::RectF(0.0f, 0.0f,
                                             static_cast<float>(snapshot_.width),
                                             static_cast<float>(snapshot_.height));
  const float progress = EaseOutCubic(longPreviewProgress_);
  ComPtr<ID2D1SolidColorBrush> dim;
  renderTarget_->CreateSolidColorBrush(
      D2D1::ColorF(0.0f, 0.02f, 0.05f, kLongPreviewDimAlpha * progress), &dim);
  renderTarget_->FillRectangle(fullscreen, dim.Get());

  // Wheel and minimap navigation both use unscaled image rows.
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  renderTarget_->PushAxisAlignedClip(viewport, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  if (longCaptureResult_ && !longPreviewTiles_.empty() && longPreviewTileRows_ > 0) {
    const float scale = LongPreviewScale();
    const D2D1_POINT_2F origin = LongPreviewImageOrigin();
    const float imageWidth = longCaptureResult_->width * scale;
    for (size_t index = 0; index < longPreviewTiles_.size(); ++index) {
      const int tileTop = static_cast<int>(index) * longPreviewTileRows_;
      const int tileRows = std::min(longPreviewTileRows_,
                                    longCaptureResult_->height - tileTop);
      if (tileRows <= 0) break;
      const D2D1_RECT_F destination{
          origin.x, origin.y + tileTop * scale, origin.x + imageWidth,
          origin.y + (tileTop + tileRows) * scale};
      if (destination.bottom < viewport.top || destination.top > viewport.bottom) continue;
      renderTarget_->DrawBitmap(longPreviewTiles_[index].Get(), destination, progress,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
  }
  // Grayed-out overlay for the regions the user has cropped away.  Drawn over
  // the full image (not the active crop) so the cut-off strips are still
  // visible but visually subdued.  A clipped layer keeps the rectangles
  // strictly inside the image bounds and lets the dim brush bleed softly into
  // the active region for a less abrupt edge.
  if (longCropAppliedValid_ && longCaptureResult_ &&
      (longCropApplied_.left > 0.5f || longCropApplied_.top > 0.5f ||
       longCropApplied_.right < longCaptureResult_->width - 0.5f ||
       longCropApplied_.bottom < longCaptureResult_->height - 0.5f)) {
    const float scale = LongPreviewScale();
    const D2D1_POINT_2F origin = LongPreviewImageOrigin();
    const D2D1_RECT_F activeRect{
        origin.x + longCropApplied_.left * scale,
        origin.y + longCropApplied_.top * scale,
        origin.x + longCropApplied_.right * scale,
        origin.y + longCropApplied_.bottom * scale};
    const D2D1_RECT_F imageRect{
        origin.x, origin.y,
        origin.x + longCaptureResult_->width * scale,
        origin.y + longCaptureResult_->height * scale};
    ComPtr<ID2D1SolidColorBrush> dimOverlay;
    renderTarget_->CreateSolidColorBrush(
        D2D1::ColorF(0.0f, 0.02f, 0.05f, 0.55f * progress), &dimOverlay);
    const std::array<D2D1_RECT_F, 4> strips{{
        {imageRect.left, imageRect.top, imageRect.right, activeRect.top},
        {imageRect.left, activeRect.bottom, imageRect.right, imageRect.bottom},
        {imageRect.left, activeRect.top, activeRect.left, activeRect.bottom},
        {activeRect.right, activeRect.top, imageRect.right, activeRect.bottom}}};
    for (const D2D1_RECT_F& strip : strips) {
      if (strip.right > strip.left && strip.bottom > strip.top)
        renderTarget_->FillRectangle(strip, dimOverlay.Get());
    }
    // Diagonal hatch inside the cut-off strips signals "removed" without
    // entirely hiding the underlying pixels (the user can still scroll into
    // the strip to inspect or revert the crop).
    ComPtr<ID2D1BitmapRenderTarget> hatchTarget;
    if (SUCCEEDED(renderTarget_->CreateCompatibleRenderTarget(
            D2D1::SizeF(imageRect.right - imageRect.left,
                        imageRect.bottom - imageRect.top), &hatchTarget))) {
      hatchTarget->BeginDraw();
      hatchTarget->Clear(D2D1::ColorF(0, 0, 0, 0));
      ComPtr<ID2D1SolidColorBrush> hatchBrush;
      hatchTarget->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.85f, 1.0f, 0.10f), &hatchBrush);
      const float w = imageRect.right - imageRect.left;
      const float h = imageRect.bottom - imageRect.top;
      const float step = 12.0f;
      for (float offset = -h; offset < w; offset += step) {
        hatchTarget->DrawLine({offset, 0}, {offset + h, h}, hatchBrush.Get(), 1.0f);
      }
      HRESULT hatchEnd = hatchTarget->EndDraw();
      if (SUCCEEDED(hatchEnd)) {
        ComPtr<ID2D1Bitmap> hatchBitmap;
        if (SUCCEEDED(hatchTarget->GetBitmap(&hatchBitmap))) {
          for (const D2D1_RECT_F& strip : strips) {
            if (strip.right <= strip.left || strip.bottom <= strip.top) continue;
            const D2D1_RECT_F src{
                std::max(0.0f, strip.left - imageRect.left),
                std::max(0.0f, strip.top - imageRect.top),
                std::min(w, strip.right - imageRect.left),
                std::min(h, strip.bottom - imageRect.top)};
            if (src.right > src.left && src.bottom > src.top) {
              renderTarget_->DrawBitmap(hatchBitmap.Get(), strip, progress * 0.6f,
                                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
            }
          }
        }
      }
    }
  }
  // Committed annotations always render; the crop overlay fades in over them.
  DrawLongPreviewCommands();
  if (selectedCommand_ && longPreviewStage_ == LongPreviewStage::Annotate && !textEdit_) {
    DrawLongCommandHandles();
  }
  if (longPreviewStage_ == LongPreviewStage::Crop) {
    DrawLongCropOverlay(EaseOutCubic(longPreviewStageProgress_));
  }
  renderTarget_->PopAxisAlignedClip();
  // Top and bottom 10% of the SCREEN (the active monitor's bounds, not the
  // screenshot's edges) get a soft feather so the 1:1 stitched image eases out
  // toward the display edge instead of meeting a hard black border.  Computed
  // in screen pixels from the monitor rect, so the cushion tracks the display
  // size independent of the image and its zoom level.
  // Top and bottom of the SCREEN (the active monitor's bounds, not the
  // screenshot's edges) get a soft feather so the 1:1 stitched image eases out
  // toward the display edge instead of meeting a hard black border.  Computed
  // in screen pixels from the monitor rect, so the cushion tracks the display
  // size independent of the image and its zoom level.  The gradient is densest
  // exactly at the screen edge and clears kLongPreviewFeather of the screen
  // height inward -- the image fades into the backdrop, it does not sink into
  // a dark band.
  const float featherPx = (viewport.bottom - viewport.top) * kLongPreviewFeather * progress;
  if (featherPx > 1.0f) {
    const float edgeAlpha = kLongPreviewDimAlpha * progress;
    ComPtr<ID2D1GradientStopCollection> stops;
    const D2D1_GRADIENT_STOP gradient[] = {
        {0.0f, D2D1::ColorF(0.0f, 0.02f, 0.05f, edgeAlpha)},
        {1.0f, D2D1::ColorF(0.0f, 0.02f, 0.05f, 0.0f)}};
    if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(
            gradient, std::size(gradient), D2D1_GAMMA_2_2,
            D2D1_EXTEND_MODE_CLAMP, &stops))) {
      // Top: gradient position 0 sits on the screen edge, 1 at 5% inward.
      ComPtr<ID2D1LinearGradientBrush> topBrush;
      if (SUCCEEDED(renderTarget_->CreateLinearGradientBrush(
              D2D1::LinearGradientBrushProperties({viewport.left, viewport.top},
                                                  {viewport.left, viewport.top + featherPx}),
              stops.Get(), &topBrush))) {
        const D2D1_RECT_F topFeather{viewport.left, viewport.top, viewport.right,
                                     viewport.top + featherPx};
        renderTarget_->FillRectangle(topFeather, topBrush.Get());
      }
      // Bottom: mirrored, gradient position 0 sits on the bottom screen edge.
      ComPtr<ID2D1LinearGradientBrush> bottomBrush;
      if (SUCCEEDED(renderTarget_->CreateLinearGradientBrush(
              D2D1::LinearGradientBrushProperties({viewport.left, viewport.bottom},
                                                  {viewport.left, viewport.bottom - featherPx}),
              stops.Get(), &bottomBrush))) {
        const D2D1_RECT_F bottomFeather{viewport.left, viewport.bottom - featherPx,
                                        viewport.right, viewport.bottom};
        renderTarget_->FillRectangle(bottomFeather, bottomBrush.Get());
      }
    }
  }
  DrawSubtitleDeletes();
  DrawLongPreviewThumb();
  if (!RangeDragging()) DrawToolbar();
}

// The first strip starts immediately after the opening image. Every
// subsequent strip has a one-pixel separator before it.
RECT CaptureOverlay::SubtitleCutBounds(int index) const {
  if (!longCaptureResult_ || index < 0 || index >= subtitleRowCount_) return {};
  const int band = bandBottom_ - bandTop_;
  const int start = bandTop_ + index * (band + 1) - (index ? 1 : 0);
  const int rows = band + (subtitleRowCount_ > 1 ? 1 : 0);
  if (start < 0 || band <= 0 || start + rows > longCaptureResult_->height ||
      rows >= longCaptureResult_->height) return {};
  // Removing the entire active crop would otherwise expose excluded pixels.
  if (longCropAppliedValid_ && longCropApplied_.top >= start &&
      longCropApplied_.bottom <= start + rows) return {};
  return {0, start, longCaptureResult_->width, start + rows};
}

RECT CaptureOverlay::SubtitleDeleteRect(int index) const {
  const auto cut = SubtitleCutBounds(index);
  if (IsRectEmpty(&cut)) return {};
  const auto origin = LongPreviewImageOrigin();
  const float scale = LongPreviewScale();
  const int band = bandBottom_ - bandTop_;
  const int x = std::lround(origin.x + longCaptureResult_->width * scale + kSubtitleGutter / 2);
  const float top = origin.y + (bandTop_ + index * (band + 1)) * scale;
  const int y = std::lround(top + band * scale / 2);
  const int half = std::clamp(int((band + 1) * scale / 2), 1, 14);
  return {x - 14, y - half, x + 14, y + half};
}

std::optional<int> CaptureOverlay::HitSubtitleDelete(POINT point) const {
  if (!longPreview_ || !subtitleRowCount_ || !longCaptureResult_ || longPreviewAnimating_ ||
      longPreviewStage_ != LongPreviewStage::View || Contains(ToolbarRect(), point) ||
      HitLongThumb(point) || !Contains(longPreviewViewport_, point)) return std::nullopt;
  const float y = LongPreviewToImage(point).y;
  const int index = static_cast<int>(std::floor((y - bandTop_) / (bandBottom_ - bandTop_ + 1)));
  if (Contains(SubtitleDeleteRect(index), point)) return index;
  return std::nullopt;
}

void CaptureOverlay::DrawSubtitleDeletes() {
  if (!subtitleRowCount_ || longPreviewStage_ != LongPreviewStage::View ||
      longPreviewAnimating_ || !longCaptureResult_) return;
  const auto origin = LongPreviewImageOrigin();
  const auto view = LongPreviewViewportRect();
  const auto hover = HitSubtitleDelete(currentPoint_);
  const float scale = LongPreviewScale();
  const int band = bandBottom_ - bandTop_;
  ComPtr<ID2D1SolidColorBrush> brush;
  if (FAILED(renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush))) return;
  renderTarget_->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (int index = 0; index < subtitleRowCount_; ++index) {
    const RECT rect = SubtitleDeleteRect(index);
    if (rect.bottom <= view.top || IsRectEmpty(&rect)) continue;
    if (rect.top >= view.bottom) break;
    const bool hot = hover == index && (!pressedSubtitleRow_ || *pressedSubtitleRow_ == index);
    const float x = (rect.left + rect.right) * .5f, y = (rect.top + rect.bottom) * .5f;
    const float radius = std::clamp((rect.bottom - rect.top) * .42f, 1.f, 11.f);
    if (hot) {
      const float top = origin.y + (bandTop_ + index * (band + 1)) * scale;
      const D2D1_RECT_F strip{origin.x, top, origin.x + longCaptureResult_->width * scale,
                              top + band * scale};
      brush->SetColor(D2D1::ColorF(1.f, .18f, .2f, .14f));
      renderTarget_->FillRectangle(strip, brush.Get());
      brush->SetColor(D2D1::ColorF(1.f, .32f, .34f, .95f));
      renderTarget_->DrawRectangle(strip, brush.Get(), 1.5f);
    }
    const auto circle = D2D1::Ellipse({x, y}, radius, radius);
    brush->SetColor(hot ? D2D1::ColorF(.87f, .16f, .22f, 1.f)
                        : D2D1::ColorF(.065f, .083f, .12f, .96f));
    renderTarget_->FillEllipse(circle, brush.Get());
    brush->SetColor(hot ? D2D1::ColorF(1, 1, 1, 1) : D2D1::ColorF(1.f, .43f, .45f, 1.f));
    renderTarget_->DrawEllipse(circle, brush.Get(), 1.5f);
    const float d = radius * .41f;
    renderTarget_->DrawLine({x - d, y - d}, {x + d, y + d}, brush.Get(), 1.8f);
    renderTarget_->DrawLine({x - d, y + d}, {x + d, y - d}, brush.Get(), 1.8f);
  }
  renderTarget_->PopAxisAlignedClip();
}

void CaptureOverlay::DeleteSubtitleRow(int index, bool redo) {
  if (!longPreview_ || !longCaptureResult_ || longPreviewStage_ != LongPreviewStage::View ||
      index < 0 || index >= subtitleRowCount_ ||
      (redo && (subtitleRedo_.empty() || subtitleRedo_.back() != index))) return;
  const auto cut = SubtitleCutBounds(index);
  if (IsRectEmpty(&cut)) return;
  const int start = cut.top, rows = cut.bottom - cut.top;
  auto& image = *longCaptureResult_;
  const bool hasBase = !longMosaicBase_.empty();
  auto& pixels = hasBase ? longMosaicBase_ : image.bgra;
  const auto first = pixels.begin() + size_t(start) * image.stride;
  const auto last = first + size_t(rows) * image.stride;
  subtitleUndo_.push_back({index, start, {first, last}, longCropApplied_, document_, hasBase});
  if (redo) subtitleRedo_.pop_back();
  else subtitleRedo_.clear();
  pixels.erase(first, last);
  image.height -= rows;
  --subtitleRowCount_;
  document_.EraseRows(start, rows);
  const auto collapse = [=](float y) { return y < start ? y : std::max(float(start), y - rows); };
  longCropApplied_.top = collapse(longCropApplied_.top);
  longCropApplied_.bottom = collapse(longCropApplied_.bottom);
  RefreshSubtitleReview();
}

void CaptureOverlay::UndoSubtitleDelete() {
  if (!longPreview_ || !longCaptureResult_ || subtitleUndo_.empty() ||
      longPreviewStage_ != LongPreviewStage::View) return;
  auto& image = *longCaptureResult_;
  auto cut = std::move(subtitleUndo_.back());
  subtitleUndo_.pop_back();
  if (cut.hadMosaicBase && longMosaicBase_.empty()) longMosaicBase_ = std::move(image.bgra);
  auto& pixels = cut.hadMosaicBase ? longMosaicBase_ : image.bgra;
  pixels.insert(pixels.begin() + size_t(cut.start) * image.stride,
                cut.pixels.begin(), cut.pixels.end());
  image.height += static_cast<int>(cut.pixels.size() / image.stride);
  ++subtitleRowCount_;
  document_ = std::move(cut.document);
  longCropApplied_ = cut.crop;
  subtitleRedo_.push_back(cut.index);
  RefreshSubtitleReview();
}

void CaptureOverlay::RefreshSubtitleReview() {
  longCrop_ = longCropApplied_;
  tooltipVisible_ = false;
  selectedCommand_.reset();
  ClampLongPreviewScroll();
  if (longMosaicBase_.empty()) {
    longPreviewTiles_.clear();
    EnsureLongPreviewTiles();
  } else {
    RebuildLongMosaicPixels();
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// Minimap anchored to the long-review palette so it visually groups with the
// rest of the review controls.  The thumb's height is fixed at 30% of the
// monitor height (regardless of capture length) so the strip is always a
// comfortable browsing size; its width follows the image aspect ratio within a
// capped width.  Preferred slot is directly above the bar, horizontally
// centered on it; when the bar sits too high for that (the thumb would hit
// the screen's top edge) it hangs below the bar instead.
RECT CaptureOverlay::LongPreviewThumbRect() const {
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  const int viewportH = std::max(1, static_cast<int>(viewport.bottom - viewport.top));
  if (!longCaptureResult_ || longCaptureResult_->width <= 0 ||
      longCaptureResult_->height <= 0) {
    return RECT{};
  }
  const RECT toolbar = ToolbarRect();
  // 30% of the monitor's top-to-bottom height is the minimap's height budget,
  // so the strip scales with the display instead of with the bar.
  const int maxHeight = std::max(80, static_cast<int>(viewportH * 0.30f));
  const float imageW = static_cast<float>(longCaptureResult_->width);
  const float imageH = static_cast<float>(longCaptureResult_->height);
  const float scale = std::min(static_cast<float>(kLongPreviewThumbMaxWidth) / imageW,
                               static_cast<float>(maxHeight) / imageH);
  const int width = std::max(8, static_cast<int>(std::lround(imageW * scale)));
  const int height = std::min(std::max(8, static_cast<int>(std::lround(imageH * scale))),
                              viewportH - 16);
  const int viewportLeft = static_cast<int>(viewport.left);
  const int viewportRight = static_cast<int>(viewport.right);
  const int viewportTop = static_cast<int>(viewport.top);
  const int viewportBottom = static_cast<int>(viewport.bottom);
  // Horizontally centered on the bar, clamped inside the screen.
  const int centerX = toolbar.left + (toolbar.right - toolbar.left) / 2;
  const int left = std::clamp(centerX - width / 2, viewportLeft + 8,
                              std::max(viewportLeft + 8, viewportRight - width - 8));
  // Preferred: directly above the bar.  Hits the screen top -> hang below.
  const int aboveTop = toolbar.top - 14 - height;
  if (aboveTop >= viewportTop + 8) {
    return {left, aboveTop, left + width, aboveTop + height};
  }
  // Anchor to the maximum footprint so changing tools does not move the minimap.
  const int belowTop = std::clamp(static_cast<int>(toolbar.top) + kToolbarEditHeight + 14, viewportTop + 8,
                                  std::max(viewportTop + 8, viewportBottom - height - 8));
  return {left, belowTop, left + width, belowTop + height};
}

float CaptureOverlay::LongThumbScale() const {
  const RECT thumb = LongPreviewThumbRect();
  if (thumb.bottom <= thumb.top || !longCaptureResult_ || longCaptureResult_->height <= 0) {
    return 0.0f;
  }
  return static_cast<float>(thumb.bottom - thumb.top) /
         static_cast<float>(longCaptureResult_->height);
}

bool CaptureOverlay::HitLongThumb(POINT point) const {
  if (!longPreview_ || !longCaptureResult_) return false;
  const RECT thumb = LongPreviewThumbRect();
  return PtInRect(&thumb, point) != FALSE;
}

void CaptureOverlay::LongThumbBeginDrag(POINT point) {
  const RECT thumb = LongPreviewThumbRect();
  const float scale = LongThumbScale();
  if (scale <= 0.0f) return;
  // Click-to-jump: a mouse-down on the minimap centers the visible window on
  // the click position (unless the click is already inside the visible window,
  // in which case it is a grab for a subsequent drag).  This lets the user
  // jump to any vertical slice of the long screenshot with one click instead
  // of having to wheel-scroll all the way down.
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  const float viewportH = (viewport.bottom - viewport.top) / LongPreviewScale();
  const int imageH = longCaptureResult_->height;
  const float maxScroll = std::max(0.0f, static_cast<float>(imageH) - viewportH);
  const float row = (static_cast<float>(point.y) - thumb.top) / scale;
  const float visibleTop = std::clamp(longPreviewScroll_, 0.0f, maxScroll);
  const float visibleBottom = std::min(static_cast<float>(imageH),
                                       visibleTop + viewportH);
  const float rowInThumb = static_cast<float>(point.y) - thumb.top;
  const float visibleMarkerTop = visibleTop * scale;
  const float visibleMarkerBottom = visibleBottom * scale;
  if (rowInThumb < visibleMarkerTop || rowInThumb > visibleMarkerBottom) {
    // Outside the visible window: jump so the clicked row sits at the
    // viewport's center (or as close to it as the scroll range allows).
    const float target = row - viewportH * 0.5f;
    longPreviewScroll_ = std::clamp(target, 0.0f, maxScroll);
  }
  longThumbGrabOffset_ = longPreviewScroll_ - row;
  longThumbDragging_ = true;
  SetCapture(hwnd_);
}

void CaptureOverlay::LongThumbDrag(POINT point) {
  if (!longThumbDragging_) return;
  const RECT thumb = LongPreviewThumbRect();
  const float scale = LongThumbScale();
  if (scale <= 0.0f) return;
  const float row = (static_cast<float>(point.y) - thumb.top) / scale;
  longPreviewScroll_ = row + longThumbGrabOffset_;
  ClampLongPreviewScroll();
}

PointF CaptureOverlay::LongThumbToImage(POINT point) const {
  // The minimap draws the whole strip with the same scale on both axes.
  const RECT thumb = LongPreviewThumbRect();
  const float scale = LongThumbScale();
  if (scale <= 0.0f) return {};
  return {(static_cast<float>(point.x) - thumb.left) / scale,
          (static_cast<float>(point.y) - thumb.top) / scale};
}

void CaptureOverlay::DrawLongPreviewThumb() {
  if (!longCaptureResult_ || longPreviewTiles_.empty() || longPreviewTileRows_ <= 0) return;
  const RECT thumb = LongPreviewThumbRect();
  const int width = thumb.right - thumb.left;
  const int height = thumb.bottom - thumb.top;
  if (width < 8 || height < 8) return;
  const float left = static_cast<float>(thumb.left);
  const float top = static_cast<float>(thumb.top);
  ComPtr<ID2D1SolidColorBrush> background;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.03f, .05f, .08f, .92f), &background);
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(thumb), 8, 8), background.Get());

  const int imageW = longCaptureResult_->width;
  const int imageH = longCaptureResult_->height;
  const float scale = LongThumbScale();
  if (scale <= 0.0f) return;

  renderTarget_->PushAxisAlignedClip(ToD2D(thumb), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (size_t index = 0; index < longPreviewTiles_.size(); ++index) {
    const int tileTop = static_cast<int>(index) * longPreviewTileRows_;
    const int tileRows = std::min(longPreviewTileRows_, imageH - tileTop);
    if (tileRows <= 0) break;
    const D2D1_RECT_F destination{left, top + tileTop * scale, left + imageW * scale,
                                  top + (tileTop + tileRows) * scale};
    renderTarget_->DrawBitmap(longPreviewTiles_[index].Get(), destination, 1.0f,
                              D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
  // Keep the minimap in sync with a committed crop: the cut-away strips are
  // dimmed here exactly like they are in the main 1:1 view, so the strip
  // always shows the same active range.
  if (longCropAppliedValid_ &&
      (longCropApplied_.left > 0.5f || longCropApplied_.top > 0.5f ||
       longCropApplied_.right < imageW - 0.5f ||
       longCropApplied_.bottom < imageH - 0.5f)) {
    const float cropLeft = left + longCropApplied_.left * scale;
    const float cropTop = top + longCropApplied_.top * scale;
    const float cropRight = left + longCropApplied_.right * scale;
    const float cropBottom = top + longCropApplied_.bottom * scale;
    const float thumbRight = left + static_cast<float>(width);
    const float thumbBottom = top + static_cast<float>(height);
    ComPtr<ID2D1SolidColorBrush> cropDim;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.02f, 0.05f, 0.55f), &cropDim);
    const D2D1_RECT_F strips[] = {
        {left, top, thumbRight, cropTop},
        {left, cropBottom, thumbRight, thumbBottom},
        {left, cropTop, cropLeft, cropBottom},
        {cropRight, cropTop, thumbRight, cropBottom}};
    for (const D2D1_RECT_F& strip : strips) {
      if (strip.right > strip.left && strip.bottom > strip.top)
        renderTarget_->FillRectangle(strip, cropDim.Get());
    }
  }
  // Mirror the annotations onto the minimap (scaled into the strip) so edits
  // made on the 1:1 preview are visible here at a glance, including the
  // in-flight stroke while it is being drawn.
  DrawLongCommandsTransformed({left, top}, scale);
  renderTarget_->PopAxisAlignedClip();

  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  const float viewportH = (viewport.bottom - viewport.top) / LongPreviewScale();
  // The visible window on the minimap is measured in image rows, not in
  // screen pixels: the marker only makes sense relative to the source image.
  // When the image fits inside the viewport (imageH <= viewportH) the
  // surviving scroll is 0 and the marker should cover the full strip, so the
  // raw height uses the full image height in that case.
  const bool imageFits = static_cast<float>(imageH) <= viewportH;
  const float maxScroll = std::max(0.0f, static_cast<float>(imageH) - viewportH);
  const float visibleTop = std::clamp(longPreviewScroll_, 0.0f, maxScroll);
  const float visibleBottom = imageFits ? static_cast<float>(imageH)
                                        : std::min(static_cast<float>(imageH),
                                                   visibleTop + viewportH);
  // The marker's height is the size of the visible window in image rows
  // mapped onto the strip.  No artificial cap when the image fits (so the
  // marker covers the whole strip), and a small floor only when the actual
  // visible slice would be sub-pixel — anything bigger and the floor starts
  // misrepresenting the viewport.
  const float rawHeight = (visibleBottom - visibleTop) * scale;
  const float minHeight = std::max(6.0f, static_cast<float>(height) * 0.04f);
  const float markerHeight = std::max(minHeight, std::min(rawHeight,
                                                          static_cast<float>(height)));
  const float centerY = top + ((visibleTop + visibleBottom) * 0.5f) * scale;
  // Clamp the marker inside the strip so a very large rawHeight (image
  // shorter than the viewport) cannot poke above or below the minimap.
  const float markerTop = std::clamp(centerY - markerHeight * 0.5f,
                                     top, top + height - markerHeight);
  const D2D1_RECT_F marker{left, markerTop, left + static_cast<float>(width),
                           markerTop + markerHeight};
  ComPtr<ID2D1SolidColorBrush> markerFill, markerOutline, border;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.28f, 0.66f, 1.0f, 0.28f), &markerFill);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.55f, 0.82f, 1.0f, 0.95f), &markerOutline);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.38f, .52f, .68f, .95f), &border);
  renderTarget_->FillRectangle(marker, markerFill.Get());
  renderTarget_->DrawRectangle(marker, markerOutline.Get(), 1.5f);
  // Top/bottom grip lines for easier targeting during drag, plus a percentage
  // caption so the user can read the current window directly off the strip.
  const float gripWidth = std::min(static_cast<float>(width) * 0.42f, 22.0f);
  const float gripLeft = left + (static_cast<float>(width) - gripWidth) * 0.5f;
  ComPtr<ID2D1SolidColorBrush> grip;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.85f, 0.95f, 1.0f, 0.85f), &grip);
  renderTarget_->FillRectangle(
      D2D1::RectF(gripLeft, markerTop, gripLeft + gripWidth, markerTop + 1.5f), grip.Get());
  renderTarget_->FillRectangle(
      D2D1::RectF(gripLeft, markerTop + markerHeight - 1.5f,
                  gripLeft + gripWidth, markerTop + markerHeight), grip.Get());
  // Position label: top edge if the visible window sits in the upper half of
  // the image, otherwise the bottom edge, to avoid covering the marker.
  const float scrollPercent = imageH > viewportH
      ? std::clamp(longPreviewScroll_ / (imageH - viewportH), 0.0f, 1.0f) * 100.0f
      : 0.0f;
  const std::wstring label = std::to_wstring(static_cast<int>(scrollPercent + 0.5f)) + L"%";
  const float labelY = centerY < top + height * 0.5f
      ? markerTop + markerHeight + 2.0f
      : markerTop - 12.0f;
  if (labelY + 11.0f <= top + height && labelY >= top) {
    DrawText(label,
             D2D1::RectF(left, labelY, left + static_cast<float>(width), labelY + 12.0f),
             9.5f, D2D1::ColorF(0.78f, 0.88f, 1.0f, 0.95f));
  }
  // While cropping, the crop rect is also shown (and adjusted) on the minimap.
  if (longPreviewStage_ == LongPreviewStage::Crop && longCrop_.right > longCrop_.left &&
      longCrop_.bottom > longCrop_.top) {
    const D2D1_RECT_F cropThumb{left + longCrop_.left * scale, top + longCrop_.top * scale,
                                left + longCrop_.right * scale, top + longCrop_.bottom * scale};
    ComPtr<ID2D1SolidColorBrush> cropBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.25f, 0.70f, 1.0f, 0.95f), &cropBrush);
    renderTarget_->DrawRectangle(cropThumb, cropBrush.Get(), 1.2f);
  }
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(thumb), 8, 8), border.Get(), 1.0f);
}

// Shared by the viewport and the minimap: which crop grip (or move) does an
// image-space point grab?  The tolerance is passed in screen pixels converted
// to image pixels by the caller's scale.
CaptureOverlay::LongPreviewDrag CaptureOverlay::HitLongCropAdjustment(
    PointF image, float tolerance) const {
  const bool nearLeft = std::abs(image.x - longCrop_.left) < tolerance;
  const bool nearRight = std::abs(image.x - longCrop_.right) < tolerance;
  const bool nearTop = std::abs(image.y - longCrop_.top) < tolerance;
  const bool nearBottom = std::abs(image.y - longCrop_.bottom) < tolerance;
  const bool inside = image.x > longCrop_.left && image.x < longCrop_.right &&
                      image.y > longCrop_.top && image.y < longCrop_.bottom;
  if (nearLeft && nearTop) return LongPreviewDrag::CropTL;
  if (nearRight && nearTop) return LongPreviewDrag::CropTR;
  if (nearLeft && nearBottom) return LongPreviewDrag::CropBL;
  if (nearRight && nearBottom) return LongPreviewDrag::CropBR;
  if (nearLeft) return LongPreviewDrag::CropL;
  if (nearRight) return LongPreviewDrag::CropR;
  if (nearTop) return LongPreviewDrag::CropT;
  if (nearBottom) return LongPreviewDrag::CropB;
  if (inside) return LongPreviewDrag::CropMove;
  return LongPreviewDrag::None;
}

void CaptureOverlay::DrawLongCropOverlay(float stage) {
  if (!longCaptureResult_) return;
  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  const float scale = LongPreviewScale();
  const D2D1_POINT_2F origin = LongPreviewImageOrigin();
  const D2D1_RECT_F crop{origin.x + longCrop_.left * scale, origin.y + longCrop_.top * scale,
                         origin.x + longCrop_.right * scale, origin.y + longCrop_.bottom * scale};
  // Dim everything outside the crop rect (four strips), then frame it.
  ComPtr<ID2D1SolidColorBrush> dim;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f * stage), &dim);
  const D2D1_RECT_F strips[] = {
      {viewport.left, viewport.top, viewport.right, crop.top},
      {viewport.left, crop.bottom, viewport.right, viewport.bottom},
      {viewport.left, crop.top, crop.left, crop.bottom},
      {crop.right, crop.top, viewport.right, crop.bottom}};
  for (const D2D1_RECT_F& strip : strips) {
    if (strip.right > strip.left && strip.bottom > strip.top)
      renderTarget_->FillRectangle(strip, dim.Get());
  }
  ComPtr<ID2D1SolidColorBrush> frame;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.25f, 0.70f, 1.0f, stage), &frame);
  renderTarget_->DrawRectangle(crop, frame.Get(), 1.8f);
  // Grid guides.
  ComPtr<ID2D1SolidColorBrush> guide;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.18f * stage), &guide);
  for (int i = 1; i <= 2; ++i) {
    const float fx = Lerp(crop.left, crop.right, i / 3.0f);
    const float fy = Lerp(crop.top, crop.bottom, i / 3.0f);
    renderTarget_->DrawLine({fx, crop.top}, {fx, crop.bottom}, guide.Get(), 1.0f);
    renderTarget_->DrawLine({crop.left, fy}, {crop.right, fy}, guide.Get(), 1.0f);
  }
  // Corner handles.
  const float handle = 7.0f;
  const D2D1_POINT_2F corners[] = {
      {crop.left, crop.top}, {crop.right, crop.top},
      {crop.left, crop.bottom}, {crop.right, crop.bottom}};
  for (const D2D1_POINT_2F& corner : corners) {
    const D2D1_ELLIPSE ellipse{corner, handle, handle};
    renderTarget_->FillEllipse(ellipse, frame.Get());
    ComPtr<ID2D1SolidColorBrush> ring;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.9f * stage), &ring);
    renderTarget_->DrawEllipse(ellipse, ring.Get(), 1.6f);
  }
  // Live size caption.
  const int cropWidth = static_cast<int>(longCrop_.right - longCrop_.left + 0.5f);
  const int cropHeight = static_cast<int>(longCrop_.bottom - longCrop_.top + 0.5f);
  const std::wstring caption = std::to_wstring(cropWidth) + L" × " + std::to_wstring(cropHeight);
  const D2D1_RECT_F captionRect{crop.left, crop.top - 26.0f, crop.left + 120.0f, crop.top - 4.0f};
  DrawText(caption.c_str(), captionRect, 11.5f, D2D1::ColorF(0.55f, 0.85f, 1.0f, stage),
           DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_WEIGHT_SEMI_BOLD);
}

void CaptureOverlay::DrawLongPreviewCommands() {
  if (!longCaptureResult_) return;
  DrawLongCommandsTransformed(LongPreviewImageOrigin(), LongPreviewScale());
}

// Renders every committed (non-baked) annotation plus the in-flight preview
// command in image coordinates, mapped through the given origin/scale.  The
// main 1:1 view and the minimap share this so edits are visible on both.
void CaptureOverlay::DrawLongCommandsTransformed(D2D1_POINT_2F origin, float scale) {
  // Annotate coordinates are image pixels: map them into the target area.
  // D2D matrices compose left-to-right (p' = p * A * B applies A first), so
  // the scale must come first: Translation * Scale would drag the origin
  // through the scale factor, which is only harmless at the 1:1 view scale
  // and throws every stroke off the minimap.
  const D2D1_MATRIX_3X2_F transform =
      D2D1::Matrix3x2F::Scale(D2D1::SizeF(scale, scale), D2D1::Point2F(0, 0)) *
      D2D1::Matrix3x2F::Translation(origin.x, origin.y);
  std::wstring liveText;
  if (textEdit_) {
    const int length = GetWindowTextLengthW(textEdit_);
    if (length > 0) {
      std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1);
      GetWindowTextW(textEdit_, buffer.data(), length + 1);
      liveText.assign(buffer.data(), static_cast<size_t>(length));
    }
    if (textImeComposing_) {
      if (HIMC context = ImmGetContext(textEdit_)) {
        const LONG bytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
        if (bytes > 0) {
          std::wstring composition(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
          ImmGetCompositionStringW(context, GCS_COMPSTR, composition.data(), bytes);
          if (liveText.size() < composition.size() ||
              liveText.compare(liveText.size() - composition.size(), composition.size(), composition) != 0) {
            liveText += composition;
          }
        }
        ImmReleaseContext(textEdit_, context);
      }
    }
  }
  const auto placeholderCommand = [&] {
    TextSetting style = textInputStyle_;
    style.opacity *= 0.35f;
    style.outline = false;
    return TextCommand{textOrigin_, std::wstring(kTextPlaceholder), style};
  };

  std::vector<EditCommand> commands;
  commands.reserve(document_.Size() + (textEdit_ ? 1u : 0u) + (previewCommand_ ? 1u : 0u));
  std::optional<size_t> editingTextIndex;
  for (size_t index = 0; index < document_.Size(); ++index) {
    const EditCommand* command = document_.At(index);
    if (!command) continue;
    // Committed mosaics are baked into the stitched pixels themselves.
    if (std::holds_alternative<MosaicCommand>(*command)) continue;
    if (textEdit_ && textEditingCommand_ && *textEditingCommand_ == index) {
      if (liveText.empty()) commands.emplace_back(placeholderCommand());
      else commands.emplace_back(TextCommand{textOrigin_, liveText, textInputStyle_});
      editingTextIndex = commands.size() - 1;
      continue;
    }
    commands.push_back(*command);
  }
  if (textEdit_ && !textEditingCommand_) {
    if (liveText.empty()) commands.emplace_back(placeholderCommand());
    else commands.emplace_back(TextCommand{textOrigin_, liveText, textInputStyle_});
    editingTextIndex = commands.size() - 1;
  }
  renderTarget_->SetTransform(transform);
  if (previewCommand_) {
    if (const auto* mosaic = std::get_if<MosaicCommand>(&*previewCommand_)) DrawLiveMosaic(*mosaic);
    else commands.push_back(*previewCommand_);
  } else if (propertySliderDragging_ && !selectedCommand_ &&
             (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle)) {
    const auto view = LongPreviewViewportRect();
    const POINT middle{LONG((view.left + view.right) * .5f), LONG((view.top + view.bottom) * .5f)};
    DrawMosaicSample(LongPreviewToImage(middle));
  }
  // On the minimap the image shrinks by an order of magnitude, which would
  // scale stroke widths down to invisible sub-pixel hairlines (only baked
  // mosaics stayed visible there).  Clamp every stroke to at least ~1 device
  // pixel after the transform; at the 1:1 view scale this changes nothing.
  const auto visibleWidth = [scale](float width) {
    return scale > 0.0f ? std::max(width, 1.0f / scale) : width;
  };
  for (size_t commandIndex = 0; commandIndex < commands.size(); ++commandIndex) {
    const EditCommand& command = commands[commandIndex];
    if (!std::holds_alternative<MosaicCommand>(command)) {
      const auto* text = std::get_if<TextCommand>(&command);
      const bool editing = text && textEdit_ && editingTextIndex == commandIndex;
      if (editing) DrawTextEditBackdrop(*text);
      annotationLayer_.Draw(renderTarget_.Get(), d2dFactory_.Get(), dwriteFactory_.Get(), command,
                            0, 0, visibleWidth(0));
      if (editing) DrawTextCaret(*text);
    }
  }
  renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Annotation picking in image coordinates, mirroring HitTestCommand.
std::optional<size_t> CaptureOverlay::HitLongCommand(PointF image, Tool toolFilter) const {
  for (size_t index = document_.Size(); index > 0; --index) {
    const EditCommand* command = document_.At(index - 1);
    if (!command) continue;
    if (!CommandMatchesTool(*command, toolFilter)) continue;
    const RectF bounds = CommandBounds(*command);
    if (NearRect(bounds, image, 8.0f) && HitCommandGeometry(*command, image)) return index - 1;
  }
  return std::nullopt;
}

CaptureOverlay::SelectionAdjustment CaptureOverlay::HitLongCommandAdjustment(PointF image) const {
  return HitCommandAdjustment(image, LongPreviewScale());
}

void CaptureOverlay::DrawLongCommandHandles() {
  DrawCommandHandlesTransformed(LongPreviewImageOrigin(), LongPreviewScale());
}

void CaptureOverlay::BeginLongCrop() {
  if (!longCaptureResult_) return;
  BeginLongPreviewStage(LongPreviewStage::Crop);
  // Re-entering crop starts from the currently active region (the committed
  // crop when one exists, the full stitched image otherwise) so the user
  // can grow the rectangle to bring grayed-out strips back.
  longCrop_ = longCropAppliedValid_
      ? longCropApplied_
      : RectF{0.0f, 0.0f, static_cast<float>(longCaptureResult_->width),
              static_cast<float>(longCaptureResult_->height)};
  longCropBefore_ = longCrop_;
  longPreviewDrag_ = LongPreviewDrag::None;
  longCropOnThumb_ = false;
  longThumbDragging_ = false;
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::ApplyLongCrop() {
  LongCaptureImage* image = longCaptureResult_.get();
  if (!image || image->width <= 0 || image->height <= 0) return;
  const int left = std::clamp(static_cast<int>(std::lround(longCrop_.left)), 0, image->width - 2);
  const int top = std::clamp(static_cast<int>(std::lround(longCrop_.top)), 0, image->height - 2);
  const int right = std::clamp(static_cast<int>(std::lround(longCrop_.right)), left + 2, image->width);
  const int bottom = std::clamp(static_cast<int>(std::lround(longCrop_.bottom)), top + 2, image->height);
  if (right - left < 2 || bottom - top < 2) {
    // Degenerate/no-op crop: simply leave the crop mode.
    BeginLongPreviewStage(LongPreviewStage::View);
    return;
  }
  // Soft crop: the full pixel buffer stays put so the user can re-enter Crop
  // and grow the rectangle to bring the grayed-out strips back.  The
  // committed crop is recorded as longCropApplied_ for the renderer; the
  // pre-crop size remains the source of truth for scroll range, annotation
  // coordinates and any future stitching pass.
  const bool wasIdentity = longCropAppliedValid_ &&
      std::lround(longCropApplied_.left) == 0 && std::lround(longCropApplied_.top) == 0 &&
      std::lround(longCropApplied_.right) == image->width &&
      std::lround(longCropApplied_.bottom) == image->height;
  const bool isIdentity = (left == 0 && top == 0 &&
                           right == image->width && bottom == image->height);
  if (wasIdentity && isIdentity) {
    // No change: just exit crop mode without touching anything.
    BeginLongPreviewStage(LongPreviewStage::View);
    return;
  }
  longCropApplied_ = {static_cast<float>(left), static_cast<float>(top),
                      static_cast<float>(right), static_cast<float>(bottom)};
  longCropAppliedValid_ = true;
  longCropChanged_ = true;
  // Reset the live crop rectangle to the new active area so the next
  // adjustment starts from the committed state, not the previous one.
  longCrop_ = longCropApplied_;
  longPreviewScroll_ = 0.0f;
  longPreviewStage_ = LongPreviewStage::View;
  // Replay the window transition so the cropped result eases into place.
  longPreviewProgress_ = 0.0f;
  longPreviewAnimating_ = true;
  longPreviewAnimStart_ = std::chrono::steady_clock::now();
  SetTimer(hwnd_, kLongPreviewTimer, 16, nullptr);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

PointF CaptureOverlay::LongPreviewToImage(POINT point) const {
  const D2D1_POINT_2F origin = LongPreviewImageOrigin();
  const float scale = LongPreviewScale();
  // origin already encodes the current scroll offset (it shifts the image up
  // by longPreviewScroll_ * scale when the picture is taller than the
  // viewport), so the y term does not need to add it again.
  return {(point.x - origin.x) / scale, (point.y - origin.y) / scale};
}

// Mosaics are baked into the stitched pixels for display, but their commands
// stay in the document so they can be selected, moved, resized and undone.
// longMosaicBase_ holds the pristine pixels from before the first bake; every
// rebuild resets to that base and re-applies the whole mosaic set.
void CaptureOverlay::CommitLongMosaic(const MosaicCommand& command) {
  LongCaptureImage* image = longCaptureResult_.get();
  if (!image || image->width <= 0 || image->height <= 0 || image->bgra.empty()) return;
  if (longMosaicBase_.empty()) longMosaicBase_ = image->bgra;
  const std::array<EditCommand, 1> one{EditCommand{command}};
  ApplyMosaics(image->bgra, image->width, image->height, image->stride, one);
  document_.Add(one[0]);
  longPreviewTiles_.clear();
  EnsureLongPreviewTiles();
}

void CaptureOverlay::RebuildLongMosaicPixels() {
  LongCaptureImage* image = longCaptureResult_.get();
  if (!image || longMosaicBase_.empty()) return;  // no mosaic has ever been baked
  std::vector<EditCommand> mosaics;
  for (size_t index = 0; index < document_.Size(); ++index) {
    const EditCommand* command = document_.At(index);
    if (command && std::holds_alternative<MosaicCommand>(*command)) mosaics.push_back(*command);
  }
  image->bgra = longMosaicBase_;
  if (mosaics.empty()) {
    if (!document_.CanRedo()) longMosaicBase_.clear();
  } else {
    ApplyMosaics(image->bgra, image->width, image->height, image->stride, mosaics);
  }
  longPreviewTiles_.clear();
  EnsureLongPreviewTiles();
}

// Keep the hit order aligned with painting: toolbar above minimap above image.
void CaptureOverlay::LongPreviewGestureStart(POINT point) {
  if (!longCaptureResult_ || longPreviewAnimating_) return;
  if (const auto index = HitSubtitleDelete(point)) {
    pressedSubtitleRow_ = index;
    SetCapture(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }

  if (textEdit_) {
    // Clicking the current text moves the caret. Clicking elsewhere commits it
    // first; the pending-release gate below then prevents accidental chaining.
    if (!Contains(ToolbarRect(), point) && TryPositionTextCaret(point)) return;
    CommitTextInput();
  }

  if (HitUtilityClose(point)) { Cancel(); return; }
  if (HitUtilityBack(point)) { UtilityBack(); return; }

  if (longPreviewStage_ == LongPreviewStage::Crop) {
    if (HitSave(point)) { ApplyLongCrop(); return; }
    if (HitCopy(point)) { BeginLongPreviewStage(LongPreviewStage::View); return; }
  } else {
    if (HitCopy(point)) { Complete(CaptureCompletion::Copy); return; }
    if (HitSave(point)) { Complete(CaptureCompletion::Save); return; }
  }

  if (Contains(ToolbarLongEntryRect(), point)) {
    BeginLongCrop();
    textPlacementReleasePending_ = false;
    return;
  }

  if (BeginSlider(point)) return;
  if (HitTestToolbarMoreColor(point)) {
    ChooseActiveColor();
    return;
  }
  if (auto fillPreset = HitTestFillColorPreset(point)) {
    SetActiveFillPresetColor(*fillPreset);
    return;
  }
  if (HitTestToolbarFillMoreColor(point)) {
    ChooseFillColor();
    return;
  }
  if (auto preset = HitTestColorPreset(point)) {
    SetActivePresetColor(*preset);
    return;
  }
  if (auto hitTool = HitTestTool(point)) {
    SelectTool(*hitTool);
    previewCommand_.reset();
    BeginLongPreviewStage(LongPreviewStage::Annotate);
    return;
  }
  if (auto property = HitTestProperty(point)) {
    ActivateProperty(*property);
    return;
  }

  if (Contains(ToolbarRect(), point)) {
    const RECT toolbar = ToolbarRect();
    toolbarDragging_ = true;
    toolbarPositionSet_ = true;
    toolbarDragStart_ = point;
    toolbarPositionStart_ = {toolbar.left, toolbar.top};
    toolbarPosition_ = toolbarPositionStart_;
    SetCapture(hwnd_);
    return;
  }

  if (HitLongThumb(point)) {
    if (longPreviewStage_ == LongPreviewStage::Crop) {
      const PointF image = LongThumbToImage(point);
      const LongPreviewDrag drag = HitLongCropAdjustment(
          image, 12.0f / std::max(0.001f, LongThumbScale()));
      if (drag != LongPreviewDrag::None) {
        longCropOnThumb_ = true;
        longPreviewDrag_ = drag;
        longPreviewDragStart_ = image;
        longCropBefore_ = longCrop_;
        SetCapture(hwnd_);
      }
      return;
    }
    LongThumbBeginDrag(point);
    return;
  }

  const D2D1_RECT_F viewport = LongPreviewViewportRect();
  if (point.x < viewport.left || point.x > viewport.right ||
      point.y < viewport.top || point.y > viewport.bottom) {
    return;
  }
  const PointF image = LongPreviewToImage(point);
  if (longPreviewStage_ == LongPreviewStage::Crop) {
    const LongPreviewDrag drag = HitLongCropAdjustment(
        image, 12.0f / std::max(0.01f, LongPreviewScale()));
    if (drag != LongPreviewDrag::None) {
      longPreviewDrag_ = drag;
      longPreviewDragStart_ = image;
      longCropBefore_ = longCrop_;
      SetCapture(hwnd_);
    }
    return;
  }
  if (longPreviewStage_ == LongPreviewStage::View) {
    if (image.x < 0 || image.y < 0 || image.x >= longCaptureResult_->width ||
        image.y >= longCaptureResult_->height) return;
    BeginLongPreviewStage(LongPreviewStage::Annotate);
  }
  BeginEditGesture(point);
}

void CaptureOverlay::LongPreviewGestureMove(POINT point) {
  currentPoint_ = point;
  if (longPreviewDrag_ == LongPreviewDrag::None) return;
  // Crop gestures started on the minimap stay in minimap coordinates.
  const PointF image = longCropOnThumb_ ? LongThumbToImage(point)
                                        : LongPreviewToImage(point);
  if (longPreviewDrag_ == LongPreviewDrag::Annotate) {
    ContinueEditGesture(point);
    return;
  }
  if (!longCaptureResult_) return;
  const float dx = image.x - longPreviewDragStart_.x;
  const float dy = image.y - longPreviewDragStart_.y;
  const float imageWidth = static_cast<float>(longCaptureResult_->width);
  const float imageHeight = static_cast<float>(longCaptureResult_->height);
  const float minSize = 16.0f;
  switch (longPreviewDrag_) {
    case LongPreviewDrag::CropL:
      longCrop_.left = std::clamp(longCropBefore_.left + dx, 0.0f, longCrop_.right - minSize);
      break;
    case LongPreviewDrag::CropR:
      longCrop_.right = std::clamp(longCropBefore_.right + dx, longCrop_.left + minSize, imageWidth);
      break;
    case LongPreviewDrag::CropT:
      longCrop_.top = std::clamp(longCropBefore_.top + dy, 0.0f, longCrop_.bottom - minSize);
      break;
    case LongPreviewDrag::CropB:
      longCrop_.bottom = std::clamp(longCropBefore_.bottom + dy, longCrop_.top + minSize, imageHeight);
      break;
    case LongPreviewDrag::CropTL:
      longCrop_.left = std::clamp(longCropBefore_.left + dx, 0.0f, longCrop_.right - minSize);
      longCrop_.top = std::clamp(longCropBefore_.top + dy, 0.0f, longCrop_.bottom - minSize);
      break;
    case LongPreviewDrag::CropTR:
      longCrop_.right = std::clamp(longCropBefore_.right + dx, longCrop_.left + minSize, imageWidth);
      longCrop_.top = std::clamp(longCropBefore_.top + dy, 0.0f, longCrop_.bottom - minSize);
      break;
    case LongPreviewDrag::CropBL:
      longCrop_.left = std::clamp(longCropBefore_.left + dx, 0.0f, longCrop_.right - minSize);
      longCrop_.bottom = std::clamp(longCropBefore_.bottom + dy, longCrop_.top + minSize, imageHeight);
      break;
    case LongPreviewDrag::CropBR:
      longCrop_.right = std::clamp(longCropBefore_.right + dx, longCrop_.left + minSize, imageWidth);
      longCrop_.bottom = std::clamp(longCropBefore_.bottom + dy, longCrop_.top + minSize, imageHeight);
      break;
    case LongPreviewDrag::CropMove: {
      const float width = longCropBefore_.right - longCropBefore_.left;
      const float height = longCropBefore_.bottom - longCropBefore_.top;
      longCrop_.left = std::clamp(longCropBefore_.left + dx, 0.0f, imageWidth - width);
      longCrop_.top = std::clamp(longCropBefore_.top + dy, 0.0f, imageHeight - height);
      longCrop_.right = longCrop_.left + width;
      longCrop_.bottom = longCrop_.top + height;
      break;
    }
    default: break;
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::LongPreviewGestureEnd(POINT point) {
  if (longPreviewDrag_ == LongPreviewDrag::None) return;
  if (longPreviewDrag_ == LongPreviewDrag::Annotate) {
    EndEditGesture(point);
    return;
  }
  LongPreviewGestureMove(point);
  longPreviewDrag_ = LongPreviewDrag::None;
  longCropOnThumb_ = false;
  if (GetCapture() == hwnd_) ReleaseCapture();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

// The thumbnail panel grows beside the selection: prefer the right side, then
// the left, then below/above, avoiding the toolbar and staying inside the
// work area.  It must never cover the selection itself — the panel is overlay
// content and would be stitched into the live capture.
RECT CaptureOverlay::ScrollPreviewPanelRect() const {
  if (!HasArea(selection_)) return RECT{};
  const RECT work = ToolbarWorkArea();
  const RECT toolbar = ToolbarRect();
  const int workHeight = std::max(1, static_cast<int>(work.bottom - work.top));
  const int selectionWidth = selection_.right - selection_.left;
  const int selectionHeight = selection_.bottom - selection_.top;
  const int panelWidth = std::clamp(selectionWidth * 3 / 5, 200, 320);
  const int panelHeight = std::clamp(selectionHeight, 200, std::max(200, workHeight - 24));
  const int shortHeight = std::min(panelHeight, 260);
  std::array<RECT, 6> candidates{{
      {selection_.right + 14, selection_.top,
       selection_.right + 14 + panelWidth, selection_.top + panelHeight},
      {selection_.left - 14 - panelWidth, selection_.top,
       selection_.left - 14, selection_.top + panelHeight},
      {selection_.right + 14, selection_.bottom - panelHeight,
       selection_.right + 14 + panelWidth, selection_.bottom},
      {selection_.left - 14 - panelWidth, selection_.bottom - panelHeight,
       selection_.left - 14, selection_.bottom},
      {selection_.left, selection_.bottom + 14,
       selection_.left + panelWidth, selection_.bottom + 14 + shortHeight},
      {selection_.left, selection_.top - 14 - shortHeight,
       selection_.left + panelWidth, selection_.top - 14},
  }};
  RECT overlap{};
  for (const RECT& candidate : candidates) {
    if (candidate.left < work.left || candidate.top < work.top ||
        candidate.right > work.right || candidate.bottom > work.bottom) {
      continue;
    }
    if (IntersectRect(&overlap, &candidate, &toolbar)) continue;
    return candidate;
  }
  // A clipped preview would look like missing rows. Only show a full panel
  // outside the live region and the toolbar.
  RECT fallback = candidates.front();
  const int width = fallback.right - fallback.left;
  const int height = fallback.bottom - fallback.top;
  fallback.left = std::clamp(static_cast<int>(fallback.left), static_cast<int>(work.left),
                             std::max(static_cast<int>(work.left),
                                      static_cast<int>(work.right) - width));
  fallback.top = std::clamp(static_cast<int>(fallback.top), static_cast<int>(work.top),
                            std::max(static_cast<int>(work.top),
                                     static_cast<int>(work.bottom) - height));
  fallback.right = fallback.left + width;
  fallback.bottom = fallback.top + height;
  RECT collision{};
  if (IntersectRect(&collision, &fallback, &selection_) ||
      IntersectRect(&collision, &fallback, &toolbar)) return {};
  return fallback;
}

void CaptureOverlay::DrawScrollPreviewPanel() {
  const RECT rect = ScrollPreviewPanelRect();
  if (!HasArea(rect)) return;
  const float left = static_cast<float>(rect.left);
  const float top = static_cast<float>(rect.top);
  const float width = static_cast<float>(rect.right - rect.left);
  const float height = static_cast<float>(rect.bottom - rect.top);
  if (width < 120 || height < 90) return;
  ComPtr<ID2D1SolidColorBrush> background, border;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.05f, .07f, .10f, .95f), &background);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.28f, .54f, .82f, .90f), &border);
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), 12, 12), background.Get());
  renderTarget_->DrawRoundedRectangle(
      D2D1::RoundedRect(D2D1::RectF(left + 1, top + 1, left + width - 1, top + height - 1), 11, 11),
      border.Get(), 1.0f);
  DrawText(subtitles_ ? L"字幕预览" : L"长截图预览", D2D1::RectF(left + 12, top + 5, left + width * 0.5f, top + 27),
           13, D2D1::ColorF(.96f, .98f, 1.0f, 1), DWRITE_TEXT_ALIGNMENT_LEADING,
           DWRITE_FONT_WEIGHT_SEMI_BOLD);
  const std::wstring dimensions = subtitles_ && !subtitles_->Count() ? L"等待字幕" : std::to_wstring(scrollImage_.width) + L" × " +
                                  std::to_wstring(std::max(0, scrollImage_.height)) + L" px";
  DrawText(dimensions, D2D1::RectF(left + width * 0.5f, top + 5, left + width - 12, top + 27),
           11, D2D1::ColorF(.62f, .72f, .86f, 1), DWRITE_TEXT_ALIGNMENT_TRAILING);

  if (subtitles_ && !subtitles_->Count()) {
    DrawText(L"未播放时可点击视频", {left + 6, top + 30, left + width - 6, top + height - 28},
             12, D2D1::ColorF(.74f, .83f, .96f, 1));
  }
  if (scrollPreviewBitmap_ && scrollPreviewWidth_ > 0 && scrollPreviewHeight_ > 0) {
    const D2D1_RECT_F body{left + 10, top + 31, left + width - 10, top + height - 28};
    const float bodyWidth = body.right - body.left;
    const float bodyHeight = body.bottom - body.top;
    // Contain-fit the texture window (tail for down, head for up, the whole
    // image for rightward captures) inside the panel body.
    const int validHeight = std::min(scrollPreviewHeight_, scrollImage_.height);
    const float scale = std::min(bodyWidth / scrollPreviewWidth_,
                                 bodyHeight / validHeight);
    const float drawWidth = scrollPreviewWidth_ * scale;
    const float drawHeight = validHeight * scale;
    const D2D1_RECT_F destination{body.left + (bodyWidth - drawWidth) * 0.5f,
                                  body.top + (bodyHeight - drawHeight) * 0.5f,
                                  body.left + (bodyWidth + drawWidth) * 0.5f,
                                  body.top + (bodyHeight + drawHeight) * 0.5f};
    renderTarget_->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->DrawBitmap(scrollPreviewBitmap_.Get(), destination, 1.0f,
                              D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                              D2D1::RectF(0, 0, static_cast<float>(scrollPreviewWidth_),
                                          static_cast<float>(validHeight)));
    renderTarget_->PopAxisAlignedClip();
  }
  const wchar_t* status = scrollStop_ == ScrollStop::None && !scrollFinishPending_
                              ? (subtitles_ ? L"空格补录 · Enter 完成 · Esc 取消" : L"滚动中 · Enter 完成 · Esc 取消")
                              : ScrollStatus();
  DrawText(status, D2D1::RectF(left + 10, top + height - 26, left + width - 10,
                               top + height - 6),
           11, D2D1::ColorF(.62f, .72f, .86f, 1));
}

void CaptureOverlay::UpdateTooltip(POINT point) {
  if (RangeDragging()) {
    tooltipVisible_ = false;
    return;
  }
  tooltipVisible_ = false;
  tooltipText_.clear();
  if (!editing_ || drawing_ || toolbarDragging_ || propertySliderDragging_) return;
  if (longPreview_) {
    if (const auto index = HitSubtitleDelete(point)) {
      tooltipText_ = L"删除第 " + std::to_wstring(*index + 1) + L" 条字幕 · Ctrl+Z 撤销";
      tooltipVisible_ = true;
      return;
    }
    if (Contains(ToolbarLongEntryRect(), point)) {
      tooltipText_ = L"裁剪"; tooltipVisible_ = true; return;
    }
    if (!Contains(ToolbarRect(), point) && HitLongThumb(point)) {
      tooltipText_ = L"拖动定位"; tooltipVisible_ = true; return;
    }
    if (longPreviewStage_ == LongPreviewStage::Crop) {
      if (HitSave(point)) { tooltipText_ = L"应用裁剪（Enter）"; tooltipVisible_ = true; return; }
      if (HitCopy(point)) { tooltipText_ = L"取消裁剪（Esc）"; tooltipVisible_ = true; return; }
    }
    // The rest of the bar is the ordinary editor bar, so use its shared
    // tool/property tooltip handling below.
  }
  if (longCaptureMode_) {
    // Long-capture bars: only their own controls have labels; everything else
    // drags.  While capturing, the selection is a live hole, so hovering the
    // page below never produces a tooltip.
    if (HitUtilityBack(point)) { tooltipText_ = subtitleSelecting_ ? L"返回长截图" : L"返回编辑"; tooltipVisible_ = true; return; }
    if (HitUtilityClose(point)) { tooltipText_ = L"退出截图"; tooltipVisible_ = true; return; }
    if (scrollCapturing_) {
      if (HitLongFinish(point)) tooltipText_ = L"结束长截图（Enter）";
      else if (HitLongCancel(point)) tooltipText_ = L"取消长截图（Esc）";
      else if (Contains(ToolbarRect(), point)) tooltipText_ = L"拖动工具栏";
    } else if (subtitleSelecting_) {
      if (Contains(SubtitleStartRect(true), point)) tooltipText_ = L"播放并采集，结束时尝试暂停（Enter）";
      else if (Contains(SubtitleStartRect(false), point)) tooltipText_ = L"直接采集字幕，不点击视频";
      else if (Contains(ToolbarRect(), point)) tooltipText_ = L"拖动工具栏";
    } else {
      if (Contains(ToolbarLongSubtitleRect(), point)) tooltipText_ = L"选择字幕高度并连续拼接";
      else if (HitLongDirection(ScrollDirection::Down, point)) tooltipText_ = L"向下滚动长截图";
      else if (HitLongDirection(ScrollDirection::Up, point)) tooltipText_ = L"向上滚动长截图";
      else if (HitLongDirection(ScrollDirection::Right, point)) tooltipText_ = L"向右滚动长截图";
      else if (Contains(ToolbarRect(), point)) tooltipText_ = L"拖动工具栏";
    }
    tooltipVisible_ = !tooltipText_.empty();
    return;
  }
  if (!Contains(ToolbarRect(), point)) return;
  static constexpr std::array<const wchar_t*, 9> toolTips{{
      L"画笔", L"矩形", L"圆形", L"直线", L"箭头", L"文字", L"马赛克画笔", L"马赛克矩形", L"选择/调整"}};
  for (size_t index = 0; index < toolButtons_.size(); ++index) {
    if (Contains(ToolbarToolRect(index), point)) {
      tooltipText_ = toolTips[index]; tooltipVisible_ = true; return;
    }
  }
  if (HitCopy(point)) { tooltipText_ = L"复制到剪贴板"; tooltipVisible_ = true; return; }
  if (HitSave(point)) { tooltipText_ = L"保存为图片"; tooltipVisible_ = true; return; }
  if (HitLongEntry(point)) { tooltipText_ = L"长截图"; tooltipVisible_ = true; return; }
  if (HitUtilityBack(point)) {
    tooltipText_ = !longPreview_ ? L"返回选区" :
        longPreviewStage_ == LongPreviewStage::View ? L"返回长截图" : L"返回长截图预览";
    tooltipVisible_ = true; return;
  }
  if (HitUtilityClose(point)) { tooltipText_ = L"退出截图"; tooltipVisible_ = true; return; }
  if (HasSizeControl() && Contains(PropertyLayout(false).left, point)) {
    tooltipText_ = tool_ == Tool::MosaicBrush ? L"画笔直径（像素）" : tool_ == Tool::Text ? L"字号（像素）" : L"线宽（像素）";
    tooltipVisible_ = true; return;
  }
  if (HitTestColorPreset(point)) return;  // palette dots intentionally have no tooltip
  if (HitTestToolbarMoreColor(point)) {
    tooltipText_ = tool_ == Tool::Text ? L"自定义文字色" : L"自定义描边色";
    tooltipVisible_ = true; return;
  }
  if (HitTestFillColorPreset(point)) return;  // fill palette dots intentionally have no tooltip
  if (HitTestToolbarFillMoreColor(point)) { tooltipText_ = L"自定义填充色"; tooltipVisible_ = true; return; }
  if (const auto property = HitTestProperty(point)) {
    switch (*property) {
      case PropertyAction::Size: return;
      case PropertyAction::Color: tooltipText_ = L"更多颜色"; break;
      case PropertyAction::Opacity: tooltipText_ = L"透明度"; break;
      case PropertyAction::FillToggle: tooltipText_ = ActiveFillOpacity() > 0 ? L"关闭填充" : L"开启填充"; break;
      case PropertyAction::FillColor: tooltipText_ = L"填充颜色"; break;
      case PropertyAction::FillOpacity: tooltipText_ = L"填充透明度"; break;
      case PropertyAction::MosaicPixel: tooltipText_ = L"像素化"; break;
      case PropertyAction::MosaicBlur: tooltipText_ = L"模糊"; break;
      case PropertyAction::MosaicCover: tooltipText_ = L"纯黑覆盖，不透明、无羽化"; break;
      case PropertyAction::MosaicStrength: tooltipText_ = L"马赛克强度"; break;
      case PropertyAction::MosaicFeather: tooltipText_ = L"边缘羽化"; break;
      case PropertyAction::TextHorizontal: tooltipText_ = L"横排文字"; break;
      case PropertyAction::TextVertical: tooltipText_ = L"竖排文字"; break;
      case PropertyAction::ArrowFilled: tooltipText_ = L"实心直箭头"; break;
      case PropertyAction::ArrowOpen: tooltipText_ = L"开口直箭头"; break;
      case PropertyAction::ArrowDashed: tooltipText_ = L"空心虚线箭头"; break;
      case PropertyAction::ArrowCurve: tooltipText_ = L"开口曲线箭头"; break;
      case PropertyAction::ArrowDashedCurve: tooltipText_ = L"空心虚线曲箭头"; break;
      case PropertyAction::Curvature: tooltipText_ = ActiveArrow().Curved() ? L"曲率" : L"选用曲线箭头后可调节曲率"; break;
      case PropertyAction::CornerRadius: tooltipText_ = L"圆角半径（像素）"; break;
      case PropertyAction::LineDensity: tooltipText_ = L"虚线密度，最右端为实线"; break;
      case PropertyAction::Stabilization: tooltipText_ = L"画笔防抖，0% 保留原始轨迹"; break;
      case PropertyAction::OutlineWidth:
        tooltipText_ = ActiveTextStyle()->outline ? L"描边宽度（像素）" : L"开启描边后可调节宽度";
        break;
      case PropertyAction::TextOutline: tooltipText_ = L"文字描边开关"; break;
      case PropertyAction::FrameToggle: tooltipText_ = L"截图外框阴影开关"; break;
      default: break;
    }
    tooltipVisible_ = !tooltipText_.empty();
    return;
  }
  tooltipText_ = L"拖动工具栏";
  tooltipVisible_ = true;
}

void CaptureOverlay::DrawTooltip() {
  if (!tooltipVisible_ || tooltipText_.empty() || drawing_ || toolbarDragging_ || propertySliderDragging_) return;
  const auto row = HitSubtitleDelete(currentPoint_);
  const RECT toolbar = row ? SubtitleDeleteRect(*row) : ToolbarRect();
  const int width = std::clamp(static_cast<int>(tooltipText_.size()) * 14 + 24, 76, 280);
  const int height = 28;
  int left = toolbar.left + (toolbar.right - toolbar.left - width) / 2;
  left = std::clamp(left, 4, std::max(4, static_cast<int>(snapshot_.width) - width - 4));
  int top = toolbar.bottom + 5;
  if (top + height > static_cast<int>(snapshot_.height) - 4)
    top = std::max(4, static_cast<int>(toolbar.top) - height - 5);
  RECT rect{left, top, left + width, top + height};
  ComPtr<ID2D1SolidColorBrush> background, border;
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.03f, .05f, .08f, .96f), &background);
  renderTarget_->CreateSolidColorBrush(D2D1::ColorF(.28f, .54f, .82f, .98f), &border);
  renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), 7, 7), background.Get());
  renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(rect), 7, 7), border.Get(), 1.0f);
  DrawText(tooltipText_, ToD2D(rect), 12, D2D1::ColorF(.92f, .96f, 1.0f, 1.0f));
}

void CaptureOverlay::DrawText(std::wstring_view text, const D2D1_RECT_F& rect, float size,
                              D2D1_COLOR_F color, DWRITE_TEXT_ALIGNMENT alignment,
                              DWRITE_FONT_WEIGHT weight) {
  ComPtr<IDWriteTextFormat> format;
  if (FAILED(dwriteFactory_->CreateTextFormat(AppTypeface(), nullptr, weight,
      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &format))) return;
  format->SetTextAlignment(alignment); format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  ComPtr<ID2D1SolidColorBrush> brush; renderTarget_->CreateSolidColorBrush(color, &brush);
  renderTarget_->DrawTextW(text.data(), static_cast<UINT32>(text.size()), format.Get(), rect, brush.Get());
}

std::optional<Tool> CaptureOverlay::HitTestTool(POINT point) const {
  for (size_t index = 0; index < toolButtons_.size(); ++index) {
    if (Contains(ToolbarToolRect(index), point)) return toolButtons_[index].tool;
  }
  return std::nullopt;
}

std::vector<CaptureOverlay::PropertyButton> CaptureOverlay::PropertyButtons() const {
  std::vector<PropertyButton> result;
  if (tool_ == Tool::Select || (longPreview_ && longPreviewStage_ == LongPreviewStage::Crop)) return result;
  const auto main = PropertyLayout(false), extra = PropertyLayout(true);
  const auto slider = [&](PropertyAction action, RECT rect) {
    result.push_back({action, rect, L"", false, true});
  };
  if (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle) {
    const auto style = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
    if (style != MosaicStyle::Cover) {
      if (tool_ == Tool::MosaicRectangle) slider(PropertyAction::MosaicFeather, main.left);
      slider(PropertyAction::MosaicStrength, main.right);
    }
    const auto cell = [&](LONG index) {
      const auto& r = main.middle;
      const LONG w = r.right - r.left;
      return RECT{r.left + index * w / 3, r.top, r.left + (index + 1) * w / 3, r.bottom};
    };
    result.push_back({PropertyAction::MosaicPixel, cell(0), L"像素化"});
    result.push_back({PropertyAction::MosaicBlur, cell(1), L"模糊"});
    result.push_back({PropertyAction::MosaicCover, cell(2), L"覆盖"});
    return result;
  }
  slider(PropertyAction::Opacity, main.right);
  const auto part = [&](LONG index, LONG count) {
    const auto& band = extra.left;
    const auto edge = [&](LONG i) { return band.left + i * (band.right - band.left) / count; };
    return RECT{edge(index), band.top, edge(index + 1), band.bottom};
  };
  if (tool_ == Tool::Arrow) {
    LONG index = 0;
    for (auto action : {PropertyAction::ArrowFilled, PropertyAction::ArrowOpen, PropertyAction::ArrowDashed,
                        PropertyAction::ArrowCurve, PropertyAction::ArrowDashedCurve})
      result.push_back({action, part(index++, 5), L""});
    slider(PropertyAction::Curvature, main.middle);
  } else if (tool_ == Tool::Line) {
    slider(PropertyAction::LineDensity, main.middle);
  } else if (tool_ == Tool::Pen) {
    slider(PropertyAction::Stabilization, main.middle);
  } else if (tool_ == Tool::Text) {
    slider(PropertyAction::OutlineWidth, main.middle);
    auto outline = part(2, 3);
    outline.left += kToolbarToolGap;
    result.push_back({PropertyAction::TextHorizontal, part(0, 3), L"横排"});
    result.push_back({PropertyAction::TextVertical, part(1, 3), L"竖排"});
    result.push_back({PropertyAction::TextOutline, outline, L"文字描边", true});
  } else if (ActiveShape()) {
    if (tool_ == Tool::Rectangle) slider(PropertyAction::CornerRadius, extra.left);
    result.push_back({PropertyAction::FillToggle, PaletteCell(0, true), L""});
    result.push_back({PropertyAction::FillColor, extra.middle, L"填充颜色"});
    slider(PropertyAction::FillOpacity, extra.right);
  }
  return result;
}

std::optional<CaptureOverlay::PropertyAction> CaptureOverlay::HitTestProperty(POINT point) const {
  for (const PropertyButton& button : PropertyButtons()) {
    if (button.action == PropertyAction::FillColor) continue;
    if (!Contains(button.rect, point)) continue;
    return button.action;
  }
  return std::nullopt;
}

std::optional<ArrowKind> CaptureOverlay::ArrowChoice(PropertyAction action) {
  switch (action) {
    case PropertyAction::ArrowFilled: return ArrowKind::Filled;
    case PropertyAction::ArrowOpen: return ArrowKind::Open;
    case PropertyAction::ArrowDashed: return ArrowKind::Dashed;
    case PropertyAction::ArrowCurve: return ArrowKind::Curve;
    case PropertyAction::ArrowDashedCurve: return ArrowKind::DashedCurve;
    default: return std::nullopt;
  }
}

void CaptureOverlay::ActivateProperty(PropertyAction action) {
  if (const auto kind = ArrowChoice(action)) {
    ActiveArrow().kind = *kind;
    if (!selectedCommand_ && configChanged_) configChanged_();
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  switch (action) {
    default: break;
    case PropertyAction::Size: break;
    case PropertyAction::Color: ChooseActiveColor(); break;
    case PropertyAction::Opacity: CycleActiveOpacity(); break;
    case PropertyAction::FillColor: ChooseFillColor(); break;
    case PropertyAction::FillOpacity: CycleFillOpacity(); break;
    case PropertyAction::FillToggle: {
      if (ShapeSetting* shape = ActiveShape()) {
        shape->fillOpacity = shape->fillOpacity > 0.0f ? 0.0f : 0.5f;
        if (shape->fillOpacity > 0.0f && (shape->fill.rgba & 0xFFu) == 0) shape->fill.rgba |= 0xFFu;
        if (configChanged_) configChanged_();
      }
      break;
    }
    case PropertyAction::MosaicPixel:
    case PropertyAction::MosaicBlur:
    case PropertyAction::MosaicCover: {
      const auto mode = action == PropertyAction::MosaicCover ? MosaicStyle::Cover :
                        action == PropertyAction::MosaicBlur ? MosaicStyle::Blur : MosaicStyle::Pixel;
      if (MosaicCommand* mosaic = ActiveMosaic()) {
        mosaic->style = mode;
        if (longPreview_) RebuildLongMosaicPixels();
      } else {
        config_.mosaicStyle = mode;
        if (configChanged_) configChanged_();
      }
      break;
    }
    case PropertyAction::MosaicStrength:
    case PropertyAction::MosaicFeather:
      break;
    case PropertyAction::FrameToggle:
      config_.frameEnabled = !config_.frameEnabled;
      if (configChanged_) configChanged_();
      break;
    case PropertyAction::TextHorizontal:
    case PropertyAction::TextVertical:
      ActiveTextStyle()->vertical = action == PropertyAction::TextVertical;
      if (configChanged_) configChanged_();
      break;
    case PropertyAction::TextOutline:
      ActiveTextStyle()->outline = !ActiveTextStyle()->outline;
      if (configChanged_) configChanged_();
      break;
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

bool CaptureOverlay::HitCopy(POINT point) const {
  return Contains(ToolbarCopyRect(), point);
}

bool CaptureOverlay::HitSave(POINT point) const {
  return Contains(ToolbarSaveRect(), point);
}

PointF CaptureOverlay::ToSelectionPoint(POINT point) const { return {static_cast<float>(point.x - selection_.left), static_cast<float>(point.y - selection_.top)}; }

TextSetting* CaptureOverlay::ActiveTextStyle() {
  if (selectedCommand_ && tool_ == Tool::Text) {
    if (EditCommand* command = document_.At(*selectedCommand_)) {
      if (auto* text = std::get_if<TextCommand>(command)) return &text->style;
    }
  }
  return &config_.text;
}

const TextSetting* CaptureOverlay::ActiveTextStyle() const {
  if (selectedCommand_ && tool_ == Tool::Text) {
    if (const EditCommand* command = document_.At(*selectedCommand_)) {
      if (const auto* text = std::get_if<TextCommand>(command)) return &text->style;
    }
  }
  return &config_.text;
}

ShapeSetting* CaptureOverlay::ActiveShape() {
  if (selectedCommand_ && (tool_ == Tool::Rectangle || tool_ == Tool::Ellipse)) {
    if (EditCommand* command = document_.At(*selectedCommand_)) {
      if (auto* shape = std::get_if<ShapeCommand>(command); shape && CommandMatchesTool(*command, tool_))
        return &shape->style;
    }
  }
  if (tool_ == Tool::Rectangle) return &config_.rectangle;
  if (tool_ == Tool::Ellipse) return &config_.ellipse;
  return nullptr;
}

const ShapeSetting* CaptureOverlay::ActiveShape() const {
  if (selectedCommand_ && (tool_ == Tool::Rectangle || tool_ == Tool::Ellipse)) {
    if (const EditCommand* command = document_.At(*selectedCommand_)) {
      if (const auto* shape = std::get_if<ShapeCommand>(command); shape && CommandMatchesTool(*command, tool_))
        return &shape->style;
    }
  }
  if (tool_ == Tool::Rectangle) return &config_.rectangle;
  if (tool_ == Tool::Ellipse) return &config_.ellipse;
  return nullptr;
}

MosaicCommand* CaptureOverlay::ActiveMosaic() {
  if (selectedCommand_ && (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle)) {
    if (EditCommand* command = document_.At(*selectedCommand_)) {
      if (auto* mosaic = std::get_if<MosaicCommand>(command); mosaic && CommandMatchesTool(*command, tool_))
        return mosaic;
    }
  }
  return nullptr;
}

const MosaicCommand* CaptureOverlay::ActiveMosaic() const {
  if (selectedCommand_ && (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle)) {
    if (const EditCommand* command = document_.At(*selectedCommand_)) {
      if (const auto* mosaic = std::get_if<MosaicCommand>(command); mosaic && CommandMatchesTool(*command, tool_))
        return mosaic;
    }
  }
  return nullptr;
}

ArrowOptions& CaptureOverlay::ActiveArrow() {
  return const_cast<ArrowOptions&>(std::as_const(*this).ActiveArrow());
}

const ArrowOptions& CaptureOverlay::ActiveArrow() const {
  if (selectedCommand_) {
    if (auto* shape = std::get_if<ShapeCommand>(document_.At(*selectedCommand_));
        shape && shape->kind == ShapeKind::Arrow) return shape->arrow;
  }
  return config_.arrowOptions;
}

float& CaptureOverlay::ActiveLineDensity() {
  if (selectedCommand_) {
    if (auto* shape = std::get_if<ShapeCommand>(document_.At(*selectedCommand_));
        shape && shape->kind == ShapeKind::Line) return shape->lineDensity;
  }
  return config_.lineDensity;
}

float& CaptureOverlay::ActiveStabilization() {
  if (selectedCommand_) {
    if (auto* pen = std::get_if<PenCommand>(document_.At(*selectedCommand_))) return pen->stabilization;
  }
  return config_.penStabilization;
}

StrokeSetting* CaptureOverlay::ActiveStroke() {
  if (selectedCommand_) {
    if (EditCommand* command = document_.At(*selectedCommand_)) {
      if (tool_ == Tool::Pen) {
        if (auto* pen = std::get_if<PenCommand>(command)) return &pen->style;
      } else if (auto* shape = std::get_if<ShapeCommand>(command); shape && CommandMatchesTool(*command, tool_)) {
        return &shape->style.stroke;
      }
    }
  }
  switch (tool_) {
    case Tool::Pen: return &config_.pen;
    case Tool::Rectangle: return &config_.rectangle.stroke;
    case Tool::Ellipse: return &config_.ellipse.stroke;
    case Tool::Line: return &config_.line;
    case Tool::Arrow: return &config_.arrow;
    case Tool::Frame: return &config_.frame;
    default: return nullptr;
  }
}

void CaptureOverlay::AdjustActiveSize(float delta) {
  if (!HasSizeControl()) return;
  const float step = tool_ == Tool::MosaicBrush ? 4.0f :
                     tool_ == Tool::Text ? 2.0f : 1.0f;
  SetActiveSize(ActiveSize() + delta * step);
}

void CaptureOverlay::CycleActiveOpacity() {
  if (tool_ == Tool::Text) {
    TextSetting* style = ActiveTextStyle();
    style->opacity -= .25f;
    if (style->opacity < .24f) style->opacity = 1.0f;
  } else if (StrokeSetting* stroke = ActiveStroke()) {
    stroke->opacity -= .25f; if (stroke->opacity < .24f) stroke->opacity = 1.0f;
  } else return;
  if (configChanged_) configChanged_();
}

void CaptureOverlay::ChooseActiveColor() {
  ColorSetting* color = ActiveColor(); if (!color) return;
  if (ChooseColorFor(hwnd_, *color)) {
    if (configChanged_) configChanged_();
  }
}

void CaptureOverlay::ChooseFillColor() {
  ShapeSetting* shape = ActiveShape();
  if (shape && ChooseColorFor(hwnd_, shape->fill)) {
    if (shape->fillOpacity <= 0) shape->fillOpacity = .5f;
    if (configChanged_) configChanged_();
  }
}

void CaptureOverlay::CycleFillOpacity() {
  ShapeSetting* shape = ActiveShape();
  if (!shape) return;
  shape->fillOpacity += .25f;
  if (shape->fillOpacity > 1.0f) shape->fillOpacity = 0.0f;
  if (configChanged_) configChanged_();
}

float CaptureOverlay::ActiveSize() const {
  if (tool_ == Tool::Text) return ActiveTextStyle()->size;
  if (tool_ == Tool::MosaicBrush) {
    if (const MosaicCommand* mosaic = ActiveMosaic()) return mosaic->brushSize;
    return config_.mosaicBrushSize;
  }
  if (const StrokeSetting* stroke = const_cast<CaptureOverlay*>(this)->ActiveStroke()) return stroke->width;
  return 1.0f;
}

void CaptureOverlay::SetActiveSize(float size) {
  if (!HasSizeControl()) return;
  if (tool_ == Tool::Text) ActiveTextStyle()->size = std::clamp(size, 8.0f, 256.0f);
  else if (tool_ == Tool::MosaicBrush && ActiveMosaic())
    ActiveMosaic()->brushSize = std::clamp(size, 4.0f, 256.0f);
  else if (tool_ == Tool::MosaicBrush)
    config_.mosaicBrushSize = std::clamp(size, 4.0f, 256.0f);
  else if (StrokeSetting* stroke = ActiveStroke()) stroke->width = std::clamp(size, 1.0f, 128.0f);
  else return;
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

ColorSetting* CaptureOverlay::ActiveColor() {
  if (tool_ == Tool::Text) return &ActiveTextStyle()->color;
  if (StrokeSetting* stroke = ActiveStroke()) return &stroke->color;
  return nullptr;
}

float CaptureOverlay::ActiveOpacity() const {
  if (tool_ == Tool::Text) return ActiveTextStyle()->opacity;
  if (const StrokeSetting* stroke = const_cast<CaptureOverlay*>(this)->ActiveStroke()) return stroke->opacity;
  return 1.0f;
}

void CaptureOverlay::SetActiveOpacity(float opacity) {
  opacity = std::clamp(opacity, 0.0f, 1.0f);
  if (tool_ == Tool::Text) ActiveTextStyle()->opacity = opacity;
  else if (StrokeSetting* stroke = ActiveStroke()) stroke->opacity = opacity;
  else return;
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

float CaptureOverlay::ActiveFillOpacity() const {
  const ShapeSetting* shape = ActiveShape();
  return shape ? shape->fillOpacity : 0.0f;
}

void CaptureOverlay::SetActiveFillOpacity(float opacity) {
  ShapeSetting* shape = ActiveShape();
  if (!shape) return;
  shape->fillOpacity = std::clamp(opacity, 0.0f, 1.0f);
  if (shape->fillOpacity > 0) shape->fill.rgba |= 0xFFu;
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

float CaptureOverlay::ActiveMosaicStrength() const {
  const MosaicStyle style = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
  if (const MosaicCommand* mosaic = ActiveMosaic()) return style == MosaicStyle::Pixel
                                                         ? static_cast<float>(mosaic->pixelSize)
                                                         : mosaic->blurRadius;
  return style == MosaicStyle::Pixel ? static_cast<float>(config_.mosaicPixelSize) : config_.mosaicBlurRadius;
}

void CaptureOverlay::SetActiveMosaicStrength(float value) {
  const MosaicStyle style = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
  if (MosaicCommand* mosaic = ActiveMosaic()) {
    if (style == MosaicStyle::Pixel) mosaic->pixelSize = std::clamp(static_cast<int>(std::lround(value)), 2, 128);
    else mosaic->blurRadius = std::clamp(value, 1.0f, 64.0f);
  } else if (style == MosaicStyle::Pixel) config_.mosaicPixelSize = std::clamp(static_cast<int>(std::lround(value)), 2, 128);
  else config_.mosaicBlurRadius = std::clamp(value, 1.0f, 64.0f);
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

float CaptureOverlay::ActiveMosaicFeather() const {
  if (const MosaicCommand* mosaic = ActiveMosaic()) {
    if (!mosaic->brush) return mosaic->feather;
  } else if (config_.mosaicFeather >= 0.0f) {
    return config_.mosaicFeather;
  }
  // No explicit override yet: keep the strength-derived default visible.
  const MosaicStyle style = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
  const int pixelSize = ActiveMosaic() ? ActiveMosaic()->pixelSize : config_.mosaicPixelSize;
  const float blurRadius = ActiveMosaic() ? ActiveMosaic()->blurRadius : config_.mosaicBlurRadius;
  return RectMosaicFeather(style, pixelSize, blurRadius);
}

void CaptureOverlay::SetActiveMosaicFeather(float value) {
  value = std::clamp(value, 0.0f, 32.0f);
  if (MosaicCommand* mosaic = ActiveMosaic()) {
    if (mosaic->brush) return;
    mosaic->feather = value;
  } else {
    config_.mosaicFeather = value;
  }
  if (!propertySliderDragging_ && !selectedCommand_ && configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

bool CaptureOverlay::HasSizeControl() const {
  return tool_ != Tool::Select && tool_ != Tool::MosaicRectangle &&
         !(longPreview_ && longPreviewStage_ == LongPreviewStage::Crop);
}

std::optional<size_t> CaptureOverlay::HitTestColorPreset(POINT point) const {
  if (!HasSizeControl() || !const_cast<CaptureOverlay*>(this)->ActiveColor()) return std::nullopt;
  for (size_t i = 0; i < kPresetColors.size(); ++i) {
    if (Contains(ToolbarPresetRect(i), point)) return i;
  }
  return std::nullopt;
}

std::optional<size_t> CaptureOverlay::HitTestFillColorPreset(POINT point) const {
  if (!HasSizeControl() || !ActiveShape()) return std::nullopt;
  for (size_t i = 0; i < kPresetColors.size(); ++i) {
    if (Contains(ToolbarFillPresetRect(i), point)) return i;
  }
  return std::nullopt;
}

void CaptureOverlay::SetActivePresetColor(size_t index) {
  ColorSetting* color = ActiveColor();
  if (!color || index >= kPresetColors.size()) return;
  color->rgba = kPresetColors[index];
  if (configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::SetActiveFillPresetColor(size_t index) {
  ShapeSetting* shape = ActiveShape();
  if (!shape || index >= kPresetColors.size()) return;
  shape->fill.rgba = kPresetColors[index];
  if (shape->fillOpacity <= 0) shape->fillOpacity = .5f;
  if (configChanged_) configChanged_();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::ShowEditorContextMenu(POINT point) {
  HMENU menu = CreatePopupMenu();
  HMENU tools = CreatePopupMenu();
  HMENU colors = CreatePopupMenu();
  HMENU sizes = HasSizeControl() ? CreatePopupMenu() : nullptr;
  HMENU opacity = CreatePopupMenu();
  if (!menu || !tools || !colors || (HasSizeControl() && !sizes) || !opacity) return;
  ScopeExit cleanup{[&] { DestroyMenu(menu); }};
  for (size_t i = 0; i < kContextTools.size(); ++i) {
    AppendMenuW(tools, MF_STRING | (tool_ == kContextTools[i] ? MF_CHECKED : 0),
                kContextToolBase + static_cast<UINT>(i), kContextToolNames[i]);
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(tools), L"工具");
  if (ActiveColor()) {
    for (size_t i = 0; i < kPresetColors.size(); ++i)
      AppendMenuW(colors, MF_STRING, kContextColorBase + static_cast<UINT>(i), kPresetNames[i]);
    AppendMenuW(colors, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(colors, MF_STRING, kContextMoreColor, L"更多颜色…");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(colors), L"颜色");
  }
  if (HasSizeControl()) {
    for (size_t i = 0; i < kContextSizes.size(); ++i) {
      const std::wstring label = std::to_wstring(static_cast<int>(kContextSizes[i])) + L" px";
      AppendMenuW(sizes, MF_STRING, kContextSizeBase + static_cast<UINT>(i), label.c_str());
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sizes), L"尺寸");
  }
  for (size_t i = 0; i < kContextOpacities.size(); ++i) {
    const std::wstring label = std::to_wstring(static_cast<int>(kContextOpacities[i] * 100)) + L"%";
    AppendMenuW(opacity, MF_STRING, kContextOpacityBase + static_cast<UINT>(i), label.c_str());
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(opacity), L"透明度");
  if (tool_ == Tool::Rectangle || tool_ == Tool::Ellipse) {
    HMENU fill = CreatePopupMenu();
    AppendMenuW(fill, MF_STRING, kContextFillOpacityBase, L"无填充");
    for (size_t i = 0; i < kContextOpacities.size(); ++i) {
      const std::wstring label = std::to_wstring(static_cast<int>(kContextOpacities[i] * 100)) + L"%";
      AppendMenuW(fill, MF_STRING, kContextFillOpacityBase + 1 + static_cast<UINT>(i), label.c_str());
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(fill), L"填充透明度");
  }
  if (tool_ == Tool::MosaicBrush || tool_ == Tool::MosaicRectangle) {
    HMENU style = CreatePopupMenu();
    const MosaicStyle activeStyle = ActiveMosaic() ? ActiveMosaic()->style : config_.mosaicStyle;
    AppendMenuW(style, MF_STRING | (activeStyle == MosaicStyle::Pixel ? MF_CHECKED : 0),
                kContextMosaicPixel, L"像素化");
    AppendMenuW(style, MF_STRING | (activeStyle == MosaicStyle::Blur ? MF_CHECKED : 0),
                kContextMosaicBlur, L"模糊");
    AppendMenuW(style, MF_STRING | (activeStyle == MosaicStyle::Cover ? MF_CHECKED : 0),
                kContextMosaicCover, L"覆盖");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(style), L"马赛克样式");
  }
  if (tool_ == Tool::Text) {
    HMENU orientation = CreatePopupMenu();
    const bool vertical = ActiveTextStyle()->vertical;
    AppendMenuW(orientation, MF_STRING | (!vertical ? MF_CHECKED : 0),
                kContextTextHorizontal, L"横排");
    AppendMenuW(orientation, MF_STRING | (vertical ? MF_CHECKED : 0),
                kContextTextVertical, L"竖排");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(orientation), L"文字方向");
    AppendMenuW(menu, MF_STRING | (ActiveTextStyle()->outline ? MF_CHECKED : 0),
                kContextTextOutline, L"文字描边");
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (document_.CanUndo() ? 0 : MF_GRAYED), kContextUndo, L"撤销\tCtrl+Z");
  AppendMenuW(menu, MF_STRING | (document_.CanRedo() ? 0 : MF_GRAYED), kContextRedo, L"重做\tCtrl+Y");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kContextCopy, L"复制\tCtrl+C");
  AppendMenuW(menu, MF_STRING, kContextSave, L"保存\tCtrl+S");
  AppendMenuW(menu, MF_STRING, kContextCancel, L"取消截图\tEsc");

  POINT screen = point;
  ClientToScreen(hwnd_, &screen);
  SetForegroundWindow(hwnd_);
  const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                      screen.x, screen.y, 0, hwnd_, nullptr);
  PostMessageW(hwnd_, WM_NULL, 0, 0);
  if (command >= kContextToolBase && command < kContextToolBase + kContextTools.size())
    SelectTool(kContextTools[command - kContextToolBase]);
  else if (command >= kContextColorBase && command < kContextColorBase + kPresetColors.size())
    SetActivePresetColor(command - kContextColorBase);
  else if (command == kContextMoreColor) ChooseActiveColor();
  else if (command >= kContextSizeBase && command < kContextSizeBase + kContextSizes.size())
    SetActiveSize(kContextSizes[command - kContextSizeBase]);
  else if (command >= kContextOpacityBase && command < kContextOpacityBase + kContextOpacities.size()) {
    const float value = kContextOpacities[command - kContextOpacityBase];
    if (tool_ == Tool::Text) ActiveTextStyle()->opacity = value;
    else if (StrokeSetting* stroke = ActiveStroke()) stroke->opacity = value;
    if (configChanged_) configChanged_();
  } else if (command >= kContextFillOpacityBase && command <= kContextFillOpacityBase + kContextOpacities.size()) {
    ShapeSetting* shape = ActiveShape();
    if (!shape) return;
    shape->fillOpacity = command == kContextFillOpacityBase ? 0.0f :
        kContextOpacities[command - kContextFillOpacityBase - 1];
    if (configChanged_) configChanged_();
  } else if (command == kContextMosaicPixel || command == kContextMosaicBlur || command == kContextMosaicCover) {
    ActivateProperty(command == kContextMosaicCover ? PropertyAction::MosaicCover :
                     command == kContextMosaicBlur ? PropertyAction::MosaicBlur : PropertyAction::MosaicPixel);
  } else if (command == kContextTextHorizontal || command == kContextTextVertical) {
    ActiveTextStyle()->vertical = command == kContextTextVertical;
    if (configChanged_) configChanged_();
  } else if (command == kContextTextOutline) {
    ActiveTextStyle()->outline = !ActiveTextStyle()->outline;
    if (configChanged_) configChanged_();
  } else if (command == kContextUndo) document_.Undo();
  else if (command == kContextRedo) document_.Redo();
  else if (command == kContextCopy) Complete(CaptureCompletion::Copy);
  else if (command == kContextSave) Complete(CaptureCompletion::Save);
  else if (command == kContextCancel) Cancel();
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::BeginTextInput(POINT point, std::optional<size_t> existingCommand) {
  if (textEdit_) CommitTextInput();
  textPlacementReleasePending_ = false;
  textEditingCommand_ = existingCommand;
  std::wstring initialValue;
  if (existingCommand) {
    const EditCommand* command = document_.At(*existingCommand);
    const auto* text = command ? std::get_if<TextCommand>(command) : nullptr;
    if (!text) {
      textEditingCommand_.reset();
    } else {
      textOrigin_ = text->origin;
      textInputStyle_ = text->style;
      initialValue = text->text;
      if (longPreview_) {
        const D2D1_POINT_2F imageOrigin = LongPreviewImageOrigin();
        const float scale = LongPreviewScale();
        point = {static_cast<LONG>(std::lround(imageOrigin.x + text->origin.x * scale)),
                 static_cast<LONG>(std::lround(imageOrigin.y + text->origin.y * scale))};
      } else {
        point = {selection_.left + static_cast<LONG>(std::lround(text->origin.x)),
                 selection_.top + static_cast<LONG>(std::lround(text->origin.y))};
      }
    }
  } else {
    textOrigin_ = longPreview_ ? LongPreviewToImage(point) : ToSelectionPoint(point);
    textInputStyle_ = config_.text;
  }
  int x = 0;
  int y = 0;
  if (longPreview_) {
    const D2D1_RECT_F viewport = LongPreviewViewportRect();
    const int left = static_cast<int>(std::floor(viewport.left));
    const int top = static_cast<int>(std::floor(viewport.top));
    const int right = std::max(left, static_cast<int>(std::ceil(viewport.right)) - 2);
    const int bottom = std::max(top, static_cast<int>(std::ceil(viewport.bottom)) - 2);
    x = std::clamp(static_cast<int>(point.x), left, right);
    y = std::clamp(static_cast<int>(point.y), top, bottom);
  } else {
    const int selectionLeft = static_cast<int>(selection_.left);
    const int selectionTop = static_cast<int>(selection_.top);
    x = std::clamp(static_cast<int>(point.x), selectionLeft,
                   std::max(selectionLeft, static_cast<int>(selection_.right) - 2));
    y = std::clamp(static_cast<int>(point.y), selectionTop,
                   std::max(selectionTop, static_cast<int>(selection_.bottom) - 2));
  }
  // The EDIT is an invisible keyboard/IME host.  DrawDocument renders the
  // current value through the same DWrite path used by committed text.
  // ES_AUTOHSCROLL keeps the multiline host on one logical column: the host
  // window is 2px wide and only serves keyboard/IME input, so soft word wrap
  // would scramble EM_POSFROMCHAR caret positions even though DrawDocument
  // renders the real text.  ES_WANTRETURN makes Enter insert a CRLF.
  textEdit_ = CreateWindowExW(WS_EX_TRANSPARENT, L"EDIT", L"",
      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL |
          ES_WANTRETURN | ES_NOHIDESEL,
      x, y, 2, 2, hwnd_, nullptr, instance_, nullptr);
  if (!textEdit_) return;
  LOGFONTW font{};
  font.lfHeight = -std::max(8L, static_cast<LONG>(std::lround(textInputStyle_.size)));
  font.lfWeight = FW_NORMAL;
  font.lfQuality = CLEARTYPE_QUALITY;
  wcsncpy_s(font.lfFaceName, AppTypeface(), _TRUNCATE);
  textEditFont_ = CreateFontIndirectW(&font);
  SendMessageW(textEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(textEditFont_), TRUE);
  SendMessageW(textEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(8, 8));
  if (!initialValue.empty()) SetWindowTextW(textEdit_, initialValue.c_str());
  SetWindowSubclass(textEdit_, TextEditProc, 1, reinterpret_cast<DWORD_PTR>(this));
  SetFocus(textEdit_);
  textImeComposing_ = false;
  // Re-opened text gets the caret at its end so users can append right away;
  // Home/End and the arrow keys still reach any line.
  const DWORD caret = static_cast<DWORD>(initialValue.size());
  SendMessageW(textEdit_, EM_SETSEL, caret, caret);
  UpdateTextImePosition();
  textCaretBlinkStart_ = GetTickCount64();
  UINT blink = GetCaretBlinkTime();
  if (blink == 0 || blink == INFINITE) blink = 530;
  SetTimer(hwnd_, kTextCaretTimer, blink, nullptr);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void CaptureOverlay::ResetTextCaretBlink() {
  textCaretBlinkStart_ = GetTickCount64();
}

// Keeps the IME composition/candidate windows next to the caret line.  The
// invisible EDIT is only 2px tall per line of its own layout, so without
// repositioning, typing Chinese on a second line would pop the candidate
// window back up at the first line.
void CaptureOverlay::UpdateTextImePosition() {
  if (!textEdit_) return;
  DWORD selStart = 0, selEnd = 0;
  SendMessageW(textEdit_, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart),
               reinterpret_cast<LPARAM>(&selEnd));
  const LRESULT packed = SendMessageW(textEdit_, EM_POSFROMCHAR, static_cast<WPARAM>(selStart), 0);
  const int caretX = static_cast<int>(static_cast<short>(LOWORD(packed)));
  const int caretY = static_cast<int>(static_cast<short>(HIWORD(packed)));
  if (caretX < 0 && caretY < 0) return;
  const int lineHeight = std::max(28, static_cast<int>(std::lround(textInputStyle_.size * 1.45f)));
  const POINT pos{std::max(0, caretX - 8), std::max(0, caretY) + lineHeight};
  if (HIMC context = ImmGetContext(textEdit_)) {
    COMPOSITIONFORM composition{};
    composition.dwStyle = CFS_POINT;
    composition.ptCurrentPos = pos;
    ImmSetCompositionWindow(context, &composition);
    CANDIDATEFORM candidate{};
    candidate.dwIndex = 0;
    candidate.dwStyle = CFS_CANDIDATEPOS;
    candidate.ptCurrentPos = pos;
    ImmSetCandidateWindow(context, &candidate);
    ImmReleaseContext(textEdit_, context);
  }
}

void CaptureOverlay::CommitTextInput() {
  if (!textEdit_) return;
  const int length = GetWindowTextLengthW(textEdit_);
  std::vector<wchar_t> buffer(static_cast<size_t>(length + 1));
  GetWindowTextW(textEdit_, buffer.data(), length + 1);
  const std::wstring value(buffer.data(), static_cast<size_t>(length));
  HWND edit = textEdit_;
  RemoveWindowSubclass(edit, TextEditProc, 1);
  textEdit_ = nullptr;
  DestroyWindow(edit);
  KillTimer(hwnd_, kTextCaretTimer);
  textBackdropBitmap_.Reset();
  textBackdropValid_ = false;
  if (textEditingCommand_) {
    if (!value.empty()) document_.Replace(*textEditingCommand_, TextCommand{textOrigin_, value, textInputStyle_});
    else document_.Remove(*textEditingCommand_);
    if (value.empty()) selectedCommand_.reset();
    else selectedCommand_ = textEditingCommand_;
  } else if (!value.empty()) {
    document_.Add(TextCommand{textOrigin_, value, textInputStyle_});
    selectedCommand_ = document_.Size() - 1;
  }
  textPlacementReleasePending_ = !value.empty() && selectedCommand_.has_value();
  textEditingCommand_.reset();
  textImeComposing_ = false;
  if (textEditFont_) { DeleteObject(textEditFont_); textEditFont_ = nullptr; }
  if (hwnd_) { SetFocus(hwnd_); InvalidateRect(hwnd_, nullptr, FALSE); }
}

void CaptureOverlay::CancelTextInput() {
  if (!textEdit_) return;
  HWND edit = textEdit_;
  RemoveWindowSubclass(edit, TextEditProc, 1);
  textEdit_ = nullptr;
  DestroyWindow(edit);
  KillTimer(hwnd_, kTextCaretTimer);
  textBackdropBitmap_.Reset();
  textBackdropValid_ = false;
  textEditingCommand_.reset();
  textPlacementReleasePending_ = false;
  textImeComposing_ = false;
  if (textEditFont_) { DeleteObject(textEditFont_); textEditFont_ = nullptr; }
  if (hwnd_) { SetFocus(hwnd_); InvalidateRect(hwnd_, nullptr, FALSE); }
}

LRESULT CALLBACK CaptureOverlay::TextEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                               UINT_PTR subclassId, DWORD_PTR referenceData) {
  (void)subclassId;
  auto* self = reinterpret_cast<CaptureOverlay*>(referenceData);
  const auto invalidateText = [self]() {
    if (!self || !self->hwnd_) return;
    if (self->longPreview_) {
      InvalidateRect(self->hwnd_, nullptr, FALSE);
      return;
    }
    RECT dirty = self->selection_;
    if (HasArea(dirty)) {
      InflateRect(&dirty, 8, 8);
      InvalidateRect(self->hwnd_, &dirty, FALSE);
    } else {
      InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
  };
  if (message == WM_GETDLGCODE) return DLGC_WANTALLKEYS;
  if (message == WM_IME_STARTCOMPOSITION) {
    self->textImeComposing_ = true;
    const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    self->UpdateTextImePosition();
    invalidateText();
    return result;
  }
  if (message == WM_IME_ENDCOMPOSITION) {
    const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    self->textImeComposing_ = false;
    invalidateText();
    return result;
  }
  if (message == WM_IME_COMPOSITION) {
    const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    if (lParam & GCS_RESULTSTR) self->textImeComposing_ = false;
    else if (lParam & GCS_COMPSTR) self->textImeComposing_ = true;
    invalidateText();
    return result;
  }
  // TranslateMessage synthesises WM_CHAR '\n' for Ctrl+Enter *before* the
  // WM_KEYDOWN below commits.  A lone LF would be meaningless in the CRLF
  // edit buffer, so swallow it; plain Enter arrives as '\r' and must pass.
  if (message == WM_CHAR && wParam == L'\n' &&
      (GetKeyState(VK_CONTROL) & 0x8000) != 0 && !self->textImeComposing_) {
    return 0;
  }
  if (message == WM_KEYDOWN && wParam == VK_RETURN &&
      (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
      (GetKeyState(VK_SHIFT) & 0x8000) == 0 && !self->textImeComposing_) {
    // Ctrl+Enter finishes editing; plain Enter (and Shift+Enter) fall through
    // to the multiline EDIT, which inserts a line break.  While the IME has a
    // live composition, Enter is reserved for confirming the candidates.
    HIMC context = ImmGetContext(hwnd);
    const LONG composingLength = context ? ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) : 0;
    if (context) ImmReleaseContext(hwnd, context);
    if (composingLength <= 0) { self->CommitTextInput(); return 0; }
  }
  if (message == WM_KEYDOWN && wParam == VK_ESCAPE) { self->CancelTextInput(); return 0; }
  const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
  // Arrow/Home/End movement never posts EN_CHANGE, so without an immediate
  // repaint the custom caret would only catch up on the next 530 ms blink
  // tick — which made keyboard movement feel laggy.  Restart the blink phase
  // on every physical key press and redraw right away.  Key-ups do the same
  // so auto-repeat never leaves the caret in its hidden half-cycle.
  if (message == WM_KEYDOWN || message == WM_KEYUP) {
    self->ResetTextCaretBlink();
    self->UpdateTextImePosition();
    invalidateText();
  }
  return result;
}

}  // namespace rc
