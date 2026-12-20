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
 * Commit 1 active keys ONLY (no dead/placebo toggles):
 *   ExperimentalEnabled   = 0 | 1                              (default 0)
 *   RamProfile            = auto | 6gb | 8gb | 12gb            (default auto)
 *   MaxDeviceMemoryMB     = auto | 1536 | 1792 | 2048 | 2351   (default auto)
 *   MaxSharedMemoryMB     = auto | 1536 | 2048 | 2304          (default auto)
 *   CompilerThreads       = auto | 2 | 3 | 4                   (default auto)
 *   TrackPipelineLifetime = 0 | 1                              (default 1)
 *   MesaShaderCacheMB     = 128 | 256 | 512                    (default 256)
 *   LogRenderTargets      = 0 | 1                              (default 0; requires W64_LOG=1)
 *   TilerMode             = auto | on | off                    (default auto -> dxvk.tilerMode)
 *   RelaxedGraphicsBarriers = 0 | 1                            (default 0 -> d3d11.relaxedGraphicsBarriers)
 *   MemoryDefrag          = auto | on | off                    (default auto -> dxvk.enableMemoryDefrag)
 *   DxvkChunkSizeMB       = auto | 32 | 64 | 128               (default auto -> HP_DXVK_CHUNK_MB)
 *   TuAutotuneAlgo        = bandwidth | profiled               (default bandwidth -> TU_AUTOTUNE_ALGO)
 *   TuDebugGmem           = 0 | 1                              (default 0 -> TU_DEBUG=gmem, opt-in only)
 *   DxvkLogInfo           = 0 | 1                              (default 0 -> DXVK_LOG_LEVEL=info for GPL check)
 *   DxvkGpl               = auto | on | off                    (default auto -> dxvk.enableGraphicsPipelineLibrary)
 *   SamplerAnisotropy     = auto | 4 | 8 | 16                  (default auto -> d3d11.samplerAnisotropy)
 *   SamplerLodBias        = 0.0 | -0.5 | 0.5 | 1.0             (default 0.0 -> d3d11.samplerLodBias)
 *   CachedDynamicResources = off | c | cv | cvi                (default off -> d3d11.cachedDynamicResources)
 *   AllowTessellation     = 0 | 1                              (default 0 across ALL presets; opt-in test)
 *   AllowPureHair         = 0 | 1                              (default 0 across ALL presets; opt-in test)
 *   TsoMode               = 3 | 2 | 1                          (default 3 safe -> SE64_JIT_TSO; separate -t{n} cache)
 *   CpuGpuSync            = 0 | 1                              (default 0 -> zero-spin sleep, setFrameRate, ADPF)
 *   MaxFrameLatency       = auto | 1 | 2                       (default auto -> dxgi.maxFrameLatency)
 *   CameraMode            = virtual_stick | mouse_trackpad     (default virtual_stick; always active)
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
 * When ExperimentalEnabled=0, native ignores the manual overrides and applies
 * the safe RAM-auto baseline (1536 MB / 32 MB chunks on <=6.5 GiB, 2048 MB / 64 MB chunks on <=9 GiB).
 */
final class UserPrefs {
    static final String FILE_NAME = "preferences.txt";

    static final String[] RAM_PROFILES = {"auto", "6gb", "8gb", "12gb"};
    static final String[] VRAM_OPTIONS = {"auto", "1536", "1792", "2048", "2351"};
    static final String[] SHARED_OPTIONS = {"auto", "1536", "2048", "2304"};
    static final String[] COMPILER_OPTIONS = {"auto", "2", "3", "4"};
    static final int[] MESA_CACHE_OPTIONS = {128, 256, 512};
    static final String[] TRI_OPTIONS = {"auto", "on", "off"};
    static final String[] CHUNK_OPTIONS = {"auto", "32", "64", "128"};
    static final String[] TU_ALGO_OPTIONS = {"bandwidth", "profiled"};
    static final String[] AF_OPTIONS = {"auto", "4", "8", "16"};
    static final String[] LOD_BIAS_OPTIONS = {"0.0", "-0.5", "0.5", "1.0"};
    static final String[] CACHED_DYN_OPTIONS = {"off", "c", "cv", "cvi"};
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

    boolean experimentalEnabled = false;
    String ramProfile = "auto";
    String maxDeviceMemoryMB = "auto";
    String maxSharedMemoryMB = "auto";
    String compilerThreads = "auto";
    boolean trackPipelineLifetime = true;
    int mesaShaderCacheMB = 256;
    boolean logRenderTargets = false;
    String tilerMode = "auto";
    boolean relaxedGraphicsBarriers = false;
    String memoryDefrag = "auto";
    String dxvkChunkSizeMB = "auto";
    String tuAutotuneAlgo = "bandwidth";
    boolean tuDebugGmem = false;
    boolean dxvkLogInfo = false;
    String dxvkGpl = "auto";
    String samplerAnisotropy = "auto";
    String samplerLodBias = "0.0";
    String cachedDynamicResources = "off";
    boolean allowTessellation = false;
    boolean allowPureHair = false;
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

