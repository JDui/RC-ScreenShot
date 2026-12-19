#include "stitch.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace rc {

namespace {

// ---------------------------------------------------------------------------
// A "line" is the unit of stitching: a pixel row for vertical captures, a
// pixel column for rightward ones.  Both strides are signed, which lets a
// single matcher core serve all three scroll directions:
//
//   Down   frame and accumulated both walk forward; the seam joins the
//          accumulated tail to the frame head.
//   Up     both walk backward, which is exactly the mirrored Down case: the
//          seam joins the accumulated head to the frame tail.
//   Right  lines are columns (element stride = row stride), everything else
//          identical to Down.
// ---------------------------------------------------------------------------
struct LineView {
  const uint8_t* base = nullptr;
  std::ptrdiff_t lineStride = 0;  // bytes from one line to the next
  std::ptrdiff_t elemStride = 0;  // bytes from one element to the next
  int lineCount = 0;
  int elemCount = 0;

  bool valid() const { return base != nullptr && lineCount > 0 && elemCount > 0; }
};

inline const uint8_t* At(const LineView& view, int line, int elem) {
  return view.base + static_cast<std::ptrdiff_t>(line) * view.lineStride +
         static_cast<std::ptrdiff_t>(elem) * view.elemStride;
}

int Difference(const uint8_t* a, const uint8_t* b) {
  return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
}

// The previous *raw* viewport and this one share screen coordinates. Stationary
// pixels are not votes for a scroll, even when they have high contrast.
constexpr int kStill = 9;  // sum of absolute RGB differences
constexpr int kMinOverlap = 16;

bool Moving(const LineView& previous, const LineView& frame, int y, int x) {
  return Difference(At(previous, y, x), At(frame, y, x)) > kStill;
}

struct Candidate {
  int shift;
  int votes;
  double error = 255;
  int support = 0;
};

// Verify on a separate, denser grid. Empty margins, sticky chrome and repeated
// whitespace neither reward nor penalize a shift. Require agreement spread
// across the viewport, rather than a match to a single blinking control.
void Verify(Candidate& candidate, const LineView& old, const LineView& frame) {
  const int shift = candidate.shift;
  const int begin = std::max(0, -shift);
  const int end = std::min(frame.lineCount, frame.lineCount - shift);
  int left = frame.elemCount, right = 0, top = end, bottom = begin;
  int tested = 0;
  double error = 0;
  const int dy = std::max(1, (end - begin) / 512);
  const int dx = std::max(1, frame.elemCount / 128);
  for (int y = begin; y < end; y += dy) {
    for (int x = dx / 2; x < frame.elemCount; x += dx) {
      if (!Moving(old, frame, y, x) || !Moving(old, frame, y + shift, x)) continue;
      const int diff = Difference(At(frame, y, x), At(old, y + shift, x));
      ++tested;
      error += std::min(120, diff);
      if (diff <= 18) {
        ++candidate.support;
        left = std::min(left, x); right = std::max(right, x);
        top = std::min(top, y); bottom = std::max(bottom, y);
      }
    }
  }
  if (tested < 12 || candidate.support * 5 < tested * 3 ||
      (right - left < frame.elemCount / 6 && bottom - top < (end - begin) / 6) ||
      right - left < std::min(16, frame.elemCount / 5) ||
      bottom - top < std::min(16, (end - begin) / 4)) return;
  candidate.error = error / (3.0 * tested);
}

ScrollMatch MatchLines(LineView frame, LineView old, int prior) {
  ScrollMatch result;
  const int lines = frame.lineCount;
  if (!frame.valid() || !old.valid() || old.lineCount < lines || lines < kMinOverlap + 1) return result;
  old.base = At(old, old.lineCount - lines, 0);
  old.lineCount = lines;
  // Never accept a tiny accidental overlap at the edge of a blank page.
  const int limit = lines - std::max(kMinOverlap, lines / 4);
  std::vector<int> votes(static_cast<size_t>(2 * limit + 1));
  const int lane = std::max(1, frame.elemCount / 56);
  const int band = std::max(4, lines / 24);
  int changed = 0, anchors = 0;
  // Sample one moving edge per cell. Search in both directions: a backscroll
  // must not be mistaken for the next occurrence of a similar list item.
  for (int x = lane / 2; x < frame.elemCount; x += lane) {
    for (int start = 1; start < lines - 1; start += band) {
      int best = 0, edge = kStill;
      for (int y = start; y < std::min(start + band, lines - 1); ++y) {
        if (!Moving(old, frame, y, x)) continue;
        ++changed;
        const auto* p = At(frame, y, x);
        const int strength = std::max(Difference(p, At(frame, y - 1, x)),
                                      Difference(p, At(frame, y + 1, x)));
        if (strength > edge) { best = y; edge = strength; }
      }
      if (!best) continue;
      ++anchors;
      const auto* center = At(frame, best, x);
      const int last = std::min(lines - 2, best + limit);
      for (int row = std::max(1, best - limit); row <= last; ++row) {
        if (row == best || Difference(center, At(old, row, x)) > 18) continue;
        if (!Moving(old, frame, row, x)) continue;
        const int neighbors = Difference(At(frame, best - 1, x), At(old, row - 1, x)) +
                              Difference(At(frame, best + 1, x), At(old, row + 1, x));
        if (neighbors <= 36) ++votes[static_cast<size_t>(limit + row - best)];
      }
    }
  }
  if (changed < 12) {
    result.identical = true;
    result.residual = 0;
    return result;
  }
  std::vector<Candidate> candidates;
  const int minimumVotes = std::max(3, anchors / 20);
  for (int offset = -limit; offset <= limit; ++offset) {
    const int count = votes[static_cast<size_t>(limit + offset)];
    if (count >= minimumVotes) candidates.push_back({offset, count});
  }
  if (candidates.empty()) return result;
  const auto moreVotes = [](const Candidate& a, const Candidate& b) {
    return a.votes > b.votes;
  };
  const size_t shortlist = std::min<size_t>(12, candidates.size());
  std::partial_sort(candidates.begin(), candidates.begin() + shortlist, candidates.end(), moreVotes);
  candidates.resize(shortlist);
  if (prior > 0 && prior <= limit && votes[limit + prior] >= minimumVotes &&
      std::none_of(candidates.begin(), candidates.end(), [prior](auto c) { return c.shift == prior; }))
    candidates.push_back({prior, votes[limit + prior]});
  for (auto& candidate : candidates) Verify(candidate, old, frame);
  // Reject subset matches: a few exact rows at the far edge must not beat
  // a full overlap with a minor repaint. Prefer the wider consensus.
  int mostSupport = 0;
  for (const auto& c : candidates)
    if (c.error <= 8) mostSupport = std::max(mostSupport, c.support);
  if (!mostSupport) return result;
  const auto score = [mostSupport](const Candidate& c) {
    if (c.support * 3 < mostSupport || c.error > 8) return 255.0;
    return c.error + 1.5 * (1.0 - static_cast<double>(c.support) / mostSupport);
  };
  std::sort(candidates.begin(), candidates.end(), [&](const Candidate& a, const Candidate& b) {
    return score(a) < score(b);
  });
  const Candidate& best = candidates.front();
  const Candidate* chosen = &best;
  double runner = 255;
  bool ambiguous = false;
  for (const auto& c : candidates) {
    if (c.shift == best.shift || c.error > 8) continue;
    // Identical periodic rows remain ambiguous even when one offset has
    // more overlap. Only a previously measured step may resolve that tie.
    const bool periodic = c.error < .15 && best.error < .15;
    if (periodic || score(c) - score(best) < .25) {
      ambiguous = true;
      if (c.shift == prior) chosen = &c;
    }
    runner = std::min(runner, score(c));
  }
  result.shift = chosen->shift;
  result.residual = chosen->error;
  result.margin = ambiguous ? 0 : std::clamp((runner - score(best)) / 3.0, 0.0, 1.0);
  result.confident = result.shift > 0 && (!ambiguous || result.shift == prior);
  return result;
}

bool Valid(const CroppedImage& image) {
  return image.width > 0 && image.height > 0 && image.stride > 0 &&
         image.stride / 4 >= image.width &&
         image.bgra.size() >= static_cast<size_t>(image.stride) * image.height;
}

LineView View(const CroppedImage& image, ScrollDirection direction) {
  if (direction == ScrollDirection::Right)
    return {image.bgra.data(), 4, image.stride, image.width, image.height};
  if (direction == ScrollDirection::Up)
    return {image.bgra.data() + static_cast<size_t>(image.height - 1) * image.stride,
            -image.stride, 4, image.height, image.width};
  return {image.bgra.data(), image.stride, 4, image.height, image.width};
}

// A side panel that never scrolls has no second view of the page underneath.
// Keep its controls once and extend a quiet background line between them.
// Limit this to contiguous stationary strips touching the viewport sides.
struct PinnedStrip {
  int begin, end, cut;
};

std::vector<PinnedStrip> PinnedStrips(const LineView& old, const LineView& frame) {
  const int width = frame.elemCount, height = frame.lineCount;
  const auto stationary = [&](int x) {
    for (int y = 0; y < height; ++y)
      if (Moving(old, frame, y, x)) return false;
    return true;
  };
  int left = 0, right = width;
  while (left < width && stationary(left)) ++left;
  while (right > left && stationary(right - 1)) --right;
  // A short scroll may leave the margin beside a sidebar motionless too.
  // Require a continuous panel boundary before extending it. Otherwise a
  // floating button straddling that margin would be cut in half and repeated.
  const auto divider = [&](int x) {
    if (x <= 0 || x >= width) return false;
    int different = 0;
    for (int y = 0; y < height; ++y)
      if (Difference(At(frame, y, x - 1), At(frame, y, x)) > kStill) ++different;
    return different * 3 >= height * 2;
  };
  while (left >= 4 && !divider(left)) --left;
  while (right <= width - 4 && !divider(right)) ++right;
  std::vector<PinnedStrip> strips;
  for (auto strip : {PinnedStrip{0, left, 0}, PinnedStrip{right, width, 0}}) {
    if (strip.end - strip.begin < 4) continue;
    // Favour a flat patch near the middle, away from toolbars and footers.
    int best = 1000000;
    for (int y = height / 4; y < height * 3 / 4; ++y) {
      int cost = std::abs(2 * y - height);
      for (int x = strip.begin; x < strip.end; x += 2) {
        const auto* p = At(frame, y, x);
        cost += Difference(p, At(frame, y - 1, x)) + Difference(p, At(frame, y + 1, x));
        if (x > strip.begin) cost += Difference(p, At(frame, y, x - 1));
      }
      if (cost < best) { best = cost; strip.cut = y; }
    }
    strips.push_back(strip);
  }
  return strips;
}

// Whitespace and an opaque floating button can both be perfectly static.
// In that case compare each observed colour with the surrounding page along
// the scroll axis. Repeated page background is a better source than a
// localized control. This only chooses between captured pixels.
bool PreferIncoming(const LineView& old, const LineView& frame, int y, int x, int shift) {
  const int prior = y + shift;
  const bool movingHere = Moving(old, frame, y, x);
  const bool movingBefore = Moving(old, frame, prior, x);
  if (movingHere != movingBefore) return movingHere;
  const bool nearerCenter = y >= (frame.lineCount - shift) / 2;
  if (movingHere) return nearerCenter;
  const auto* a = At(old, prior, x);
  const auto* b = At(frame, y, x);
  if (Difference(a, b) <= kStill) return nearerCenter;

  int oldSupport = 0, newSupport = 0;
  const int step = std::max(1, frame.lineCount / 24);
  for (int row = step / 2; row < frame.lineCount; row += step) {
    const auto* sample = At(frame, row, x);
    oldSupport += Difference(a, sample) <= kStill;
    newSupport += Difference(b, sample) <= kStill;
  }
  if (std::abs(newSupport - oldSupport) >= 6) return newSupport > oldSupport;
  // Otherwise use the interior of each viewport: keep the original header
  // and the latest footer, never interpolate between two text observations.
  return nearerCenter;
}

void Grow(CroppedImage& image, ScrollDirection direction, int shift) {
  const int oldStride = image.stride;
  if (direction == ScrollDirection::Right) {
    image.width += shift;
    image.stride = image.width * 4;
    image.bgra.resize(static_cast<size_t>(image.height) * image.stride);
    for (int y = image.height - 1; y > 0; --y)
      std::memmove(image.bgra.data() + static_cast<size_t>(y) * image.stride,
                   image.bgra.data() + static_cast<size_t>(y) * oldStride, oldStride);
  } else {
    const size_t oldSize = static_cast<size_t>(image.height) * oldStride;
    image.height += shift;
    image.bgra.resize(static_cast<size_t>(image.height) * oldStride);
    if (direction == ScrollDirection::Up)
      std::memmove(image.bgra.data() + static_cast<size_t>(shift) * oldStride,
                   image.bgra.data(), oldSize);
  }
}

void Compose(CroppedImage& image, const LineView& old, const LineView& frame,
             ScrollDirection direction, int shift) {
  const auto strips = PinnedStrips(old, frame);
  Grow(image, direction, shift);
  const int lines = frame.lineCount, overlap = lines - shift;
  const auto output = View(image, direction);
  const int origin = output.lineCount - lines;
  auto* base = image.bgra.data() + (direction == ScrollDirection::Up
      ? static_cast<std::ptrdiff_t>(lines - 1) * image.stride : origin * output.lineStride);
  const int first = !strips.empty() && strips.front().begin == 0 ? strips.front().end : 0;
  const int last = !strips.empty() && strips.back().end == frame.elemCount ? strips.back().begin : frame.elemCount;
  // A wheel step can be shorter than a fixed toolbar. Keep the first
  // leading bar and the last trailing bar intact, including text on them.
  const auto stationaryLine = [&](int y) {
    int changed = 0;
    const int tolerance = (last - first) / 100;
    for (int x = first; x < last; ++x)
      if (Moving(old, frame, y, x) && ++changed > tolerance) return false;
    return true;
  };
  const int scan = std::min(lines / 4, overlap / 3);
  int head = 0, tail = lines;
  while (head < scan && stationaryLine(head)) ++head;
  while (tail > lines - scan && stationaryLine(tail - 1)) --tail;
  for (int y = head; y < lines; ++y) {
    auto* row = base + y * output.lineStride;
    if (y + shift >= tail && output.elemStride == 4) {
      std::memcpy(row, At(frame, y, 0), static_cast<size_t>(frame.elemCount) * 4);
      continue;
    }
    for (int x = first; x < last; ++x) {
      auto* dst = row + x * output.elemStride;
      const auto* src = At(frame, y, x);
      if (y + shift < tail) {
        const auto* before = At(old, y + shift, x);
        if (std::memcmp(dst, src, 4) == 0) continue;
        // Keep a previously recovered clean observation through subsequent
        // frames where the same area is hidden behind the floating control.
        if (std::memcmp(dst, before, 4) != 0) continue;
        if (!PreferIncoming(old, frame, y, x, shift)) continue;
      }
      std::memcpy(dst, src, 4);
    }
  }
  // Restore stationary panels independently of the moving-content seam.
  for (const auto& strip : strips) {
    for (int y = strip.cut - shift; y < lines; ++y) {
      auto* row = base + y * output.lineStride;
      for (int x = strip.begin; x < strip.end; ++x)
        std::memcpy(row + x * output.elemStride, At(frame, std::max(y, strip.cut), x), 4);
    }
  }
}

}  // namespace

