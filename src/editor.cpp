#include "editor.hpp"

#include <cstring>
#include <random>

namespace rc {

void EditorDocument::Clear() {
  commands_.clear();
  cursor_ = 0;
}

void EditorDocument::Add(EditCommand command) {
  if (cursor_ < commands_.size())
    commands_.erase(commands_.begin() + static_cast<ptrdiff_t>(cursor_), commands_.end());
  commands_.push_back(std::move(command));
  cursor_ = commands_.size();
}

bool EditorDocument::Replace(size_t index, EditCommand command) {
  if (index >= cursor_) return false;
  commands_[index] = std::move(command);
  return true;
}

bool EditorDocument::Remove(size_t index) {
  if (index >= cursor_) return false;
  if (cursor_ < commands_.size())
    commands_.erase(commands_.begin() + static_cast<ptrdiff_t>(cursor_), commands_.end());
  commands_.erase(commands_.begin() + static_cast<ptrdiff_t>(index));
  cursor_ = commands_.size();
  return true;
}

bool EditorDocument::Undo() {
  if (!cursor_) return false;
  --cursor_;
  return true;
}

bool EditorDocument::Redo() {
  if (cursor_ >= commands_.size()) return false;
  ++cursor_;
  return true;
}

EditCommand* EditorDocument::At(size_t index) {
  return index < cursor_ ? &commands_[index] : nullptr;
}

const EditCommand* EditorDocument::At(size_t index) const {
  return index < cursor_ ? &commands_[index] : nullptr;
}

void EditorDocument::Translate(float dx, float dy) {
  if (dx == 0 && dy == 0) return;
  for (EditCommand& command : commands_) {
    if (auto* pen = std::get_if<PenCommand>(&command)) {
      for (PointF& point : pen->points) { point.x += dx; point.y += dy; }
    } else if (auto* shape = std::get_if<ShapeCommand>(&command)) {
      shape->start.x += dx; shape->start.y += dy;
      shape->end.x += dx; shape->end.y += dy;
    } else if (auto* mosaic = std::get_if<MosaicCommand>(&command)) {
      for (PointF& point : mosaic->points) { point.x += dx; point.y += dy; }
      mosaic->bounds.left += dx; mosaic->bounds.top += dy;
      mosaic->bounds.right += dx; mosaic->bounds.bottom += dy;
    } else if (auto* text = std::get_if<TextCommand>(&command)) {
      text->origin.x += dx; text->origin.y += dy;
    }
  }
}

void EditorDocument::EraseRows(int top, int rows) {
  if (rows <= 0) return;
  size_t kept = 0, active = 0;
  for (size_t i = 0; i < commands_.size(); ++i) {
    bool survives = false;
    const auto collapse = [&](float& y) {
      if (y < top || y >= top + rows) survives = true;
      if (y >= top) y = std::max(float(top), y - rows);
    };
    auto& command = commands_[i];
    if (auto* pen = std::get_if<PenCommand>(&command)) {
      for (auto& p : pen->points) collapse(p.y);
    } else if (auto* shape = std::get_if<ShapeCommand>(&command)) {
      collapse(shape->start.y);
      collapse(shape->end.y);
    } else if (auto* mosaic = std::get_if<MosaicCommand>(&command)) {
      if (mosaic->brush) {
        for (auto& p : mosaic->points) collapse(p.y);
      } else {
        collapse(mosaic->bounds.top);
        collapse(mosaic->bounds.bottom);
      }
    } else if (auto* text = std::get_if<TextCommand>(&command)) {
      collapse(text->origin.y);
    }
    if (!survives) continue;
    if (i < cursor_) ++active;
    if (kept != i) commands_[kept] = std::move(command);
    ++kept;
  }
  commands_.resize(kept);
  cursor_ = active;
}

RectF NormalizeRect(PointF a, PointF b) {
  return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
}

bool Contains(const RectF& rect, PointF point) {
  return point.x >= rect.left && point.x < rect.right && point.y >= rect.top && point.y < rect.bottom;
}

float DistanceToSegment(PointF point, PointF a, PointF b) {
  const float dx = b.x - a.x;
  const float dy = b.y - a.y;
  const float lengthSquared = dx * dx + dy * dy;
  if (lengthSquared < 0.0001f) return std::hypot(point.x - a.x, point.y - a.y);
  const float t = std::clamp(((point.x - a.x) * dx + (point.y - a.y) * dy) / lengthSquared, 0.0f, 1.0f);
  return std::hypot(point.x - (a.x + t * dx), point.y - (a.y + t * dy));
}

PointF SnapPenPoint(std::span<const uint8_t> bgra, int width, int height, int stride,
                    PointF cursor, PointF movement, std::optional<PointF> previous) {
  if (width < 3 || height < 3 || stride < width * 4 ||
      bgra.size() < static_cast<size_t>(height - 1) * stride + static_cast<size_t>(width) * 4)
    return cursor;
  constexpr int radius = 9;
  const int cx = static_cast<int>(std::lround(cursor.x));
  const int cy = static_cast<int>(std::lround(cursor.y));
  const float speed = std::max(1.f, std::hypot(movement.x, movement.y));
  float bestScore = 0;
  PointF best = cursor;
  // Compare adjacent pixel columns/rows. Averaging signed RGB differences
  // along the edge rejects isolated specks without losing thin colored rules.
  for (bool vertical : {true, false}) {
    const int normal = vertical ? 4 : stride;
    const int tangent = vertical ? stride : 4;
    const int maxX = std::min(width - (vertical ? 1 : 2), cx + radius);
    const int maxY = std::min(height - (vertical ? 2 : 1), cy + radius);
    const float crossing = std::abs(vertical ? movement.x : movement.y) / speed;
    for (int y = std::max(1, cy - radius); y <= maxY; ++y) {
      for (int x = std::max(1, cx - radius); x <= maxX; ++x) {
        const auto* p = bgra.data() + static_cast<size_t>(y) * stride + x * 4;
        int contrast = 0;
        const bool diagonalRoom = vertical ? x >= 2 && x + 1 < width : y >= 2 && y + 1 < height;
        for (int channel = 0; channel < 3; ++channel) {
          const auto* c = p + channel;
          const int center = c[0] - c[-normal];
          if (std::abs(center) < 24) continue;
          // Follow a one-pixel diagonal as well as horizontal/vertical rules.
          // A single isolated pixel has no matching transition on either side.
          const auto along = [&](int step) {
            const int sides = c[step] - c[step - normal] + c[-step] - c[-step - normal];
            if (center * sides > 0)
              contrast = std::max(contrast, std::min(std::abs(center), std::abs(sides)));
          };
          along(tangent);
          if (diagonalRoom) {
            along(tangent + normal);
            along(tangent - normal);
          }
        }
        if (contrast < 24) continue;
        // The center of the transition lies between the two source pixels.
        const PointF hit{vertical ? static_cast<float>(x) : std::clamp(cursor.x, x + 0.f, x + 1.f),
                         vertical ? std::clamp(cursor.y, y + 0.f, y + 1.f) : static_cast<float>(y)};
        const float dx = hit.x - cursor.x, dy = hit.y - cursor.y;
        const float squared = dx * dx + dy * dy;
        if (squared > radius * radius) continue;
        float score = 105.f + .35f * std::min(contrast, 160) - squared - 54.f * crossing;
        if (previous) {
          // Prefer staying on the same contour when several parallel edges compete.
          const float jump = vertical ? std::abs(hit.x - previous->x) : std::abs(hit.y - previous->y);
          score -= std::min(35.f, jump * 6.f);
        }
        if (score > bestScore) { bestScore = score; best = hit; }
      }
    }
  }
  return best;
}

PointF ConstrainShapeEnd(ShapeKind kind, PointF start, PointF end, const RectF& canvas,
                         bool constrained) {
  end.x = std::clamp(end.x, canvas.left, canvas.right);
  end.y = std::clamp(end.y, canvas.top, canvas.bottom);
  if (!constrained) return end;
  float dx = end.x - start.x;
  float dy = end.y - start.y;
  if (kind == ShapeKind::Rectangle || kind == ShapeKind::Ellipse) {
    const float side = std::max(std::abs(dx), std::abs(dy));
    dx = std::copysign(side, dx);
    dy = std::copysign(side, dy);
  } else {
    constexpr float step = 3.14159265358979323846f / 12.0f;
    const float length = std::hypot(dx, dy);
    const float angle = std::round(std::atan2(dy, dx) / step) * step;
    dx = std::cos(angle) * length;
    dy = std::sin(angle) * length;
    if (std::abs(dx) < 0.0001f) dx = 0.0f;
    if (std::abs(dy) < 0.0001f) dy = 0.0f;
  }
  // Shorten along the constrained direction at a canvas edge so clipping does
  // not turn a circle into an ellipse or undo an angle snap.
  float scale = 1.0f;
  if (dx > 0) scale = std::min(scale, (canvas.right - start.x) / dx);
  if (dx < 0) scale = std::min(scale, (canvas.left - start.x) / dx);
  if (dy > 0) scale = std::min(scale, (canvas.bottom - start.y) / dy);
  if (dy < 0) scale = std::min(scale, (canvas.top - start.y) / dy);
  return {std::clamp(start.x + dx * scale, canvas.left, canvas.right),
          std::clamp(start.y + dy * scale, canvas.top, canvas.bottom)};
}

float PenWidthScaleForSpeed(float pixelsPerSecond) {
  // Preserve more width through slow turns, tapering faster near full speed.
  const float normalized = std::clamp(std::max(0.0f, pixelsPerSecond) / 1400.0f, 0.0f, 1.0f);
  return std::lerp(1.35f, 0.55f, std::pow(normalized, 1.5f));
}

float PenPointWidth(const PenCommand& command, size_t index) {
  const float scale = index < command.widthScales.size()
                          ? std::clamp(command.widthScales[index], 0.35f, 1.6f)
                          : 1.0f;
  return std::clamp(command.style.width * scale, 0.5f, 192.0f);
}

float PenMaximumWidth(const PenCommand& command) {
  float width = std::max(0.5f, command.style.width);
  for (size_t index = 0; index < command.points.size(); ++index)
    width = std::max(width, PenPointWidth(command, index));
  return width;
}

uint32_t NewMosaicSeed() {
  static thread_local std::mt19937 generator(std::random_device{}());
  return std::max(1u, static_cast<uint32_t>(generator()));
}

float RectMosaicFeather(MosaicStyle style, int pixelSize, float blurRadius) {
  if (style == MosaicStyle::Cover) return 0;
  // One pixel tile / roughly one blur diameter reads as a natural soft edge;
  // cap it so a high strength slider cannot wash out the whole rectangle.
  const float feather = style == MosaicStyle::Blur
                            ? std::clamp(blurRadius, 1.0f, 64.0f) * 2.0f
                            : static_cast<float>(std::clamp(pixelSize, 2, 128));
  return std::clamp(feather, 0.0f, 32.0f);
}

namespace {

RectF MosaicAffectBounds(const MosaicCommand& command, int width, int height) {
  if (!command.brush) {
    if (command.style == MosaicStyle::Cover) return command.bounds;
    // The feather band reaches half a feather outside every edge, so pixels
    // just outside the rectangle are touched by the soft blend as well.
    const float half = std::clamp(command.feather, 0.0f, 256.0f) * 0.5f;
    if (half <= 0.0f) return command.bounds;
    return {std::clamp(command.bounds.left - half, 0.0f, static_cast<float>(width)),
            std::clamp(command.bounds.top - half, 0.0f, static_cast<float>(height)),
            std::clamp(command.bounds.right + half, 0.0f, static_cast<float>(width)),
            std::clamp(command.bounds.bottom + half, 0.0f, static_cast<float>(height))};
  }
  if (command.points.empty()) return {};
  RectF bounds{command.points.front().x, command.points.front().y,
               command.points.front().x, command.points.front().y};
  for (const PointF point : command.points) {
    bounds.left = std::min(bounds.left, point.x);
    bounds.top = std::min(bounds.top, point.y);
    bounds.right = std::max(bounds.right, point.x);
    bounds.bottom = std::max(bounds.bottom, point.y);
  }
  // Preserve every previously black pixel and smooth only the outer rim.
  const float radius = command.brushSize * 0.5f + (command.style == MosaicStyle::Cover ? 1.f : 0.f);
  return {std::clamp(bounds.left - radius, 0.0f, static_cast<float>(width)),
          std::clamp(bounds.top - radius, 0.0f, static_cast<float>(height)),
          std::clamp(bounds.right + radius, 0.0f, static_cast<float>(width)),
          std::clamp(bounds.bottom + radius, 0.0f, static_cast<float>(height))};
}

// Per-pixel coverage of a mosaic: 0 = untouched, 255 = fully covered,
// intermediate values mark rectangle feathering or the cover brush silhouette.
struct MosaicMask {
  int left = 0;
  int top = 0;
  int right = 0;
  int bottom = 0;
  std::vector<uint8_t> pixels;

