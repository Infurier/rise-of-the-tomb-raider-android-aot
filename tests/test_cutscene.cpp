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

  // --- v2 pixel evidence (CI #31 device log) ---------------------------
  // The flapping OFF samples: bars exactly 58/58, 41-69% lit content.
  // Only the near-edge test can reject those: a dark edge of the shot
  // (here 16/255 beside the left bar: not near-black, not clearly lit).
  auto darkEdge = frame(58, 58);
  for (int y = 0; y < ROWS; y++)
    for (int x = 58; x < 70; x++) {
      uint8_t* q = &darkEdge[y * STRIDE + x * 4];
      q[0] = q[1] = q[2] = 16;
    }
  Detection de = detect(darkEdge.data(), ROWS, W, STRIDE);
  CHECK(!de.bars && de.left == 58 && de.right == 58 && de.contentPct > 90);
  CHECK(de.edgeRowsL == 0 && de.edgeRowsR == ROWS && !de.barsGone);

  // Black transition with a bright pixel at each edge: left=right=0 like
  // the logged 0/0 samples, but no real content, so not bars-gone.
  auto trans = black;
  trans[3 * STRIDE] = 200;
  trans[7 * STRIDE + (W - 1) * 4] = 200;
  Detection tr = detect(trans.data(), ROWS, W, STRIDE);
  CHECK(tr.left == 0 && tr.right == 0 && tr.litPct < kRealContentPct && !tr.barsGone);

  // The logged left=902 right=39 frame: nearly all black, a lit patch
  // near the right. Evidence for nothing.
  auto patch = black;
  for (int y = 0; y < ROWS; y++)
    for (int x = 902; x <= 920; x++) patch[y * STRIDE + x * 4] = 180;
  Detection pa = detect(patch.data(), ROWS, W, STRIDE);
  CHECK(pa.left == 902 && pa.right == 39 && !pa.bars && !pa.barsGone);

  // Gameplay and the full-frame menu are positive bars-gone evidence; a
  // prompt straying into one bar is not (other bar still all black).
  CHECK(detect(full.data(), ROWS, W, STRIDE).barsGone);
  CHECK(!detect(prompt.data(), ROWS, W, STRIDE).barsGone);
  CHECK(!detect(black.data(), ROWS, W, STRIDE).barsGone);

  // --- latch ------------------------------------------------------------
  // ON after 2 strict samples; a dark-edge sample between them holds
  // the candidate instead of resetting it (v1's seconds-long onset).
  State s;
  Detection none;
  CHECK(!s.feed(d) && s.activeBar == 0);
  CHECK(!s.feed(de) && s.activeBar == 0);
  CHECK(s.feed(d) && s.activeBar == 58);
  CHECK(std::strcmp(s.reason, "proven-bars") == 0);

  // Dark shots, black frames, transitions and prompts never drop it,
  // however many in a row.
  for (int i = 0; i < 20; i++) {
    CHECK(!s.feed(de)); CHECK(!s.feed(tr)); CHECK(!s.feed(pa));
    CHECK(!s.feed(none)); CHECK(!s.feed(detect(prompt.data(), ROWS, W, STRIDE)));
  }
  CHECK(s.activeBar == 58);

  // Release needs 4 CONSECUTIVE bars-gone samples (~8 presents): three,
  // a dark frame, three more still holds; the fourth straight releases.
  Detection gone = detect(full.data(), ROWS, W, STRIDE);
  s.feed(gone); s.feed(gone); s.feed(gone); s.feed(tr);
  s.feed(gone); s.feed(gone); CHECK(!s.feed(gone) && s.activeBar == 58);
  CHECK(s.feed(gone) && s.activeBar == 0);
  CHECK(std::strcmp(s.reason, "bars-gone") == 0);

  // Exact CI #31 log sequence (every logged ON/OFF sample, in order).
  // ON samples were strict, OFF samples were not; the 0/0 frames are
  // fed worst-case as real full-frame content (v1 never measured their
  // content). v2 must latch once and never flap.
  struct Logged { int l, r, content; bool strict; };
  const Logged logSeq[] = {
    {58,58,100,true}, {902,39,0,false}, {58,58,53,true}, {58,58,41,false},
    {58,58,77,true}, {58,58,23,false}, {58,58,100,true}, {0,0,0,false},
    {58,58,69,true}, {58,58,67,false}, {58,58,95,true}, {58,58,69,false},
    {58,58,60,true}, {58,58,69,false}, {58,58,90,true}, {0,0,0,false},
    {58,58,47,true}, {58,58,50,false}, {58,58,71,true}, {0,0,0,false},
  };
  State v2; int transitions = 0;
  for (const Logged& e : logSeq) {
    Detection x;
    x.left = e.l; x.right = e.r; x.contentPct = e.content; x.bars = e.strict;
    x.bar = e.strict ? 58 : 0;
    x.litPct = e.l == 0 ? 60 : e.content * 844 / 960;   // 902/39 -> 0
    x.barsGone = e.l <= 2 && e.r <= 2 && x.litPct >= kRealContentPct;
    transitions += v2.feed(x) ? 1 : 0;
  }
  CHECK(transitions == 1 && v2.activeBar == 58);
  // ...and real gameplay after it still releases promptly (the last
  // logged 0/0 already counted as gone sample 1 of 4).
  v2.feed(gone); v2.feed(gone);
  CHECK(v2.feed(gone) && v2.activeBar == 0);

  // No crop from gameplay noise: one strict-looking sample, then
  // full-frame picture, repeatedly; a candidate also expires if no
  // second strict sample arrives within 8 held samples.
  State g;
  g.feed(d); g.feed(gone); g.feed(d); g.feed(gone);
  CHECK(g.activeBar == 0);
  State x2;
  x2.feed(d);
  for (int i = 0; i < 9; i++) x2.feed(de);
  CHECK(!x2.feed(d) && x2.activeBar == 0);   // expired: this is #1 again
  CHECK(x2.feed(d) && x2.activeBar == 58);

  // Width change while latched needs 3 strict agreeing samples.
  Detection d2 = d; d2.bar = 82; d2.left = d2.right = 82;
  x2.feed(d2); CHECK(x2.activeBar == 58);
  x2.feed(d2); CHECK(x2.activeBar == 58);
  CHECK(x2.feed(d2) && x2.activeBar == 82);
  CHECK(std::strcmp(x2.reason, "bar-width-change") == 0);

  std::printf(fails ? "%d failures\n" : "cutscene detection: all ok\n", fails);
  return fails != 0;
}