    private static int pickInt(String raw, int[] allowed, int fallback) {
        if (raw == null) return fallback;
        try {
            int n = Integer.parseInt(raw.trim());
            for (int a : allowed) if (a == n) return a;
        } catch (NumberFormatException ignored) { }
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

    static int cycleInt(int cur, int[] opts, int dir) {
        int i = 0;
        for (int k = 0; k < opts.length; k++) if (opts[k] == cur) { i = k; break; }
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
            case "RamProfile":
                ramProfile = pick(value, RAM_PROFILES, "auto");
                break;
            case "MaxDeviceMemoryMB":
                maxDeviceMemoryMB = pick(value, VRAM_OPTIONS, "auto");
                break;
            case "MaxSharedMemoryMB":
                maxSharedMemoryMB = pick(value, SHARED_OPTIONS, "auto");
                break;
            case "CompilerThreads":
                compilerThreads = pick(value, COMPILER_OPTIONS, "auto");
                break;
            case "TrackPipelineLifetime":
                trackPipelineLifetime = parseBool(value, true);
                break;
            case "MesaShaderCacheMB":
                mesaShaderCacheMB = pickInt(value, MESA_CACHE_OPTIONS, 256);
                break;
            case "LogRenderTargets":
                logRenderTargets = parseBool(value, false);
                break;
            case "TilerMode":
                tilerMode = pick(value, TRI_OPTIONS, "auto");
                break;
            case "RelaxedGraphicsBarriers":
                relaxedGraphicsBarriers = parseBool(value, false);
                break;
            case "MemoryDefrag":
                memoryDefrag = pick(value, TRI_OPTIONS, "auto");
                break;
            case "DxvkChunkSizeMB":
                dxvkChunkSizeMB = pick(value, CHUNK_OPTIONS, "auto");
                break;
            case "TuAutotuneAlgo":
                tuAutotuneAlgo = pick(value, TU_ALGO_OPTIONS, "bandwidth");
                break;
            case "TuDebugGmem":
                tuDebugGmem = parseBool(value, false);
                break;
            case "DxvkLogInfo":
                dxvkLogInfo = parseBool(value, false);
                break;
            case "DxvkGpl":
                dxvkGpl = pick(value, TRI_OPTIONS, "auto");
                break;
            case "SamplerAnisotropy":
                samplerAnisotropy = pick(value, AF_OPTIONS, "auto");
                break;
            case "SamplerLodBias":
                samplerLodBias = pick(value, LOD_BIAS_OPTIONS, "0.0");
                break;
            case "CachedDynamicResources":
                cachedDynamicResources = pick(value, CACHED_DYN_OPTIONS, "off");
                break;
            case "AllowTessellation":
                allowTessellation = parseBool(value, false);
                break;
            case "AllowPureHair":
                allowPureHair = parseBool(value, false);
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
            default:
                break;
        }
    }

