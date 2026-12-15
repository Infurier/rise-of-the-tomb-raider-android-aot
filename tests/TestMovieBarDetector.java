package com.rottr.android;

// skip-v2 detector tests. Synthetic grids mirror the measured
// 2026-12-15 device screenshots: movie bars 8/128 columns pure
// black each side, menu left edge luminance ~10 (dark, not black)
// with a bright right edge, gameplay lit to both edges. The same
// logic classified all five real screenshots correctly offline.
//   javac -d /tmp/mbt android/app/src/main/java/com/rottr/android/MovieBarDetector.java tests/TestMovieBarDetector.java
//   java -cp /tmp/mbt com.rottr.android.TestMovieBarDetector
public class TestMovieBarDetector {
    static int fails = 0;
    static void check(boolean c, String what) {
        if (!c) { System.out.println("FAIL " + what); fails++; }
    }
    static int[] grid(int fill) {
        int[] g = new int[MovieBarDetector.NX * MovieBarDetector.NY];
        java.util.Arrays.fill(g, fill);
        return g;
    }
    static void set(int[] g, int x0, int x1, int v) {
        for (int i = x0; i < x1; i++)
            for (int j = 0; j < MovieBarDetector.NY; j++) g[i * MovieBarDetector.NY + j] = v;
    }
    public static void main(String[] args) {
        int nx = MovieBarDetector.NX;
        // Movie: 8 pure-black columns each side, lit centre.
        int[] movie = grid(60); set(movie, 0, 8, 0); set(movie, nx - 8, nx, 0);
        MovieBarDetector.Result m = MovieBarDetector.classify(movie);
        check(m.frame == MovieBarDetector.Frame.MOVIE && m.left == 8 && m.right == 8, "movie " + m);

        // Prompt pixels inside one bar must not stop detection.
        int[] prompt = movie.clone();
        for (int j = 50; j < 58; j++) prompt[3 * MovieBarDetector.NY + j] = 200;
        check(MovieBarDetector.classify(prompt).frame == MovieBarDetector.Frame.MOVIE, "prompt in bar");

        // Menu confound: dark left edge (lum 10), bright right.
        int[] menu = grid(55); set(menu, 0, 10, 10);
        check(MovieBarDetector.classify(menu).frame == MovieBarDetector.Frame.NO_BARS, "dark menu");

        // Gameplay lit to both edges; black loading; asymmetric cave.
        check(MovieBarDetector.classify(grid(90)).frame == MovieBarDetector.Frame.NO_BARS, "gameplay");
        check(MovieBarDetector.classify(grid(0)).frame == MovieBarDetector.Frame.BLACK_UNKNOWN, "black");
        int[] cave = grid(60); set(cave, 0, 8, 0); set(cave, nx - 15, nx, 0);
        check(MovieBarDetector.classify(cave).frame != MovieBarDetector.Frame.MOVIE, "asymmetric");

        // Dark scenery bars are not pure black.
        int[] impure = grid(60); set(impure, 0, 8, 6); set(impure, nx - 8, nx, 6);
        check(MovieBarDetector.classify(impure).frame != MovieBarDetector.Frame.MOVIE, "impure bars");

        // Latch: enter after 3, hold through dark/black, exit after 4.
        MovieBarDetector.Latch l = new MovieBarDetector.Latch();
        check(!l.feed(MovieBarDetector.Frame.MOVIE) && !l.isOn(), "1 sample hidden");
        l.feed(MovieBarDetector.Frame.MOVIE);
        check(l.feed(MovieBarDetector.Frame.MOVIE) && l.isOn(), "3 samples shown");
        for (int i = 0; i < 20; i++) l.feed(MovieBarDetector.Frame.HOLD_BARS);
        for (int i = 0; i < 5; i++) l.feed(MovieBarDetector.Frame.BLACK_UNKNOWN);
        check(l.isOn(), "dark shot holds");
        for (int i = 0; i < 3; i++) l.feed(MovieBarDetector.Frame.NO_BARS);
        check(l.isOn(), "3 gone still shown");
        check(l.feed(MovieBarDetector.Frame.NO_BARS) && !l.isOn(), "4 gone hidden");

        // Menu/gameplay noise never shows it.
        MovieBarDetector.Latch n = new MovieBarDetector.Latch();
        for (int i = 0; i < 30; i++) {
            n.feed(MovieBarDetector.Frame.NO_BARS);
            n.feed(MovieBarDetector.Frame.BLACK_UNKNOWN);
        }
        check(!n.isOn(), "noise hidden");

        System.out.println(fails > 0 ? fails + " failures" : "movie bar detector: all ok");
        if (fails > 0) System.exit(1);
    }
}
