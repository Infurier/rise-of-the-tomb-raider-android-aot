package com.rottr.android;

import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Build;
import android.view.Display;
import android.view.Surface;
import android.view.WindowManager;

/**
 * Feral-style gyroscope motion aim:
 *   Sensor.TYPE_GYROSCOPE @ 9000 us (~111 Hz, under Android 12+ 200 Hz cap)
 *   -> dt clamped <= 0.05 s
 *   -> landscape display-rotation-aware axes (ROTATION_90 vs ROTATION_270)
 *   -> radial micro-deadzone (rad/sample)
 *   -> 3-frame moving average smoothing
 *   -> sensX / sensY * BASE_COUNTS_PER_RAD
 *   -> sub-pixel remainder -> coalesced RottrActivity.nativeMouseDelta(ix, iy)
 *
 * Modes: off | aim | always (default off).
 * Automatically unregisters on pause, gamepad hide, or mode=off.
 */
final class GyroAim implements SensorEventListener {
    // 600 counts/rad at sens=1.0 turns ~90 deg in ~942 raw mouse counts.
    private static final float BASE_COUNTS_PER_RAD = 600.0f;
    private static final int SAMPLE_PERIOD_US = 9000; // ~111 Hz (within 8000..10000 us)
    private static final float MAX_DT_SEC = 0.05f;
    private static final int SMOOTH_FRAMES = 3;

    private final Context context;
    private final PadView padView;
    private final SensorManager sensorManager;
    private final Sensor gyro;
    private final WindowManager windowManager;

    private String mode = "off";
    private float sensX = 1.0f;
    private float sensY = 1.0f;
    private float deadzone = 0.0005f;

    private boolean resumed;
    private boolean hiddenForGamepad;
    private boolean registered;

    private long lastTimestampNs;
    private final float[] histX = new float[SMOOTH_FRAMES];
    private final float[] histY = new float[SMOOTH_FRAMES];
    private int histIdx;
    private int histCount;
    private float remX;
    private float remY;

    GyroAim(Context context, PadView padView) {
        this.context = context;
        this.padView = padView;
        this.sensorManager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        this.gyro = sensorManager != null ? sensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
        this.windowManager = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
    }

    boolean isAvailable() {
        return gyro != null;
    }

    void setConfig(String mode, float sensX, float sensY, float deadzone) {
        if ("aim".equals(mode) || "always".equals(mode)) this.mode = mode;
        else this.mode = "off";
        this.sensX = Math.max(0.25f, Math.min(3.0f, sensX));
        this.sensY = Math.max(0.25f, Math.min(3.0f, sensY));
        this.deadzone = Math.max(0.0f, Math.min(0.01f, deadzone));
        updateRegistration();
    }

    void setActive(boolean resumed) {
        this.resumed = resumed;
        updateRegistration();
    }

    void setHiddenForGamepad(boolean hidden) {
        this.hiddenForGamepad = hidden;
        updateRegistration();
    }

    void destroy() {
        resumed = false;
        updateRegistration();
    }

    private void resetState() {
        lastTimestampNs = 0;
        histIdx = 0;
        histCount = 0;
        for (int i = 0; i < SMOOTH_FRAMES; i++) {
            histX[i] = 0f;
            histY[i] = 0f;
        }
        remX = 0f;
        remY = 0f;
    }

    private void updateRegistration() {
        boolean want = resumed && !hiddenForGamepad && !"off".equals(mode) && gyro != null && sensorManager != null;
        if (want && !registered) {
            resetState();
            try {
                registered = sensorManager.registerListener(this, gyro, SAMPLE_PERIOD_US);
            } catch (Throwable ignored) {
                registered = false;
            }
        } else if (!want && registered) {
            registered = false;
            try {
                sensorManager.unregisterListener(this);
            } catch (Throwable ignored) { }
            resetState();
        } else if (!want) {
            resetState();
        }
    }

    @SuppressWarnings("deprecation")
    private int currentRotation() {
        try {
            if (Build.VERSION.SDK_INT >= 30) {
                Display d = context.getDisplay();
                if (d != null) return d.getRotation();
            }
            if (windowManager != null) {
                Display d = windowManager.getDefaultDisplay();
                if (d != null) return d.getRotation();
            }
        } catch (Throwable ignored) { }
        return Surface.ROTATION_90;
    }

    @Override public void onSensorChanged(SensorEvent event) {
        if (!registered || event == null || event.sensor == null
                || event.sensor.getType() != Sensor.TYPE_GYROSCOPE || event.values == null
                || event.values.length < 3) {
            return;
        }
        boolean active = padView != null && padView.isInGameState()
                && ("always".equals(mode) || ("aim".equals(mode) && padView.isAimingActive()));
        if (!active) {
            resetState();
            return;
        }
        long ts = event.timestamp;
        if (lastTimestampNs == 0) {
            lastTimestampNs = ts;
            return;
        }
        float dt = (ts - lastTimestampNs) / 1e9f;
        lastTimestampNs = ts;
        if (dt <= 0f) return;
        if (dt > MAX_DT_SEC) dt = MAX_DT_SEC;

        float gx = event.values[0];
        float gy = event.values[1];
        float rawYaw;
        float rawPitch;
        // Derived from v = omega x (-k) for the back-facing camera normal:
        // ROTATION_90  (top on left):  +dx (right) = -gx, +dy (down) = +gy
        // ROTATION_270 (top on right): +dx (right) = +gx, +dy (down) = -gy
        switch (currentRotation()) {
            case Surface.ROTATION_270:
                rawYaw = gx;
                rawPitch = -gy;
                break;
            case Surface.ROTATION_0:
                rawYaw = -gy;
                rawPitch = -gx;
                break;
            case Surface.ROTATION_180:
                rawYaw = gy;
                rawPitch = gx;
                break;
            case Surface.ROTATION_90:
            default:
                rawYaw = -gx;
                rawPitch = gy;
                break;
        }

        float radX = rawYaw * dt;
        float radY = rawPitch * dt;
        if (deadzone > 0f && Math.hypot(radX, radY) < deadzone) {
            radX = 0f;
            radY = 0f;
        }

        histX[histIdx] = radX;
        histY[histIdx] = radY;
        histIdx = (histIdx + 1) % SMOOTH_FRAMES;
        if (histCount < SMOOTH_FRAMES) histCount++;

        float avgX = 0f;
        float avgY = 0f;
        for (int i = 0; i < histCount; i++) {
            avgX += histX[i];
            avgY += histY[i];
        }
        avgX /= histCount;
        avgY /= histCount;

        remX += avgX * BASE_COUNTS_PER_RAD * sensX;
        remY += avgY * BASE_COUNTS_PER_RAD * sensY;
        int ix = (int) remX;
        int iy = (int) remY;
        if (ix != 0 || iy != 0) {
            remX -= ix;
            remY -= iy;
            try { RottrActivity.nativeMouseDelta(ix, iy); } catch (Throwable ignored) { }
        }
    }

    @Override public void onAccuracyChanged(Sensor sensor, int accuracy) {
        // Not needed for relative angular velocity deltas.
    }
}
