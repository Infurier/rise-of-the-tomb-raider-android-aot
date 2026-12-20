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
 *
 * When ExperimentalEnabled=0, native ignores the manual overrides and applies
 * the safe RAM-auto baseline (1536 MB on <=6.5 GiB, 2048 MB on <=9 GiB).
 */
final class UserPrefs {
    static final String FILE_NAME = "preferences.txt";

    static final String[] RAM_PROFILES = {"auto", "6gb", "8gb", "12gb"};
    static final String[] VRAM_OPTIONS = {"auto", "1536", "1792", "2048", "2351"};
    static final String[] SHARED_OPTIONS = {"auto", "1536", "2048", "2304"};
    static final String[] COMPILER_OPTIONS = {"auto", "2", "3", "4"};
    static final int[] MESA_CACHE_OPTIONS = {128, 256, 512};

    boolean experimentalEnabled = false;
    String ramProfile = "auto";
    String maxDeviceMemoryMB = "auto";
    String maxSharedMemoryMB = "auto";
    String compilerThreads = "auto";
    boolean trackPipelineLifetime = true;
    int mesaShaderCacheMB = 256;
    boolean logRenderTargets = false;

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
             + "LogRenderTargets=" + (logRenderTargets ? "1" : "0") + "\n";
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
                + ", logRt=" + logRenderTargets + "}";
    }
}
