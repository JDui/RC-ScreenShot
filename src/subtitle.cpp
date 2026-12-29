#include "subtitle.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace rc {
namespace {

// Look for narrow, locally contrasting ink runs. A plain edge between a
// dark and a light area is not a stroke. Keep the polarity separate so the
// dark outline of light lettering cannot become a second copy after a cut.
struct Marks {
  std::vector<int> light, dark, outline;
};

Marks StrokeMap(const CroppedImage& frame, int top, int height) {
  const int width = frame.width;
  const int maxOutlinedStroke = std::clamp(width / 36, 8, 76);
  const int maxStroke = std::clamp(width / 120, 5, 24);
  const int cell = std::clamp(width / 720, 1, 4);
  const int columns = (width + cell - 1) / cell;
  std::vector<int> luma(width), tone(width);
  Marks map, softened;
  int busyRows = 0;
  for (int y = 0; y < height; ++y) {
    const auto* row = frame.bgra.data() + size_t(top + y) * frame.stride;
    for (int x = 0; x < width; ++x) {
      const auto* pixel = row + x * 4;
      const int b = pixel[0], g = pixel[1], r = pixel[2];
      luma[x] = (b * 29 + g * 150 + r * 77) >> 8;
      // Ignore bright coloured scenery. Include yellow captions and
      // antialiased edges of white or black glyphs.
      const bool light = luma[x] >= 177 && (std::min({b, g, r}) >= 142 || (r > 193 && g > 165));
      const bool dark = luma[x] <= 74 && std::max({b, g, r}) <= 109;
      tone[x] = light ? 1 : dark ? -1 : 0;
    }
    int first = width, last = 0;
    for (int x = 1; x + 1 < width; ++x) {
      const int sign = tone[x];
      if (!sign || sign == tone[x - 1]) continue;
      int end = x + 1;
      while (end < width && tone[end] == sign) ++end;
      if (end == width || end - x > (sign > 0 ? maxOutlinedStroke : maxStroke)) { x = end - 1; continue; }
      const int middle = (x + end - 1) / 2;
      int left = 0, right = 0;
      for (int step = 0; step <= cell; ++step) {
        left = std::max(left, sign * (luma[middle] - luma[std::max(0, x - 1 - step)]));
        right = std::max(right, sign * (luma[middle] - luma[std::min(width - 1, end + step)]));
      }
      // Dark clothing and equipment often have narrow seams. For dark
      // ink require a light surround on both sides, not a midtone edge.
      const int contrast = std::min(left, right);
      if (contrast >= 78 && (sign > 0 || luma[middle] + contrast >= 165)) {
        const int id = (y / cell) * columns + middle / cell;
        // Bold outlined captions can be wider than ordinary text. Both
        // edges must run into a dark border, even over bright scenery.
        const bool outlined = sign > 0 && luma[middle] >= 198 &&
                              luma[middle] - contrast <= 76;
        if (outlined) map.outline.push_back(id);
        if (end - x <= maxStroke) (sign > 0 ? map.light : map.dark).push_back(id);
        first = std::min(first, middle);
        last = middle;
        // A rendered glyph usually has intermediate edge tones. Track them
        // separately to distinguish ink from hard repeated tiles and grids.
        const auto intermediate = [&](int px, int contrast) {
          const int delta = sign * (luma[px] - luma[middle]);
          return -delta >= 16 && -delta <= contrast - 16;
        };
        if (intermediate(x - 1, left) || intermediate(x, left) ||
            intermediate(end - 1, right) || intermediate(end, right)) {
          if (outlined) softened.outline.push_back(id);
          if (end - x <= maxStroke)
            (sign > 0 ? softened.light : softened.dark).push_back(id);
        }
      }
      x = end - 1;
    }
    if (last - first > width * .85f) ++busyRows;
  }
  // Limit this stricter test to edge texture spanning most of the band.
  // This also works when a video starts with text over the pattern.
  if (busyRows * 4 > height * 3) map = std::move(softened);
  for (auto* strokes : {&map.light, &map.dark, &map.outline}) {
    std::sort(strokes->begin(), strokes->end());
    strokes->erase(std::unique(strokes->begin(), strokes->end()), strokes->end());
  }
  return map;
}

// Detect horizontal lines in the intersection, not in either whole frame.
// Moving scenery drops out before scoring, even across a hard scene cut.
std::vector<int> StableText(const std::vector<int>& before, const std::vector<int>& now,
                            int width, int height) {
  if (before.empty() || now.empty()) return {};
  const int cell = std::clamp(width / 720, 1, 4);
  const int columns = (width + cell - 1) / cell;
  const int rows = (height + cell - 1) / cell;
  std::vector<int> common, result;
  std::set_intersection(before.begin(), before.end(), now.begin(), now.end(),
                        std::back_inserter(common));
  const bool cluttered = common.size() * 2 < std::min(before.size(), now.size());
  // On a busy background global overlap can be low even when every letter
  // is still. Look for vertical support in neighbouring scanlines instead.
  std::vector<int> coherent;
  if (cluttered) {
    const auto nearby = [&](int position) {
      const auto it = std::lower_bound(common.begin(), common.end(), position - 1);
      return it != common.end() && *it <= position + 1;
    };
    for (int p : common)
      if (nearby(p - columns) && nearby(p + columns)) coherent.push_back(p);
  }
  const auto& ink = cluttered ? coherent : common;
  const int minSpan = std::min(22, width / 12) / cell;
  const int minRows = std::clamp(rows / 12, 3, 7);
  int startRow = -1, lastRow = -1, wideRows = 0;
  size_t start = 0;
  const auto finishLine = [&] {
    if (lastRow - startRow + 1 < minRows) result.resize(start);
    start = result.size();
  };
  for (size_t i = 0; i < ink.size();) {
    const int row = ink[i] / columns;
    size_t end = i + 1;
    while (end < ink.size() && ink[end] / columns == row) ++end;
    const int span = ink[end - 1] - ink[i];
    if (end - i >= 3 && span >= minSpan) {
      if (span > columns * .85f) ++wideRows;
      if (startRow < 0 || row - lastRow > 2) {
        finishLine();
        startRow = row;
      }
      lastRow = row;
      result.insert(result.end(), ink.begin() + i, ink.begin() + end);
    }
    i = end;
  }
  finishLine();
  // A repeating texture covering the entire band has no text baseline.
  if (wideRows * 4 > rows * 3) return {};
  if (cluttered && result.size() < size_t(minRows * std::max(4, columns / 96))) return {};
  // Scattered highlights at opposite ends of the band can span an
  // entire line. Require a local group of strokes as well.
  const int neighbourhood = std::max(30, columns / 8);
  std::vector<int> groups(columns / neighbourhood + 2);
  int peak = 0;
  for (int p : result) {
    const int group = (p % columns) / neighbourhood;
    ++groups[group];
    peak = std::max(peak, groups[group] + std::max(group ? groups[group - 1] : 0,
                                                   groups[group + 1]));
  }
  if (peak < std::clamp(columns / 18, 10, 64)) return {};
  return result;
}

// A sentence can change by only one word. Look for a local replacement,
// requiring many *lost and gained* strokes in the same place. A fade or an
// uncovered patch of background typically gives only a one-sided change.
bool WordChanged(const std::vector<int>& a, const std::vector<int>& b, int width) {
  const int cell = std::clamp(width / 720, 1, 4);
  const int columns = (width + cell - 1) / cell;
  const int step = std::clamp(columns / 40, 10, 36);
  struct Bin { int oldCount = 0, newCount = 0, shared = 0; };
  std::vector<Bin> bins(columns / step + 2);
  for (int p : a) ++bins[(p % columns) / step].oldCount;
  for (int p : b) ++bins[(p % columns) / step].newCount;
  size_t j = 0;
  for (int p : a) {
    while (j < b.size() && b[j] < p - 1) ++j;
    if (j < b.size() && b[j] <= p + 1) ++bins[(p % columns) / step].shared;
  }
  for (size_t i = 1; i < bins.size(); ++i) {
    const int oldCount = bins[i - 1].oldCount + bins[i].oldCount;
    const int newCount = bins[i - 1].newCount + bins[i].newCount;
    const int shared = bins[i - 1].shared + bins[i].shared;
    const int support = std::min(oldCount, newCount);
    if (support >= step * 2 && shared * 100 < support * 40) return true;
  }
  return false;
}

bool SameLine(const std::vector<int>& a, const std::vector<int>& b, int width) {
  if (a.empty() || b.empty()) return false;
  size_t i = 0, j = 0, common = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] < b[j]) ++i;
    else if (b[j] < a[i]) ++j;
    else { ++common; ++i; ++j; }
  }
  // Retain a line through fades and scene changes that expose extra edges
  // behind it. Compare both total similarity and coverage of the smaller set.
  const bool similar = 200 * common >= (a.size() + b.size()) * 54 ||
                       100 * common >= std::min(a.size(), b.size()) * 72;
  return similar && !WordChanged(a, b, width);
}

}  // namespace