ScrollMatch MatchScrollDown(const uint8_t* accumulated, int accumulatedHeight,
                            int accumulatedStride, const uint8_t* frame, int frameHeight,
                            int frameStride, int width, const ScrollHint& hint) {
  ScrollMatch empty;
  if (!accumulated || !frame || width <= 0 || frameHeight <= 0 || accumulatedHeight <= 0 ||
      accumulatedStride <= 0 || frameStride <= 0) {
    return empty;
  }
  const LineView frameView{frame, frameStride, 4, frameHeight, width};
  const LineView accumulatedView{accumulated, accumulatedStride, 4, accumulatedHeight, width};
  return MatchLines(frameView, accumulatedView, hint.priorShift);
}

ScrollMatch MatchScrollUp(const uint8_t* accumulated, int accumulatedHeight,
                          int accumulatedStride, const uint8_t* frame, int frameHeight,
                          int frameStride, int width, const ScrollHint& hint) {
  ScrollMatch empty;
  if (!accumulated || !frame || width <= 0 || frameHeight <= 0 || accumulatedHeight <= 0 ||
      accumulatedStride <= 0 || frameStride <= 0) {
    return empty;
  }
  // Both buffers walk backward: the seam joins the accumulated head to the
  // frame tail, which is the mirrored form of the downward case.
  const LineView frameView{
      frame + static_cast<std::ptrdiff_t>(frameHeight - 1) * frameStride,
      -static_cast<std::ptrdiff_t>(frameStride), 4, frameHeight, width};
  const LineView accumulatedView{
      accumulated + static_cast<std::ptrdiff_t>(accumulatedHeight - 1) * accumulatedStride,
      -static_cast<std::ptrdiff_t>(accumulatedStride), 4, accumulatedHeight, width};
  return MatchLines(frameView, accumulatedView, hint.priorShift);
}

