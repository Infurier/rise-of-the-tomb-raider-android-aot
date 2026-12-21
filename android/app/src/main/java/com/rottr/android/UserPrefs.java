package com.rottr.android;

import android.content.Intent;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;

/**
 * Human-editable key=value preferences at <userDir>/preferences.txt.
 *
 * Kept experimental keys (all other legacy keys are ignored on load and stripped on save):
 *   ExperimentalEnabled   = 0 | 1                              (default 0)
 *   TuAutotuneAlgo        = profiled | prefer_sysmem | bandwidth (default profiled -> TU_AUTOTUNE_ALGO)
 *   MesaShaderCacheMB     = 512 | 1024 | 2048                  (default 2048 -> MESA_SHADER_CACHE_MAX_SIZE)
 *   DxvkChunkSizeMB       = auto | 32 | 64                     (default auto -> HP_DXVK_CHUNK_MB)
 *   TsoMode               = 3 | 2 | 1                          (default 3 safe -> SE64_JIT_TSO; separate -t{n} cache)
 *   CpuGpuSync            = 0 | 1                              (default 0 -> zero-spin sleep, setFrameRate, ADPF)
 *   MaxFrameLatency       = auto | 1 | 2                       (default auto -> dxgi.maxFrameLatency)
 *
 * Touch, camera, gyro, and ergonomics keys (always active, independent of ExperimentalEnabled):
 *   CameraMode            = virtual_stick | mouse_trackpad     (default virtual_stick)
 *   ExploreSensitivity    = 0.25..3.0                          (default 1.0)
 *   AimSensitivity        = 0.25..3.0                          (default 0.75)
 *   CameraSmooth          = 0.0..1.0                           (default 0.35; 0.0 raw, 0.35 light, 0.65 smooth)
 *   CameraPitchScale      = 0.5..1.0                           (default 0.80)
 *   CameraDeadzoneDp      = 0.0..1.5                           (default 0.40)
 *   TrackpadAccel         = 0.0..1.5                           (default 0.0; disabled while aiming)
 *   GyroMode              = off | aim | always                 (default off)
 *   GyroSensX             = 0.25..3.0                          (default 1.0)
 *   GyroSensY             = 0.25..3.0                          (default 1.0)
 *   GyroDeadzone          = 0.0..0.01                          (default 0.0005 rad/sample)
 *   TouchPreset           = default | claw_3f                  (default default)
 *   AlwaysShowWeapons     = 0 | 1                              (default 0)
 *   AimToggle             = 0 | 1                              (default 0 = hold, 1 = toggle)
 *   TouchHapticStrength   = 0.0 | 0.25 | 0.5 | 0.75            (default 0.5)
 *   TapAnywhereInteract   = 0 | 1                              (default 1)
 *
 * Culling keys (always active, dedicated Culling tab beside Experimental):
 *   CullBindDedup         = 0 | 1                              (default 1 -> D3D11 shadow cache + GS/HS/DS deferral)
 *   CullShadowCap         = off | medium | low                 (default off -> ShadowQuality/SoftShadowQuality cap)
 *   CullDistantGeo        = off | foliage | lod | both         (default off -> DynamicFoliage/LevelOfDetail cap)
 *   CullMinIndices        = off | 18 | 36 | 72 | 120           (default off -> skip tiny 1-instance draws >6 indices)
 *   CullOcclusionMode     = off | skip_pred                    (default off -> skip SetPredication stalls)
 *
 * Safe RAM-auto defaults (VRAM, shared memory, compiler threads, pipeline lifetime,
 * Tessellation=0, TressFX=0) are baked permanently in native.
 */
final class UserPrefs {
    static final String FILE_NAME = "preferences.txt";

