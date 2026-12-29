#pragma once

#include "config.hpp"

namespace rc {

struct PointF {
  float x = 0;
  float y = 0;
};

struct RectF {
  float left = 0;
  float top = 0;
  float right = 0;
  float bottom = 0;
};

enum class Tool {
  Select,
  Pen,
  Rectangle,
  Ellipse,
  Line,
  Arrow,
  Text,
  MosaicBrush,
  MosaicRectangle,
  Frame
};

enum class ShapeKind { Rectangle, Ellipse, Line, Arrow };

struct PenCommand {
  std::vector<PointF> points;
  StrokeSetting style;
  // Per-point width multipliers generated from pointer velocity. Keeping these relative to the
  // base style means an existing stroke can still be resized as a whole after it is drawn.
  std::vector<float> widthScales;
  float stabilization = 0.35f;
};

struct ShapeCommand {
  ShapeKind kind = ShapeKind::Rectangle;
  PointF start{};
  PointF end{};
  ShapeSetting style{};
  ArrowOptions arrow{};
  // Signed control-point offsets, sampled once and retained across edits and undo.
  float bendA = 1.0f;
  float bendB = -1.0f;
  float lineDensity = 1.0f;
  // User displacement of the cubic midpoint in chord-relative coordinates.
  PointF bendOffset{};
};

uint32_t NewMosaicSeed();

struct MosaicCommand {
  bool brush = true;
  std::vector<PointF> points;
  RectF bounds{};
  MosaicStyle style = MosaicStyle::Pixel;
  float brushSize = 32.0f;
  int pixelSize = 16;
  float blurRadius = 6.0f;
  // Rectangle mosaics only. Total width (in image pixels) of the soft edge band:
  // coverage fades from 0 half a feather outside the rect to 1 half inside it.
  // 0 keeps the legacy hard edge; brush strokes always ignore this value.
  float feather = 0.0f;
  // Keep the same grain through repaint, undo, re-baking and export.
  uint32_t noiseSeed = NewMosaicSeed();
};

struct MosaicPatch {
  int left = 0, top = 0, width = 0, height = 0;
  std::vector<uint8_t> bgra;
};

MosaicPatch BuildMosaicPreview(const uint8_t* pixels, int width, int height, int stride,
                               const MosaicCommand& command);

struct TextCommand {
  PointF origin{};
  std::wstring text;
  TextSetting style{};
};

using EditCommand = std::variant<PenCommand, ShapeCommand, MosaicCommand, TextCommand>;

class EditorDocument {
 public:
  void Clear();
  void Add(EditCommand command);
  bool Replace(size_t index, EditCommand command);
  bool Remove(size_t index);
  bool Undo();
  bool Redo();
  bool CanUndo() const { return cursor_ > 0; }
  bool CanRedo() const { return cursor_ < commands_.size(); }
  size_t Size() const { return cursor_; }
  std::span<const EditCommand> Commands() const { return {commands_.data(), cursor_}; }
  EditCommand* At(size_t index);
  const EditCommand* At(size_t index) const;
  // Rebase all commands, including redo history, when the crop origin changes.
  void Translate(float dx, float dy);
  // Collapse a deleted subtitle strip in both visible edits and redo history.
  void EraseRows(int top, int rows);

 private:
  std::vector<EditCommand> commands_;
  size_t cursor_ = 0;
};

RectF NormalizeRect(PointF a, PointF b);
bool Contains(const RectF& rect, PointF point);
float DistanceToSegment(PointF point, PointF a, PointF b);
// Sample only the local area around the pointer, in image coordinates.
PointF SnapPenPoint(std::span<const uint8_t> bgra, int width, int height, int stride,
                    PointF cursor, PointF movement, std::optional<PointF> previous = {});
// A drawing modifier keeps equal sides or snaps to 15-degree angles.
PointF ConstrainShapeEnd(ShapeKind kind, PointF start, PointF end, const RectF& canvas,
                         bool constrained);
float PenWidthScaleForSpeed(float pixelsPerSecond);
float PenPointWidth(const PenCommand& command, size_t index);
float PenMaximumWidth(const PenCommand& command);

// Default soft-edge width for a freshly drawn rectangle mosaic, derived from
// its current strength so the band always matches the pixel block / blur look.
float RectMosaicFeather(MosaicStyle style, int pixelSize, float blurRadius);

// Applies raster edits and optionally records their coverage for HDR export. Vector commands are rendered by Direct2D.
void ApplyMosaics(std::vector<uint8_t>& bgra, int width, int height, int stride,
                  std::span<const EditCommand> commands, std::span<uint8_t> touched = {});

}  // namespace rc
