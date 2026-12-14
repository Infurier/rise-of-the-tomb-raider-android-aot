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
//
// v2 (device log 2026-12-15, CI #31): v1 re-applied that strict test to
// STAY cropped, releasing after any 2 non-qualifying samples, and the
// cinematic flapped ON/OFF all through. The logged OFF samples prove why:
// bars still exactly 58/58 with 41-69% lit content can only have failed
// the near-edge test (a dark edge of the shot lights <4 of 12 rows in the
// 12 px strip beside a bar), 58/58 at 23% failed the content share, and
// left=902/right=39 or 0/0 were dark/transition frames whose content=0%
// was never even measured (geometry returned first). None of those is
// evidence the bars left. So v2 latches: strict proof to start, then the
// crop is held through dark shots, fades and black frames, and released
// only on sustained positive evidence the bars are gone (picture lit to
// both screen edges with real content). See State below.
#pragma once

#include <cstdint>
#include <cstdlib>

namespace hp_cut {

struct Detection {
  bool bars = false;      // strict pillarbox criteria above all held
  bool barsGone = false;  // lit to both edges with real content (below)
  int bar = 0;            // bar width in pixels (mean of both sides)
  int left = 0, right = 0;  // all-rows-near-black columns from each edge
  int contentPct = 0;     // % of sampled in-picture pixels clearly lit
                          // (0 when the bar geometry was not sane)
  int litPct = 0;         // % of sampled full-width pixels clearly lit,
                          // always measured
  int edgeRowsL = -1, edgeRowsR = -1;  // rows lit beside each bar, -1 = n/a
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

// A frame with less than this share of clearly lit sampled pixels is a
// fade, a black transition or a loading screen with a spinner: it is
// evidence for nothing, in either direction. Real gameplay/menu frames
// are far above it (even the darkest logged cinematic shot measured
// 23% inside the bars alone).
constexpr int kRealContentPct = 8;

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
  auto litPctOf = [&](int x0, int x1) {
    long lit = 0, total = 0;
    for (int r = 0; r < nrows; r++)
      for (int x = x0; x < x1; x += 4) {
        total++;
        if (clearlyLit(rows + r * stride + x * 4))
          lit++;
      }
    return total ? int((lit * 100) / total) : 0;
  };

  int left = 0;
  while (left < w && columnAllBlack(left))
    left++;
  int right = 0;
  while (right < w - left && columnAllBlack(w - 1 - right))
    right++;
  d.left = left;
  d.right = right;
  d.litPct = litPctOf(0, w);

  // Positive evidence the bars are gone: some sampled row is non-black
  // within 2 px of BOTH screen edges (a pillarboxed frame, however dark
  // its shot, has the whole bar black in every row) and the frame has
  // real content (a black transition with one bright edge pixel, or a
  // loading spinner, does not count). Both edges are required, so a
  // subtitle or prompt straying into one bar cannot release the latch.
  d.barsGone = left <= 2 && right <= 2 && d.litPct >= kRealContentPct;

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
  // bar boundary in at least some rows. This strictness is for STARTING
  // a crop only; the latch below does not re-demand it every sample.
  const int x0 = left, x1 = w - right;
  d.contentPct = litPctOf(x0, x1);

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
  d.edgeRowsL = edgeLit(x0, x0 + edge < x1 ? x0 + edge : x1);
  d.edgeRowsR = edgeLit(x1 - edge > x0 ? x1 - edge : x0, x1);
  if (d.contentPct < 25)
    return d;
  if (d.edgeRowsL < nrows / 3 || d.edgeRowsR < nrows / 3)
    return d;

  d.bars = true;
  d.bar = (left + right) / 2;
  return d;
}

// Latch, sampled every 2 presents (prepare.py):
//   ON:  2 strict agreeing samples. A non-strict sample in between does
//        not reset the candidate while it stays bar-compatible (same bar
//        geometry, or too dark to judge) -- v1 reset on every dark-edge
//        shot, which is why onset took seconds; a bars-gone sample, or
//        8 held samples without a second strict one, drops it. Nominal
//        onset 2 samples = ~4 presents (~0.3 s at 12 fps, plus one
//        present of fence lag), worst held case ~10 samples.
//   OFF: 4 CONSECUTIVE bars-gone samples, nothing else. Dark shots,
//        content dips, fades, black frames and one-sided prompts all
//        hold the crop and reset the gone count. Release is ~8 presents
//        after full-frame picture returns (~0.7 s at 12 fps, ~0.4 s at
//        20, ~0.13 s at 60): gameplay is cropped for well under a
//        second, never indefinitely, because gameplay is lit to both
//        edges in essentially every frame.
//   A different bar width while latched needs 3 strict agreeing samples
//   before the crop moves, so the picture never jumps on noise.
struct State {
  int activeBar = 0;      // 0 = not cropping
  int candBar = 0, candCount = 0, candHeld = 0, goneCount = 0;
  const char* reason = "";  // why feed() last changed activeBar

  static bool compatible(const Detection& d, int bar) {
    return d.litPct < kRealContentPct
        || (std::abs(d.left - bar) <= 2 && std::abs(d.right - bar) <= 2);
  }

  // Returns true when activeBar changed (caller logs the transition).
  bool feed(const Detection& d) {
    const int before = activeBar;
    if (d.bars) {
      goneCount = 0;
      candHeld = 0;
      if (activeBar && std::abs(d.bar - activeBar) <= 1) {
        candBar = 0; candCount = 0;
      } else if (candBar && std::abs(d.bar - candBar) <= 1) {
        if (++candCount >= (activeBar ? 3 : 2)) {
          reason = activeBar ? "bar-width-change" : "proven-bars";
          activeBar = candBar; candBar = 0; candCount = 0;
        }
      } else {
        candBar = d.bar; candCount = 1;
      }
    } else if (d.barsGone) {
      candBar = 0; candCount = 0; candHeld = 0;
      if (activeBar && ++goneCount >= 4) {
        reason = "bars-gone";
        activeBar = 0; goneCount = 0;
      }
    } else {
      // No evidence either way (dark shot, fade, black, prompt in one
      // bar): hold the latch, break any gone streak, and keep a
      // candidate only while the frame still fits its bars.
      goneCount = 0;
      if (candBar && (!compatible(d, candBar) || ++candHeld > 8)) {
        candBar = 0; candCount = 0; candHeld = 0;
      }
    }
    return activeBar != before;
  }

  void reset() { *this = State(); }
};

}  // namespace hp_cut