    static final String[] TU_ALGO_OPTIONS = {"profiled", "prefer_sysmem", "bandwidth"};
    static final String[] MESA_CACHE_OPTIONS = {"512", "1024", "2048"};
    static final String[] CHUNK_OPTIONS = {"auto", "32", "64"};
    static final String[] TSO_OPTIONS = {"3", "2", "1"};
    static final String[] LATENCY_OPTIONS = {"auto", "1", "2"};
    static final String[] CAMERA_MODES = {"virtual_stick", "mouse_trackpad"};
    static final float[] SENS_OPTIONS = {0.25f, 0.50f, 0.75f, 1.00f, 1.25f, 1.50f, 2.00f, 2.50f, 3.00f};
    static final float[] SMOOTH_OPTIONS = {0.0f, 0.35f, 0.65f};
    static final float[] PITCH_OPTIONS = {0.50f, 0.65f, 0.80f, 0.90f, 1.00f};
    static final float[] DEADZONE_OPTIONS = {0.0f, 0.25f, 0.40f, 0.75f, 1.00f, 1.50f};
    static final float[] ACCEL_OPTIONS = {0.0f, 0.35f, 0.70f, 1.00f, 1.50f};
    static final String[] GYRO_MODES = {"off", "aim", "always"};
    static final float[] GYRO_DZ_OPTIONS = {0.0f, 0.0002f, 0.0005f, 0.0010f, 0.0020f};
    static final String[] TOUCH_PRESETS = {"default", "claw_3f"};
    static final float[] HAPTIC_OPTIONS = {0.0f, 0.25f, 0.50f, 0.75f};
    static final String[] CULL_SHADOW_OPTIONS = {"off", "medium", "low"};
    static final String[] CULL_GEO_OPTIONS = {"off", "foliage", "lod", "both"};
    static final String[] CULL_MIN_IDX_OPTIONS = {"off", "18", "36", "72", "120"};
    static final String[] CULL_OCC_OPTIONS = {"off", "skip_pred"};

    boolean experimentalEnabled = false;
    String tuAutotuneAlgo = "profiled";
    String mesaShaderCacheMB = "2048";
    String dxvkChunkSizeMB = "auto";
    String tsoMode = "3";
    boolean cpuGpuSync = false;
    String maxFrameLatency = "auto";
    String cameraMode = "virtual_stick";
    float exploreSensitivity = 1.0f;
    float aimSensitivity = 0.75f;
    float cameraSmooth = 0.35f;
    float cameraPitchScale = 0.80f;
    float cameraDeadzoneDp = 0.40f;
    float trackpadAccel = 0.0f;
    String gyroMode = "off";
    float gyroSensX = 1.0f;
    float gyroSensY = 1.0f;
    float gyroDeadzone = 0.0005f;
    String touchPreset = "default";
    boolean alwaysShowWeapons = false;
    boolean aimToggle = false;
    float touchHapticStrength = 0.50f;
    boolean tapAnywhereInteract = true;
    boolean cullBindDedup = true;
    String cullShadowCap = "off";
    String cullDistantGeo = "off";
    String cullMinIndices = "off";
    String cullOcclusionMode = "off";

    static File fileIn(File userDir) {
        return new File(userDir, FILE_NAME);
    }

    static UserPrefs defaults() {
        return new UserPrefs();
    }

    private static String pick(String raw, String[] allowed, String fallback) {
        if (raw == null) return fallback;
        String v = raw.trim().toLowerCase(java.util.Locale.ROOT);
        for (String a : allowed) if (a.equals(v)) return a;
        return fallback;
    }

    private static boolean parseBool(String raw, boolean fallback) {
        if (raw == null) return fallback;
        String v = raw.trim().toLowerCase(java.util.Locale.ROOT);
        if ("1".equals(v) || "true".equals(v) || "yes".equals(v) || "on".equals(v)) return true;
        if ("0".equals(v) || "false".equals(v) || "no".equals(v) || "off".equals(v)) return false;
        return fallback;
    }

    static String cycle(String cur, String[] opts, int dir) {
        int i = 0;
        for (int k = 0; k < opts.length; k++) if (opts[k].equals(cur)) { i = k; break; }
        int n = opts.length;
        return opts[(i + dir + n) % n];
    }