    String serialize() {
        return "# ROTTR Android Phase 1 experimental preferences (editable via file manager or ADB).\n"
             + "# Changes are read automatically when the launcher resumes.\n"
             + "# When ExperimentalEnabled=0, safe RAM-auto defaults are used.\n\n"
             + "# Master switch: 0 = safe RAM-auto baseline, 1 = apply overrides below\n"
             + "ExperimentalEnabled=" + (experimentalEnabled ? "1" : "0") + "\n\n"
             + "# RAM tier: auto | 6gb | 8gb | 12gb\n"
             + "RamProfile=" + ramProfile + "\n\n"
             + "# Reported DXGI VRAM cap (MB): auto | 1536 | 1792 | 2048 | 2351\n"
             + "# (auto: 1536 on <=6.5 GiB, 2048 on <=9 GiB)\n"
             + "MaxDeviceMemoryMB=" + maxDeviceMemoryMB + "\n\n"
             + "# Reported DXGI shared memory cap (MB): auto | 1536 | 2048 | 2304\n"
             + "# (auto: matches MaxDeviceMemoryMB)\n"
             + "MaxSharedMemoryMB=" + maxSharedMemoryMB + "\n\n"
             + "# DXVK shader compiler threads: auto | 2 | 3 | 4\n"
             + "# (auto: 2 on 6gb, 3 on 8gb)\n"
             + "CompilerThreads=" + compilerThreads + "\n\n"
             + "# Reclaim unused pipeline memory (0/1; default 1 on <=9 GiB)\n"
             + "TrackPipelineLifetime=" + (trackPipelineLifetime ? "1" : "0") + "\n\n"
             + "# Mesa/Turnip shader cache limit (MB): 128 | 256 | 512\n"
             + "MesaShaderCacheMB=" + mesaShaderCacheMB + "\n\n"
             + "# Log unique FP16/FP32 render targets at CreateTexture2D (requires W64_LOG=1)\n"
             + "LogRenderTargets=" + (logRenderTargets ? "1" : "0") + "\n\n"
             + "# DXVK 3.2.1 tiler flush heuristics: auto | on | off\n"
             + "TilerMode=" + tilerMode + "\n\n"
             + "# Relaxed graphics barriers (opt-in visual test): 0 | 1\n"
             + "RelaxedGraphicsBarriers=" + (relaxedGraphicsBarriers ? "1" : "0") + "\n\n"
             + "# DXVK memory defragmentation: auto | on | off\n"
             + "MemoryDefrag=" + memoryDefrag + "\n\n"
             + "# DXVK max memory chunk size (MB): auto | 32 | 64 | 128 (auto: 32 on 6gb, 64 on 8gb)\n"
             + "DxvkChunkSizeMB=" + dxvkChunkSizeMB + "\n\n"
             + "# Turnip GMEM autotuner algorithm: bandwidth | profiled (never sysmem)\n"
             + "TuAutotuneAlgo=" + tuAutotuneAlgo + "\n"
             + "# Turnip TU_DEBUG=gmem (opt-in A/B test only; default 0)\n"
             + "TuDebugGmem=" + (tuDebugGmem ? "1" : "0") + "\n"
             + "# Force DXVK_LOG_LEVEL=info to verify VK_EXT_graphics_pipeline_library on Turnip (0 | 1)\n"
             + "DxvkLogInfo=" + (dxvkLogInfo ? "1" : "0") + "\n"
             + "# DXVK Graphics Pipeline Library: auto | on | off\n"
             + "DxvkGpl=" + dxvkGpl + "\n"
             + "# Global anisotropic filtering cap: auto | 4 | 8 | 16\n"
             + "SamplerAnisotropy=" + samplerAnisotropy + "\n"
             + "# Global mip LOD bias: 0.0 | -0.5 | 0.5 | 1.0\n"
             + "SamplerLodBias=" + samplerLodBias + "\n"
             + "# Dynamic buffer caching (opt-in A/B test): off | c | cv | cvi\n"
             + "CachedDynamicResources=" + cachedDynamicResources + "\n"
             + "# Opt-in Adreno direct-mode overrides (default 0 across ALL presets)\n"
             + "AllowTessellation=" + (allowTessellation ? "1" : "0") + "\n"
             + "AllowPureHair=" + (allowPureHair ? "1" : "0") + "\n"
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
             + "TapAnywhereInteract=" + (tapAnywhereInteract ? "1" : "0") + "\n";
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
        i.putExtra("exp_ram_profile", ramProfile);
        i.putExtra("exp_max_vram_mb", maxDeviceMemoryMB);
        i.putExtra("exp_max_shared_mb", maxSharedMemoryMB);
        i.putExtra("exp_compiler_threads", compilerThreads);
        i.putExtra("exp_track_pipe_life", trackPipelineLifetime);
        i.putExtra("exp_mesa_cache_mb", mesaShaderCacheMB);
        i.putExtra("exp_log_rt", logRenderTargets);
        i.putExtra("exp_tiler_mode", tilerMode);
        i.putExtra("exp_relaxed_barriers", relaxedGraphicsBarriers);
        i.putExtra("exp_mem_defrag", memoryDefrag);
        i.putExtra("exp_chunk_mb", dxvkChunkSizeMB);
        i.putExtra("exp_tu_algo", tuAutotuneAlgo);
        i.putExtra("exp_tu_gmem", tuDebugGmem);
        i.putExtra("exp_dxvk_log_info", dxvkLogInfo);
        i.putExtra("exp_dxvk_gpl", dxvkGpl);
        i.putExtra("exp_sampler_af", samplerAnisotropy);
        i.putExtra("exp_sampler_lod", samplerLodBias);
        i.putExtra("exp_cached_dyn", cachedDynamicResources);
        i.putExtra("exp_allow_tess", allowTessellation);
        i.putExtra("exp_allow_hair", allowPureHair);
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
    }

