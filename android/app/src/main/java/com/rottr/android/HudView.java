package com.rottr.android;

import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.BatteryManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.View;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.Locale;

/**
 * Top-right ROTTR ice-glass performance HUD. Tap cycles 3 modes:
 *   0 = standard pill (FPS, ms, CPU%, GPU%, BAT)
 *   1 = detailed panel (FPS, FT, Peak, CPU ms/%, GPU ms/%, BOT, RAM, COM/f, BAT, frametime graph)
 *   2 = compact pill (FPS only)
 * Long-press hides for the session.
 */
public class HudView extends View {
    private static final int MODE_PILL = 0, MODE_DETAILED = 1, MODE_MINIMAL = 2;
    private static final int GRAPH_LEN = 48;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF pill = new RectF();
    private final RectF graphRect = new RectF();
    private int mode = MODE_PILL;
    private boolean running = false;
    private Typeface noto;
    private android.graphics.LinearGradient bgGrad;
    private float bgGradH = -1;

    private double fps = 0;
    private float frameMs = 0, peakMs = 0, cpuMs = 0, gpuWaitMs = 0;
    private double comPerFrame = 0, hlePerFrame = 0;
    private int ramUsedMb = -1, ramAvailMb = -1;
    private final float[] ftRing = new float[GRAPH_LEN];
    private int ftHead = 0, ftCount = 0;
    private boolean hung = true;
    // winfg-v1: measured FG shift. Both rates come from the SAME rolling
    // 1 s window over the native counters (real presents in, successful
    // downstream presents out); the output is never input x2 arithmetic.
    private boolean fgActive = false;
    private double fgInFps = 0, fgOutFps = 0;
    private final java.util.ArrayDeque<long[]> fgSamples = new java.util.ArrayDeque<>(); // {ms,in,out}
    private int cpuPct = -1, gpuPct = -1;
    private float battTemp = -1;

