#pragma once

#include "common.hpp"

namespace rc::slider {

// DIPs at the editor's 96-DPI target. Slots are fixed so changing a value
// never moves the track. The surrounding panel supplies the overall width.
inline constexpr LONG height = 28;
inline constexpr LONG icon = 20;
inline constexpr LONG readout = 34;
inline constexpr LONG thumbRadius = 6;
inline constexpr LONG railRadius = 2;

constexpr RECT Track(RECT cell) {
  cell.left += icon;
  cell.right -= icon + readout;
  return cell;
}

constexpr RECT HitArea(RECT cell) {
  auto r = Track(cell);
  return {r.left - thumbRadius - 1, r.top + 3, r.right + thumbRadius + 1, r.bottom - 3};
}

constexpr RECT ValueRect(RECT cell) {
  return {cell.right - readout, cell.top, cell.right - 4, cell.bottom};
}

inline float Ratio(RECT cell, LONG x) {
  const auto track = Track(cell);
  return std::clamp(static_cast<float>(x - track.left) / std::max(1L, track.right - track.left), 0.f, 1.f);
}

inline int WheelSteps(int& remainder, int delta) {
  remainder += delta;
  const int steps = remainder / WHEEL_DELTA;
  remainder %= WHEEL_DELTA;
  return steps;
}

}  // namespace rc::slider
