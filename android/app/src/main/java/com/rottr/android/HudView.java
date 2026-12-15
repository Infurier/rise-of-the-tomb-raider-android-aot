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
 * Small top-right ROTTR ice-glass performance pill: FPS, CPU %, GPU %,
 * battery temp. Nothing else. Default on (launcher toggle). Tap toggles
 * FPS-only, long-press hides for the session. A restrained coral FPS
 * value at 0 still makes a >1s hang visible inside the ice style.
 * GPU% comes from the native KGSL memstore sampler (sysfs is blocked on
 * the test device); sysfs is only a fallback.
 */
public class HudView extends View {
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF pill = new RectF();
    private boolean compact = false;
    private boolean running = false;
    private Typeface noto;

    private double fps = 0;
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
        setOnClickListener(v -> { compact = !compact; requestLayout(); invalidate(); });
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
        // Fixed template widths so the pill does not jitter as digits change.
        setMeasuredDimension((int) dp(fgActive ? (compact ? 88 : 240)
                : (compact ? 64 : 216)), (int) dp(22));
    }

    private void update() {
        long now = SystemClock.elapsedRealtime();
        long[] st = null;
        try { st = RottrActivity.nativeHudStats(); } catch (Throwable ignored) { }
        long presents = (st != null && st.length >= 3) ? st[0] : 0;
        long ageMs = (st != null && st.length >= 3) ? st[2] : -1;
        int nativeGpu = (st != null && st.length >= 4) ? (int) st[3] : -1;

        fps = 0;
        if (lastPresents >= 0 && now > lastPollMs && presents > lastPresents) {
            fps = (presents - lastPresents) * 1000.0 / (now - lastPollMs);
        }
        hung = presents == 0 || ageMs > 1000;
        if (hung) fps = 0;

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
        float r = h / 2f;
        pill.set(0.5f, 0.5f, w - 0.5f, h - 0.5f);
        paint.setStyle(Paint.Style.FILL);
        paint.setShader(new android.graphics.LinearGradient(0, 0, 0, h,
                Color.argb(218, 20, 48, 72), Color.argb(228, 7, 20, 38),
                android.graphics.Shader.TileMode.CLAMP));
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

        float mid = h / 2f;
        float x = dp(11);
        paint.setTextAlign(Paint.Align.LEFT);
        paint.setTypeface(noto != null ? noto : Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));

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
        if (compact) return;
        x += paint.measureText("FPS") + dp(7);

        x = metric(c, x, mid, "CPU", cpuPct >= 0 ? cpuPct + "%" : "--%");
        x = metric(c, x, mid, "GPU", gpuPct >= 0 ? gpuPct + "%" : "--%");
        metric(c, x, mid, "BAT",
                battTemp > 0 ? String.format(Locale.US, "%.0f°", battTemp) : "--°");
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
