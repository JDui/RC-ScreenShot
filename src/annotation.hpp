#pragma once

#include "editor.hpp"
#include <d2d1.h>
#include <dwrite.h>

namespace rc {

struct ArrowPath {
  PointF start, controlA, controlB, end;
  PointF tip, left, right;
  PointF bendHandle;
  PointF At(float t) const;
};

void InitializeArrow(ShapeCommand& shape, ArrowOptions options);
ArrowPath MakeArrowPath(const ShapeCommand& shape);
void SetArrowBendHandle(ShapeCommand& shape, PointF point);
float CornerRadius(const ShapeCommand& shape);
struct LinePattern {
  float dash = 0;
  float gap = 0;
};
LinePattern MakeLinePattern(const ShapeCommand& shape);
bool HitLine(const ShapeCommand& shape, PointF point, float tolerance);
struct PenSample {
  PointF point;
  float width;
};
std::vector<PenSample> PenTrace(const PenCommand& pen);

// All coordinates are in image pixels. The overlay offsets to screen space,
// while the stitched preview transforms the target and the exporter adds margins.
void DrawPen(ID2D1RenderTarget* target, ID2D1Factory* factory, const PenCommand& pen,
             float dx = 0, float dy = 0, float minimumWidth = 0);
void DrawShape(ID2D1RenderTarget* target, ID2D1Factory* factory, const ShapeCommand& shape,
               float dx = 0, float dy = 0, float minimumWidth = 0);
void DrawAnnotationText(ID2D1RenderTarget* target, ID2D1Factory* factory, IDWriteFactory* write,
                        const TextCommand& command, float dx = 0, float dy = 0);

// One lazily allocated scratch tile per editor or export, never a second
// full-size screenshot. Release it with the owning render target.
class AnnotationLayer {
 public:
  void Reset() { tile_.Reset(); }
  void Draw(ID2D1RenderTarget* target, ID2D1Factory* factory, IDWriteFactory* write,
            const EditCommand& command, float dx = 0, float dy = 0, float minimumWidth = 0);

 private:
  ComPtr<ID2D1BitmapRenderTarget> tile_;
};

}  // namespace rc
