#pragma once

#include "stitch.hpp"

namespace rc {

enum class SubtitleUpdate { Pending, Added, Limit };

// Compare glyph strokes, never the changing scene as a whole. Input is the
// video rectangle through bottom; after the opening frame, just the band
// suffices. The output always contains the original, unprocessed BGRA.
class SubtitleCollector {
 public:
  SubtitleCollector(int top, int bottom) : top_(top), bottom_(bottom) {}
  SubtitleUpdate Push(const CroppedImage& frame, CroppedImage& output, int maxLines,
                      bool manual = false);
  int Count() const { return count_; }

 private:
  int top_, bottom_;
  int count_ = 0;
  std::vector<int> previousLight_, previousDark_, previousOutline_;
  std::vector<int> acceptedLight_, acceptedDark_, acceptedOutline_;
};

}  // namespace rc
