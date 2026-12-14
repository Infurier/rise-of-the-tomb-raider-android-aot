// Pillarbox detection + hysteresis (gfx/dxvk/hp_cutscene.h).
//   g++ -std=c++17 -Wall -Wextra -o /tmp/test_cutscene tests/test_cutscene.cpp
#include <cstdio>
#include <cstring>
#include <vector>

#include "../gfx/dxvk/hp_cutscene.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static const int W = 960, ROWS = 12, STRIDE = W * 4;

// Frame with black bars of l/r px and a lit, varied picture between them.
static std::vector<uint8_t> frame(int l, int r, int lit = 90) {
  std::vector<uint8_t> b(ROWS * STRIDE, 0);
  for (int y = 0; y < ROWS; y++)
    for (int x = l; x < W - r; x++) {
      uint8_t* p = &b[y * STRIDE + x * 4];
      p[0] = uint8_t(lit + (x * 7 + y * 13) % (lit > 24 ? 60 : 5));
      p[1] = uint8_t(lit + (x * 3 + y * 29) % (lit > 24 ? 50 : 5));
      p[2] = uint8_t(lit);
      p[3] = 255;
    }
  return b;
}

int main() {
  using namespace hp_cut;

  // Measured device cutscene: 57-58 px bars in a 960x448 swapchain
  // (123 px each side of the 2048x945 screenshot).
  auto cut = frame(58, 58);
  Detection d = detect(cut.data(), ROWS, W, STRIDE);
  CHECK(d.bars && d.bar == 58 && d.left == 58 && d.right == 58);

  // Off-by-one asymmetry (odd content width) still counts.
  auto odd = frame(57, 58);
  CHECK(detect(odd.data(), ROWS, W, STRIDE).bars);

  // Gameplay/menu: picture to both edges.
  auto full = frame(0, 0);
  CHECK(!detect(full.data(), ROWS, W, STRIDE).bars);

  // Dark menu, black only on the left.
  auto menu = frame(120, 0);
  CHECK(!detect(menu.data(), ROWS, W, STRIDE).bars);

  // Asymmetric dark cave edges.
  auto cave = frame(58, 90);
  CHECK(!detect(cave.data(), ROWS, W, STRIDE).bars);

  // Black loading screen and a near-black frame.
  std::vector<uint8_t> black(ROWS * STRIDE, 0);
  CHECK(!detect(black.data(), ROWS, W, STRIDE).bars);
  auto dim = frame(58, 58, 12);
  CHECK(!detect(dim.data(), ROWS, W, STRIDE).bars);

  // One sampled row with content in the bar (e.g. a prompt) rejects it:
  // bars must be black in every row, never crop real pixels.
  auto prompt = frame(58, 58);
  prompt[5 * STRIDE + 10 * 4] = 200;
  CHECK(!detect(prompt.data(), ROWS, W, STRIDE).bars);

  // Bars too wide to be a pillarbox.
  auto wide = frame(240, 240);
  CHECK(!detect(wide.data(), ROWS, W, STRIDE).bars);

  // Hysteresis: 3 agreeing samples on, 2 bar-free samples off, no
  // flicker from a single odd sample either way.
  State s;
  Detection none;
  CHECK(!s.feed(d) && s.activeBar == 0);
  CHECK(!s.feed(d) && s.activeBar == 0);
  CHECK(s.feed(d) && s.activeBar == 58);
  CHECK(!s.feed(none) && s.activeBar == 58);   // one miss: hold
  CHECK(!s.feed(d) && s.activeBar == 58);
  CHECK(!s.feed(none) && s.activeBar == 58);
  CHECK(s.feed(none) && s.activeBar == 0);     // two misses: release

  // A single dark frame in gameplay never starts a crop.
  State g;
  g.feed(d); g.feed(none); g.feed(d); g.feed(none);
  CHECK(g.activeBar == 0);

  // Width change while active also needs agreement.
  State c;
  c.feed(d); c.feed(d); c.feed(d);
  Detection d2 = d; d2.bar = 82;
  c.feed(d2); CHECK(c.activeBar == 58);
  c.feed(d2); c.feed(d2); CHECK(c.activeBar == 82);

  std::printf(fails ? "%d failures\n" : "cutscene detection: all ok\n", fails);
  return fails != 0;
}
