package com.rottr.android;

import java.util.ArrayList;
import java.util.List;

/**
 * gfx-clarity-v1: the single source of truth for the internal render
 * resolution. The launcher label, the cycler and RottrActivity all go
 * through here, so the pixels the player reads are the pixels the game
 * renders.
 *
 * Why: the old modes were width-based but labelled as heights. On the
 * 2772x1280 test panel "720p" was really 1280x592 (a 2.17x
 * SurfaceFlinger upscale = the proven blur; window, backbuffer and
 * swapchain were all 1280x592 in the device log, no hidden downscale).
 * The two proven modes keep their exact old sizes; the new modes are
 * true render heights at the panel aspect, and labels show actual
 * pixels, never fictional "p" names.
 *
 *   540    960 px wide, height rounded to 16 (old, byte-identical)
 *   w1088  1088 px wide, height rounded to 16 (Adreno 16px-aligned step)
 *   720    1280 px wide, height rounded to 16 (old, byte-identical)
 *   h640   640 px tall (half of a 1280 panel), even width
 *   h720   720 px tall, even width
 *   h900   900 px tall, even width
 *   native the panel itself
 *
 * Saved 900/1080 (the old 1600/1920-wide modes) migrate to h720/h900.
 * Modes that collapse to the same pixels on a smaller panel are
 * deduped (native wins) and the cycler is ordered by pixel count, so
 * Left/Right always steps to a genuinely different size.
 */
final class RenderRes {
    private RenderRes() { }

    static final String[] ALL = {"540", "w1088", "720", "h640", "h720", "h900", "native"};

    static String normalizeResMode(String mode) {
        if ("900".equals(mode)) return "h720";    // old 1600-wide
        if ("1080".equals(mode)) return "h900";   // old 1920-wide
        for (String m : ALL) if (m.equals(mode)) return m;
        return "720";
    }

    /** Actual render pixels {w, h} for a mode on a landscape panel. */
    static int[] renderSize(String mode, int panelW, int panelH) {
        if (panelW < panelH) { int t = panelW; panelW = panelH; panelH = t; }
        mode = normalizeResMode(mode);
        if ("540".equals(mode) || "w1088".equals(mode) || "720".equals(mode)) {
            // Fixed width, height to a multiple of 16, panel untouched
            // when it is already narrower.
            int maxW = "540".equals(mode) ? 960 : "w1088".equals(mode) ? 1088 : 1280;
            if (panelW <= maxW) return new int[]{panelW, panelH};
            int sh = Math.round((float) panelH * maxW / panelW / 16f) * 16;
            return new int[]{maxW, Math.max(16, sh)};
        }
        if ("native".equals(mode)) return new int[]{panelW, panelH};
        int target = "h640".equals(mode) ? 640 : "h720".equals(mode) ? 720 : 900;
        int h = Math.min(target, panelH);
        if (h >= panelH) return new int[]{panelW, panelH}; // native path
        int w = Math.round((float) panelW * h / panelH / 2f) * 2; // even
        return new int[]{Math.min(w, panelW), h};
    }

    /** Modes worth offering on this panel: deduped, pixel-count order. */
    static String[] resModes(int panelW, int panelH) {
        List<String> kept = new ArrayList<>();
        int[] nat = renderSize("native", panelW, panelH);
        for (String m : ALL) {
            int[] s = renderSize(m, panelW, panelH);
            if (!"native".equals(m) && s[0] == nat[0] && s[1] == nat[1]) continue;
            boolean dup = false;
            for (String k : kept) {
                int[] ks = renderSize(k, panelW, panelH);
                if (ks[0] == s[0] && ks[1] == s[1]) { dup = true; break; }
            }
            if (!dup) kept.add(m);
        }
        // Stable sort by area: on a 16:9 panel the 1280-wide mode is
        // bigger than h640, and the cycler must not step backwards.
        kept.sort((a, b) -> {
            int[] sa = renderSize(a, panelW, panelH), sb = renderSize(b, panelW, panelH);
            return Long.compare((long) sa[0] * sa[1], (long) sb[0] * sb[1]);
        });
        return kept.toArray(new String[0]);
    }

    /** A saved mode mapped onto this panel's offered modes. A deduped
     *  mode lands on the offered mode with the identical pixels. */
    static String effectiveMode(String mode, int panelW, int panelH) {
        mode = normalizeResMode(mode);
        String[] modes = resModes(panelW, panelH);
        for (String m : modes) if (m.equals(mode)) return m;
        int[] s = renderSize(mode, panelW, panelH);
        for (String m : modes) {
            int[] ms = renderSize(m, panelW, panelH);
            if (ms[0] == s[0] && ms[1] == s[1]) return m;
        }
        return modes[modes.length - 1];
    }
}