  int width() const { return right - left; }
  bool empty() const { return right <= left || bottom <= top || pixels.empty(); }
  bool At(int x, int y) const { return Coverage(x, y) != 0; }
  uint8_t Coverage(int x, int y) const {
    if (x < left || x >= right || y < top || y >= bottom) return 0;
    return pixels[static_cast<size_t>((y - top) * width() + (x - left))];
  }
  void Mark(int x, int y, uint8_t coverage) {
    // A join or retraced segment must not darken the same edge twice.
    auto& value = pixels[static_cast<size_t>(y - top) * width() + (x - left)];
    value = std::max(value, coverage);
  }
};

MosaicMask BuildMosaicMask(const MosaicCommand& command, int width, int height) {
  const RectF affect = MosaicAffectBounds(command, width, height);
  MosaicMask mask;
  mask.left = std::clamp(static_cast<int>(std::floor(affect.left)), 0, width);
  mask.top = std::clamp(static_cast<int>(std::floor(affect.top)), 0, height);
  mask.right = std::clamp(static_cast<int>(std::ceil(affect.right)), mask.left, width);
  mask.bottom = std::clamp(static_cast<int>(std::ceil(affect.bottom)), mask.top, height);
  // Check geometry before allocating; MosaicMask::empty() also looks at pixels.empty(), so
  // checking it here (before the buffer exists) would always bail out and no-op every mosaic.
  if (mask.right <= mask.left || mask.bottom <= mask.top) return mask;
  mask.pixels.resize(static_cast<size_t>(mask.width() * (mask.bottom - mask.top)));

  if (!command.brush) {
    const float feather = std::clamp(command.feather, 0.0f, 256.0f);
    if (command.style == MosaicStyle::Cover || feather <= 0.0f) {
      std::fill(mask.pixels.begin(), mask.pixels.end(), static_cast<uint8_t>(255));
      return mask;
    }
    // Coverage ramps along a smoothstep over the feather band: the geometric
    // rect edge sits at 50%, the band extends half a feather in and out.
    const float half = feather * 0.5f;
    const RectF rect = command.bounds;
    for (int y = mask.top; y < mask.bottom; ++y) {
      const float py = y + 0.5f;
      const float dy = std::min(py - rect.top, rect.bottom - py);
      for (int x = mask.left; x < mask.right; ++x) {
        const float px = x + 0.5f;
        const float dx = std::min(px - rect.left, rect.right - px);
        const float distance = std::min(dx, dy);
        const float t = std::clamp((distance + half) / feather, 0.0f, 1.0f);
        const float smooth = t * t * (3.0f - 2.0f * t);
        mask.pixels[static_cast<size_t>((y - mask.top) * mask.width() + (x - mask.left))] =
            static_cast<uint8_t>(std::lround(smooth * 255.0f));
      }
    }
    return mask;
  }
  if (command.points.empty()) return mask;

  const float radius = std::max(command.brushSize * 0.5f, 0.5f);
  const float extent = radius + (command.style == MosaicStyle::Cover ? 1.f : 0.f);
  const auto markSegment = [&](PointF a, PointF b) {
    const int left = std::clamp(static_cast<int>(std::floor(std::min(a.x, b.x) - extent)), mask.left, mask.right - 1);
    const int right = std::clamp(static_cast<int>(std::ceil(std::max(a.x, b.x) + extent)), left + 1, mask.right);
    const int top = std::clamp(static_cast<int>(std::floor(std::min(a.y, b.y) - extent)), mask.top, mask.bottom - 1);
    const int bottom = std::clamp(static_cast<int>(std::ceil(std::max(a.y, b.y) + extent)), top + 1, mask.bottom);
    for (int y = top; y < bottom; ++y) {
      for (int x = left; x < right; ++x) {
        const float distance = DistanceToSegment({x + 0.5f, y + 0.5f}, a, b);
        if (distance <= radius) mask.Mark(x, y, 255);
        else if (distance < extent)
          mask.Mark(x, y, static_cast<uint8_t>(std::lround((extent - distance) * 255.f)));
      }
    }
  };
  if (command.points.size() == 1) markSegment(command.points.front(), command.points.front());
  else for (size_t i = 1; i < command.points.size(); ++i) markSegment(command.points[i - 1], command.points[i]);
  return mask;
}

// A block-scale offset survives local averaging. Fine grain breaks up smooth
// gradients. Both are monochrome and anchored to the gesture, not the crop.
int Grain(uint32_t seed, uint32_t x, uint32_t y) {
  uint32_t h = seed ^ (x * 0x9e3779b9u) ^ (y * 0x85ebca6bu);
  h = (h ^ (h >> 16)) * 0x7feb352du;
  h = (h ^ (h >> 15)) * 0x846ca68bu;
  h ^= h >> 16;
  return static_cast<int>((h >> 24) * 17 / 256) - 8;
}

// Perturb filter inputs only. The original stays available for feathered
// compositing, and the filter output never receives a second layer of grain.
struct SourceNoise {
  explicit SourceNoise(const MosaicCommand& command) : seed(command.noiseSeed) {
    const PointF origin = command.brush ? command.points.front()
                                       : PointF{command.bounds.left, command.bounds.top};
    ox = static_cast<int>(std::floor(origin.x));
    oy = static_cast<int>(std::floor(origin.y));
  }

