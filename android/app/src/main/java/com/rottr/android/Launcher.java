package com.rottr.android;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.hardware.input.InputManager;
import android.view.Gravity;
import android.view.InputDevice;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Start screen for Rise of the Tomb Raider Android: locates or imports PC game data
 * (including removable SD cards via getExternalFilesDirs), manages Vulkan drivers
 * (Auto / Bundled Turnip / System / Custom .zip/.so), saves, presets, and launches the game.
 */
public class Launcher extends Activity {
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, EXPORT_LOG = 4;
    static final String PREFS = "rottrrecomp";
    static final String PREF_RES = "res_mode";     // 540 | 720 | 900 | native
    static final String PREF_PRESET = "gfx_preset"; // low | balanced | high
    static final String PREF_FPS = "fps_cap";      // 30 | 60
    static final String PREF_TOUCH = "touch_mode"; // auto | on | off
    static final String PREF_HUD = "hud_on";       // boolean, default on
    static final String PREF_PERF = "perf_tweaks"; // legacy master switch: default for the 5 split switches below
    static final String PREF_PERF_ASYNC = "perf_async";       // DXVK async pipeline compile
    static final String PREF_PERF_AFFINITY = "perf_affinity"; // pin game threads to big cores
    static final String PREF_PERF_LATENCY = "perf_latency";   // dxgi.maxFrameLatency=1 at 30 FPS
    static final String PREF_PERF_CACHE = "perf_cache";       // DXVK state + pipeline + Mesa shader cache
    static final String PREF_PERF_LIGHT = "perf_light";       // lighter Balanced profile (tex/shadow/AO/FSR)

    /** Split perf switch value; unset switches inherit the old master toggle (default on). */
    static boolean perfPref(SharedPreferences p, String key) {
        return p.getBoolean(key, p.getBoolean(PREF_PERF, true));
    }
    static final String PREF_PAD_POPUP = "pad_popup"; // gamepad connected popup, default on
    /* Graphics compression switches: each forces one real game registry value
     * (HKCU\Software\Crystal Dynamics\Rise of the Tomb Raider\Graphics) at launch.
     * Default on (less GPU work/heat); turn off singly to restore the normal value. */
    static final String PREF_GFX_SCALE = "gfx_scale";         // int 100 | 75 | 50 (ResolutionModifier)
    static final String PREF_GFX_TEX_LOW = "gfx_tex_low";     // TextureQuality Low
    static final String PREF_GFX_SHADOW_LOW = "gfx_shadow_low"; // ShadowQuality Low
    static final String PREF_GFX_CONTACT_OFF = "gfx_contact_off"; // ScreenSpaceContactShadows off
    static final String PREF_GFX_AO_OFF = "gfx_ao_off";       // AmbientOcclusionQuality off
    static final String PREF_GFX_AA_SMAA = "gfx_aa_smaa";     // AA SMAA (no MSAA/TAA cost)
    static final String PREF_GFX_ANISO_TRI = "gfx_aniso_tri"; // TextureFiltering trilinear
    static final String PREF_GFX_CAS = "gfx_cas";             // FidelityFX CAS sharpening
    static final String PREF_GFX_VOL_OFF = "gfx_vol_off";     // VolumetricLighting off
    static final String PREF_GFX_TESS_OFF = "gfx_tess_off";   // Tessellation off
    static final String PREF_GFX_SSR_OFF = "gfx_ssr_off";     // ScreenSpaceReflections off
    static final String PREF_GFX_LOD_LOW = "gfx_lod_low";     // LevelOfDetail Low
    static final String PREF_ZEROFG = "zerofg";               // int 0=off | 2 | 3 | 4 (ZeroFG frame generation)
    static boolean gfxPref(SharedPreferences p, String key) { return p.getBoolean(key, true); }