    static UserPrefs fromIntent(Intent in, File prefsFile) {
        UserPrefs p = load(prefsFile);
        if (in == null) return p;
        if (in.hasExtra("exp_enabled")) p.experimentalEnabled = in.getBooleanExtra("exp_enabled", p.experimentalEnabled);
        if (in.hasExtra("exp_ram_profile")) p.ramProfile = pick(in.getStringExtra("exp_ram_profile"), RAM_PROFILES, p.ramProfile);
        if (in.hasExtra("exp_max_vram_mb")) p.maxDeviceMemoryMB = pick(in.getStringExtra("exp_max_vram_mb"), VRAM_OPTIONS, p.maxDeviceMemoryMB);
        if (in.hasExtra("exp_max_shared_mb")) p.maxSharedMemoryMB = pick(in.getStringExtra("exp_max_shared_mb"), SHARED_OPTIONS, p.maxSharedMemoryMB);
        if (in.hasExtra("exp_compiler_threads")) p.compilerThreads = pick(in.getStringExtra("exp_compiler_threads"), COMPILER_OPTIONS, p.compilerThreads);
        if (in.hasExtra("exp_track_pipe_life")) p.trackPipelineLifetime = in.getBooleanExtra("exp_track_pipe_life", p.trackPipelineLifetime);
        if (in.hasExtra("exp_mesa_cache_mb")) p.mesaShaderCacheMB = pickInt(String.valueOf(in.getIntExtra("exp_mesa_cache_mb", p.mesaShaderCacheMB)), MESA_CACHE_OPTIONS, p.mesaShaderCacheMB);
        if (in.hasExtra("exp_log_rt")) p.logRenderTargets = in.getBooleanExtra("exp_log_rt", p.logRenderTargets);
        if (in.hasExtra("exp_tiler_mode")) p.tilerMode = pick(in.getStringExtra("exp_tiler_mode"), TRI_OPTIONS, p.tilerMode);
        if (in.hasExtra("exp_relaxed_barriers")) p.relaxedGraphicsBarriers = in.getBooleanExtra("exp_relaxed_barriers", p.relaxedGraphicsBarriers);
        if (in.hasExtra("exp_mem_defrag")) p.memoryDefrag = pick(in.getStringExtra("exp_mem_defrag"), TRI_OPTIONS, p.memoryDefrag);
        if (in.hasExtra("exp_chunk_mb")) p.dxvkChunkSizeMB = pick(in.getStringExtra("exp_chunk_mb"), CHUNK_OPTIONS, p.dxvkChunkSizeMB);
        if (in.hasExtra("exp_tu_algo")) p.tuAutotuneAlgo = pick(in.getStringExtra("exp_tu_algo"), TU_ALGO_OPTIONS, p.tuAutotuneAlgo);
        if (in.hasExtra("exp_tu_gmem")) p.tuDebugGmem = in.getBooleanExtra("exp_tu_gmem", p.tuDebugGmem);
        if (in.hasExtra("exp_dxvk_log_info")) p.dxvkLogInfo = in.getBooleanExtra("exp_dxvk_log_info", p.dxvkLogInfo);
        if (in.hasExtra("exp_dxvk_gpl")) p.dxvkGpl = pick(in.getStringExtra("exp_dxvk_gpl"), TRI_OPTIONS, p.dxvkGpl);
        if (in.hasExtra("exp_sampler_af")) p.samplerAnisotropy = pick(in.getStringExtra("exp_sampler_af"), AF_OPTIONS, p.samplerAnisotropy);
        if (in.hasExtra("exp_sampler_lod")) p.samplerLodBias = pick(in.getStringExtra("exp_sampler_lod"), LOD_BIAS_OPTIONS, p.samplerLodBias);
        if (in.hasExtra("exp_cached_dyn")) p.cachedDynamicResources = pick(in.getStringExtra("exp_cached_dyn"), CACHED_DYN_OPTIONS, p.cachedDynamicResources);
        if (in.hasExtra("exp_allow_tess")) p.allowTessellation = in.getBooleanExtra("exp_allow_tess", p.allowTessellation);
        if (in.hasExtra("exp_allow_hair")) p.allowPureHair = in.getBooleanExtra("exp_allow_hair", p.allowPureHair);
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
        return p;
    }

    @Override public String toString() {
        return "UserPrefs{exp=" + experimentalEnabled
                + ", ram=" + ramProfile
                + ", vram=" + maxDeviceMemoryMB
                + ", shared=" + maxSharedMemoryMB
                + ", ct=" + compilerThreads
                + ", tpl=" + trackPipelineLifetime
                + ", mesa=" + mesaShaderCacheMB
                + ", logRt=" + logRenderTargets
                + ", tiler=" + tilerMode
                + ", relaxed=" + relaxedGraphicsBarriers
                + ", defrag=" + memoryDefrag
                + ", chunk=" + dxvkChunkSizeMB
                + ", tu=" + tuAutotuneAlgo + "/gmem=" + tuDebugGmem
                + ", gpl=" + dxvkGpl + "/info=" + dxvkLogInfo
                + ", af=" + samplerAnisotropy + "/lod=" + samplerLodBias
                + ", cdyn=" + cachedDynamicResources
                + ", tess=" + allowTessellation + "/hair=" + allowPureHair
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
                + ", tapX=" + tapAnywhereInteract + "}";
    }
}
