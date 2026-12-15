package com.rottr.android;

/**
 * skip-v2: pillarbox detection for showing SKIP only during a movie.
 *
 * Pure Java, no Android types, so tests/TestMovieBarDetector.java runs
 * the exact shipped logic in CI.
 *
 * Measured on the user's 2026-12-15 device screenshots (2048x945):
 * the movie has exactly symmetric pure-black side bars, 132 px each
 * (6.45% of width), full-height content, no top/bottom bars. The
 * main menu is the confound: its left edge is genuinely dark
 * (median luminance 9-10) but not black, and its right edge is
 * bright; gameplay is lit to both edges. Hence the strict black
 * threshold (luminance <= 8, never 12/16 -- at 16 the menu's left
 * edge is bar-like), both-sides symmetry, and bar purity (real bars
 * are cleared (0,0,0); dark scenery is not).
 *
 * This is deliberately NOT the old stretch detector's all-rows-black
 * test: a prompt or subtitle touching a bar must not stop SKIP from
 * appearing. A column counts black at >=70% black samples.
 *
 * Stretch stays OFF. SKIP appearing a fraction of a second into a
 * movie is fine; a visible stretch transition was not.
 */
final class MovieBarDetector {
    static final int NX = 128, NY = 64;
    static final int BLACK_LUM = 8;
    static final int PURE_LUM = 2;
    static final double COL_BLACK_FRAC = 0.70;
    static final int MIN_RUN = 3, MAX_RUN = 18;   // 2.3%..14.1% of width
    static final int MAX_ASYM = 2;
    static final double MIN_PURITY = 0.50;
    static final int CENTRE_LIT_LUM = 24;
    static final double MIN_CENTRE_LIT = 0.20;
    static final double MIN_CENTRE_MEAN = 16.0;

    enum Frame { MOVIE, NO_BARS, HOLD_BARS, BLACK_UNKNOWN }

    static final class Result {
        Frame frame = Frame.BLACK_UNKNOWN;
        int left, right;
        double purityL, purityR, centreLit, centreMean;
        public String toString() {
            return frame + " L=" + left + " R=" + right
                    + " purity=" + Math.round(purityL * 100) + "/" + Math.round(purityR * 100)
                    + " centre-lit=" + Math.round(centreLit * 100) + "%"
                    + " centre-mean=" + Math.round(centreMean);
        }
    }

    static int luminance(int argb) {
        int r = (argb >> 16) & 0xff, g = (argb >> 8) & 0xff, b = argb & 0xff;
        return (299 * r + 587 * g + 114 * b) / 1000;
    }

    /** Point-sample cell centres into a 128x64 luminance grid [x*NY+y].
     *  Point sampling, not box averaging: averaging smears bright
     *  content into the bars. */
    static int[] gridFromArgb(int[] px, int w, int h) {
        int[] g = new int[NX * NY];
        for (int i = 0; i < NX; i++) {
            int x = Math.min(w - 1, (int) ((i + 0.5) * w / NX));
            for (int j = 0; j < NY; j++) {
                int y = Math.min(h - 1, (int) ((j + 0.5) * h / NY));
                g[i * NY + j] = luminance(px[y * w + x]);
            }
        }
        return g;
    }

    static Result classify(int[] g) {
        Result d = new Result();
        if (g == null || g.length != NX * NY) return d;
        double[] colBlack = new double[NX];
        for (int i = 0; i < NX; i++) {
            int n = 0;
            for (int j = 0; j < NY; j++) if (g[i * NY + j] <= BLACK_LUM) n++;
            colBlack[i] = (double) n / NY;
        }
        int l = 0;
        while (l < NX && colBlack[l] >= COL_BLACK_FRAC) l++;
        int r = 0;
        while (r < NX && colBlack[NX - 1 - r] >= COL_BLACK_FRAC) r++;
        d.left = l; d.right = r;
        d.purityL = purity(g, 0, l);
        d.purityR = purity(g, NX - r, NX);

        long sum = 0; int lit = 0, total = 0;
        for (int i = NX / 4; i < 3 * NX / 4; i++)
            for (int j = NY / 5; j < 4 * NY / 5; j++) {
                int v = g[i * NY + j];
                sum += v; total++;
                if (v > CENTRE_LIT_LUM) lit++;
            }
        d.centreLit = total > 0 ? (double) lit / total : 0;
        d.centreMean = total > 0 ? (double) sum / total : 0;

        boolean bars = l >= MIN_RUN && l <= MAX_RUN && r >= MIN_RUN && r <= MAX_RUN
                && Math.abs(l - r) <= MAX_ASYM
                && d.purityL >= MIN_PURITY && d.purityR >= MIN_PURITY;
        boolean centreLit = d.centreLit >= MIN_CENTRE_LIT && d.centreMean >= MIN_CENTRE_MEAN;
        if (bars && centreLit) d.frame = Frame.MOVIE;
        else if (d.centreMean < 8 && d.centreLit < 0.02) d.frame = Frame.BLACK_UNKNOWN;
        else if (l >= MIN_RUN && r >= MIN_RUN) d.frame = Frame.HOLD_BARS;
        else d.frame = Frame.NO_BARS;
        return d;
    }

    private static double purity(int[] g, int x0, int x1) {
        if (x1 <= x0) return 0;
        int n = 0;
        for (int i = x0; i < x1; i++)
            for (int j = 0; j < NY; j++) if (g[i * NY + j] <= PURE_LUM) n++;
        return (double) n / ((x1 - x0) * NY);
    }

    /**
     * Latch sampled about every 200 ms. Enter after 3 strict MOVIE
     * samples (~0.4-0.6 s), exit after 4 NO_BARS (~0.8 s).
     * HOLD_BARS (dark shot, content edges merged into the bars)
     * freezes the counters and can never exit, so SKIP does not flap
     * or vanish mid-movie; a long all-black stretch (loading, ~6 s)
     * drops it.
     */
    static final class Latch {
        private boolean on;
        private int pos, neg, black;
        boolean isOn() { return on; }
        void reset() { on = false; pos = neg = black = 0; }
        /** Returns true when visibility changed. */
        boolean feed(Frame s) {
            boolean before = on;
            switch (s) {
                case MOVIE: pos++; neg = 0; black = 0; break;
                case NO_BARS: neg++; pos = 0; black = 0; break;
                case BLACK_UNKNOWN: black++; pos = 0; break;
                default: black = 0; break; // HOLD_BARS: freeze
            }
            if (!on && pos >= 3) on = true;
            if (on && (neg >= 4 || black >= 30)) on = false;
            return on != before;
        }
    }
}
