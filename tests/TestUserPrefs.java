package com.rottr.android;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.LinkedHashSet;
import java.util.Set;

// Unit tests for trimmed UserPrefs: verifies defaults, graceful ignoring of
// removed legacy keys on load, stripping on save, exact key set
// (7 experimental + 16 control + 5 culling keys), and safe fallback/clamping.
//
// Compile & run with android.jar on the classpath:
//   javac -cp <android.jar> -d /tmp/upt android/app/src/main/java/com/rottr/android/UserPrefs.java tests/TestUserPrefs.java
//   java -cp /tmp/upt:<android.jar> com.rottr.android.TestUserPrefs
public class TestUserPrefs {
    static int fails = 0;

    static void check(boolean cond, String what) {
        if (!cond) {
            System.out.println("FAIL " + what);
            fails++;
        }
    }

    static Set<String> keysOf(String text) {
        Set<String> keys = new LinkedHashSet<>();
        for (String line : text.split("\n")) {
            String t = line.trim();
            if (t.isEmpty() || t.startsWith("#") || t.startsWith(";")) continue;
            int eq = t.indexOf('=');
            if (eq > 0) keys.add(t.substring(0, eq).trim());
        }
        return keys;
    }

    public static void main(String[] args) throws Exception {
        File tmpDir = Files.createTempDirectory("rottr-prefs-test").toFile();
        File f = new File(tmpDir, UserPrefs.FILE_NAME);
        try {
            // 1. Write a legacy preferences.txt containing all 19 removed keys + kept keys + invalid values.
            String legacy = ""
                    + "ExperimentalEnabled=1\n"
                    + "RamProfile=12gb\n"
                    + "MaxDeviceMemoryMB=2351\n"
                    + "MaxSharedMemoryMB=2304\n"
                    + "CompilerThreads=4\n"
                    + "TrackPipelineLifetime=0\n"
                    + "MesaShaderCacheMB=128\n"
                    + "LogRenderTargets=1\n"
                    + "TilerMode=on\n"
                    + "RelaxedGraphicsBarriers=1\n"
                    + "MemoryDefrag=on\n"
                    + "DxvkChunkSizeMB=128\n"
                    + "TuAutotuneAlgo=profiled\n"
                    + "TuDebugGmem=1\n"
                    + "DxvkLogInfo=1\n"
                    + "DxvkGpl=on\n"
                    + "SamplerAnisotropy=16\n"
                    + "SamplerLodBias=-0.5\n"
                    + "CachedDynamicResources=cvi\n"
                    + "AllowTessellation=1\n"
                    + "AllowPureHair=1\n"
                    + "TsoMode=1\n"
                    + "CpuGpuSync=1\n"
                    + "MaxFrameLatency=2\n"
                    + "CameraMode=mouse_trackpad\n"
                    + "ExploreSensitivity=1.50\n"
                    + "AimSensitivity=0.50\n"
                    + "CameraSmooth=0.00\n"
                    + "CameraPitchScale=0.90\n"
                    + "CameraDeadzoneDp=0.25\n"
                    + "TrackpadAccel=0.35\n"
                    + "GyroMode=aim\n"
                    + "GyroSensX=1.25\n"
                    + "GyroSensY=0.75\n"
                    + "GyroDeadzone=0.0010\n"
                    + "TouchPreset=claw_3f\n"
                    + "AlwaysShowWeapons=1\n"
                    + "AimToggle=1\n"
                    + "TouchHapticStrength=0.25\n"
                    + "TapAnywhereInteract=0\n";
            Files.write(f.toPath(), legacy.getBytes(StandardCharsets.UTF_8));

            UserPrefs p = UserPrefs.load(f);
            check(p.experimentalEnabled, "ExperimentalEnabled=1 loaded");
            check("profiled".equals(p.tuAutotuneAlgo), "TuAutotuneAlgo=profiled loaded, got " + p.tuAutotuneAlgo);
            check("2048".equals(p.mesaShaderCacheMB), "legacy MesaShaderCacheMB=128 falls back to 2048, got " + p.mesaShaderCacheMB);
            check("auto".equals(p.dxvkChunkSizeMB), "legacy DxvkChunkSizeMB=128 falls back to auto, got " + p.dxvkChunkSizeMB);
            check("1".equals(p.tsoMode), "TsoMode=1 loaded");
            check(p.cpuGpuSync, "CpuGpuSync=1 loaded");
            check("2".equals(p.maxFrameLatency), "MaxFrameLatency=2 loaded");

            // All 16 control keys preserved cleanly.
            check("mouse_trackpad".equals(p.cameraMode), "CameraMode preserved");
            check(Math.abs(p.exploreSensitivity - 1.50f) < 0.001f, "ExploreSensitivity preserved");
            check(Math.abs(p.aimSensitivity - 0.50f) < 0.001f, "AimSensitivity preserved");
            check(Math.abs(p.cameraSmooth - 0.00f) < 0.001f, "CameraSmooth preserved");
            check(Math.abs(p.cameraPitchScale - 0.90f) < 0.001f, "CameraPitchScale preserved");
            check(Math.abs(p.cameraDeadzoneDp - 0.25f) < 0.001f, "CameraDeadzoneDp preserved");
            check(Math.abs(p.trackpadAccel - 0.35f) < 0.001f, "TrackpadAccel preserved");
            check("aim".equals(p.gyroMode), "GyroMode preserved");
            check(Math.abs(p.gyroSensX - 1.25f) < 0.001f, "GyroSensX preserved");
            check(Math.abs(p.gyroSensY - 0.75f) < 0.001f, "GyroSensY preserved");
            check(Math.abs(p.gyroDeadzone - 0.0010f) < 0.00001f, "GyroDeadzone preserved");
            check("claw_3f".equals(p.touchPreset), "TouchPreset preserved");
            check(p.alwaysShowWeapons, "AlwaysShowWeapons preserved");
            check(p.aimToggle, "AimToggle preserved");
            check(Math.abs(p.touchHapticStrength - 0.25f) < 0.001f, "TouchHapticStrength preserved");
            check(!p.tapAnywhereInteract, "TapAnywhereInteract preserved");

            // 2. Save and verify exact key set (legacy keys stripped).
            p.dxvkChunkSizeMB = "32";
            check(p.save(f), "save() succeeded");
            String saved = new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8);
            Set<String> expected = new LinkedHashSet<>(Arrays.asList(
                    "ExperimentalEnabled", "TuAutotuneAlgo", "MesaShaderCacheMB", "DxvkChunkSizeMB", "TsoMode", "CpuGpuSync", "MaxFrameLatency",
                    "CameraMode", "ExploreSensitivity", "AimSensitivity", "CameraSmooth",
                    "CameraPitchScale", "CameraDeadzoneDp", "TrackpadAccel",
                    "GyroMode", "GyroSensX", "GyroSensY", "GyroDeadzone",
                    "TouchPreset", "AlwaysShowWeapons", "AimToggle",
                    "TouchHapticStrength", "TapAnywhereInteract",
                    "CullBindDedup", "CullShadowCap", "CullDistantGeo", "CullMinIndices", "CullOcclusionMode"
            ));
            Set<String> actual = keysOf(saved);
            check(expected.equals(actual), "saved keys mismatch: actual=" + actual);

            // 3. Reload saved file and check valid chunk size + invalid fallbacks.
            UserPrefs r = UserPrefs.load(f);
            check("32".equals(r.dxvkChunkSizeMB), "DxvkChunkSizeMB=32 round-tripped");
            r.applyKey("TuAutotuneAlgo", "prefer_sysmem");
            check("prefer_sysmem".equals(r.tuAutotuneAlgo), "TuAutotuneAlgo=prefer_sysmem accepted");
            r.applyKey("TuAutotuneAlgo", "bandwidth");
            check("bandwidth".equals(r.tuAutotuneAlgo), "TuAutotuneAlgo=bandwidth accepted");
            r.applyKey("TuAutotuneAlgo", "prefer_gmem");
            check("profiled".equals(r.tuAutotuneAlgo), "removed prefer_gmem falls back to profiled");
            r.applyKey("MesaShaderCacheMB", "1024");
            check("1024".equals(r.mesaShaderCacheMB), "MesaShaderCacheMB=1024 accepted");
            r.applyKey("MesaShaderCacheMB", "2048");
            check("2048".equals(r.mesaShaderCacheMB), "MesaShaderCacheMB=2048 accepted");
            r.applyKey("MesaShaderCacheMB", "4096");
            check("2048".equals(r.mesaShaderCacheMB), "invalid MesaShaderCacheMB=4096 falls back to 2048");
            r.applyKey("DxvkChunkSizeMB", "64");
            check("64".equals(r.dxvkChunkSizeMB), "DxvkChunkSizeMB=64 accepted");
            r.applyKey("TsoMode", "9");
            check("3".equals(r.tsoMode), "invalid TsoMode falls back to 3");
            r.applyKey("MaxFrameLatency", "5");
            check("auto".equals(r.maxFrameLatency), "invalid MaxFrameLatency falls back to auto");

            // 4. Defaults check.
            UserPrefs d = UserPrefs.defaults();
            check(!d.experimentalEnabled, "default ExperimentalEnabled=false");
            check("profiled".equals(d.tuAutotuneAlgo), "default TuAutotuneAlgo=profiled");
            check("2048".equals(d.mesaShaderCacheMB), "default MesaShaderCacheMB=2048");
            check("auto".equals(d.dxvkChunkSizeMB), "default DxvkChunkSizeMB=auto");
            check("3".equals(d.tsoMode), "default TsoMode=3");
            check(!d.cpuGpuSync, "default CpuGpuSync=false");
            check("auto".equals(d.maxFrameLatency), "default MaxFrameLatency=auto");
            check(d.cullBindDedup, "default CullBindDedup=true");
            check("off".equals(d.cullShadowCap), "default CullShadowCap=off");
            check("off".equals(d.cullDistantGeo), "default CullDistantGeo=off");
            check("off".equals(d.cullMinIndices), "default CullMinIndices=off");
            check("off".equals(d.cullOcclusionMode), "default CullOcclusionMode=off");
        } finally {
            f.delete();
            tmpDir.delete();
        }
        if (fails > 0) {
            System.out.println(fails + " FAILURES");
            System.exit(1);
        }
        System.out.println("UserPrefs OK (7 experimental + 16 control + 5 culling keys, 17 legacy keys stripped)");
    }
}