    private static float parseFloatClamped(String raw, float min, float max, float fallback) {
        if (raw == null) return fallback;
        try {
            float v = Float.parseFloat(raw.trim());
            if (Float.isNaN(v) || Float.isInfinite(v)) return fallback;
            return Math.max(min, Math.min(max, v));
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    static float cycleFloat(float cur, float[] opts, int dir) {
        int best = 0;
        float bestD = Float.MAX_VALUE;
        for (int k = 0; k < opts.length; k++) {
            float d = Math.abs(opts[k] - cur);
            if (d < bestD) { bestD = d; best = k; }
        }
        int n = opts.length;
        return opts[(best + dir + n) % n];
    }

    static UserPrefs load(File file) {
        UserPrefs p = new UserPrefs();
        if (file == null || !file.isFile()) {
            if (file != null) p.save(file);
            return p;
        }
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                String t = line.trim();
                if (t.isEmpty() || t.startsWith("#") || t.startsWith(";")) continue;
                int eq = t.indexOf('=');
                if (eq <= 0) continue;
                String k = t.substring(0, eq).trim();
                String v = t.substring(eq + 1).trim();
                int hash = v.indexOf('#');
                if (hash >= 0) v = v.substring(0, hash).trim();
                p.applyKey(k, v);
            }
        } catch (Exception ignored) { }
        return p;
    }

    void applyKey(String key, String value) {
        if (key == null) return;
        switch (key) {
            case "ExperimentalEnabled":
                experimentalEnabled = parseBool(value, false);
                break;
            case "TuAutotuneAlgo":
                tuAutotuneAlgo = pick(value, TU_ALGO_OPTIONS, "profiled");
                break;
            case "MesaShaderCacheMB":
                mesaShaderCacheMB = pick(value, MESA_CACHE_OPTIONS, "2048");
                break;
            case "DxvkChunkSizeMB":
                dxvkChunkSizeMB = pick(value, CHUNK_OPTIONS, "auto");
                break;
            case "TsoMode":
                tsoMode = pick(value, TSO_OPTIONS, "3");
                break;
            case "CpuGpuSync":
                cpuGpuSync = parseBool(value, false);
                break;
            case "MaxFrameLatency":
                maxFrameLatency = pick(value, LATENCY_OPTIONS, "auto");
                break;
            case "CameraMode":
                cameraMode = pick(value, CAMERA_MODES, "virtual_stick");
                break;
            case "ExploreSensitivity":
                exploreSensitivity = parseFloatClamped(value, 0.25f, 3.0f, 1.0f);
                break;
            case "AimSensitivity":
                aimSensitivity = parseFloatClamped(value, 0.25f, 3.0f, 0.75f);
                break;
            case "CameraSmooth":
                cameraSmooth = parseFloatClamped(value, 0.0f, 1.0f, 0.35f);
                break;
            case "CameraPitchScale":
                cameraPitchScale = parseFloatClamped(value, 0.5f, 1.0f, 0.80f);
                break;
            case "CameraDeadzoneDp":
                cameraDeadzoneDp = parseFloatClamped(value, 0.0f, 1.5f, 0.40f);
                break;
            case "TrackpadAccel":
                trackpadAccel = parseFloatClamped(value, 0.0f, 1.5f, 0.0f);
                break;
            case "GyroMode":
                gyroMode = pick(value, GYRO_MODES, "off");
                break;
            case "GyroSensX":
                gyroSensX = parseFloatClamped(value, 0.25f, 3.0f, 1.0f);
                break;
            case "GyroSensY":
                gyroSensY = parseFloatClamped(value, 0.25f, 3.0f, 1.0f);
                break;
            case "GyroDeadzone":
                gyroDeadzone = parseFloatClamped(value, 0.0f, 0.01f, 0.0005f);
                break;
            case "TouchPreset":
                touchPreset = pick(value, TOUCH_PRESETS, "default");
                break;
            case "AlwaysShowWeapons":
                alwaysShowWeapons = parseBool(value, false);
                break;
            case "AimToggle":
                aimToggle = parseBool(value, false);
                break;
            case "TouchHapticStrength":
                touchHapticStrength = parseFloatClamped(value, 0.0f, 0.75f, 0.50f);
                break;
            case "TapAnywhereInteract":
                tapAnywhereInteract = parseBool(value, true);
                break;
            case "CullBindDedup":
                cullBindDedup = parseBool(value, true);
                break;
            case "CullShadowCap":
                cullShadowCap = pick(value, CULL_SHADOW_OPTIONS, "off");
                break;
            case "CullDistantGeo":
                cullDistantGeo = pick(value, CULL_GEO_OPTIONS, "off");
                break;
            case "CullMinIndices":
                cullMinIndices = pick(value, CULL_MIN_IDX_OPTIONS, "off");
                break;
            case "CullOcclusionMode":
                cullOcclusionMode = pick(value, CULL_OCC_OPTIONS, "off");
                break;
            default:
                break;
        }
    }

