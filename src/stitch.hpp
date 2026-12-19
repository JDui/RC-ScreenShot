#pragma once

#include <cstdint>
#include <vector>

namespace rc {

enum class ScrollDirection { Up, Right, Down };

// Tightly packed BGRA sub-rectangle cut out of a stitched long screenshot.
struct CroppedImage {
  int width = 0;
  int height = 0;
  int stride = 0;
  std::vector<uint8_t> bgra;
};

// Positive shift is the number of new lines along the requested direction.
// Keep a clean output separate from the unmodified viewport used for matching.
struct ScrollMatch {
  // Rows/columns of new content revealed by the scroll.  Only meaningful when
  // `confident` is true.
  int shift = 0;
  // Robust mean per-channel absolute difference at `shift`, 0-255.  Low means
  // the overlapping pixels really are the same pixels.
  double residual = 255.0;
  // Separation from alternative offsets, normalized to 0..1. A periodic
  // match resolved by the last measured step still has zero margin.
  double margin = 0.0;
  // True when the match is unambiguous enough to stitch.
  bool confident = false;
  // No significant movement was observed in the viewport.
  bool identical = false;
  bool limitReached = false;  // verified step would exceed the output budget
};

// Optional prior knowledge handed to the matcher.
struct ScrollHint {
  // May resolve an exact tie on periodic content, never substitute for overlap.
  int priorShift = 0;
};

// Downward capture: the frame's leading rows continue the stitched buffer's
// tail.  `width` is the shared image width in pixels.
ScrollMatch MatchScrollDown(const uint8_t* accumulated, int accumulatedHeight,
                            int accumulatedStride, const uint8_t* frame, int frameHeight,
                            int frameStride, int width, const ScrollHint& hint);

// Upward capture: the frame's trailing rows continue the stitched buffer's
// head, and its leading rows are the new content to prepend.
ScrollMatch MatchScrollUp(const uint8_t* accumulated, int accumulatedHeight,
                          int accumulatedStride, const uint8_t* frame, int frameHeight,
                          int frameStride, int width, const ScrollHint& hint);

// Rightward capture: the frame's leading columns continue the stitched
// buffer's trailing columns.  Both buffers share `frameHeight` rows.
ScrollMatch MatchScrollRight(const uint8_t* accumulated, int accumulatedWidth,
                             int accumulatedStride, const uint8_t* frame, int frameWidth,
                             int frameStride, int frameHeight, const ScrollHint& hint);

// Commit one verified step, including repairs to previously occluded pixels.
// On failure image is unchanged. Keep previous until a frame is accepted.
ScrollMatch StitchScrollFrame(CroppedImage& image, const CroppedImage& previous,
                              const CroppedImage& frame, ScrollDirection direction,
                              const ScrollHint& hint, int maxLines);

// Compare distributed screen regions while ignoring small local animations.
bool FramesDiffer(const uint8_t* first, int firstStride, const uint8_t* second,
                  int secondStride, int width, int height, double threshold = 1.5);

// Copies the sub-rectangle [left, right) x [top, bottom) of a stitched BGRA
// image into a tightly packed buffer.  Clamps to the source bounds; returns
// an empty result when the clamped rect has no area.
CroppedImage CropStitchedPixels(const uint8_t* pixels, int width, int height, int stride,
                                int left, int top, int right, int bottom);

}  // namespace rc