    private long lastPresents = -1, lastPollMs = 0, lastCpuTicks = -1;
    private long lastComTotal = -1, lastHleTotal = -1;
    private int ramTick = 0;
    private String gpuPath = null;
    private boolean gpuProbed = false;

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (!running) return;
            update();
            handler.postDelayed(this, 500);
        }
    };

    public HudView(Context ctx) {
        super(ctx);
        try { noto = Typeface.createFromAsset(ctx.getAssets(), "fonts/NotoSans-SemiBold.ttf"); }
        catch (Throwable ignored) { }
        setClickable(true);
        setFocusable(false);
        setOnClickListener(v -> { mode = (mode + 1) % 3; requestLayout(); invalidate(); });
        setOnLongClickListener(v -> { setVisibility(GONE); stop(); return true; });
    }

    public void start() {
        if (running) return;
        running = true;
        handler.post(poll);
    }

    public void stop() {
        running = false;
        handler.removeCallbacks(poll);
    }

    @Override protected void onDetachedFromWindow() {
        stop();
        super.onDetachedFromWindow();
    }

    private float dp(float v) { return v * getResources().getDisplayMetrics().density; }

    @Override protected void onMeasure(int wSpec, int hSpec) {
        if (mode == MODE_DETAILED) {
            setMeasuredDimension((int) dp(256), (int) dp(92));
        } else if (mode == MODE_MINIMAL) {
            setMeasuredDimension((int) dp(fgActive ? 88 : 64), (int) dp(22));
        } else {
            // Fixed template widths so the pill does not jitter as digits change.
            setMeasuredDimension((int) dp(fgActive ? 286 : 262), (int) dp(22));
        }
    }

    private void update() {
        long now = SystemClock.elapsedRealtime();
        long[] st = null;
        try { st = RottrActivity.nativeHudStats(); } catch (Throwable ignored) { }
        long presents = (st != null && st.length >= 3) ? st[0] : 0;
        long intervalUs = (st != null && st.length >= 3) ? st[1] : 0;
        long ageMs = (st != null && st.length >= 3) ? st[2] : -1;
        int nativeGpu = (st != null && st.length >= 4) ? (int) st[3] : -1;

        long df = (lastPresents >= 0 && presents > lastPresents) ? (presents - lastPresents) : 0;
        fps = 0;
        if (lastPresents >= 0 && now > lastPollMs && df > 0) {
            fps = df * 1000.0 / (now - lastPollMs);
        }
        hung = presents == 0 || ageMs > 1000;
        if (hung) fps = 0;
        frameMs = hung ? 0 : (intervalUs > 0 ? intervalUs / 1000f : (fps > 0 ? (float)(1000.0 / fps) : 0));

        if (st != null && st.length >= 12) {
            cpuMs = hung ? 0 : st[7] / 1000f;
            gpuWaitMs = hung ? 0 : st[8] / 1000f;
            peakMs = hung ? 0 : st[9] / 1000f;
            long comTotal = st[10], hleTotal = st[11];
            if (df > 0 && lastComTotal >= 0 && comTotal >= lastComTotal)
                comPerFrame = (comTotal - lastComTotal) / (double) df;
            if (df > 0 && lastHleTotal >= 0 && hleTotal >= lastHleTotal)
                hlePerFrame = (hleTotal - lastHleTotal) / (double) df;
            lastComTotal = comTotal;
            lastHleTotal = hleTotal;
        }
        if (!hung && frameMs > 0) {
            ftRing[ftHead] = frameMs;
            ftHead = (ftHead + 1) % GRAPH_LEN;
            if (ftCount < GRAPH_LEN) ftCount++;
        }
        if ((ramTick++ & 1) == 0) updateRam();

        boolean wasActive = fgActive;
        fgActive = st != null && st.length >= 7 && st[6] == 2;
        if (fgActive) {
            fgSamples.addLast(new long[]{now, st[4], st[5]});
            while (fgSamples.size() > 2) {
                java.util.Iterator<long[]> it = fgSamples.iterator();
                it.next();
                if (it.next()[0] <= now - 1000) fgSamples.removeFirst(); else break;
            }
            long[] base = fgSamples.peekFirst();
            double dt = base != null ? (now - base[0]) / 1000.0 : 0;
            if (dt >= 0.4 && st[4] >= base[1] && st[5] >= base[2]) {
                fgInFps = (st[4] - base[1]) / dt;
                fgOutFps = (st[5] - base[2]) / dt;
            }
            if (hung) { fgInFps = 0; fgOutFps = 0; }
        } else {
            fgSamples.clear();
            fgInFps = 0; fgOutFps = 0;
        }
        if (fgActive != wasActive) requestLayout();

        updateCpu(now);
        gpuPct = nativeGpu >= 0 ? nativeGpu : readGpuSysfs();
        battTemp = readBattTemp();
        lastPresents = presents;
        lastPollMs = now;
        invalidate();
    }

    @Override protected void onDraw(Canvas c) {
        float w = getWidth(), h = getHeight();
        float r = mode == MODE_DETAILED ? dp(10) : h / 2f;
        pill.set(0.5f, 0.5f, w - 0.5f, h - 0.5f);
        paint.setStyle(Paint.Style.FILL);
        if (bgGrad == null || Math.abs(bgGradH - h) > 0.5f) {
            bgGrad = new android.graphics.LinearGradient(0, 0, 0, h,
                    Color.argb(222, 18, 44, 68), Color.argb(234, 6, 18, 34),
                    android.graphics.Shader.TileMode.CLAMP);
            bgGradH = h;
        }
        paint.setShader(bgGrad);
        c.drawRoundRect(pill, r, r, paint);
        paint.setShader(null);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(Math.max(1f, dp(1)));
        paint.setColor(Color.argb(205, 120, 215, 250));
        c.drawRoundRect(pill, r, r, paint);
        pill.inset(dp(1.5f), dp(1.5f));
        paint.setColor(Color.argb(70, 220, 245, 255));
        c.drawRoundRect(pill, r, r, paint);
        paint.setStyle(Paint.Style.FILL);

        paint.setTextAlign(Paint.Align.LEFT);
        paint.setTypeface(noto != null ? noto : Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));

        if (mode == MODE_DETAILED) {
            drawDetailed(c, w, h);
            return;
        }

        float mid = h / 2f;
        float x = dp(11);

        // FPS (restrained coral only when hung). FG active: measured
        // "20 -> 40" with a Canvas arrow (the HUD font has no arrow glyph).
        paint.setTextSize(dp(11));
        paint.setColor(hung ? Color.rgb(255, 170, 150) : Color.rgb(238, 245, 250));
        if (fgActive) {
            String inStr = String.format(Locale.US, "%.0f", Math.min(999, fgInFps));
            c.drawText(inStr, x, mid + dp(4f), paint);
            x += paint.measureText(inStr) + dp(3);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(1.2f));
            paint.setColor(Color.rgb(94, 225, 255));
            float ay = mid, ax = x, aw = dp(9);
            c.drawLine(ax, ay, ax + aw, ay, paint);
            c.drawLine(ax + aw - dp(3.5f), ay - dp(3), ax + aw, ay, paint);
            c.drawLine(ax + aw - dp(3.5f), ay + dp(3), ax + aw, ay, paint);
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(hung ? Color.rgb(255, 170, 150) : Color.rgb(238, 245, 250));
            x += aw + dp(3);
            String outStr = String.format(Locale.US, "%.0f", Math.min(999, fgOutFps));
            c.drawText(outStr, x, mid + dp(4f), paint);
            x += paint.measureText(outStr) + dp(3);
        } else {
            String fpsStr = String.format(Locale.US, "%.0f", Math.min(999, fps));
            c.drawText(fpsStr, x, mid + dp(4f), paint);
            x += paint.measureText(fpsStr) + dp(3);
        }
        paint.setTextSize(dp(7));
        paint.setColor(Color.rgb(94, 225, 255));
        c.drawText("FPS", x, mid + dp(3.2f), paint);
        if (mode == MODE_MINIMAL) return;
        x += paint.measureText("FPS") + dp(6);

        x = metric(c, x, mid, "FT", frameMs > 0 ? String.format(Locale.US, "%.1f", Math.min(999f, frameMs)) : "--");
        x = metric(c, x, mid, "CPU", cpuPct >= 0 ? cpuPct + "%" : "--%");
        x = metric(c, x, mid, "GPU", gpuPct >= 0 ? gpuPct + "%" : "--%");
        metric(c, x, mid, "BAT",
                battTemp > 0 ? String.format(Locale.US, "%.0f°", battTemp) : "--°");
    }

    private void drawDetailed(Canvas c, float w, float h) {
        float x0 = dp(10);
        // Row 1: FPS + FT + PK + BOT badge
        float y1 = dp(17);
        paint.setTextSize(dp(11.5f));
        paint.setColor(hung ? Color.rgb(255, 170, 150) : Color.rgb(238, 245, 250));
        String fpsTxt = fgActive
                ? String.format(Locale.US, "%.0f/%.0f", Math.min(999, fgInFps), Math.min(999, fgOutFps))
                : String.format(Locale.US, "%.0f", Math.min(999, fps));
        c.drawText(fpsTxt, x0, y1, paint);
        float x = x0 + paint.measureText(fpsTxt) + dp(2.5f);
        paint.setTextSize(dp(6.8f));
        paint.setColor(Color.rgb(94, 225, 255));
        c.drawText("FPS", x, y1, paint);
        x += paint.measureText("FPS") + dp(8);

        x = metricSmall(c, x, y1, "FT", frameMs > 0 ? String.format(Locale.US, "%.1fms", Math.min(999f, frameMs)) : "--",
                frameMs >= 45f ? Color.rgb(255, 150, 130) : Color.rgb(238, 245, 250));
        metricSmall(c, x, y1, "PK", peakMs > 0 ? String.format(Locale.US, "%.0fms", Math.min(999f, peakMs)) : "--",
                peakMs >= 50f ? Color.rgb(255, 150, 130) : Color.rgb(238, 245, 250));

        // Bottleneck badge on far right
        if (!hung && (cpuMs > 0.5f || gpuWaitMs > 0.5f)) {
            boolean cpuBound = cpuMs >= gpuWaitMs * 1.15f;
            boolean gpuBound = gpuWaitMs >= cpuMs * 1.15f;
            String btxt = cpuBound ? "CPU" : gpuBound ? "GPU" : "BAL";
            int bcol = cpuBound ? Color.rgb(255, 204, 102) : gpuBound ? Color.rgb(94, 225, 255) : Color.rgb(140, 235, 165);
            paint.setTextSize(dp(7f));
            paint.setColor(bcol);
            float bw = paint.measureText(btxt) + dp(7);
            graphRect.set(w - dp(9) - bw, dp(7.5f), w - dp(9), dp(19.5f));
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(0.9f));
            c.drawRoundRect(graphRect, dp(4), dp(4), paint);
            paint.setStyle(Paint.Style.FILL);
            c.drawText(btxt, graphRect.left + dp(3.5f), dp(16.2f), paint);
        }

        // Row 2: CPU ms/% | GPU ms/%
        float y2 = dp(33);
        String cpuStr = (cpuMs > 0 ? String.format(Locale.US, "%.1fms", Math.min(999f, cpuMs)) : "--")
                + " " + (cpuPct >= 0 ? cpuPct + "%" : "--%");
        String gpuStr = (gpuWaitMs > 0 ? String.format(Locale.US, "%.1fms", Math.min(999f, gpuWaitMs)) : "--")
                + " " + (gpuPct >= 0 ? gpuPct + "%" : "--%");
        x = metricSmall(c, x0, y2, "CPU", cpuStr, Color.rgb(238, 245, 250));
        metricSmall(c, x + dp(4), y2, "GPU", gpuStr, Color.rgb(238, 245, 250));

        // Row 3: RAM | COM/f | HLE/f | BAT
        float y3 = dp(48);
        String ramStr = ramUsedMb > 0 ? String.format(Locale.US, "%.1fG", ramUsedMb / 1024f) : "--";
        if (ramAvailMb > 0) ramStr += "/" + String.format(Locale.US, "%.1fG", ramAvailMb / 1024f);
        String comStr = comPerFrame >= 1000 ? String.format(Locale.US, "%.0fk", comPerFrame / 1000.0)
                : (comPerFrame > 0 ? String.format(Locale.US, "%.0f", comPerFrame) : "--");
        x = metricSmall(c, x0, y3, "RAM", ramStr, Color.rgb(238, 245, 250));
        x = metricSmall(c, x + dp(2), y3, "COM", comStr, Color.rgb(238, 245, 250));
        metricSmall(c, x + dp(2), y3, "BAT",
                battTemp > 0 ? String.format(Locale.US, "%.0f°", battTemp) : "--°",
                battTemp >= 44f ? Color.rgb(255, 150, 130) : Color.rgb(238, 245, 250));

        // Frametime sparkline graph (0..66.7 ms scale)
        float gx = x0, gy = dp(55), gw = w - dp(20), gh = dp(29);
        graphRect.set(gx, gy, gx + gw, gy + gh);
        paint.setColor(Color.argb(120, 4, 12, 24));
        c.drawRoundRect(graphRect, dp(4), dp(4), paint);
        float maxScale = 66.7f;
        // 33.3 ms (30 FPS) reference line
        float y30 = gy + gh * (1f - 33.3f / maxScale);
        paint.setColor(Color.argb(65, 120, 215, 250));
        c.drawLine(gx + dp(2), y30, gx + gw - dp(2), y30, paint);
        // 16.7 ms (60 FPS) reference line
        float y60 = gy + gh * (1f - 16.7f / maxScale);
        paint.setColor(Color.argb(45, 140, 235, 165));
        c.drawLine(gx + dp(2), y60, gx + gw - dp(2), y60, paint);

        if (ftCount > 0) {
            float barW = (gw - dp(4)) / GRAPH_LEN;
            int start = (ftHead - ftCount + GRAPH_LEN) % GRAPH_LEN;
            for (int i = 0; i < ftCount; i++) {
                float v = ftRing[(start + i) % GRAPH_LEN];
                float frac = Math.max(0.06f, Math.min(1f, v / maxScale));
                float bx = gx + dp(2) + (GRAPH_LEN - ftCount + i) * barW;
                float by = gy + gh - dp(2) - frac * (gh - dp(4));
                paint.setColor(v < 18f ? Color.rgb(120, 235, 160)
                        : v < 30f ? Color.rgb(94, 225, 255)
                        : v < 45f ? Color.rgb(255, 204, 102)
                        : Color.rgb(255, 120, 105));
                c.drawRect(bx, by, bx + Math.max(1.2f, barW - dp(0.9f)), gy + gh - dp(2), paint);
            }
        }
    }

    private float metricSmall(Canvas c, float x, float y, String label, String value, int valColor) {
        paint.setTextSize(dp(6.8f));
        paint.setColor(Color.rgb(94, 225, 255));
        c.drawText(label, x, y, paint);
        x += paint.measureText(label) + dp(2.5f);
        paint.setTextSize(dp(8.6f));
        paint.setColor(valColor);
        c.drawText(value, x, y, paint);
        return x + paint.measureText(value) + dp(7);
    }

    private void updateRam() {
        try {
            android.app.ActivityManager am = (android.app.ActivityManager)
                    getContext().getSystemService(Context.ACTIVITY_SERVICE);
            if (am != null) {
                android.app.ActivityManager.MemoryInfo mi = new android.app.ActivityManager.MemoryInfo();
                am.getMemoryInfo(mi);
                ramAvailMb = (int) (mi.availMem >> 20);
            }
            String statm = readSmall("/proc/self/statm");
            if (statm != null) {
                String[] parts = statm.trim().split("\\s+");
                if (parts.length >= 2) {
                    long rssPages = Long.parseLong(parts[1]);
                    long ps = android.system.Os.sysconf(android.system.OsConstants._SC_PAGESIZE);
                    ramUsedMb = (int) ((rssPages * (ps > 0 ? ps : 4096L)) >> 20);
                }
            }
        } catch (Throwable ignored) { }
    }

    /** Muted label + white value. Returns next x. */
    private float metric(Canvas c, float x, float mid, String label, String value) {
        paint.setTextSize(dp(7.5f));
        paint.setColor(Color.rgb(94, 225, 255));
        c.drawText(label, x, mid + dp(3.6f), paint);
        x += paint.measureText(label) + dp(4);
        paint.setTextSize(dp(10));
        paint.setColor(Color.rgb(238, 245, 250));
        c.drawText(value, x, mid + dp(4f), paint);
        // Reserve room for a 3-char value ("100%"/"100°" is 4) so spacing is stable.
        return x + Math.max(paint.measureText(value), paint.measureText("100%")) + dp(6);
    }

    /** Process CPU as % of total device capacity, from /proc/self/stat. */
    private void updateCpu(long now) {
        long ticks = -1;
        try (BufferedReader r = new BufferedReader(new FileReader("/proc/self/stat"))) {
            String line = r.readLine();
            if (line != null) {
                int close = line.lastIndexOf(')');
                if (close >= 0) {
                    String[] f = line.substring(close + 2).split(" ");
                    if (f.length > 12) ticks = Long.parseLong(f[11]) + Long.parseLong(f[12]);
                }
            }
        } catch (Throwable ignored) { }
        if (ticks >= 0 && lastCpuTicks >= 0 && lastPollMs > 0 && now > lastPollMs) {
            int cores = Math.max(1, Runtime.getRuntime().availableProcessors());
            double pct = (ticks - lastCpuTicks) * 1000.0 / ((now - lastPollMs) * cores);
            cpuPct = (int) Math.max(0, Math.min(100, Math.round(pct)));
        }
        if (ticks >= 0) lastCpuTicks = ticks;
    }

    private float readBattTemp() {
        try {
            Intent i = getContext().registerReceiver(null,
                    new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            if (i != null) {
                int t = i.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1);
                if (t > 0) return t / 10f;
            }
        } catch (Throwable ignored) { }
        return -1;
    }

    /** Fallback only: KGSL/devfreq sysfs (blocked on test device, native sampler is primary). */
    private int readGpuSysfs() {
        if (!gpuProbed) {
            gpuProbed = true;
            String[] candidates = {
                "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",
                "/sys/class/kgsl/kgsl-3d0/devfreq/gpu_load",
                "/sys/class/kgsl/kgsl-3d0/gpu_load",
            };
            for (String p : candidates) {
                if (parsePct(readSmall(p)) >= 0) { gpuPath = p; break; }
            }
            if (gpuPath == null) {
                try {
                    File[] devfreq = new File("/sys/class/devfreq").listFiles();
                    if (devfreq != null) {
                        for (File f : devfreq) {
                            String n = f.getName().toLowerCase(Locale.US);
                            if (n.contains("gpu") || n.contains("kgsl") || n.contains("3d")) {
                                String p = new File(f, "load").getAbsolutePath();
                                if (parsePct(readSmall(p)) >= 0) { gpuPath = p; break; }
                            }
                        }
                    }
                } catch (Throwable ignored) { }
            }
        }
        return gpuPath != null ? parsePct(readSmall(gpuPath)) : -1;
    }

    private static int parsePct(String s) {
        if (s == null) return -1;
        try {
            int v = Integer.parseInt(s.trim().split("[\\s@%]")[0]);
            return (v >= 0 && v <= 100) ? v : -1;
        } catch (Throwable ignored) { return -1; }
    }

    private static String readSmall(String path) {
        try (BufferedReader r = new BufferedReader(new FileReader(path))) {
            return r.readLine();
        } catch (Throwable ignored) { return null; }
    }
}