    String serialize() {
        return "# ROTTR Android preferences (editable via file manager or ADB).\n"
             + "# Changes are read automatically when the launcher resumes.\n"
             + "# When ExperimentalEnabled=0, safe RAM-auto defaults are used.\n\n"
             + "# Master switch: 0 = safe RAM-auto baseline, 1 = apply overrides below\n"
             + "ExperimentalEnabled=" + (experimentalEnabled ? "1" : "0") + "\n\n"
             + "# Turnip GMEM autotuner: profiled (default) | prefer_sysmem | bandwidth\n"
             + "TuAutotuneAlgo=" + tuAutotuneAlgo + "\n\n"
             + "# Mesa Turnip disk shader cache cap (MB): 512 | 1024 | 2048 (default 2048)\n"
             + "MesaShaderCacheMB=" + mesaShaderCacheMB + "\n\n"
             + "# DXVK max memory chunk size (MB): auto | 32 | 64 (auto: 32 on 6gb, 64 on 8gb)\n"
             + "DxvkChunkSizeMB=" + dxvkChunkSizeMB + "\n\n"
             + "# AOT memory ordering (3 = full strict default, 2 = store-release only, 1 = smart TSO; separate -t{n} cache)\n"
             + "TsoMode=" + tsoMode + "\n\n"
             + "# CPU/GPU clock sync: zero-spin sleep + ANativeWindow_setFrameRate + ADPF hint session (0 | 1)\n"
             + "CpuGpuSync=" + (cpuGpuSync ? "1" : "0") + "\n"
             + "# DXVK max queued frames: auto | 1 (lowest lag/coolest capped) | 2 (CPU/GPU overlap)\n"
             + "MaxFrameLatency=" + maxFrameLatency + "\n\n"
             + "# Touch camera look mode (always active, independent of ExperimentalEnabled): virtual_stick | mouse_trackpad\n"
             + "CameraMode=" + cameraMode + "\n\n"
             + "# Mouse trackpad sensitivity (0.25..3.0, linear zero-accel)\n"
             + "ExploreSensitivity=" + String.format(java.util.Locale.ROOT, "%.2f", exploreSensitivity) + "\n"
             + "AimSensitivity=" + String.format(java.util.Locale.ROOT, "%.2f", aimSensitivity) + "\n\n"
             + "# Feral-style VSync adaptive camera smoothing (0.0 raw, 0.35 light default, 0.65 cinematic)\n"
             + "CameraSmooth=" + String.format(java.util.Locale.ROOT, "%.2f", cameraSmooth) + "\n"
             + "# Vertical-to-horizontal sensitivity ratio (0.50..1.00)\n"
             + "CameraPitchScale=" + String.format(java.util.Locale.ROOT, "%.2f", cameraPitchScale) + "\n"
             + "# Capacitive rest micro-deadzone in dp (0.0..1.5)\n"
             + "CameraDeadzoneDp=" + String.format(java.util.Locale.ROOT, "%.2f", cameraDeadzoneDp) + "\n"
             + "# Optional finger-speed acceleration multiplier (0.0 = linear fixed speed; disabled while aiming)\n"
             + "TrackpadAccel=" + String.format(java.util.Locale.ROOT, "%.2f", trackpadAccel) + "\n\n"
             + "# Gyroscope motion aim (100-125 Hz, 3-frame smoothing, landscape rotation aware): off | aim | always\n"
             + "GyroMode=" + gyroMode + "\n"
             + "GyroSensX=" + String.format(java.util.Locale.ROOT, "%.2f", gyroSensX) + "\n"
             + "GyroSensY=" + String.format(java.util.Locale.ROOT, "%.2f", gyroSensY) + "\n"
             + "GyroDeadzone=" + String.format(java.util.Locale.ROOT, "%.4f", gyroDeadzone) + "\n\n"
             + "# Touch ergonomics: default | claw_3f\n"
             + "TouchPreset=" + touchPreset + "\n"
             + "# Always show 4-slot bottom weapon bar in gameplay (0 | 1)\n"
             + "AlwaysShowWeapons=" + (alwaysShowWeapons ? "1" : "0") + "\n"
             + "# Aim button mode: 0 = hold, 1 = toggle (auto-clears on pause/cancel/NAV)\n"
             + "AimToggle=" + (aimToggle ? "1" : "0") + "\n"
             + "# Light touch button haptic feedback: 0.0 | 0.25 | 0.50 | 0.75\n"
             + "TouchHapticStrength=" + String.format(java.util.Locale.ROOT, "%.2f", touchHapticStrength) + "\n"
             + "# Clean empty-space tap (<=200 ms, <=12 dp, not aiming/firing) sends 100 ms X pulse (0 | 1)\n"
             + "TapAnywhereInteract=" + (tapAnywhereInteract ? "1" : "0") + "\n\n"
             + "# Culling tab options (dedicated tab beside Experimental)\n"
             + "CullBindDedup=" + (cullBindDedup ? "1" : "0") + "\n"
             + "CullShadowCap=" + cullShadowCap + "\n"
             + "CullDistantGeo=" + cullDistantGeo + "\n"
             + "CullMinIndices=" + cullMinIndices + "\n"
             + "CullOcclusionMode=" + cullOcclusionMode + "\n";
    }

