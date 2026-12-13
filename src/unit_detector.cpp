#include "unit_detector.hpp"

#include <numeric>
#include <cstring>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rc {
namespace {

struct Downsampled {
  int width = 0;
  int height = 0;
  int scale = 1;
  std::vector<uint8_t> pixels;
};

Downsampled MakeColor(std::span<const uint8_t> bgra, int width, int height, int stride,
                      std::stop_token stopToken) {
  Downsampled out;
  // Preserve native pixels on ordinary 4K captures. Sparse point sampling at
  // scale 2-3 used to skip one-pixel borders and entire compact controls.
  out.scale = std::max(1, static_cast<int>(std::ceil(std::max(width / 5000.0, height / 2800.0))));
  out.width = (width + out.scale - 1) / out.scale;
  out.height = (height + out.scale - 1) / out.scale;
  if (out.scale == 1) return out;  // Use the source buffer directly at native resolution.
  out.pixels.resize(static_cast<size_t>(out.width * out.height) * 4);
  for (int y = 0; y < out.height; ++y) {
    if (stopToken.stop_requested()) return {};
    for (int x = 0; x < out.width; ++x) {
      std::array<int, 3> sum{};
      int samples = 0;
      const int endX = std::min(width, (x + 1) * out.scale);
      const int endY = std::min(height, (y + 1) * out.scale);
      for (int sy = y * out.scale; sy < endY; ++sy) {
        for (int sx = x * out.scale; sx < endX; ++sx) {
          const uint8_t* pixel = bgra.data() + static_cast<size_t>(sy * stride + sx * 4);
          for (int channel = 0; channel < 3; ++channel) sum[channel] += pixel[channel];
          ++samples;
        }
      }
      const size_t target = static_cast<size_t>((y * out.width + x) * 4);
      for (int channel = 0; channel < 3; ++channel)
        out.pixels[target + channel] = static_cast<uint8_t>(sum[channel] / std::max(1, samples));
    }
  }
  return out;
}

float IoU(const RECT& a, const RECT& b) {
  const int left = std::max(a.left, b.left), top = std::max(a.top, b.top);
  const int right = std::min(a.right, b.right), bottom = std::min(a.bottom, b.bottom);
  const float intersection = static_cast<float>(std::max(0, right - left) * std::max(0, bottom - top));
  const float areaA = static_cast<float>((a.right - a.left) * (a.bottom - a.top));
  const float areaB = static_cast<float>((b.right - b.left) * (b.bottom - b.top));
  return intersection / std::max(1.0f, areaA + areaB - intersection);
}

float SideSupport(const std::vector<uint8_t>& edges, int width, int height,
                  int start, int end, int fixed, bool horizontal) {
  if (start > end) return 0.0f;
  int supported = 0;
  int samples = 0;
  for (int value = start; value <= end; ++value) {
    bool hit = false;
    for (int offset = -2; offset <= 2; ++offset) {
      const int x = horizontal ? value : fixed + offset;
      const int y = horizontal ? fixed + offset : value;
      if (x >= 0 && x < width && y >= 0 && y < height &&
          edges[static_cast<size_t>(y * width + x)]) {
        hit = true;
        break;
      }
    }
    supported += hit ? 1 : 0;
    ++samples;
  }
  return samples ? static_cast<float>(supported) / static_cast<float>(samples) : 0.0f;
}

struct BorderScore {
  float minimum = 0.0f;
  float average = 0.0f;
};

BorderScore ScoreBorder(const std::vector<uint8_t>& vertical,
                        const std::vector<uint8_t>& horizontal, int width, int height,
                        int left, int top, int right, int bottom) {
  const float topScore = SideSupport(horizontal, width, height, left, right, top, true);
  const float bottomScore = SideSupport(horizontal, width, height, left, right, bottom, true);
  const float leftScore = SideSupport(vertical, width, height, top, bottom, left, false);
  const float rightScore = SideSupport(vertical, width, height, top, bottom, right, false);
  return {std::min(std::min(topScore, bottomScore), std::min(leftScore, rightScore)),
          (topScore + bottomScore + leftScore + rightScore) * 0.25f};
}

BorderScore ScoreRoundedBorder(const std::vector<uint8_t>& vertical,
                               const std::vector<uint8_t>& horizontal, int width, int height,
                               int left, int top, int right, int bottom) {
  BorderScore best{};
  const int shortSide = std::min(right - left, bottom - top);
  for (float fraction : {0.10f, 0.18f, 0.26f, 0.34f}) {
    const int inset = std::max(2, static_cast<int>(std::lround(shortSide * fraction)));
    if (left + inset >= right - inset || top + inset >= bottom - inset) continue;
    const float topScore = SideSupport(horizontal, width, height, left + inset, right - inset,
                                       top, true);
    const float bottomScore = SideSupport(horizontal, width, height, left + inset, right - inset,
                                          bottom, true);
    const float leftScore = SideSupport(vertical, width, height, top + inset, bottom - inset,
                                        left, false);
    const float rightScore = SideSupport(vertical, width, height, top + inset, bottom - inset,
                                         right, false);
    const BorderScore score{
        std::min(std::min(topScore, bottomScore), std::min(leftScore, rightScore)),
        (topScore + bottomScore + leftScore + rightScore) * 0.25f};
    if (score.minimum + score.average > best.minimum + best.average) best = score;
  }
  return best;
}

bool EdgeNear(const std::vector<uint8_t>& edges, int width, int height, int x, int y,
              int radius = 2) {
  for (int dy = -radius; dy <= radius; ++dy) {
    for (int dx = -radius; dx <= radius; ++dx) {
      const int px = x + dx, py = y + dy;
      if (px >= 0 && px < width && py >= 0 && py < height &&
          edges[static_cast<size_t>(py * width + px)]) return true;
    }
  }
  return false;
}

BorderScore ScoreEllipse(const std::vector<uint8_t>& edges, int width, int height,
                         int left, int top, int right, int bottom) {
  constexpr int samplesPerQuadrant = 24;
  constexpr float pi = 3.14159265358979323846f;
  const float centerX = (left + right) * 0.5f;
  const float centerY = (top + bottom) * 0.5f;
  const float radiusX = (right - left) * 0.5f;
  const float radiusY = (bottom - top) * 0.5f;
  if (radiusX < 6.0f || radiusY < 6.0f) return {};

  std::array<float, 4> quadrantSupport{};
  for (int quadrant = 0; quadrant < 4; ++quadrant) {
    int supported = 0;
    for (int sample = 0; sample < samplesPerQuadrant; ++sample) {
      const float angle = (quadrant + (sample + 0.5f) / samplesPerQuadrant) * pi * 0.5f;
      const int x = static_cast<int>(std::lround(centerX + std::cos(angle) * radiusX));
      const int y = static_cast<int>(std::lround(centerY + std::sin(angle) * radiusY));
      supported += EdgeNear(edges, width, height, x, y) ? 1 : 0;
    }
    quadrantSupport[static_cast<size_t>(quadrant)] =
        static_cast<float>(supported) / samplesPerQuadrant;
  }
  return {*std::min_element(quadrantSupport.begin(), quadrantSupport.end()),
          std::accumulate(quadrantSupport.begin(), quadrantSupport.end(), 0.0f) * 0.25f};
}

}  // namespace

