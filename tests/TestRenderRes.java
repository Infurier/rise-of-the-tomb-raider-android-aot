package com.rottr.android;

import java.util.Arrays;

// gfx-clarity-v1 resolution tests: the old width modes must stay
// byte-identical, the new height modes must be the exact pixels the
// launcher prints, and small panels must dedupe instead of offering
// the same size twice.
//   javac -d /tmp/rrt android/app/src/main/java/com/rottr/android/RenderRes.java tests/TestRenderRes.java
//   java -cp /tmp/rrt com.rottr.android.TestRenderRes
public class TestRenderRes {
    static int fails = 0;
    static void size(String mode, int pw, int ph, int w, int h) {
        int[] s = RenderRes.renderSize(mode, pw, ph);
        if (s[0] != w || s[1] != h) {
            System.out.println("FAIL " + mode + " on " + pw + "x" + ph
                    + " = " + s[0] + "x" + s[1] + ", want " + w + "x" + h);
            fails++;
        }
    }
    static void check(boolean c, String what) {
        if (!c) { System.out.println("FAIL " + what); fails++; }
    }
    public static void main(String[] args) {
        // Test panel 2772x1280: old modes unchanged, w1088 16px-aligned, new true heights.
        size("540", 2772, 1280, 960, 448);
        size("w1088", 2772, 1280, 1088, 496);
        size("w1088", 2400, 1080, 1088, 496);
        size("720", 2772, 1280, 1280, 592);
        size("h640", 2772, 1280, 1386, 640);
        size("h720", 2772, 1280, 1560, 720);
        size("h900", 2772, 1280, 1950, 900);
        size("native", 2772, 1280, 2772, 1280);
        check(Arrays.equals(RenderRes.resModes(2772, 1280),
                new String[]{"540", "w1088", "720", "h640", "h720", "h900", "native"}),
                "test panel order " + Arrays.toString(RenderRes.resModes(2772, 1280)));
        // Migration of the old saved widths.
        check("h720".equals(RenderRes.normalizeResMode("900")), "900 -> h720");
        check("h900".equals(RenderRes.normalizeResMode("1080")), "1080 -> h900");
        check("720".equals(RenderRes.normalizeResMode(null)), "null -> 720");
        check("720".equals(RenderRes.normalizeResMode("junk")), "junk -> 720");
        size("900", 2772, 1280, 1560, 720);
        // 16:9 1080 panel: h720 is exactly the 1280-wide mode, and the
        // 1280-wide mode is bigger than h640, so order by pixels.
        size("540", 1920, 1080, 960, 544);
        size("w1088", 1920, 1080, 1088, 608);
        size("h640", 1920, 1080, 1138, 640);
        size("720", 1920, 1080, 1280, 720);
        size("h900", 1920, 1080, 1600, 900);
        check(Arrays.equals(RenderRes.resModes(1920, 1080),
                new String[]{"540", "w1088", "h640", "720", "h900", "native"}),
                "1080 panel " + Arrays.toString(RenderRes.resModes(1920, 1080)));
        check("720".equals(RenderRes.effectiveMode("900", 1920, 1080)),
                "saved 900 on 1080 panel -> identical 1280x720 mode");
        // Small 720 panel: everything at or above it is native, once.
        check(Arrays.equals(RenderRes.resModes(1280, 720),
                new String[]{"540", "w1088", "h640", "native"}),
                "720 panel " + Arrays.toString(RenderRes.resModes(1280, 720)));
        check("native".equals(RenderRes.effectiveMode("h900", 1280, 720)),
                "h900 on 720 panel -> native");
        check("native".equals(RenderRes.effectiveMode("720", 1280, 720)),
                "720-wide mode on 1280 panel -> native");
        // Portrait metrics and odd panels stay sane and even.
        size("h640", 1280, 2772, 1386, 640);
        for (int[] p : new int[][]{{2772, 1280}, {2400, 1080}, {1920, 1080},
                {1600, 720}, {1280, 720}, {3200, 1440}, {2340, 1080}}) {
            long prev = 0;
            for (String m : RenderRes.resModes(p[0], p[1])) {
                int[] s = RenderRes.renderSize(m, p[0], p[1]);
                check(s[0] > 0 && s[1] > 0 && s[0] <= p[0] && s[1] <= p[1],
                        m + " fits " + p[0] + "x" + p[1]);
                if (m.equals("w1088")) check(s[0] % 16 == 0 && s[1] % 16 == 0, m + " 16px aligned " + s[0] + "x" + s[1]);
                if (m.startsWith("h")) check(s[0] % 2 == 0, m + " even width " + s[0]);
                long area = (long) s[0] * s[1];
                check(area > prev, "strictly increasing on " + p[0] + "x" + p[1]);
                prev = area;
            }
        }
        if (fails > 0) { System.out.println(fails + " FAILURES"); System.exit(1); }
        System.out.println("RenderRes OK");
    }
}