    boolean save(File file) {
        if (file == null) return false;
        try {
            File parent = file.getParentFile();
            if (parent != null) parent.mkdirs();
            File tmp = new File(file.getPath() + ".tmp");
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(serialize().getBytes(StandardCharsets.UTF_8));
                fos.flush();
            }
            if (!tmp.renameTo(file)) {
                file.delete();
                return tmp.renameTo(file);
            }
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    void writeToIntent(Intent i) {
        i.putExtra("exp_enabled", experimentalEnabled);
        i.putExtra("exp_tu_algo", tuAutotuneAlgo);
        i.putExtra("exp_mesa_cache_mb", mesaShaderCacheMB);
        i.putExtra("exp_chunk_mb", dxvkChunkSizeMB);
        i.putExtra("exp_tso_mode", tsoMode);
        i.putExtra("exp_cpu_gpu_sync", cpuGpuSync);
        i.putExtra("exp_max_latency", maxFrameLatency);
        i.putExtra("touch_cam_mode", cameraMode);
        i.putExtra("touch_explore_sens", exploreSensitivity);
        i.putExtra("touch_aim_sens", aimSensitivity);
        i.putExtra("touch_cam_smooth", cameraSmooth);
        i.putExtra("touch_pitch_scale", cameraPitchScale);
        i.putExtra("touch_deadzone_dp", cameraDeadzoneDp);
        i.putExtra("touch_trackpad_accel", trackpadAccel);
        i.putExtra("gyro_mode", gyroMode);
        i.putExtra("gyro_sens_x", gyroSensX);
        i.putExtra("gyro_sens_y", gyroSensY);
        i.putExtra("gyro_deadzone", gyroDeadzone);
        i.putExtra("touch_preset", touchPreset);
        i.putExtra("touch_always_weapons", alwaysShowWeapons);
        i.putExtra("touch_aim_toggle", aimToggle);
        i.putExtra("touch_haptic", touchHapticStrength);
        i.putExtra("touch_tap_interact", tapAnywhereInteract);
        i.putExtra("cull_bind_dedup", cullBindDedup);
        i.putExtra("cull_shadow_cap", cullShadowCap);
        i.putExtra("cull_distant_geo", cullDistantGeo);
        i.putExtra("cull_min_idx", cullMinIndices);
        i.putExtra("cull_occ_mode", cullOcclusionMode);
    }

    static UserPrefs fromIntent(Intent in, File prefsFile) {
        UserPrefs p = load(prefsFile);
        if (in == null) return p;
        if (in.hasExtra("exp_enabled")) p.experimentalEnabled = in.getBooleanExtra("exp_enabled", p.experimentalEnabled);
        if (in.hasExtra("exp_tu_algo")) p.tuAutotuneAlgo = pick(in.getStringExtra("exp_tu_algo"), TU_ALGO_OPTIONS, p.tuAutotuneAlgo);
        if (in.hasExtra("exp_mesa_cache_mb")) p.mesaShaderCacheMB = pick(in.getStringExtra("exp_mesa_cache_mb"), MESA_CACHE_OPTIONS, p.mesaShaderCacheMB);
        if (in.hasExtra("exp_chunk_mb")) p.dxvkChunkSizeMB = pick(in.getStringExtra("exp_chunk_mb"), CHUNK_OPTIONS, p.dxvkChunkSizeMB);
        if (in.hasExtra("exp_tso_mode")) p.tsoMode = pick(in.getStringExtra("exp_tso_mode"), TSO_OPTIONS, p.tsoMode);
        if (in.hasExtra("exp_cpu_gpu_sync")) p.cpuGpuSync = in.getBooleanExtra("exp_cpu_gpu_sync", p.cpuGpuSync);
        if (in.hasExtra("exp_max_latency")) p.maxFrameLatency = pick(in.getStringExtra("exp_max_latency"), LATENCY_OPTIONS, p.maxFrameLatency);
        if (in.hasExtra("touch_cam_mode")) p.cameraMode = pick(in.getStringExtra("touch_cam_mode"), CAMERA_MODES, p.cameraMode);
        if (in.hasExtra("touch_explore_sens")) p.exploreSensitivity = Math.max(0.25f, Math.min(3.0f, in.getFloatExtra("touch_explore_sens", p.exploreSensitivity)));
        if (in.hasExtra("touch_aim_sens")) p.aimSensitivity = Math.max(0.25f, Math.min(3.0f, in.getFloatExtra("touch_aim_sens", p.aimSensitivity)));
        if (in.hasExtra("touch_cam_smooth")) p.cameraSmooth = Math.max(0.0f, Math.min(1.0f, in.getFloatExtra("touch_cam_smooth", p.cameraSmooth)));
        if (in.hasExtra("touch_pitch_scale")) p.cameraPitchScale = Math.max(0.5f, Math.min(1.0f, in.getFloatExtra("touch_pitch_scale", p.cameraPitchScale)));
        if (in.hasExtra("touch_deadzone_dp")) p.cameraDeadzoneDp = Math.max(0.0f, Math.min(1.5f, in.getFloatExtra("touch_deadzone_dp", p.cameraDeadzoneDp)));
        if (in.hasExtra("touch_trackpad_accel")) p.trackpadAccel = Math.max(0.0f, Math.min(1.5f, in.getFloatExtra("touch_trackpad_accel", p.trackpadAccel)));
        if (in.hasExtra("gyro_mode")) p.gyroMode = pick(in.getStringExtra("gyro_mode"), GYRO_MODES, p.gyroMode);
        if (in.hasExtra("gyro_sens_x")) p.gyroSensX = Math.max(0.25f, Math.min(3.0f, in.getFloatExtra("gyro_sens_x", p.gyroSensX)));
        if (in.hasExtra("gyro_sens_y")) p.gyroSensY = Math.max(0.25f, Math.min(3.0f, in.getFloatExtra("gyro_sens_y", p.gyroSensY)));
        if (in.hasExtra("gyro_deadzone")) p.gyroDeadzone = Math.max(0.0f, Math.min(0.01f, in.getFloatExtra("gyro_deadzone", p.gyroDeadzone)));
        if (in.hasExtra("touch_preset")) p.touchPreset = pick(in.getStringExtra("touch_preset"), TOUCH_PRESETS, p.touchPreset);
        if (in.hasExtra("touch_always_weapons")) p.alwaysShowWeapons = in.getBooleanExtra("touch_always_weapons", p.alwaysShowWeapons);
        if (in.hasExtra("touch_aim_toggle")) p.aimToggle = in.getBooleanExtra("touch_aim_toggle", p.aimToggle);
        if (in.hasExtra("touch_haptic")) p.touchHapticStrength = Math.max(0.0f, Math.min(0.75f, in.getFloatExtra("touch_haptic", p.touchHapticStrength)));
        if (in.hasExtra("touch_tap_interact")) p.tapAnywhereInteract = in.getBooleanExtra("touch_tap_interact", p.tapAnywhereInteract);
        if (in.hasExtra("cull_bind_dedup")) p.cullBindDedup = in.getBooleanExtra("cull_bind_dedup", p.cullBindDedup);
        if (in.hasExtra("cull_shadow_cap")) p.cullShadowCap = pick(in.getStringExtra("cull_shadow_cap"), CULL_SHADOW_OPTIONS, p.cullShadowCap);
        if (in.hasExtra("cull_distant_geo")) p.cullDistantGeo = pick(in.getStringExtra("cull_distant_geo"), CULL_GEO_OPTIONS, p.cullDistantGeo);
        if (in.hasExtra("cull_min_idx")) p.cullMinIndices = pick(in.getStringExtra("cull_min_idx"), CULL_MIN_IDX_OPTIONS, p.cullMinIndices);
        if (in.hasExtra("cull_occ_mode")) p.cullOcclusionMode = pick(in.getStringExtra("cull_occ_mode"), CULL_OCC_OPTIONS, p.cullOcclusionMode);
        return p;
    }

    @Override public String toString() {
        return "UserPrefs{exp=" + experimentalEnabled
                + ", tu=" + tuAutotuneAlgo
                + ", mesaMB=" + mesaShaderCacheMB
                + ", chunk=" + dxvkChunkSizeMB
                + ", tso=" + tsoMode
                + ", sync=" + cpuGpuSync + "/lat=" + maxFrameLatency
                + ", cam=" + cameraMode
                + ", expSens=" + exploreSensitivity
                + ", aimSens=" + aimSensitivity
                + ", smooth=" + cameraSmooth
                + ", pitch=" + cameraPitchScale
                + ", dz=" + cameraDeadzoneDp
                + ", accel=" + trackpadAccel
                + ", gyro=" + gyroMode + "(" + gyroSensX + "/" + gyroSensY + "/" + gyroDeadzone + ")"
                + ", preset=" + touchPreset
                + ", aw=" + alwaysShowWeapons
                + ", aimTgl=" + aimToggle
                + ", hap=" + touchHapticStrength
                + ", tapX=" + tapAnywhereInteract
                + ", cull=" + (cullBindDedup ? 1 : 0) + "/" + cullShadowCap + "/" + cullDistantGeo + "/" + cullMinIndices + "/" + cullOcclusionMode + "}";
    }
}
