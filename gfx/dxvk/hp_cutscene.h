// hp_cutscene.h - pillarbox (black side bar) detection for the present blit.
//
// Pure logic, no Vulkan/DXVK types: prepare.py copies this file into the
// prepared DXVK tree (src/d3d11/) and tests/test_cutscene.cpp includes it
// directly, so the shipped detection is the tested detection.
//
// Input is a small set of full-width scanlines copied out of the finished
// back buffer (RGBA or BGRA, 4 bytes per pixel; channel order does not
// matter because black is black in both). A frame only counts as
// pillarboxed when ALL of these hold, so a dark cave, a black loading
// screen or a dark menu cannot trigger a crop:
//   - both side bars are present in every sampled row (near-black),
//   - the bars are symmetric to within 2 px and a sane width,
//   - the picture between them is really there (a good share of sampled
//     pixels clearly non-black, including close to both bar edges).
// The state machine then requires the same bar width on several samples
// in a row before cropping, and several bar-free samples before letting
// go, so one dark frame never flickers the picture.
#pragma once

#include <cstdint>
#include <cstdlib>

namespace hp_cut {

struct Detection {
  bool bars = false;      // strict pillarbox criteria above all held
  int bar = 0;            // bar width in pixels (mean of both sides)
  int left = 0, right = 0;
  int contentPct = 0;     // % of sampled in-picture pixels clearly non-black
};

// Near-black: the game's bars are cleared black (0 in the framebuffer;
// 8 leaves room for a driver/format round-trip without accepting a dark
// scene, whose lit surfaces are far above this in at least some rows).
inline bool nearBlack(const uint8_t* p) {
  return p[0] <= 8 && p[1] <= 8 && p[2] <= 8;
}
inline bool clearlyLit(const uint8_t* p) {
  return p[0] > 24 || p[1] > 24 || p[2] > 24;
}

// rows: nrows scanlines, stride bytes apart, w pixels each.
inline Detection detect(const uint8_t* rows, int nrows, int w, int stride) {
  Detection d;
  if (!rows || nrows < 4 || w < 160)
    return d;

  auto columnAllBlack = [&](int x) {
    for (int r = 0; r < nrows; r++)
      if (!nearBlack(rows + r * stride + x * 4))
        return false;
    return true;
  };

  int left = 0;
  while (left < w && columnAllBlack(left))
    left++;
  int right = 0;
  while (right < w - left && columnAllBlack(w - 1 - right))
    right++;
  d.left = left;
  d.right = right;

  // Sane pillarbox geometry only: at least 2% of the width each side,
  // at most 18% each side, symmetric to 2 px (the measured cutscene is
  // 57-58 px of 960, i.e. 6%, and exactly symmetric).
  const int minBar = w / 50;
  const int maxBar = (w * 18) / 100;
  if (left < minBar || right < minBar || left > maxBar || right > maxBar)
    return d;
  if (std::abs(left - right) > 2)
    return d;

  // The picture between the bars must really be there. A black loading
  // screen fails the share test; a scene that is merely dark at the
  // edges fails the near-edge test, because real content reaches the
  // bar boundary in at least some rows.
  const int x0 = left, x1 = w - right;
  long lit = 0, total = 0;
  for (int r = 0; r < nrows; r++) {
    for (int x = x0; x < x1; x += 4) {
      total++;
      if (clearlyLit(rows + r * stride + x * 4))
        lit++;
    }
  }
  d.contentPct = total ? int((lit * 100) / total) : 0;
  if (d.contentPct < 25)
    return d;

  auto edgeLit = [&](int xa, int xb) {
    int rowsLit = 0;
    for (int r = 0; r < nrows; r++) {
      for (int x = xa; x < xb; x++) {
        if (clearlyLit(rows + r * stride + x * 4)) { rowsLit++; break; }
      }
    }
    return rowsLit;
  };
  const int edge = 12;
  if (edgeLit(x0, x0 + edge < x1 ? x0 + edge : x1) < nrows / 3)
    return d;
  if (edgeLit(x1 - edge > x0 ? x1 - edge : x0, x1) < nrows / 3)
    return d;

  d.bars = true;
  d.bar = (left + right) / 2;
  return d;
}

// Hysteresis: 3 agreeing samples to start cropping, 2 bar-free samples
// to stop. While cropping, a different bar width also needs 3 agreeing
// samples before the crop moves, so the picture never jumps on noise.
struct State {
  int activeBar = 0;      // 0 = not cropping
  int candBar = 0, candCount = 0, missCount = 0;

  // Returns true when activeBar changed (caller logs the transition).
  bool feed(const Detection& d) {
    const int before = activeBar;
    if (d.bars) {
      missCount = 0;
      if (activeBar && std::abs(d.bar - activeBar) <= 1) {
        candBar = 0; candCount = 0;
      } else if (candBar && std::abs(d.bar - candBar) <= 1) {
        if (++candCount >= 3) { activeBar = candBar; candBar = 0; candCount = 0; }
      } else {
        candBar = d.bar; candCount = 1;
      }
    } else {
      candBar = 0; candCount = 0;
      if (activeBar && ++missCount >= 2) {
        activeBar = 0; missCount = 0;
      }
    }
    return activeBar != before;
  }

  void reset() { *this = State(); }
};

}  // namespace hp_cut