    private TextView status, helpView, readyPill, locationView, topInfoChip, batteryChip;
    private LinearLayout contentPanel;
    private LinearLayout progressPanel;
    private Button[] catBtns;
    private View[] catPages;
    private int selectedCat = 0;
    private ProgressBar bar;
    private Button play, importBtn, packBtn, cancelBtn;
    private Button continueBtn, loadBtn;
    private LinearLayout loadPage;
    // remake-menu-v1: this screen is both the Android launcher and main menu.
    private Button presetBtn, resBtn, fpsBtn, hudBtn, touchBtn, drvBtn, importDrvBtn, removeDrvBtn, clearJitBtn, copyLogBtn, exportLogBtn;
    private Button perfAsyncBtn, perfAffinityBtn, perfLatencyBtn, perfCacheBtn, perfLightBtn;
    private Button gfxScaleBtn, gfxTexBtn, gfxShadowBtn, gfxContactBtn, gfxAoBtn, gfxAaBtn,
            gfxAnisoBtn, gfxCasBtn, gfxVolBtn, gfxTessBtn, gfxSsrBtn, gfxLodBtn, zeroFgBtn;
    private Button gamepadBtn, padCustomizeBtn, padPopupBtn, resetPadBtn;
    private InputManager inputManager;
    private final InputManager.InputDeviceListener gamepadListener = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int deviceId) { updateGamepadButton(); }
        @Override public void onInputDeviceRemoved(int deviceId) { updateGamepadButton(); }
        @Override public void onInputDeviceChanged(int deviceId) { updateGamepadButton(); }
    };
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** All mounted app-specific game directories (internal + removable SD cards). */
    static List<File> allImportDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null) {
            for (File f : ext) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(new File(f, "game"));
                }
            }
        }
        if (out.isEmpty()) {
            File def = a.getExternalFilesDir(null);
            if (def != null) out.add(new File(def, "game"));
        }
        return out;
    }

    /** All mounted OBB directories (internal + removable SD cards). */
    static List<File> allObbDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] obbs = a.getObbDirs();
        if (obbs != null) {
            for (File f : obbs) {
                if (f != null && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(f))) {
                    out.add(f);
                }
            }
        }
        return out;
    }

    /** Preferred import destination: mounted volume with the most free space (prefers SD card for 23.5 GB PAK). */
    static File bestImportDir(Activity a) {
        List<File> dirs = allImportDirs(a);
        File best = dirs.get(0);
        long bestFree = GameImporter.freeBytes(best);
        for (int i = 1; i < dirs.size(); i++) {
            File cand = dirs.get(i);
            long free = GameImporter.freeBytes(cand);
            if (free > bestFree) { best = cand; bestFree = free; }
        }
        return best;
    }

    static boolean isSdCard(Activity a, File dir) {
        File[] ext = a.getExternalFilesDirs(null);
        if (ext != null && ext.length > 1) {
            String p = dir.getAbsolutePath();
            for (int i = 1; i < ext.length; i++) {
                if (ext[i] != null && p.startsWith(ext[i].getAbsolutePath())) return true;
            }
        }
        return false;
    }

    /** Locates installed game data across internal storage, removable SD card, and OBB dirs. */
    static File gameDir(Activity a) {
        for (File d : allImportDirs(a)) {
            if (GameImporter.installed(d)) return d;
        }
        for (File o : allObbDirs(a)) {
            if (GameImporter.installed(o)) return o;
        }
        return bestImportDir(a);
    }

    /** Accessible save directory in Android/media/<pkg>/saves with .nomedia (falls back to userDir/steam_saves). */
    @SuppressWarnings("deprecation")
    static File saveDir(Activity a) {
        File[] media = a.getExternalMediaDirs();
        if (media != null && media.length > 0 && media[0] != null
                && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(media[0]))) {
            File s = new File(media[0], "saves");
            s.mkdirs();
            try { new File(media[0], ".nomedia").createNewFile(); } catch (Exception ignored) { }
            return s;
        }
        File fallback = new File(userDir(a), "steam_saves");
        fallback.mkdirs();
        return fallback;
    }

    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(Activity a) { return new File(userDir(a), "jit_cache"); }

    private int dp(int v) { return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()); }

    private static long dirSize(File f) {
        if (f == null || !f.exists()) return 0L;
        if (f.isFile()) return f.length();
        File[] list = f.listFiles();
        if (list == null) return 0L;
        long s = 0L;
        for (File c : list) s += dirSize(c);
        return s;
    }

    private static void deleteRecursive(File f) {
        if (f == null || !f.exists()) return;
        File[] list = f.listFiles();
        if (list != null) for (File c : list) deleteRecursive(c);
        f.delete();
    }

    private String driverLabel(SharedPreferences p) {
        String mode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        if ("turnip".equals(mode)) return getString(R.string.drv_turnip);
        if ("system".equals(mode)) return getString(R.string.drv_system);
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) return getString(R.string.drv_custom, cd.name);
        return getString(R.string.drv_auto);
    }

    private boolean isLowRamDevice() {
        android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        if (am == null) return false;
        android.app.ActivityManager.MemoryInfo mi = new android.app.ActivityManager.MemoryInfo();
        am.getMemoryInfo(mi);
        return mi.totalMem > 0L && mi.totalMem <= (9L << 30);
    }

    private String defaultPreset() { return "balanced"; }
    private int defaultFps() { return 30; } // stable pacing default: GPU-bound, 60 fluctuates + heats
    private String defaultRes() {
        if (!isLowRamDevice()) return "540";
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int maxDim = Math.max(dm.widthPixels, dm.heightPixels);
        if (maxDim >= 2400) return "1080";
        if (maxDim >= 1600) return "900";
        return "720";
    }

    /** One on/off switch per perf feature, so heat/stutter can be A/B tested singly. */
    private Button perfSwitchButton(String prefKey) {
        return featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(prefKey, !perfPref(p, prefKey)).apply();
            updateSettingButtons();
        });
    }

    /** One on/off switch per graphics-compression feature. */
    private Button gfxSwitchButton(String prefKey) {
        return featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(prefKey, !gfxPref(p, prefKey)).apply();
            updateSettingButtons();
        });
    }

    private void updateSettingButtons() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);

        String preset = p.getString(PREF_PRESET, defaultPreset());
        int pStr = R.string.preset_low;
        if ("balanced".equals(preset)) pStr = R.string.preset_balanced;
        else if ("high".equals(preset)) pStr = R.string.preset_high;
        presetBtn.setText(getString(R.string.setting_preset, getString(pStr)));

        String res = p.getString(PREF_RES, defaultRes());
        int resStr = R.string.res_720p;
        if ("540".equals(res)) resStr = R.string.res_540p;
        else if ("900".equals(res)) resStr = R.string.res_900p;
        else if ("1080".equals(res)) resStr = R.string.res_1080p;
        else if ("native".equals(res)) resStr = R.string.res_native;
        resBtn.setText(getString(R.string.setting_res, getString(resStr)));

        int fps = p.getInt(PREF_FPS, defaultFps());
        fpsBtn.setText(getString(R.string.setting_fps, getString(fps == 30 ? R.string.fps_30 : R.string.fps_60)));
        if (perfAsyncBtn != null) perfAsyncBtn.setText(getString(R.string.setting_perf_async,
                getString(perfPref(p, PREF_PERF_ASYNC) ? R.string.hud_on : R.string.hud_off)));
        if (perfAffinityBtn != null) perfAffinityBtn.setText(getString(R.string.setting_perf_affinity,
                getString(perfPref(p, PREF_PERF_AFFINITY) ? R.string.hud_on : R.string.hud_off)));
        if (perfLatencyBtn != null) perfLatencyBtn.setText(getString(R.string.setting_perf_latency,
                getString(perfPref(p, PREF_PERF_LATENCY) ? R.string.hud_on : R.string.hud_off)));
        if (perfCacheBtn != null) perfCacheBtn.setText(getString(R.string.setting_perf_cache,
                getString(perfPref(p, PREF_PERF_CACHE) ? R.string.hud_on : R.string.hud_off)));
        if (perfLightBtn != null) perfLightBtn.setText(getString(R.string.setting_perf_light,
                getString(perfPref(p, PREF_PERF_LIGHT) ? R.string.hud_on : R.string.hud_off)));

        if (gfxScaleBtn != null) gfxScaleBtn.setText(getString(R.string.setting_gfx_scale,
                p.getInt(PREF_GFX_SCALE, 100)));
        if (zeroFgBtn != null) {
            int z = p.getInt(PREF_ZEROFG, 0);
            zeroFgBtn.setText(getString(R.string.setting_zerofg,
                    z == 0 ? getString(R.string.hud_off) : "x" + z));
        }
        if (gfxTexBtn != null) gfxTexBtn.setText(getString(R.string.setting_gfx_tex,
                getString(gfxPref(p, PREF_GFX_TEX_LOW) ? R.string.hud_on : R.string.hud_off)));
        if (gfxShadowBtn != null) gfxShadowBtn.setText(getString(R.string.setting_gfx_shadow,
                getString(gfxPref(p, PREF_GFX_SHADOW_LOW) ? R.string.hud_on : R.string.hud_off)));
        if (gfxContactBtn != null) gfxContactBtn.setText(getString(R.string.setting_gfx_contact,
                getString(gfxPref(p, PREF_GFX_CONTACT_OFF) ? R.string.hud_on : R.string.hud_off)));
        if (gfxAoBtn != null) gfxAoBtn.setText(getString(R.string.setting_gfx_ao,
                getString(gfxPref(p, PREF_GFX_AO_OFF) ? R.string.hud_on : R.string.hud_off)));
        if (gfxAaBtn != null) gfxAaBtn.setText(getString(R.string.setting_gfx_aa,
                getString(gfxPref(p, PREF_GFX_AA_SMAA) ? R.string.hud_on : R.string.hud_off)));
        if (gfxAnisoBtn != null) gfxAnisoBtn.setText(getString(R.string.setting_gfx_aniso,
                getString(gfxPref(p, PREF_GFX_ANISO_TRI) ? R.string.hud_on : R.string.hud_off)));
        if (gfxCasBtn != null) gfxCasBtn.setText(getString(R.string.setting_gfx_cas,
                getString(gfxPref(p, PREF_GFX_CAS) ? R.string.hud_on : R.string.hud_off)));
        if (gfxVolBtn != null) gfxVolBtn.setText(getString(R.string.setting_gfx_vol,
                getString(gfxPref(p, PREF_GFX_VOL_OFF) ? R.string.hud_on : R.string.hud_off)));
        if (gfxTessBtn != null) gfxTessBtn.setText(getString(R.string.setting_gfx_tess,
                getString(gfxPref(p, PREF_GFX_TESS_OFF) ? R.string.hud_on : R.string.hud_off)));
        if (gfxSsrBtn != null) gfxSsrBtn.setText(getString(R.string.setting_gfx_ssr,
                getString(gfxPref(p, PREF_GFX_SSR_OFF) ? R.string.hud_on : R.string.hud_off)));
        if (gfxLodBtn != null) gfxLodBtn.setText(getString(R.string.setting_gfx_lod,
                getString(gfxPref(p, PREF_GFX_LOD_LOW) ? R.string.hud_on : R.string.hud_off)));

        if (hudBtn != null) hudBtn.setText(getString(R.string.setting_hud,
                getString(p.getBoolean(PREF_HUD, true) ? R.string.hud_on : R.string.hud_off)));

        String touch = p.getString(PREF_TOUCH, "auto");
        int tStr = R.string.touch_auto;
        if ("on".equals(touch)) tStr = R.string.touch_on;
        else if ("off".equals(touch)) tStr = R.string.touch_off;
        touchBtn.setText(getString(R.string.setting_touch, getString(tStr)));

        if (padPopupBtn != null) padPopupBtn.setText(getString(R.string.setting_pad_popup,
                getString(p.getBoolean(PREF_PAD_POPUP, true) ? R.string.hud_on : R.string.hud_off)));
        updateGamepadButton();
        updateTopChips();

        drvBtn.setText(getString(R.string.setting_driver, driverLabel(p)));
        VulkanDriverManager.CustomDriver selCustom = VulkanDriverManager.findSelected(this, p);
        removeDrvBtn.setVisibility(selCustom != null ? View.VISIBLE : View.GONE);
    }

    /** Gamepad management status: connected hardware pad name(s), live-updated. */
    private void updateGamepadButton() {
        if (gamepadBtn == null) return;
        List<InputDevice> pads = PadView.realGamepads();
        if (pads.isEmpty()) {
            gamepadBtn.setText(getString(R.string.setting_gamepad, getString(R.string.gamepad_none)));
        } else {
            String name = PadView.gamepadName(pads.get(0));
            if (name == null) name = getString(R.string.gamepad_generic);
            if (pads.size() > 1) name = getString(R.string.gamepad_plus_more, name, pads.size() - 1);
            gamepadBtn.setText(getString(R.string.setting_gamepad, name));
        }
    }

    private void cycleDriver() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        List<String> modes = new ArrayList<>();
        modes.add("auto");
        modes.add("turnip");
        modes.add("system");
        for (VulkanDriverManager.CustomDriver d : VulkanDriverManager.list(this)) {
            modes.add("custom:" + d.id);
        }
        String cur = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        int idx = modes.indexOf(cur);
        String next = modes.get((idx + 1) % modes.size());
        p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, next).apply();
        updateSettingButtons();
    }

    private void updateJitCacheButton() {
        if (clearJitBtn == null) return;
        File u = userDir(this);
        long bytes = dirSize(jitCacheDir(this))
                + dirSize(new File(u, "dxvk_cache"))
                + dirSize(new File(u, "mesa_cache"))
                + dirSize(new File(getCacheDir(), "mesa_cache"))
                + dirSize(new File(u, "app_process64.dxvk-cache"))
                + dirSize(new File(u, "vk_pipeline.cache"));
        String sz = bytes <= 0L
                ? getString(R.string.status_jit_cache_empty)
                : String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
        clearJitBtn.setText(getString(R.string.btn_clear_jit_cache, sz));
        clearJitBtn.setEnabled(bytes > 0L);
    }

    private String readSmallFile(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream fis = new FileInputStream(f)) {
            byte[] b = new byte[(int) Math.min(f.length(), 4096)];
            int n = fis.read(b);
            return n > 0 ? new String(b, 0, n, StandardCharsets.UTF_8).trim() : "";
        } catch (Exception e) {
            return "";
        }
    }

    private void appendDiagnosticHeader(StringBuilder sb) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        sb.append("=== Rise of the Tomb Raider Android Diagnostic Header ===\n");
        boolean hasAot = RottrActivity.hasBundledAot(this);
        sb.append("App: v").append(BuildConfig.VERSION_NAME)
          .append(" (code ").append(BuildConfig.VERSION_CODE)
          .append(hasAot ? ", ARM64 AOT-only rottrjit-v5" : (BuildConfig.LAZY_JIT ? ", AOT-only rottrjit-v5" : ", AOT")).append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT);
        if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL != null && !Build.SOC_MODEL.isEmpty()) {
            sb.append(" / SoC ").append(Build.SOC_MODEL);
        }
        sb.append(")\n");
        sb.append("Launcher Settings: res=").append(p.getString(PREF_RES, defaultRes()))
          .append(" preset=").append(p.getString(PREF_PRESET, defaultPreset()))
          .append(" fps=").append(p.getInt(PREF_FPS, defaultFps()))
          .append(" driver=").append(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"))
          .append(" touch=").append(p.getString(PREF_TOUCH, "auto"))
          .append(" pad_popup=").append(p.getBoolean(PREF_PAD_POPUP, true))
          .append(" zerofg=").append(p.getInt(PREF_ZEROFG, 0)).append('\n');
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            sb.append("Custom Vulkan Driver: ").append(cd.name).append(" (").append(cd.dirPath).append('/').append(cd.libName).append(")\n");
        }
        String lastDiag = readSmallFile(new File(userDir(this), "last_diag.txt"));
        if (!lastDiag.isEmpty()) {
            sb.append(lastDiag).append('\n');
        } else {
            String gpuModel = readSmallFile(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
            if (!gpuModel.isEmpty()) sb.append("GPU: ").append(gpuModel).append('\n');
        }
        sb.append("Menu: remake-menu-v1\n");
        sb.append("GameDir: ").append(gameDir(this).getAbsolutePath()).append('\n');
        sb.append("=================================================\n");
    }

    private void appendTailFiltered(StringBuilder sb, File f, long maxBytes, String tag) {
        if (!f.isFile()) { sb.append("(not present)\n"); return; }
        long len = f.length();
        if (len <= 0L) { sb.append("(empty)\n"); return; }
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            int cap = (int) Math.min(len, maxBytes);
            if (len > cap) {
                raf.seek(len - cap);
                sb.append("[").append(tag).append("] truncated first ").append((len - cap) / 1024L).append(" KB of ").append(f.getName()).append('\n');
            }
            byte[] buf = new byte[cap];
            raf.readFully(buf);
            String text = new String(buf, StandardCharsets.UTF_8);
            String[] lines = text.split("\n");
            int start = len > cap && lines.length > 1 ? 1 : 0;
            int suppressed = 0;
            for (int i = start; i < lines.length; i++) {
                String line = lines[i];
                /* Collapse repetitive teardown/DXGI query spam so real errors stay visible */
                if (line.contains("Unknown interface query") || line.contains("DeleteCriticalSection")
                        || line.contains("VirtualFree") || line.startsWith("warn:  hp: fence sync")) {
                    suppressed++;
                    continue;
                }
                sb.append(line).append('\n');
            }
            if (suppressed > 0) sb.append("[").append(tag).append("] filtered ").append(suppressed).append(" noisy lines\n");
        } catch (Exception e) {
            sb.append("[").append(tag).append("] read error (").append(f.getName()).append("): ").append(e.getMessage()).append('\n');
        }
    }

    private void copyRuntimeLog() {
        StringBuilder sb = new StringBuilder();
        appendDiagnosticHeader(sb);
        File logFile = new File(userDir(this), "runtime.log");
        boolean hasLog = logFile.isFile() && logFile.length() > 0L;
        if (hasLog) {
            appendTailFiltered(sb, logFile, 256L * 1024L, "copy-log");
        }
        File errFile = new File(userDir(this), "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            String errTail = readSmallFile(errFile);
            if (!errTail.isEmpty()) {
                sb.append("\n--- stderr / JIT ---\n").append(errTail).append('\n');
            }
        }
        String out = sb.toString();
        ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("rottr-runtime.log", out));
            if (hasLog) showStatus(getString(R.string.status_log_copied, Math.max(1, out.length() / 1024)));
            else showStatus(R.string.status_log_empty);
        }
    }

    private String buildExportLog() {
        StringBuilder sb = new StringBuilder(65536);
        appendDiagnosticHeader(sb);
        File u = userDir(this);
        sb.append("\n=== runtime.log ===\n");
        appendTailFiltered(sb, new File(u, "runtime.log"), 2L * 1024L * 1024L, "export-log");

        File errFile = new File(u, "stderr.log");
        if (errFile.isFile() && errFile.length() > 0L) {
            sb.append("\n=== stderr.log ===\n");
            appendTailFiltered(sb, errFile, 512L * 1024L, "export-log");
        }

        File[] extras = u.listFiles((dir, name) -> {
            String lo = name.toLowerCase(Locale.US);
            return lo.startsWith("crash") || lo.startsWith("stopdump") || lo.startsWith("port-last-trap")
                    || lo.endsWith("_d3d11.log") || lo.endsWith(".dmp.txt");
        });
        if (extras != null && extras.length > 0) {
            java.util.Arrays.sort(extras, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            int count = Math.min(extras.length, 4);
            for (int i = 0; i < count; i++) {
                if (!extras[i].isFile() || extras[i].length() <= 0L) continue;
                sb.append("\n=== ").append(extras[i].getName()).append(" ===\n");
                appendTailFiltered(sb, extras[i], 256L * 1024L, "export-log");
            }
        }

        sb.append("\n=== logcat (recent process lines) ===\n");
        try {
            Process proc = new ProcessBuilder("logcat", "-d", "-t", "200", "--pid=" + android.os.Process.myPid())
                    .redirectErrorStream(true).start();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                int totalChars = 0;
                while ((line = br.readLine()) != null && totalChars < 65536) {
                    sb.append(line).append('\n');
                    totalChars += line.length() + 1;
                }
            }
            proc.destroy();
        } catch (Exception e) {
            sb.append("(logcat unavailable: ").append(e.getMessage()).append(")\n");
        }
        return sb.toString();
    }

    private void exportRuntimeLog() {
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "rottr-log-" + ts + ".txt");
        try {
            startActivityForResult(i, EXPORT_LOG);
        } catch (Exception e) {
            showStatus(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage())));
        }
    }


    // ---- Launcher theme (jungle temple / gold, per design mock) ----
    private static final int GOLD = Color.rgb(232, 178, 84);
    private static final int CREAM = Color.rgb(243, 236, 222);
    private static final int CREAM_DIM = Color.rgb(198, 188, 168);

    private GradientDrawable rounded(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(Math.max(1, dp(1)), stroke);
        return d;
    }

    private Button featureButton(int textRes, View.OnClickListener l) {
        Button b = new Button(this);
        if (textRes != 0) b.setText(textRes);
        b.setAllCaps(false);
        b.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        b.setTextColor(CREAM);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        b.setPadding(dp(14), dp(8), dp(14), dp(8));
        b.setMinHeight(dp(44));
        b.setBackground(rounded(Color.argb(165, 16, 18, 14), Color.argb(120, 232, 178, 84), 8));
        if (l != null) b.setOnClickListener(l);
        return b;
    }

    private TextView sectionLabel(int textRes) {
        TextView t = new TextView(this);
        t.setText(textRes);
        t.setTextColor(GOLD);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setAllCaps(true);
        t.setPadding(dp(2), dp(10), 0, dp(6));
        return t;
    }

    private LinearLayout categoryPage() {
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setPadding(dp(14), dp(2), dp(14), dp(14));
        return page;
    }

    private void addFeature(LinearLayout page, Button b) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(8);
        page.addView(b, lp);
    }

    private void selectCategory(int idx) {
        boolean reopen = contentPanel != null && contentPanel.getVisibility() == View.VISIBLE && selectedCat == idx;
        selectedCat = idx;
        if (idx == 3) refreshLoadPage();
        if (contentPanel != null) contentPanel.setVisibility(reopen ? View.GONE : View.VISIBLE);
        if (catPages != null) {
            for (int i = 0; i < catPages.length; i++) {
                if (catPages[i] != null) catPages[i].setVisibility(i == idx ? View.VISIBLE : View.GONE);
            }
        }
    }

    /** Real save slots only. ROTTR.exe names them save%d.dat beside profile.dat;
     *  Documents saves are routed to W64_SAVEDIR, with the user-dir Documents
     *  tree kept as a legacy location. No profile.dat is counted as a save. */
    private List<File> realSaveFiles() {
        List<File> out = new ArrayList<>();
        java.util.Set<String> seen = new java.util.HashSet<>();
        File[] roots = {
                saveDir(this),
                new File(userDir(this), "steam_saves"),
                new File(userDir(this), "C/Users/Player/Documents/Rise of the Tomb Raider")
        };
        for (File root : roots) collectSaves(root, 0, out, seen);
        out.sort((a, b) -> Long.compare(b.lastModified(), a.lastModified()));
        return out;
    }

    private void collectSaves(File dir, int depth, List<File> out, java.util.Set<String> seen) {
        if (dir == null || depth > 2) return;
        File[] kids = dir.listFiles();
        if (kids == null) return;
        for (File f : kids) {
            if (f.isDirectory()) collectSaves(f, depth + 1, out, seen);
            else if (f.length() > 0 && f.getName().toLowerCase(Locale.US).matches("save[0-9]+\\.dat")) {
                String key;
                try { key = f.getCanonicalPath(); } catch (Exception e) { key = f.getAbsolutePath(); }
                if (seen.add(key)) out.add(f);
            }
        }
    }

    private void refreshLoadPage() {
        if (loadPage == null) return;
        loadPage.removeAllViews();
        loadPage.addView(sectionLabel(R.string.menu_load));
        List<File> saves = realSaveFiles();
        if (saves.isEmpty()) {
            TextView t = new TextView(this);
            t.setText(R.string.menu_no_saves);
            t.setTextColor(CREAM_DIM);
            t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            t.setPadding(dp(2), dp(6), dp(2), dp(6));
            loadPage.addView(t);
            return;
        }
        TextView note = new TextView(this);
        note.setText(R.string.menu_direct_load_not_ready);
        note.setTextColor(CREAM_DIM);
        note.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        note.setPadding(dp(2), dp(4), dp(2), dp(8));
        loadPage.addView(note);
        java.text.SimpleDateFormat fmt = new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.US);
        for (File f : saves) {
            Button b = featureButton(0, null);
            b.setText(f.getName() + "  ·  " + fmt.format(new java.util.Date(f.lastModified()))
                    + "  ·  " + Math.max(1, f.length() / 1024) + " KB");
            b.setEnabled(false);
            b.setAlpha(0.62f);
            addFeature(loadPage, b);
        }
    }

    private TextView chip(String text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(CREAM);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setGravity(Gravity.CENTER);
        t.setPadding(dp(12), dp(6), dp(12), dp(6));
        t.setBackground(rounded(Color.argb(165, 14, 18, 22), Color.argb(120, 210, 215, 220), 8));
        return t;
    }

    private void updateTopChips() {
        if (topInfoChip != null) {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String res = p.getString(PREF_RES, defaultRes());
            String resLabel = "native".equals(res) ? getString(R.string.res_native) : res + "p";
            topInfoChip.setText(getString(R.string.top_vulkan_chip, resLabel, p.getInt(PREF_FPS, defaultFps())));
        }
        if (batteryChip != null) {
            try {
                Intent bi = registerReceiver(null, new android.content.IntentFilter(Intent.ACTION_BATTERY_CHANGED));
                int level = bi != null ? bi.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1) : -1;
                int scale = bi != null ? bi.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, 100) : 100;
                int temp = bi != null ? bi.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, 0) : 0;
                int pct = level >= 0 && scale > 0 ? Math.round(level * 100f / scale) : 0;
                batteryChip.setText(getString(R.string.top_battery_chip, pct, Math.round(temp / 10f)));
            } catch (Exception ignored) { }
        }
    }

    private void applyImmersive() {
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN
                | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS);
        View decor = getWindow().getDecorView();
        if (Build.VERSION.SDK_INT >= 30) {
            WindowInsetsController c = decor.getWindowInsetsController();
            if (c != null) {
                c.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                c.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            decor.setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) applyImmersive();
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (!isTaskRoot() && Intent.ACTION_MAIN.equals(getIntent().getAction())
                && getIntent().hasCategory(Intent.CATEGORY_LAUNCHER)) {
            finish();
            return;
        }
        applyImmersive();
        inputManager = (InputManager) getSystemService(INPUT_SERVICE);
        if (inputManager != null) inputManager.registerInputDeviceListener(gamepadListener, ui);
        for (File d : allImportDirs(this)) d.mkdirs();
        userDir(this).mkdirs();

        // Root: eclipse / pyramids background (Lara right), exact design concept.
        FrameLayout root = new FrameLayout(this);
        ImageView bg = new ImageView(this);
        bg.setImageResource(R.drawable.launcher_bg);
        bg.setScaleType(ImageView.ScaleType.CENTER_CROP);
        root.addView(bg, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        View shade = new View(this);
        GradientDrawable shadeGrad = new GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT,
                new int[]{Color.argb(175, 5, 8, 10), Color.argb(85, 5, 8, 10), Color.argb(0, 5, 8, 10)});
        shade.setBackground(shadeGrad);
        root.addView(shade, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Remake main menu (also the Android launcher): glass panel left,
        // Lara/snow mountain right. No status bar, cloud-save or version text.
        LinearLayout menuCol = new LinearLayout(this);
        menuCol.setOrientation(LinearLayout.VERTICAL);
        menuCol.setPadding(dp(18), dp(14), dp(18), dp(10));
        menuCol.setBackground(rounded(Color.argb(118, 18, 28, 38), Color.argb(150, 205, 220, 232), 16));
        TextView titleSmall = new TextView(this);
        titleSmall.setText(R.string.title_rise_of_the);
        titleSmall.setGravity(Gravity.CENTER);
        titleSmall.setTextColor(Color.rgb(220, 232, 242));
        titleSmall.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        titleSmall.setTypeface(Typeface.DEFAULT_BOLD);
        titleSmall.setLetterSpacing(0.38f);
        menuCol.addView(titleSmall);
        TextView title = new TextView(this);
        title.setText(R.string.title_tomb_raider);
        title.setGravity(Gravity.CENTER);
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 27);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setShadowLayer(dp(3), 0, dp(2), Color.argb(220, 0, 0, 0));
        title.setPadding(0, 0, 0, dp(10));
        menuCol.addView(title);

        java.util.function.BiFunction<String, Boolean, Button> menuButton = (label, highlighted) -> {
            Button btn = new Button(this);
            btn.setText(label);
            btn.setAllCaps(false);
            btn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
            btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14.5f);
            btn.setPadding(dp(18), 0, dp(14), 0);
            btn.setMinHeight(0);
            btn.setMinimumHeight(0);
            if (highlighted) {
                btn.setTextColor(Color.WHITE);
                btn.setBackground(rounded(Color.argb(150, 24, 42, 60), Color.argb(255, 232, 190, 105), 22));
            } else {
                btn.setTextColor(Color.rgb(22, 30, 38));
                btn.setBackground(rounded(Color.argb(238, 232, 238, 242), Color.argb(120, 255, 255, 255), 22));
            }
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(36));
            lp.bottomMargin = dp(6);
            menuCol.addView(btn, lp);
            return btn;
        };
        continueBtn = menuButton.apply(getString(R.string.menu_continue), true);
        continueBtn.setEnabled(false);
        play = menuButton.apply(getString(R.string.menu_new_game), false);
        play.setOnClickListener(v -> {
            if (GameImporter.installed(gameDir(this))) startGame();
            else { selectCategory(2); showStatus(R.string.status_no_data); }
        });
        loadBtn = menuButton.apply(getString(R.string.menu_load_button), false);
        loadBtn.setOnClickListener(v -> {
            if (GameImporter.installed(gameDir(this))) selectCategory(3);
            else { selectCategory(2); showStatus(R.string.status_no_data); }
        });
        menuButton.apply(getString(R.string.menu_graphics), false)
                .setOnClickListener(v -> selectCategory(0));
        menuButton.apply(getString(R.string.menu_controls), false)
                .setOnClickListener(v -> selectCategory(1));
        menuButton.apply(getString(R.string.menu_exit), false)
                .setOnClickListener(v -> finish());
        View divider = new View(this);
        divider.setBackgroundColor(Color.argb(110, 220, 232, 242));
        LinearLayout.LayoutParams divLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
        divLp.topMargin = dp(2);
        divLp.bottomMargin = dp(4);
        menuCol.addView(divider, divLp);
        Button optionsBtn = new Button(this);
        optionsBtn.setText(R.string.menu_options);
        optionsBtn.setAllCaps(false);
        optionsBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        optionsBtn.setTextColor(Color.rgb(232, 190, 105));
        optionsBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        optionsBtn.setPadding(dp(8), 0, dp(8), 0);
        optionsBtn.setMinHeight(0);
        optionsBtn.setMinimumHeight(0);
        optionsBtn.setBackgroundColor(Color.TRANSPARENT);
        optionsBtn.setOnClickListener(v -> selectCategory(2));
        menuCol.addView(optionsBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(30)));
        FrameLayout.LayoutParams menuLp = new FrameLayout.LayoutParams(dp(302),
                ViewGroup.LayoutParams.WRAP_CONTENT);
        menuLp.gravity = Gravity.START | Gravity.CENTER_VERTICAL;
        menuLp.leftMargin = dp(18);
        root.addView(menuCol, menuLp);

        // Progress / status panel (import progress, transient messages).
        progressPanel = new LinearLayout(this);
        progressPanel.setVisibility(View.GONE);
        progressPanel.setOrientation(LinearLayout.VERTICAL);
        progressPanel.setPadding(dp(12), dp(6), dp(12), dp(7));
        progressPanel.setBackground(rounded(Color.argb(205, 14, 16, 12), Color.argb(180, 232, 178, 84), 12));
        LinearLayout statusRow = new LinearLayout(this);
        statusRow.setOrientation(LinearLayout.HORIZONTAL);
        statusRow.setGravity(Gravity.CENTER_VERTICAL);
        status = new TextView(this);
        status.setTextColor(CREAM);
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        status.setMaxLines(2);
        status.setEllipsize(android.text.TextUtils.TruncateAt.END);
        statusRow.addView(status, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        cancelBtn = new Button(this);
        cancelBtn.setText(R.string.btn_cancel);
        cancelBtn.setAllCaps(true);
        cancelBtn.setTextColor(Color.rgb(255, 210, 200));
        cancelBtn.setBackground(rounded(Color.argb(200, 120, 32, 28), Color.argb(200, 220, 90, 80), 8));
        cancelBtn.setVisibility(View.GONE);
        cancelBtn.setOnClickListener(v -> { if (importer != null) importer.cancel(); });
        statusRow.addView(cancelBtn, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(40)));
        progressPanel.addView(statusRow);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setProgressTintList(android.content.res.ColorStateList.valueOf(GOLD));
        bar.setProgressBackgroundTintList(android.content.res.ColorStateList.valueOf(Color.argb(90, 255, 255, 255)));
        bar.setVisibility(View.GONE);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(8));
        barLp.topMargin = dp(8);
        progressPanel.addView(bar, barLp);
        FrameLayout.LayoutParams ppLp = new FrameLayout.LayoutParams(dp(430), ViewGroup.LayoutParams.WRAP_CONTENT);
        ppLp.gravity = Gravity.TOP | Gravity.START;
        ppLp.leftMargin = dp(336);
        ppLp.topMargin = dp(14);
        root.addView(progressPanel, ppLp);

        // Feature buttons (same actions/prefs, grouped into the 2 content categories).
        importBtn = featureButton(R.string.btn_import_folder, v -> pickFolder());
        packBtn = featureButton(R.string.btn_import_pack, v -> pickPack());
        presetBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_PRESET, defaultPreset());
            String next = "low".equals(cur) ? "balanced" : "balanced".equals(cur) ? "high" : "low";
            p.edit().putString(PREF_PRESET, next).apply();
            updateSettingButtons();
        });
        resBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_RES, defaultRes());
            String next = "720".equals(cur) ? "900" : "900".equals(cur) ? "1080" : "1080".equals(cur) ? "native" : "native".equals(cur) ? "540" : "720";
            p.edit().putString(PREF_RES, next).apply();
            updateSettingButtons();
        });
        fpsBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int next = p.getInt(PREF_FPS, defaultFps()) == 60 ? 30 : 60;
            p.edit().putInt(PREF_FPS, next).apply();
            updateSettingButtons();
        });
        perfAsyncBtn = perfSwitchButton(PREF_PERF_ASYNC);
        perfAffinityBtn = perfSwitchButton(PREF_PERF_AFFINITY);
        perfLatencyBtn = perfSwitchButton(PREF_PERF_LATENCY);
        perfCacheBtn = perfSwitchButton(PREF_PERF_CACHE);
        perfLightBtn = perfSwitchButton(PREF_PERF_LIGHT);
        gfxScaleBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_GFX_SCALE, 100);
            int next = cur == 100 ? 75 : cur == 75 ? 50 : 100;
            p.edit().putInt(PREF_GFX_SCALE, next).apply();
            updateSettingButtons();
        });
        gfxTexBtn = gfxSwitchButton(PREF_GFX_TEX_LOW);
        gfxShadowBtn = gfxSwitchButton(PREF_GFX_SHADOW_LOW);
        gfxContactBtn = gfxSwitchButton(PREF_GFX_CONTACT_OFF);
        gfxAoBtn = gfxSwitchButton(PREF_GFX_AO_OFF);
        gfxAaBtn = gfxSwitchButton(PREF_GFX_AA_SMAA);
        gfxAnisoBtn = gfxSwitchButton(PREF_GFX_ANISO_TRI);
        gfxCasBtn = gfxSwitchButton(PREF_GFX_CAS);
        gfxVolBtn = gfxSwitchButton(PREF_GFX_VOL_OFF);
        gfxTessBtn = gfxSwitchButton(PREF_GFX_TESS_OFF);
        gfxSsrBtn = gfxSwitchButton(PREF_GFX_SSR_OFF);
        gfxLodBtn = gfxSwitchButton(PREF_GFX_LOD_LOW);
        zeroFgBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            int cur = p.getInt(PREF_ZEROFG, 0);
            int next = cur == 0 ? 2 : cur == 2 ? 3 : cur == 3 ? 4 : 0;
            p.edit().putInt(PREF_ZEROFG, next).apply();
            updateSettingButtons();
        });
        hudBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_HUD, !p.getBoolean(PREF_HUD, true)).apply();
            updateSettingButtons();
        });
        drvBtn = featureButton(0, v -> cycleDriver());
        importDrvBtn = featureButton(R.string.btn_import_driver, v -> pickDriver());
        removeDrvBtn = featureButton(R.string.btn_remove_driver, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
            if (cd != null) {
                VulkanDriverManager.remove(this, cd.id);
                p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, "auto").apply();
                updateSettingButtons();
                showStatus(R.string.drv_removed);
            }
        });
        touchBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            String cur = p.getString(PREF_TOUCH, "auto");
            String next = "auto".equals(cur) ? "on" : "on".equals(cur) ? "off" : "auto";
            p.edit().putString(PREF_TOUCH, next).apply();
            updateSettingButtons();
        });
        gamepadBtn = featureButton(0, v -> {
            updateGamepadButton();
            List<InputDevice> pads = PadView.realGamepads();
            if (pads.isEmpty()) {
                showStatus(R.string.gamepad_none_hint);
            } else {
                StringBuilder sb = new StringBuilder();
                for (InputDevice d : pads) {
                    if (sb.length() > 0) sb.append(", ");
                    String n = PadView.gamepadName(d);
                    sb.append(n != null ? n : getString(R.string.gamepad_generic));
                }
                showStatus(getString(R.string.gamepad_connected, sb.toString()));
            }
        });
        padCustomizeBtn = featureButton(R.string.btn_customize_pad, v -> openPadEditor());
        padPopupBtn = featureButton(0, v -> {
            SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
            p.edit().putBoolean(PREF_PAD_POPUP, !p.getBoolean(PREF_PAD_POPUP, true)).apply();
            updateSettingButtons();
        });
        resetPadBtn = featureButton(R.string.btn_reset_pad, v -> {
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putString(PREF_TOUCH, "auto")
                    .remove(PadView.PREF_PAD_CUSTOM)
                    .remove(PadView.PREF_PAD_OPACITY)
                    .putBoolean(PREF_PAD_POPUP, true)
                    .apply();
            updateSettingButtons();
            showStatus(R.string.pad_reset_done);
        });
        if (BuildConfig.LAZY_JIT) {
            clearJitBtn = featureButton(0, v -> {
                File u = userDir(this);
                deleteRecursive(jitCacheDir(this));
                deleteRecursive(new File(u, "dxvk_cache"));
                deleteRecursive(new File(u, "mesa_cache"));
                deleteRecursive(new File(getCacheDir(), "mesa_cache"));
                new File(u, "app_process64.dxvk-cache").delete();
                new File(u, "vk_pipeline.cache").delete();
                updateJitCacheButton();
                showStatus(R.string.status_jit_cache_cleared);
            });
        }
        copyLogBtn = featureButton(R.string.btn_copy_log, v -> copyRuntimeLog());
        exportLogBtn = featureButton(R.string.btn_export_log, v -> exportRuntimeLog());

        locationView = new TextView(this);
        locationView.setTextColor(CREAM);
        locationView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        locationView.setTypeface(Typeface.DEFAULT_BOLD);
        locationView.setPadding(dp(2), dp(6), dp(2), dp(4));

        helpView = new TextView(this);
        helpView.setTextColor(CREAM_DIM);
        helpView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        helpView.setPadding(dp(2), dp(6), dp(2), dp(4));

        // Graphics: existing real preset/resolution/FPS/compression/perf switches.
        LinearLayout pageGfx = categoryPage();
        pageGfx.addView(sectionLabel(R.string.sec_graphics));
        addFeature(pageGfx, presetBtn);
        addFeature(pageGfx, resBtn);
        addFeature(pageGfx, fpsBtn);
        pageGfx.addView(sectionLabel(R.string.sec_gfx_compress));
        addFeature(pageGfx, gfxScaleBtn);
        addFeature(pageGfx, gfxTexBtn);
        addFeature(pageGfx, gfxShadowBtn);
        addFeature(pageGfx, gfxContactBtn);
        addFeature(pageGfx, gfxAoBtn);
        addFeature(pageGfx, gfxAaBtn);
        addFeature(pageGfx, gfxAnisoBtn);
        addFeature(pageGfx, gfxCasBtn);
        addFeature(pageGfx, gfxVolBtn);
        addFeature(pageGfx, gfxTessBtn);
        addFeature(pageGfx, gfxSsrBtn);
        addFeature(pageGfx, gfxLodBtn);
        addFeature(pageGfx, zeroFgBtn);
        pageGfx.addView(sectionLabel(R.string.sec_perf));
        addFeature(pageGfx, perfAsyncBtn);
        addFeature(pageGfx, perfAffinityBtn);
        addFeature(pageGfx, perfLatencyBtn);
        addFeature(pageGfx, perfCacheBtn);
        addFeature(pageGfx, perfLightBtn);

        // Controls: existing real gamepad/touch layout customization.
        LinearLayout pageControls = categoryPage();
        pageControls.addView(sectionLabel(R.string.sec_gamepad));
        addFeature(pageControls, gamepadBtn);
        addFeature(pageControls, touchBtn);
        addFeature(pageControls, padCustomizeBtn);
        addFeature(pageControls, padPopupBtn);
        addFeature(pageControls, resetPadBtn);

        // Bottom Options: launcher customization and app management.
        LinearLayout pageOptions = categoryPage();
        pageOptions.addView(sectionLabel(R.string.sec_game_data));
        addFeature(pageOptions, importBtn);
        addFeature(pageOptions, packBtn);
        pageOptions.addView(locationView);
        pageOptions.addView(helpView);
        pageOptions.addView(sectionLabel(R.string.sec_launcher));
        addFeature(pageOptions, hudBtn);
        addFeature(pageOptions, drvBtn);
        addFeature(pageOptions, importDrvBtn);
        addFeature(pageOptions, removeDrvBtn);
        if (clearJitBtn != null) addFeature(pageOptions, clearJitBtn);
        pageOptions.addView(sectionLabel(R.string.sec_logs));
        addFeature(pageOptions, copyLogBtn);
        addFeature(pageOptions, exportLogBtn);
        pageOptions.addView(sectionLabel(R.string.sec_about));
        TextView aboutView = new TextView(this);
        aboutView.setText(getString(R.string.about_text, BuildConfig.VERSION_NAME));
        aboutView.setTextColor(CREAM_DIM);
        aboutView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        aboutView.setPadding(dp(2), dp(2), dp(2), dp(4));
        pageOptions.addView(aboutView);
        addFeature(pageOptions, featureButton(R.string.btn_repo, v -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW,
                        Uri.parse("https://github.com/Rinto02/rise-of-the-tomb-raider-android-aot")));
            } catch (Exception ignored) { }
        }));

        loadPage = categoryPage();

        // Content panel beside the menu (hidden until a category is tapped).
        contentPanel = new LinearLayout(this);
        contentPanel.setOrientation(LinearLayout.VERTICAL);
        contentPanel.setVisibility(View.GONE);
        contentPanel.setBackground(rounded(Color.argb(208, 10, 14, 18), Color.argb(190, 232, 178, 84), 14));
        catPages = new View[]{pageGfx, pageControls, pageOptions, loadPage};
        FrameLayout pageHost = new FrameLayout(this);
        for (View page : catPages) {
            ScrollView pageScroll = new ScrollView(this);
            pageScroll.setFillViewport(true);
            pageScroll.addView(page);
            pageHost.addView(pageScroll, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
        View[] wrappers = new View[catPages.length];
        for (int i = 0; i < wrappers.length; i++) wrappers[i] = pageHost.getChildAt(i);
        catPages = wrappers;
        contentPanel.addView(pageHost, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        FrameLayout.LayoutParams panelLp = new FrameLayout.LayoutParams(dp(430), ViewGroup.LayoutParams.MATCH_PARENT);
        panelLp.gravity = Gravity.START | Gravity.TOP;
        panelLp.leftMargin = dp(334);
        panelLp.topMargin = dp(14);
        panelLp.bottomMargin = dp(14);
        root.addView(contentPanel, panelLp);

        updateTopChips();
        updateSettingButtons();
        updateJitCacheButton();
        setContentView(root);
        refresh();
        if (getIntent().getBooleanExtra("autostart", false) && GameImporter.installed(gameDir(this))) {
            startGame();
        }
    }

    @Override protected void onResume() {
        super.onResume();
        updateJitCacheButton();
        updateSettingButtons();
        if (play != null && importer == null) refresh();
    }

    @Override protected void onDestroy() {
        if (inputManager != null) inputManager.unregisterInputDeviceListener(gamepadListener);
        super.onDestroy();
    }

    /** Transient message in the panel under the title (import progress,
     *  log/driver results). Game location is NOT shown there anymore;
     *  it lives in Options (locationView). Auto-hides when idle. */
    private void showStatus(CharSequence msg) {
        if (status == null) return;
        status.setText(msg);
        if (progressPanel != null) progressPanel.setVisibility(View.VISIBLE);
        ui.removeCallbacks(hideStatus);
        if (importer == null) ui.postDelayed(hideStatus, 4000);
    }
    private void showStatus(int res) { showStatus(getString(res)); }
    private final Runnable hideStatus = () -> {
        if (importer == null && progressPanel != null) progressPanel.setVisibility(View.GONE);
    };

    private void refresh() {
        File target = bestImportDir(this);
        String targetKind = getString(isSdCard(this, target) ? R.string.status_source_sdcard : R.string.status_source_internal);
        File obb = getObbDir();
        helpView.setText(getString(R.string.help_text,
                targetKind,
                GameImporter.freeBytes(target) / 1e9,
                target.getAbsolutePath(),
                obb != null ? obb.getAbsolutePath() : "Android/obb/com.rottr.android",
                saveDir(this).getAbsolutePath(),
                userDir(this).getAbsolutePath()));

        File found = gameDir(this);
        boolean ok = GameImporter.installed(found);
        List<File> packSearch = new ArrayList<>(allObbDirs(this));
        packSearch.add(GameImporter.HUB_FALLBACK);
        File pack = ok ? null : GameImporter.findPack(packSearch);
        if (pack != null && importer == null) { unpack(pack, pack::delete); return; }
        play.setEnabled(true);
        play.setAlpha(1f);
        play.setText(ok ? R.string.menu_new_game : R.string.menu_import_game);
        List<File> saves = ok ? realSaveFiles() : new ArrayList<>();
        if (continueBtn != null) {
            // ROTTR.exe has no proven direct-Continue command-line/load entry
            // (only -nolauncher/-benchmark style args; save%d.dat + UiMenuStateMainMenu).
            // Never fake it with normal boot or Enter/A injection.
            continueBtn.setEnabled(false);
            continueBtn.setAlpha(0.58f);
            continueBtn.setText(saves.isEmpty() ? R.string.menu_continue_no_save
                    : R.string.menu_continue_not_ready);
        }
        refreshLoadPage();
        if (ok) {
            String src;
            if (isSdCard(this, found)) src = getString(R.string.status_source_sdcard);
            else if (obb != null && found.getAbsolutePath().startsWith(obb.getAbsolutePath())) src = getString(R.string.status_source_hub);
            else src = getString(R.string.status_source_internal);
            locationView.setText(getString(R.string.status_data_found, src, found.getAbsolutePath()));
        } else {
            locationView.setText(R.string.status_no_data);
        }
        if (importer == null && progressPanel != null) progressPanel.setVisibility(View.GONE);
    }

    private void setBusy(boolean busy) {
        play.setEnabled(!busy);
        play.setAlpha(busy ? 0.45f : 1f);
        if (loadBtn != null) loadBtn.setEnabled(!busy);
        importBtn.setEnabled(!busy);
        packBtn.setEnabled(!busy);
        if (progressPanel != null) progressPanel.setVisibility(busy ? View.VISIBLE : View.GONE);
        cancelBtn.setVisibility(busy ? View.VISIBLE : View.GONE);
        bar.setVisibility(busy ? View.VISIBLE : View.GONE);
    }

    private void unpack(File pack, Runnable afterwards) {
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            showStatus(getString(R.string.progress_extracting, file, done / 1e9, total / 1e9, rate));
        }));
        final GameImporter imp = importer;
        final android.os.ParcelFileDescriptor pfd = packFd;
        new Thread(() -> {
            GameImporter.Result r;
            if (pfd != null) {
                try (java.io.FileInputStream fis = new java.io.FileInputStream(pfd.getFileDescriptor())) {
                    r = imp.extractPack(fis.getChannel(), afterwards);
                } catch (Exception e) {
                    r = new GameImporter.Result(false, getString(R.string.imp_extract_failed, String.valueOf(e.getMessage())));
                }
            } else {
                r = imp.extractPack(pack, afterwards);
            }
            final GameImporter.Result res = r;
            ui.post(() -> {
                importer = null;
                if (packFd != null) { try { packFd.close(); } catch (Exception ignored) { } packFd = null; }
                setBusy(false);
                refresh();
                boolean ok = GameImporter.installed(gameDir(this));
                play.setEnabled(true);
                showStatus(ok ? getString(R.string.status_ready_to_play, res.message) : res.message);
            });
        }, "unpack").start();
    }

    private void startGame() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        Intent i = new Intent(this, RottrActivity.class);
        i.putExtra("game_dir", gameDir(this).getAbsolutePath());
        i.putExtra("user_dir", userDir(this).getAbsolutePath());
        i.putExtra("save_dir", saveDir(this).getAbsolutePath());
        i.putExtra("res_mode", p.getString(PREF_RES, defaultRes()));
        i.putExtra("gfx_preset", p.getString(PREF_PRESET, defaultPreset()));
        i.putExtra("fps_cap", p.getInt(PREF_FPS, defaultFps()));
        i.putExtra("perf_async", perfPref(p, PREF_PERF_ASYNC));
        i.putExtra("perf_affinity", perfPref(p, PREF_PERF_AFFINITY));
        i.putExtra("perf_latency", perfPref(p, PREF_PERF_LATENCY));
        i.putExtra("perf_cache", perfPref(p, PREF_PERF_CACHE));
        i.putExtra("perf_light", perfPref(p, PREF_PERF_LIGHT));
        i.putExtra("gfx_scale", p.getInt(PREF_GFX_SCALE, 100));
        i.putExtra("gfx_tex_low", gfxPref(p, PREF_GFX_TEX_LOW));
        i.putExtra("gfx_shadow_low", gfxPref(p, PREF_GFX_SHADOW_LOW));
        i.putExtra("gfx_contact_off", gfxPref(p, PREF_GFX_CONTACT_OFF));
        i.putExtra("gfx_ao_off", gfxPref(p, PREF_GFX_AO_OFF));
        i.putExtra("gfx_aa_smaa", gfxPref(p, PREF_GFX_AA_SMAA));
        i.putExtra("gfx_aniso_tri", gfxPref(p, PREF_GFX_ANISO_TRI));
        i.putExtra("gfx_cas", gfxPref(p, PREF_GFX_CAS));
        i.putExtra("gfx_vol_off", gfxPref(p, PREF_GFX_VOL_OFF));
        i.putExtra("gfx_tess_off", gfxPref(p, PREF_GFX_TESS_OFF));
        i.putExtra("gfx_ssr_off", gfxPref(p, PREF_GFX_SSR_OFF));
        i.putExtra("gfx_lod_low", gfxPref(p, PREF_GFX_LOD_LOW));
        i.putExtra("zerofg", p.getInt(PREF_ZEROFG, 0));
        i.putExtra("touch_mode", p.getString(PREF_TOUCH, "auto"));
        i.putExtra("pad_popup", p.getBoolean(PREF_PAD_POPUP, true));
        i.putExtra("hud_on", p.getBoolean(PREF_HUD, true));
        VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, p);
        if (cd != null) {
            i.putExtra("vk_driver", "custom");
            i.putExtra("vk_dir", cd.dirPath);
            i.putExtra("vk_lib", cd.libName);
            i.putExtra("vk_name", cd.name);
        } else {
            i.putExtra("vk_driver", p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
        }
        startActivity(i);
    }

    private void pickPack() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
        startActivityForResult(i, PICK_PACK);
    }

    private void pickDriver() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, PICK_DRIVER);
    }


    /** Full on-screen controller customization: drag any button/stick anywhere,
     *  pinch or +/- to resize the selected one, opacity slider, reset, save. */
    private void openPadEditor() {
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.argb(255, 8, 18, 12));
        PadView editor = new PadView(this, "on", 1f);
        editor.setEditMode(true);
        root.addView(editor, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(8), dp(2), dp(8), dp(2));
        bar.setBackgroundColor(Color.argb(220, 10, 24, 16));
        TextView title = new TextView(this);
        title.setText(R.string.pad_editor_title);
        title.setTextColor(CREAM);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        bar.addView(title);
        android.widget.SeekBar opacity = new android.widget.SeekBar(this);
        opacity.setMax(80); // 20..100%
        opacity.setProgress(Math.round(editor.getOpacity() * 100) - 20);
        opacity.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(android.widget.SeekBar sb, int v, boolean u) {
                editor.setOpacity((v + 20) / 100f);
            }
            @Override public void onStartTrackingTouch(android.widget.SeekBar sb) { }
            @Override public void onStopTrackingTouch(android.widget.SeekBar sb) { }
        });
        bar.addView(opacity, new LinearLayout.LayoutParams(dp(90), ViewGroup.LayoutParams.WRAP_CONTENT));
        Button smaller = new Button(this); smaller.setText("−");
        smaller.setMinWidth(0); smaller.setMinimumWidth(0); smaller.setPadding(dp(10), 0, dp(10), 0);
        smaller.setOnClickListener(v -> editor.adjustSelectedSize(0.9f));
        bar.addView(smaller);
        Button bigger = new Button(this); bigger.setText("+");
        bigger.setMinWidth(0); bigger.setMinimumWidth(0); bigger.setPadding(dp(10), 0, dp(10), 0);
        bigger.setOnClickListener(v -> editor.adjustSelectedSize(1.1f));
        bar.addView(bigger);
        Button reset = new Button(this); reset.setText(R.string.btn_pad_editor_reset);
        reset.setMinWidth(0); reset.setMinimumWidth(0); reset.setPadding(dp(8), 0, dp(8), 0); reset.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        reset.setOnClickListener(v -> { editor.resetCustom(); opacity.setProgress(80); });
        bar.addView(reset);
        Button cancel = new Button(this); cancel.setText(R.string.btn_pad_editor_cancel);
        cancel.setMinWidth(0); cancel.setMinimumWidth(0); cancel.setPadding(dp(8), 0, dp(8), 0); cancel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        bar.addView(cancel);
        Button done = new Button(this); done.setText(R.string.btn_pad_editor_done);
        done.setMinWidth(0); done.setMinimumWidth(0); done.setPadding(dp(8), 0, dp(8), 0); done.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        bar.addView(done);
        // Compact bar centred at the top, clear of the LB/LT and
        // RB/RT shoulders in the corners (full-width bar covered them).
        FrameLayout.LayoutParams barLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        barLp.topMargin = dp(4);
        root.addView(bar, barLp);
        ViewGroup content = findViewById(android.R.id.content);
        content.addView(root, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        cancel.setOnClickListener(v -> content.removeView(root));
        done.setOnClickListener(v -> {
            editor.saveCustom();
            content.removeView(root);
            showStatus(R.string.pad_editor_saved);
        });
    }

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(i, PICK_FOLDER);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == EXPORT_LOG && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
                    try (java.io.OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                        if (os == null) throw new java.io.IOException("openOutputStream returned null");
                        os.write(payload);
                        os.flush();
                    }
                    int kb = Math.max(1, (payload.length + 1023) / 1024);
                    ui.post(() -> showStatus(getString(R.string.status_log_exported, kb)));
                } catch (Exception e) {
                    ui.post(() -> showStatus(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage()))));
                }
            }, "log-export").start();
            return;
        }
        if (req == PICK_DRIVER && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            new Thread(() -> {
                try {
                    VulkanDriverManager.CustomDriver drv = VulkanDriverManager.importUri(this, uri);
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                            .putString(VulkanDriverManager.PREF_DRIVER_MODE, "custom:" + drv.id).apply();
                    ui.post(() -> {
                        updateSettingButtons();
                        showStatus(getString(R.string.drv_imported, drv.name));
                    });
                } catch (Exception e) {
                    ui.post(() -> showStatus(getString(R.string.drv_import_failed, String.valueOf(e.getMessage()))));
                }
            }, "drv-import").start();
            return;
        }
        if (req == PICK_PACK && res == RESULT_OK && data != null && data.getData() != null) {
            Uri doc = data.getData();
            try {
                packFd = getContentResolver().openFileDescriptor(doc, "r");
                if (packFd == null) { showStatus(R.string.status_pack_unreadable); return; }
                unpack(null, () -> {
                    try { android.provider.DocumentsContract.deleteDocument(getContentResolver(), doc); } catch (Exception ignored) { }
                });
            } catch (Exception e) {
                showStatus(getString(R.string.status_pack_unreadable_err, String.valueOf(e.getMessage())));
            }
            return;
        }
        if (req != PICK_FOLDER || res != RESULT_OK || data == null || data.getData() == null) return;
        Uri tree = data.getData();
        setBusy(true);
        File dest = bestImportDir(this);
        importer = new GameImporter(this, dest, (file, done, total, bps) -> ui.post(() -> {
            bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
            String rate = bps > 0 ? String.format(Locale.ROOT, " (%.0f MB/s)", bps / 1e6) : "";
            showStatus(getString(R.string.progress_copying, file, done / 1e9, total / 1e9, rate));
        }));
        new Thread(() -> {
            GameImporter.Result r = importer.importTree(tree);
            ui.post(() -> {
                importer = null;
                setBusy(false);
                refresh();
                if (!r.ok || !GameImporter.installed(gameDir(this))) showStatus(r.message);
                else showStatus(getString(R.string.status_ready_to_play, r.message));
            });
        }, "import").start();
    }
}