ScrollMatch MatchScrollRight(const uint8_t* accumulated, int accumulatedWidth,
                             int accumulatedStride, const uint8_t* frame, int frameWidth,
                             int frameStride, int frameHeight, const ScrollHint& hint) {
  ScrollMatch empty;
  if (!accumulated || !frame || accumulatedWidth <= 0 || frameWidth <= 0 || frameHeight <= 0 ||
      accumulatedStride <= 0 || frameStride <= 0) {
    return empty;
  }
  // Lines are columns: the element stride is the row stride.
  const LineView frameView{frame, 4, frameStride, frameWidth, frameHeight};
  const LineView accumulatedView{accumulated, 4, accumulatedStride, accumulatedWidth,
                                 frameHeight};
  return MatchLines(frameView, accumulatedView, hint.priorShift);
}

ScrollMatch StitchScrollFrame(CroppedImage& image, const CroppedImage& previous,
                              const CroppedImage& frame, ScrollDirection direction,
                              const ScrollHint& hint, int maxLines) {
  if (!Valid(image) || !Valid(previous) || !Valid(frame) ||
      &image == &previous || &image == &frame || image.stride != image.width * 4 ||
      previous.width != frame.width || previous.height != frame.height) return {};
  const auto old = View(previous, direction), next = View(frame, direction);
  const auto output = View(image, direction);
  if (output.elemCount != next.elemCount || output.lineCount < next.lineCount) return {};
  ScrollMatch match = MatchLines(next, old, hint.priorShift);
  if (!match.confident) return match;
  if (maxLines < output.lineCount || match.shift > maxLines - output.lineCount) {
    match.confident = false;
    match.limitReached = true;
    return match;
  }
  Compose(image, old, next, direction, match.shift);
  return match;
}