SubtitleUpdate SubtitleCollector::Push(const CroppedImage& frame, CroppedImage& output,
                                       int maxLines, bool manual) {
  const int band = bottom_ - top_;
  const bool bandOnly = count_ && frame.height == band;
  if (top_ < 0 || band <= 0 || (!bandOnly && frame.height < bottom_) || frame.width <= 0 ||
      (count_ && output.width != frame.width) || frame.stride < frame.width * 4 ||
      frame.bgra.size() < size_t(frame.height) * frame.stride) return SubtitleUpdate::Pending;

  auto map = StrokeMap(frame, bandOnly ? 0 : top_, band);
  auto light = StableText(previousLight_, map.light, frame.width, band);
  auto dark = StableText(previousDark_, map.dark, frame.width, band);
  auto outline = StableText(previousOutline_, map.outline, frame.width, band);
  const auto columns = frame.width / std::clamp(frame.width / 720, 1, 4);
  const size_t strong = std::max(24, columns / 8);
  const bool hasOutline = outline.size() >= strong;
  const bool outlineTransition = std::max(previousOutline_.size(), map.outline.size()) >= strong &&
      2 * outline.size() < std::max(previousOutline_.size(), map.outline.size());
  previousOutline_ = std::move(map.outline);
  previousLight_ = std::move(map.light);
  previousDark_ = std::move(map.dark);
  if (!manual) {
    // An intersection across a cut can retain only the unchanged words
    // or a few background edges. Wait for the new glyphs to settle.
    if (outlineTransition) return SubtitleUpdate::Pending;
    if (hasOutline && !acceptedOutline_.empty()) {
      // A changed word can keep almost the same outer silhouette. Check
      // for replacement ink on the inside as well as the surrounding edge.
      if (SameLine(acceptedOutline_, outline, frame.width) &&
          !(WordChanged(acceptedLight_, light, frame.width) &&
            WordChanged(acceptedDark_, dark, frame.width))) return SubtitleUpdate::Pending;
    } else if ((!hasOutline && light.empty() && dark.empty()) ||
               SameLine(acceptedLight_, light, frame.width) ||
               SameLine(acceptedDark_, dark, frame.width)) {
      return SubtitleUpdate::Pending;
    }
  }

  const int rows = count_ ? band : bottom_;
  const int start = count_ ? output.height + 1 : 0;
  if (rows > maxLines - start) return SubtitleUpdate::Limit;
  const int stride = frame.width * 4;
  output.width = frame.width;
  output.stride = stride;
  output.height = start + rows;
  output.bgra.resize(size_t(output.height) * stride);
  if (count_) {
    auto* separator = output.bgra.data() + size_t(start - 1) * stride;
    for (int x = 0; x < stride; x += 4) separator[x + 3] = 255;
  }
  const int source = count_ && !bandOnly ? top_ : 0;
  for (int row = 0; row < rows; ++row)
    std::memcpy(output.bgra.data() + size_t(start + row) * stride,
                frame.bgra.data() + size_t(source + row) * frame.stride, stride);
  ++count_;
  acceptedOutline_ = manual ? previousOutline_ : std::move(outline);
  if (acceptedOutline_.size() < strong) acceptedOutline_.clear();
  acceptedLight_ = manual ? previousLight_ : std::move(light);
  acceptedDark_ = manual ? previousDark_ : std::move(dark);
  return SubtitleUpdate::Added;
}

}  // namespace rc