std::vector<UnitCandidate> UnitDetector::Detect(std::span<const uint8_t> bgra, int width, int height,
                                                int stride, std::stop_token stopToken) const {
  if (width < 24 || height < 24 || stride < width * 4 ||
      bgra.size() < static_cast<size_t>(stride * height) || stopToken.stop_requested()) return {};
  const Downsampled image = MakeColor(bgra, width, height, stride, stopToken);
  if (stopToken.stop_requested() || image.width <= 0 || image.height <= 0) return {};
  const int w = image.width, h = image.height;
  const auto* pixels = image.scale == 1 ? bgra.data() : image.pixels.data();
  const int pitch = image.scale == 1 ? stride : w * 4;
  // Adjacent pixel pairs give an edge at the first pixel of the new region.
  // Ignore alpha, retaining isoluminant colour changes and thin dark outlines.
  const size_t count = static_cast<size_t>(w) * h;
  std::vector<uint8_t> vertical(count), horizontal(count), edges(count);
  constexpr int threshold = 6;
  for (int y = 1; y < h - 1; ++y) {
    if (stopToken.stop_requested()) return {};
    const auto* row = pixels + static_cast<size_t>(y) * pitch;
    const auto* above = row - pitch;
    int x = 1;
#if defined(_M_X64) || defined(__SSE2__)
    const auto load = [](const uint8_t* src) {
      return _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    };
    const auto edgeMask = [=](__m128i a, __m128i b) {
      const auto delta = _mm_or_si128(_mm_subs_epu8(a,b), _mm_subs_epu8(b,a));
      const auto diff = _mm_subs_epu8(delta, _mm_set1_epi8(threshold - 1));
      return _mm_cmpeq_epi32(_mm_and_si128(diff, _mm_set1_epi32(0xffffff)), _mm_setzero_si128());
    };
    for (; x + 4 <= w - 1; x += 4) {
      const auto current = load(row + x * 4);
      const auto sameX = edgeMask(current, load(row + x * 4 - 4));
      const auto sameY = edgeMask(current, load(above + x * 4));
      const int i = y * w + x;
      const auto store = [i](std::vector<uint8_t>& dst, __m128i mask) {
        const auto bits = _mm_andnot_si128(mask, _mm_set1_epi32(1));
        const auto words = _mm_packs_epi32(bits, bits);
        const auto bytes = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
        std::memcpy(dst.data() + i, &bytes, sizeof(bytes));
      };
      store(vertical, sameX);
      store(horizontal, sameY);
      store(edges, _mm_and_si128(sameX, sameY));
    }
#endif
    for (; x < w - 1; ++x) {
      const auto different = [=](const uint8_t* other) {
        for (int c = 0; c < 3; ++c)
          if (std::abs(row[x * 4 + c] - other[x * 4 + c]) >= threshold) return true;
        return false;
      };
      const int i = y * w + x;
      vertical[i] = different(row - 4);
      horizontal[i] = different(above);
      edges[i] = vertical[i] | horizontal[i];
    }
  }

  std::vector<UnitCandidate> candidates;
  const auto addCandidate = [&](int left, int top, int right, int bottom, float score) {
    if (left <= 0 || top <= 0 || right >= w - 1 || bottom >= h - 1) return;
    RECT rect{left * image.scale, top * image.scale,
              std::min(width, right * image.scale), std::min(height, bottom * image.scale)};
    if (rect.right - rect.left < 18 || rect.bottom - rect.top < 18) return;
    if ((rect.right - rect.left) * (rect.bottom - rect.top) < 20 * 20) return;
    for (const auto& existing : candidates) if (IoU(existing.bounds, rect) > 0.92f) return;
    candidates.push_back({rect, score, -1});
  };
  // Split connected tables into actual cells. Only intersect a horizontal
  // run with vertical lines that reach it locally. Text elsewhere on the
  // screen must not subdivide this run or multiply the number of hypotheses.
  std::vector<int> lastHorizontal(w, -1);
  const int minSide = std::max(6, 18 / image.scale);
  for (int y = 1; y < h - 1; ++y) {
    if (stopToken.stop_requested()) return {};
    const int row = y * w;
    for (int x = 1; x < w - 1;) {
      if (!horizontal[row + x]) { ++x; continue; }
      const int start = x;
      while (x < w - 1 && horizontal[row + x]) ++x;
      if (x - start < minSide - 2) continue;
      int left = -1;
      if (y >= minSide) for (int col = std::max(1, start - 1); col <= std::min(w - 2, x + 1); ++col) {
        if (!vertical[row - 2*w + col] || !vertical[row - 4*w + col] ||
            !vertical[row - 6*w + col]) continue;
        if (left >= 0 && col - left <= 2) continue;
        if (left >= 0 && col - left >= minSide) {
          // A label or a progress bar can cross the middle of a cell.
          // Only a top edge that reaches both vertical sides can split it.
          const int top = lastHorizontal[left + 2];
          if (top > 0 && y - top >= minSide && std::abs(lastHorizontal[col - 2] - top) <= 2) {
            const auto border = ScoreBorder(vertical, horizontal, w, h, left, top, col, y);
            if (border.minimum >= .82f && border.average >= .90f)
              addCandidate(left, top, col, y, border.average);
          }
        }
        left = col;
      }
      std::fill(lastHorizontal.begin() + start, lastHorizontal.begin() + x, y);
    }
  }

  // Closed edge components expose shapes that global horizontal/vertical
  // projections cannot represent, especially circles and ellipses.
  // Flood whole horizontal runs. Each run is queued once, even on photos
  // where millions of adjacent edge pixels form one connected component.
  struct Run { int y, left, right; };
  std::vector<Run> queue;
  for (int startY = 1; startY < h - 1; ++startY) {
    if (stopToken.stop_requested()) return {};
    for (int startX = 1; startX < w - 1; ++startX) {
      if (edges[startY * w + startX] != 1) continue;
      int left = startX, right = startX, top = startY, bottom = startY, size = 0;
      queue.clear();
      const auto visit = [&](int y, int x) {
        auto* row = edges.data() + y * w;
        int end = x;
        while (row[x - 1] == 1) --x;
        while (row[end + 1] == 1) ++end;
        std::fill(row + x, row + end + 1, uint8_t{2});
        queue.push_back({y, x, end});
        left = std::min(left, x); right = std::max(right, end);
        top = std::min(top, y); bottom = std::max(bottom, y);
        size += end - x + 1;
        return end;
      };
      visit(startY, startX);
      for (size_t head = 0; head < queue.size(); ++head) {
        if ((head & 1023) == 0 && stopToken.stop_requested()) return {};
        const auto run = queue[head];
        for (int y : {run.y - 1, run.y + 1}) {
          for (int x = run.left - 1; x <= run.right + 1; ++x)
            if (edges[y * w + x] == 1) x = visit(y, x);
        }
      }
      if (right - left < minSide || bottom - top < minSide || size < 20) continue;
      const auto border = ScoreBorder(vertical, horizontal, w, h, left, top, right, bottom);
      if (border.minimum >= .60f && border.average >= .74f) {
        addCandidate(left, top, right, bottom, .9f * border.average);
        continue;
      }
      // Dense interiors without four supported sides are usually text or
      // texture. Avoid classifying a noisy patch as a rounded icon.
      if (size > (right - left + 1) * (bottom - top + 1) * .48f) continue;
      const auto rounded = ScoreRoundedBorder(vertical, horizontal, w, h, left, top, right, bottom);
      if (rounded.minimum >= .65f && rounded.average >= .76f) {
        addCandidate(left, top, right, bottom, .85f * rounded.average);
        continue;
      }
      const auto ellipse = ScoreEllipse(edges, w, h, left, top, right, bottom);
      if (ellipse.minimum >= .64f && ellipse.average >= .74f)
        addCandidate(left, top, right, bottom, .8f * ellipse.average);
    }
  }
  // Keep the full capture as a safe fallback. It is not a detected unit and
  // therefore must not compete with real bordered rectangles.
  candidates.push_back({{0, 0, width, height}, 0.01f, -1});

  std::sort(candidates.begin(), candidates.end(), [](const UnitCandidate& a, const UnitCandidate& b) {
    const int areaA = (a.bounds.right - a.bounds.left) * (a.bounds.bottom - a.bounds.top);
    const int areaB = (b.bounds.right - b.bounds.left) * (b.bounds.bottom - b.bounds.top);
    return areaA < areaB;
  });
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (stopToken.stop_requested()) return {};
    for (size_t j = i + 1; j < candidates.size(); ++j) {
      const RECT& inner = candidates[i].bounds;
      const RECT& outer = candidates[j].bounds;
      if (inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right && inner.bottom <= outer.bottom) {
        candidates[i].parent = static_cast<int>(j);
        break;
      }
    }
  }
  return candidates;
}

std::vector<size_t> UnitDetector::CandidatesAt(std::span<const UnitCandidate> candidates, POINT point) const {
  std::vector<size_t> result;
  for (size_t i = 0; i < candidates.size(); ++i) if (Contains(candidates[i].bounds, point)) result.push_back(i);
  std::sort(result.begin(), result.end(), [&](size_t a, size_t b) {
    const RECT& ra = candidates[a].bounds; const RECT& rb = candidates[b].bounds;
    return (ra.right - ra.left) * (ra.bottom - ra.top) < (rb.right - rb.left) * (rb.bottom - rb.top);
  });
  return result;
}

}  // namespace rc