bool FramesDiffer(const uint8_t* first, int firstStride, const uint8_t* second,
                  int secondStride, int width, int height, double threshold) {
  if (!first || !second || width <= 0 || height <= 0 || firstStride <= 0 || secondStride <= 0) {
    return false;
  }
  // Check both axes. A narrow scrolling article between wide static margins
  // can still be moving even though the median column is perfectly still.
  constexpr int bands = 12;
  int activeColumns = 0;
  for (int col = 0; col < bands; ++col) {
    const int left = col * width / bands, right = (col + 1) * width / bands;
    int activeRows = 0;
    for (int row = 0; row < bands; ++row) {
      const int top = row * height / bands, bottom = (row + 1) * height / bands;
      int64_t total = 0, count = 0;
      for (int y = top; y < bottom; y += 3) {
        for (int x = left; x < right; x += 3) {
          total += Difference(first + static_cast<size_t>(y) * firstStride + x * 4,
                              second + static_cast<size_t>(y) * secondStride + x * 4);
          count += 3;
        }
      }
      if (total > threshold * count) ++activeRows;
    }
    if (activeRows >= 4 && ++activeColumns >= 2) return true;
  }
  return false;
}

CroppedImage CropStitchedPixels(const uint8_t* pixels, int width, int height, int stride,
                                int left, int top, int right, int bottom) {
  CroppedImage result;
  if (!pixels || width <= 0 || height <= 0 || stride <= 0) return result;
  left = std::max(0, left);
  top = std::max(0, top);
  right = std::min(width, right);
  bottom = std::min(height, bottom);
  if (right - left <= 0 || bottom - top <= 0) return result;
  result.width = right - left;
  result.height = bottom - top;
  result.stride = result.width * 4;
  result.bgra.resize(static_cast<size_t>(result.stride) * result.height);
  for (int row = 0; row < result.height; ++row) {
    memcpy(result.bgra.data() + static_cast<size_t>(result.stride) * row,
           pixels + static_cast<size_t>(stride) * (top + row) + static_cast<size_t>(left) * 4,
           static_cast<size_t>(result.stride));
  }
  return result;
}

}  // namespace rc