  void Apply(uint8_t* pixel, int x, int y) const {
    if (!seed) return;
    const uint32_t u = x - ox, v = y - oy;
    const int delta = (Grain(seed, u, v) + Grain(~seed, u >> 3, v >> 3)) * pixel[3] / 255;
    for (int c = 0; c < 3; ++c)
      pixel[c] = static_cast<uint8_t>(std::clamp(pixel[c] + delta, 0, static_cast<int>(pixel[3])));
  }

  uint32_t seed;
  int ox, oy;
};

void Pixelate(std::vector<uint8_t>& image, int width, int height, int stride,
              const MosaicCommand& command, const MosaicMask& mask) {
  const SourceNoise noise(command);
  const int block = std::max(command.pixelSize, 2);
  const int left = std::clamp((mask.left / block) * block, 0, width);
  const int top = std::clamp((mask.top / block) * block, 0, height);
  const int right = std::clamp(((mask.right + block - 1) / block) * block, 0, width);
  const int bottom = std::clamp(((mask.bottom + block - 1) / block) * block, 0, height);
  for (int by = top; by < bottom; by += block) {
    for (int bx = left; bx < right; bx += block) {
      const int blockRight = std::min(bx + block, width);
      const int blockBottom = std::min(by + block, height);
      uint64_t b = 0, g = 0, r = 0, a = 0, count = 0;
      bool touched = false;
      for (int y = by; y < blockBottom; ++y) {
        for (int x = bx; x < blockRight; ++x) {
          const uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
          std::array<uint8_t, 4> sample{pixel[0], pixel[1], pixel[2], pixel[3]};
          if (mask.At(x, y)) {
            touched = true;
            noise.Apply(sample.data(), x, y);
          }
          b += sample[0]; g += sample[1]; r += sample[2]; a += sample[3]; ++count;
        }
      }
      if (!count || !touched) continue;
      const std::array<uint8_t, 4> average{
          static_cast<uint8_t>(b / count), static_cast<uint8_t>(g / count),
          static_cast<uint8_t>(r / count), static_cast<uint8_t>(a / count)};
      for (int y = by; y < blockBottom; ++y) {
        for (int x = bx; x < blockRight; ++x) {
          const uint8_t coverage = mask.Coverage(x, y);
          if (coverage == 0) continue;
          uint8_t* pixel = image.data() + static_cast<size_t>(y * stride + x * 4);
          if (coverage == 255) {
            std::copy(average.begin(), average.end(), pixel);
          } else {
            // Feathered edge: blend the tiled color with the pixel beneath.
            for (int channel = 0; channel < 4; ++channel) {
              const int blended = average[channel] * coverage + pixel[channel] * (255 - coverage);
              pixel[channel] = static_cast<uint8_t>((blended + 127) / 255);
            }
          }
        }
      }
    }
  }
}

void MipmapBlur(std::vector<uint8_t>& image, int width, int height, int stride,
                const MosaicCommand& command, const MosaicMask& mask) {
  const int radius = std::clamp(static_cast<int>(std::lround(command.blurRadius)), 1, 64);

  const int sourceLeft = std::max(0, mask.left - radius);
  const int sourceTop = std::max(0, mask.top - radius);
  const int sourceRight = std::min(width, mask.right + radius);
  const int sourceBottom = std::min(height, mask.bottom + radius);
  const int sourceWidth = sourceRight - sourceLeft;
  const int sourceHeight = sourceBottom - sourceTop;
  if (sourceWidth <= 0 || sourceHeight <= 0) return;

  struct MipLevel {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;
  };
  std::vector<MipLevel> levels;
  levels.push_back({sourceWidth, sourceHeight,
                    std::vector<uint8_t>(static_cast<size_t>(sourceWidth) * sourceHeight * 4)});
  for (int y = 0; y < sourceHeight; ++y) {
    const uint8_t* source = image.data() +
        static_cast<size_t>(sourceTop + y) * stride + sourceLeft * 4;
    std::memcpy(levels.front().pixels.data() + static_cast<size_t>(y) * sourceWidth * 4,
                source, static_cast<size_t>(sourceWidth) * 4);
  }

  // Disturb the private base level before any downsampling or smoothing.
  const SourceNoise noise(command);
  if (noise.seed) {
    for (int y = mask.top; y < mask.bottom; ++y) {
      auto* row = levels.front().pixels.data() + static_cast<size_t>(y - sourceTop) * sourceWidth * 4;
      for (int x = mask.left; x < mask.right; ++x)
        if (mask.At(x, y)) noise.Apply(row + (x - sourceLeft) * 4, x, y);
    }
  }

  const int levelCount = std::clamp(static_cast<int>(std::ceil(std::log2(radius + 1.0f))), 1, 6);
  for (int level = 0; level < levelCount; ++level) {
    const MipLevel& previous = levels.back();
    const int nextWidth = std::max(1, (previous.width + 1) / 2);
    const int nextHeight = std::max(1, (previous.height + 1) / 2);
    MipLevel next{nextWidth, nextHeight,
                  std::vector<uint8_t>(static_cast<size_t>(nextWidth) * nextHeight * 4)};
    for (int y = 0; y < nextHeight; ++y) {
      for (int x = 0; x < nextWidth; ++x) {
        uint32_t sums[4]{};
        int samples = 0;
        for (int sy = 0; sy < 2; ++sy) {
          const int sourceY = y * 2 + sy;
          if (sourceY >= previous.height) continue;
          for (int sx = 0; sx < 2; ++sx) {
            const int sourceX = x * 2 + sx;
            if (sourceX >= previous.width) continue;
            const uint8_t* pixel = previous.pixels.data() +
                (static_cast<size_t>(sourceY) * previous.width + sourceX) * 4;
            for (int channel = 0; channel < 4; ++channel) sums[channel] += pixel[channel];
            ++samples;
          }
        }
        uint8_t* output = next.pixels.data() +
            (static_cast<size_t>(y) * next.width + x) * 4;
        for (int channel = 0; channel < 4; ++channel)
          output[channel] = static_cast<uint8_t>(sums[channel] / std::max(samples, 1));
      }
    }
    levels.push_back(std::move(next));
  }

  MipLevel& mip = levels.back();
  // Smooth only the final low-resolution mip before upsampling.  A separable
  // [1,2,1] pass keeps the blur soft without paying a full-resolution
  // convolution cost, and clamped neighbors preserve crop boundaries.
  std::vector<uint8_t> horizontal(mip.pixels.size());
  for (int y = 0; y < mip.height; ++y) {
    for (int x = 0; x < mip.width; ++x) {
      uint8_t* output = horizontal.data() +
          (static_cast<size_t>(y) * mip.width + x) * 4;
      for (int channel = 0; channel < 4; ++channel) {
        const int left = std::max(0, x - 1);
        const int right = std::min(mip.width - 1, x + 1);
        const uint8_t* a = mip.pixels.data() +
            (static_cast<size_t>(y) * mip.width + left) * 4;
        const uint8_t* b = mip.pixels.data() +
            (static_cast<size_t>(y) * mip.width + x) * 4;
        const uint8_t* c = mip.pixels.data() +
            (static_cast<size_t>(y) * mip.width + right) * 4;
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      }
      output[3] = 255;
    }
  }
  for (int y = 0; y < mip.height; ++y) {
    for (int x = 0; x < mip.width; ++x) {
      uint8_t* output = mip.pixels.data() +
          (static_cast<size_t>(y) * mip.width + x) * 4;
      const int top = std::max(0, y - 1);
      const int bottom = std::min(mip.height - 1, y + 1);
      const uint8_t* a = horizontal.data() +
          (static_cast<size_t>(top) * mip.width + x) * 4;
      const uint8_t* b = horizontal.data() +
          (static_cast<size_t>(y) * mip.width + x) * 4;
      const uint8_t* c = horizontal.data() +
          (static_cast<size_t>(bottom) * mip.width + x) * 4;
      for (int channel = 0; channel < 4; ++channel)
        output[channel] = static_cast<uint8_t>((a[channel] + 2u * b[channel] + c[channel]) / 4u);
      output[3] = 255;
    }
  }
  // The crop can have a different aspect ratio from the final mip dimensions (for
  // example a thin brush stroke). Keep independent axes so absolute coordinates map
  // back to the correct source pixels without stretching one axis.
  const float scaleX = static_cast<float>(sourceWidth) / static_cast<float>(mip.width);
  const float scaleY = static_cast<float>(sourceHeight) / static_cast<float>(mip.height);
  for (int y = mask.top; y < mask.bottom; ++y) {
    for (int x = mask.left; x < mask.right; ++x) {
      const uint8_t coverage = mask.Coverage(x, y);
      if (coverage == 0) continue;
      const float sampleX = (x + 0.5f - sourceLeft) / scaleX - 0.5f;
      const float sampleY = (y + 0.5f - sourceTop) / scaleY - 0.5f;
      const float clampedX = std::clamp(sampleX, 0.0f, static_cast<float>(mip.width - 1));
      const float clampedY = std::clamp(sampleY, 0.0f, static_cast<float>(mip.height - 1));
      const int x0 = static_cast<int>(std::floor(clampedX));
      const int y0 = static_cast<int>(std::floor(clampedY));
      const int x1 = std::clamp(x0 + 1, 0, mip.width - 1);
      const int y1 = std::clamp(y0 + 1, 0, mip.height - 1);
      const float fx = clampedX - static_cast<float>(x0);
      const float fy = clampedY - static_cast<float>(y0);
      uint8_t* output = image.data() + static_cast<size_t>(y) * stride + x * 4;
      for (int channel = 0; channel < 4; ++channel) {
        const auto sample = [&](int sampleX, int sampleY) -> float {
          return static_cast<float>(mip.pixels[
              (static_cast<size_t>(sampleY) * mip.width + sampleX) * 4 + channel]);
        };
        const float top = sample(x0, y0) * (1.0f - fx) + sample(x1, y0) * fx;
        const float bottom = sample(x0, y1) * (1.0f - fx) + sample(x1, y1) * fx;
        const float blurred = static_cast<float>(
            std::clamp(std::lround(top * (1.0f - fy) + bottom * fy), 0l, 255l));
        if (coverage == 255) {
          output[channel] = static_cast<uint8_t>(blurred);
        } else {
          // Feathered edge: fade the blur out over the original pixels.
          const int blended = static_cast<int>(blurred) * coverage +
                              output[channel] * (255 - coverage);
          output[channel] = static_cast<uint8_t>((blended + 127) / 255);
        }
      }
    }
  }
}

}  // namespace

MosaicPatch BuildMosaicPreview(const uint8_t* pixels, int width, int height, int stride,
                               const MosaicCommand& command) {
  if (!pixels || width <= 0 || height <= 0 || stride < width * 4) return {};
  const RectF affect = MosaicAffectBounds(command, width, height);
  int left = std::clamp(static_cast<int>(std::floor(affect.left)), 0, width);
  int top = std::clamp(static_cast<int>(std::floor(affect.top)), 0, height);
  int right = std::clamp(static_cast<int>(std::ceil(affect.right)), 0, width);
  int bottom = std::clamp(static_cast<int>(std::ceil(affect.bottom)), 0, height);
  if (right <= left || bottom <= top) return {};
  // Keep the same tile origin and blur samples as a full-image export.
  if (command.style == MosaicStyle::Pixel) {
    const int block = std::max(2, command.pixelSize);
    left -= left % block;
    top -= top % block;
    right = std::min(width, (right + block - 1) / block * block);
    bottom = std::min(height, (bottom + block - 1) / block * block);
  } else if (command.style == MosaicStyle::Blur) {
    const int radius = std::clamp(static_cast<int>(std::lround(command.blurRadius)), 1, 64);
    left = std::max(0, left - radius);
    top = std::max(0, top - radius);
    right = std::min(width, right + radius);
    bottom = std::min(height, bottom + radius);
  }
  MosaicPatch patch{left, top, right - left, bottom - top};
  const int pitch = patch.width * 4;
  patch.bgra.resize(static_cast<size_t>(pitch) * patch.height);
  for (int y = 0; y < patch.height; ++y)
    std::memcpy(patch.bgra.data() + static_cast<size_t>(y) * pitch,
                pixels + static_cast<size_t>(top + y) * stride + left * 4, pitch);
  EditCommand local = command;
  auto& mask = std::get<MosaicCommand>(local);
  mask.bounds.left -= left; mask.bounds.right -= left;
  mask.bounds.top -= top; mask.bounds.bottom -= top;
  for (auto& point : mask.points) { point.x -= left; point.y -= top; }
  ApplyMosaics(patch.bgra, patch.width, patch.height, pitch, {&local, 1});
  return patch;
}

void ApplyMosaics(std::vector<uint8_t>& bgra, int width, int height, int stride,
                  std::span<const EditCommand> commands, std::span<uint8_t> touched) {
  if (width <= 0 || height <= 0 || stride < width * 4 ||
      bgra.size() < static_cast<size_t>(stride) * height) return;
  const bool track = touched.size() >= static_cast<size_t>(width) * height;
  for (const auto& command : commands) {
    const auto* mosaic = std::get_if<MosaicCommand>(&command);
    if (!mosaic) continue;
    const MosaicMask mask = BuildMosaicMask(*mosaic, width, height);
    if (mask.empty()) continue;
    if (mosaic->style == MosaicStyle::Pixel) Pixelate(bgra, width, height, stride, *mosaic, mask);
    if (mosaic->style == MosaicStyle::Blur) MipmapBlur(bgra, width, height, stride, *mosaic, mask);
    if (!track && mosaic->style != MosaicStyle::Cover) continue;
    for (int y = mask.top; y < mask.bottom; ++y) {
      auto* pixel = bgra.data() + static_cast<size_t>(y) * stride + mask.left * 4;
      for (int x = mask.left; x < mask.right; ++x, pixel += 4) {
        const int coverage = mask.Coverage(x, y);
        if (!coverage) continue;
        if (track) touched[static_cast<size_t>(y) * width + x] = 1;
        if (mosaic->style != MosaicStyle::Cover) continue;
        // Opaque black over premultiplied BGRA. Rectangles and the whole
        // brush interior have full coverage, regardless of feather settings.
        const int remain = 255 - coverage;
        for (int c = 0; c < 3; ++c)
          pixel[c] = static_cast<uint8_t>((pixel[c] * remain + 127) / 255);
        pixel[3] = static_cast<uint8_t>(coverage + (pixel[3] * remain + 127) / 255);
      }
    }
  }
}

}  // namespace rc
