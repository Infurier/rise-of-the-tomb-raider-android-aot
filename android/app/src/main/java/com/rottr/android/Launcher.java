package com.rottr.android;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.hardware.input.InputManager;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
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
    private static final int PICK_FOLDER = 1, PICK_PACK = 2, PICK_DRIVER = 3, EXPORT_LOG = 4, REQ_STORAGE_PERM = 5;
    static final String PREFS = "rottrrecomp";
    static final String PREF_GAME_DATA_DIR = "game_data_dir"; // in-place external folder path (zero copy)
    static final boolean LOG = "1".equals(System.getenv("W64_LOG")); // loggers-off-v1
    static final String PREF_RES = "res_mode";     // RenderRes modes; saved 900/1080 migrate
    static final String PREF_AA = "aa_mode";       // gfx-clarity-v1 off | fxaa | smaa, default smaa
    static final String PREF_MOTION_BLUR = "motion_blur"; // gfx-clarity-v1, default off
    static final String PREF_DOF = "depth_of_field";      // gfx-clarity-v1, default off
    static final String PREF_PRESET = "gfx_preset"; // perfplus | low | balanced | high
    static final String PREF_FPS = "fps_cap";      // 30 | 40 | 60 | 90 | 120
    static final String PREF_TOUCH = "touch_mode"; // legacy only, deleted: touch is always on
    static final String PREF_HUD = "hud_on";       // boolean, default on
    static final String PREF_PAD_POPUP = "pad_popup"; // gamepad connected popup, default on
    static final String PREF_WINFG = "winfg_x2";   // winfg-v1 Win-FG x2 frame generation, default off
    static final String PREF_UPSCALE = "upscale_mode"; // upscale-v1 off | sgsr1 | fsr1, default off
    static final String PREF_SHARPEN = "upscale_sharpen"; // low | default | high
    static final String PREF_LANG = "game_lang";   // re2-wiring-v1 Steam spelling, default english
    // ROTTR's Steam languages, exact Steam API spellings. The files must
    // be in the user's own copy; this only tells the game which to use.
    static final String[] GAME_LANGS = {"english", "french", "italian", "german",
            "spanish", "dutch", "polish", "brazilian", "russian", "japanese",
            "schinese", "tchinese", "koreana", "arabic"};
    static final String[] GAME_LANG_NAMES = {"English", "French", "Italian", "German",
            "Spanish", "Dutch", "Polish", "Portuguese (Brazil)", "Russian", "Japanese",
            "Chinese (Simplified)", "Chinese (Traditional)", "Korean", "Arabic"};
    static String upscaleMode(SharedPreferences p) {
        String m = p.getString(PREF_UPSCALE, "off");
        return "sgsr1".equals(m) || "fsr1".equals(m) ? m : "off";
    }
    static String sharpenMode(SharedPreferences p) {
        String m = p.getString(PREF_SHARPEN, "default");
        return "low".equals(m) || "high".equals(m) ? m : "default";
    }
    static String gameLang(SharedPreferences p) {
        String m = p.getString(PREF_LANG, "english");
        for (String l : GAME_LANGS) if (l.equals(m)) return m;
        return "english";
    }
    // core-only-v1: ZeroFG, graphics-compression and perf switches removed (2026-12-14).
    private TextView status, helpView, locationView, panelTitle, menuHint;
    private View footerHints, menuPanel;
    private Typeface fontMedium, fontSemi, fontLauncher;
    private float uiScale = 1f;
    private boolean enSprites = true;
    private final java.util.Map<String, android.graphics.Bitmap> iceCache = new java.util.HashMap<>();
    private ImageView headerImg, headerStrip;
    private FrameLayout headerHost;
    private LinearLayout contentPanel;
    private LinearLayout progressPanel;
    private View[] catPages;
    private int openCat = -1;
    private ProgressBar bar;
    private IceRow play, graphicsBtn, controlsBtn, exitBtn, optionsBtn, repoBtn;
    private IceRow importBtn, manualPathBtn, unlinkFolderBtn, packBtn;
    private Button cancelBtn;
    private boolean pendingPickFolder, pendingManualPath, pendingStartGame;
    private boolean permPromptedOnResume;
    // ice-launcher-v1 (was modern-launcher-v1): this screen is both the
    // Android launcher and the main menu -- one Start, ice-glass panel
    // from the approved concepts, full pad navigation.
    private final List<Button> menuButtons = new ArrayList<>();
    private final List<List<Button>> pageButtons = new ArrayList<>();
    private final java.util.Map<Button, java.util.function.IntConsumer> cyclers =
            new java.util.IdentityHashMap<>();
    private final Button[] rememberedPageFocus = new Button[4];
    private Button focusedButton;
    private boolean focusInPanel;
    private View padEditorRoot;
    private int confirmKeyDown, stickDir, lastNavDir;
    private long lastNavTime;
    private IceRow presetBtn, resBtn, aaBtn, motionBlurBtn, dofBtn, fpsBtn, winfgBtn, upscaleBtn, sharpenBtn, langBtn, hudBtn, touchBtn, drvBtn, importDrvBtn, removeDrvBtn, clearJitBtn, copyLogBtn, exportLogBtn;
    private IceRow openExpBtn, expEnabledBtn, expRamBtn, expVramBtn, expSharedBtn, expCompilerBtn, expPipeLifeBtn, expMesaBtn, expLogRtBtn, expTilerBtn, expRelaxedBtn, expDefragBtn, expChunkBtn, expResetBtn;
    private IceRow expTuAlgoBtn, expTuGmemBtn, expDxvkLogBtn, expGplBtn, expAfBtn, expLodBtn, expCdynBtn, expTessBtn, expHairBtn, expTsoBtn, expCpuGpuSyncBtn, expMaxLatBtn;
    private IceRow camModeBtn, exploreSensBtn, aimSensBtn, camSmoothBtn, pitchScaleBtn, camDzBtn, tpAccelBtn;
    private IceRow gyroModeBtn, gyroSensXBtn, gyroSensYBtn, gyroDzBtn;
    private IceRow touchPresetBtn, alwaysWeaponsBtn, aimToggleBtn, hapticBtn, tapInteractBtn;
    private UserPrefs userPrefs;
    private TextView expHintView;
    private IceRow gamepadBtn, padCustomizeBtn, padPopupBtn, resetPadBtn;
    private InputManager inputManager;
    private final InputManager.InputDeviceListener gamepadListener = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int deviceId) { updateGamepadButton(); }
        @Override public void onInputDeviceRemoved(int deviceId) { updateGamepadButton(); }
        @Override public void onInputDeviceChanged(int deviceId) { updateGamepadButton(); }
    };
    private android.os.ParcelFileDescriptor packFd;
    private GameImporter importer;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private android.media.SoundPool tapPool;
    private int iceTapId;
    private boolean iceTapLoaded;
    private long lastIceTapMs;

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

    /** True when the app can read real POSIX paths on shared storage (MANAGE_EXTERNAL_STORAGE on API 30+, READ_EXTERNAL_STORAGE on API 29). */
    static boolean hasAllFilesAccess(Activity a) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return a.checkSelfPermission(android.Manifest.permission.READ_EXTERNAL_STORAGE)
                == android.content.pm.PackageManager.PERMISSION_GRANTED;
    }

    /** Returns the user-linked in-place external folder path from SharedPreferences, or null. */
    static File savedExternalGameDir(Activity a) {
        String p = a.getSharedPreferences(PREFS, MODE_PRIVATE).getString(PREF_GAME_DATA_DIR, null);
        return (p != null && !p.trim().isEmpty()) ? new File(p.trim()) : null;
    }

    /** Returns true if dir is inside app-managed external/OBB dirs (never a user-owned external folder). */
    private static boolean isExternalLinkedDir(Activity a, File dir) {
        if (dir == null) return false;
        File saved = savedExternalGameDir(a);
        return saved != null && dir.getAbsolutePath().equals(saved.getAbsolutePath());
    }

    /** Locates installed game data: saved in-place external folder first, then legacy internal/SD/OBB fallbacks. */
    static File gameDir(Activity a) {
        File saved = savedExternalGameDir(a);
        if (saved != null && hasAllFilesAccess(a) && GameImporter.installed(saved)) {
            return saved;
        }
        for (File d : allImportDirs(a)) {
            if (GameImporter.installed(d)) return d;
        }
        for (File o : allObbDirs(a)) {
            if (GameImporter.installed(o)) return o;
        }
        return bestImportDir(a);
    }

    /** saves=private-v1: real app-private internal storage (data/data),
     *  NOT Android/media FUSE. Device log 2026-12-14: the main thread froze
     *  ~5 s in Steam RemoteStorage #19 doing directory work on the media
     *  saves folder at Continue/New Game click. The user does not need to
     *  pull saves out, so saves/profile/RemoteStorage all live here now;
     *  existing saves are migrated once (migrateSavesToPrivate) and the
     *  originals stay untouched as backup. In-place updates keep this
     *  directory; uninstalling the app deletes it. Clear AOT Cache only
     *  touches userDir caches, never this. */
    static File saveDir(Activity a) {
        File s = new File(a.getFilesDir(), "saves");
        s.mkdirs();
        return s;
    }

    /** Every place a previous build may have written saves. */
    @SuppressWarnings("deprecation")
    private static List<File> legacySaveDirs(Activity a) {
        List<File> out = new ArrayList<>();
        File[] media = a.getExternalMediaDirs();
        if (media != null) for (File m : media) if (m != null) out.add(new File(m, "saves"));
        out.add(new File(userDir(a), "steam_saves"));
        out.add(new File(userDir(a), "C/Users/Player/Documents/Rise of the Tomb Raider"));
        return out;
    }

    static File userDir(Activity a) { return new File(a.getExternalFilesDir(null), "user"); }
    static File jitCacheDir(Activity a) { return new File(userDir(a), "jit_cache"); }
    /** The runtime's actual AOT code cache (w64_jit.c). jit_cache is the
     *  seeded-bundle directory; size and clear must cover both. */
    static File aotCacheDir(Activity a) { return new File(userDir(a), "aot_cache"); }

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
        // gfx-clarity-v1: the old default was inverted (non-low-RAM got
        // the 960-wide mode, low-RAM big panels got 1920-wide).
        // Conservative and proven now; saved prefs are unaffected.
        return isLowRamDevice() ? "540" : "720";
    }

    /** Real landscape panel pixels {w, h}, shared by label and game. */
    static int[] panelSize(android.app.Activity a) {
        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        a.getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        return new int[]{Math.max(dm.widthPixels, dm.heightPixels),
                Math.min(dm.widthPixels, dm.heightPixels)};
    }

    /** Saved/default mode mapped onto this panel (RenderRes). */
    private String currentResMode(SharedPreferences p) {
        int[] panel = panelSize(this);
        return RenderRes.effectiveMode(p.getString(PREF_RES, defaultRes()), panel[0], panel[1]);
    }

    static String aaMode(SharedPreferences p) {
        String aa = p.getString(PREF_AA, "smaa");
        return "off".equals(aa) || "fxaa".equals(aa) ? aa : "smaa";
    }

    private void updateSettingButtons() {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);

        String preset = p.getString(PREF_PRESET, defaultPreset());
        int pStr = R.string.preset_low;
        if ("perfplus".equals(preset)) pStr = R.string.preset_perfplus;
        else if ("balanced".equals(preset)) pStr = R.string.preset_balanced;
        else if ("high".equals(preset)) pStr = R.string.preset_high;
        presetBtn.setText(getString(R.string.setting_preset, getString(pStr)));
        presetBtn.valueText = getString(pStr);
        // gfx-clarity-v1: preset labels carry no AA claim any more (the
        // Anti-Aliasing row owns it), so the old value sprites are wrong
        // and the value is live text.
        presetBtn.valueSprite = null;
        presetBtn.liveValue = true;

        // Actual render pixels for this panel, from the same RenderRes
        // the game launches with. No fictional "720p" for 1280x592.
        int[] panel = panelSize(this);
        String res = currentResMode(p);
        int[] rs = RenderRes.renderSize(res, panel[0], panel[1]);
        String resLabel = ("native".equals(res) ? getString(R.string.res_native) + " " : "")
                + rs[0] + "\u00d7" + rs[1];
        resBtn.setText(getString(R.string.setting_res, resLabel));
        resBtn.valueText = resLabel;
        resBtn.valueSprite = null;
        resBtn.liveValue = true;

        if (aaBtn != null) {
            String aa = aaMode(p);
            String aaLabel = getString("off".equals(aa) ? R.string.hud_off
                    : "fxaa".equals(aa) ? R.string.aa_fxaa : R.string.aa_smaa);
            aaBtn.setText(getString(R.string.setting_aa, aaLabel));
            aaBtn.valueText = aaLabel;
            aaBtn.valueSprite = null;
            aaBtn.liveValue = true;
        }
        if (motionBlurBtn != null) {
            boolean mb = p.getBoolean(PREF_MOTION_BLUR, false);
            motionBlurBtn.setText(getString(R.string.setting_motion_blur,
                    getString(mb ? R.string.hud_on : R.string.hud_off)));
            motionBlurBtn.valueText = getString(mb ? R.string.hud_on : R.string.hud_off);
            motionBlurBtn.valueSprite = mb ? "val_on" : "val_off";
        }
        if (dofBtn != null) {
            boolean dof = p.getBoolean(PREF_DOF, false);
            dofBtn.setText(getString(R.string.setting_dof,
                    getString(dof ? R.string.hud_on : R.string.hud_off)));
            dofBtn.valueText = getString(dof ? R.string.hud_on : R.string.hud_off);
            dofBtn.valueSprite = dof ? "val_on" : "val_off";
        }

        int fps = p.getInt(PREF_FPS, defaultFps());
        fpsBtn.setText(getString(R.string.setting_fps, getString(
                fps == 30 ? R.string.fps_30 : fps == 40 ? R.string.fps_40 : fps == 90 ? R.string.fps_90
                        : fps == 120 ? R.string.fps_120 : R.string.fps_60)));
        fpsBtn.valueText = getString(fps == 30 ? R.string.fps_30 : fps == 40 ? R.string.fps_40 : fps == 90 ? R.string.fps_90
                : fps == 120 ? R.string.fps_120 : R.string.fps_60);
        fpsBtn.valueSprite = "val_fps_" + (fps == 30 || fps == 90 || fps == 120 ? fps : 60);
        if (winfgBtn != null) {
            boolean fg = p.getBoolean(PREF_WINFG, false);
            winfgBtn.setText(getString(R.string.setting_winfg, getString(fg ? R.string.hud_on : R.string.hud_off)));
            winfgBtn.valueText = getString(fg ? R.string.hud_on : R.string.hud_off);
            winfgBtn.valueSprite = fg ? "val_on" : "val_off";
        }
        if (upscaleBtn != null) {
            // upscale-v1: spatial FSR1/SGSR1 only. No FSR2/FSR3 row: this
            // runtime has no motion vectors, identified depth, camera
            // jitter or near/far/FOV, so a temporal label would be fake.
            String up = upscaleMode(p);
            String upLabel = getString("sgsr1".equals(up) ? R.string.upscale_sgsr1
                    : "fsr1".equals(up) ? R.string.upscale_fsr1 : R.string.hud_off);
            upscaleBtn.setText(getString(R.string.setting_upscale, upLabel));
            upscaleBtn.valueText = upLabel;
            upscaleBtn.valueSprite = null;
            upscaleBtn.liveValue = true;
        }
        if (sharpenBtn != null) {
            String sh = sharpenMode(p);
            String shLabel = getString("low".equals(sh) ? R.string.sharpen_low
                    : "high".equals(sh) ? R.string.sharpen_high : R.string.sharpen_default);
            sharpenBtn.setText(getString(R.string.setting_sharpen, shLabel));
            sharpenBtn.valueText = shLabel;
            sharpenBtn.valueSprite = null;
            sharpenBtn.liveValue = true;
        }
        if (langBtn != null) {
            String name = GAME_LANG_NAMES[java.util.Arrays.asList(GAME_LANGS).indexOf(gameLang(p))];
            langBtn.setText(getString(R.string.setting_language, name));
            langBtn.valueText = name;
            langBtn.valueSprite = null;
            langBtn.liveValue = true;
        }
        if (hudBtn != null) {
            boolean hud = p.getBoolean(PREF_HUD, true);
            hudBtn.setText(getString(R.string.setting_hud, getString(hud ? R.string.hud_on : R.string.hud_off)));
            hudBtn.valueText = getString(hud ? R.string.hud_on : R.string.hud_off);
            hudBtn.valueSprite = hud ? "val_on" : "val_off";
        }

        // Same row/design, honest fixed value: no Auto/Off exists anymore.
        touchBtn.setText(getString(R.string.setting_touch, getString(R.string.touch_on)));
        touchBtn.valueText = getString(R.string.touch_on);
        touchBtn.valueSprite = "val_always_on";

        if (padPopupBtn != null) {
            boolean popup = p.getBoolean(PREF_PAD_POPUP, true);
            padPopupBtn.setText(getString(R.string.setting_pad_popup, getString(popup ? R.string.hud_on : R.string.hud_off)));
            padPopupBtn.valueText = getString(popup ? R.string.hud_on : R.string.hud_off);
            padPopupBtn.valueSprite = popup ? "toggle_on" : "toggle_off";
        }
        updateGamepadButton();

        drvBtn.setText(getString(R.string.setting_driver, driverLabel(p)));
        drvBtn.valueText = driverLabel(p);
        VulkanDriverManager.CustomDriver selCustom = VulkanDriverManager.findSelected(this, p);
        String drvMode = p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
        // Custom driver names are unknown dynamic text: live Noto, no sprite.
        drvBtn.valueSprite = selCustom != null ? null
                : "turnip".equals(drvMode) ? "val_drv_turnip"
                : "system".equals(drvMode) ? "val_drv_system" : "val_auto";
        for (IceRow r : new IceRow[]{presetBtn, resBtn, aaBtn, motionBlurBtn, dofBtn, fpsBtn, winfgBtn, upscaleBtn, sharpenBtn, langBtn, hudBtn, touchBtn, padPopupBtn, drvBtn}) {
            if (r != null) r.invalidate();
        }
        removeDrvBtn.setVisibility(selCustom != null ? View.VISIBLE : View.GONE);
        if (unlinkFolderBtn != null) {
            unlinkFolderBtn.setVisibility(savedExternalGameDir(this) != null ? View.VISIBLE : View.GONE);
        }
        updateExperimentalButtons();
        ensureValidFocus();
    }

    private UserPrefs prefsFile() {
        if (userPrefs == null) userPrefs = UserPrefs.load(UserPrefs.fileIn(userDir(this)));
        return userPrefs;
    }

    private void reloadUserPrefs() {
        userPrefs = UserPrefs.load(UserPrefs.fileIn(userDir(this)));
    }

    private void saveUserPrefs() {
        if (userPrefs != null) userPrefs.save(UserPrefs.fileIn(userDir(this)));
        updateExperimentalButtons();
    }

    private void updateExperimentalButtons() {
        if (expEnabledBtn == null) return;
        UserPrefs up = prefsFile();
        String onOff = getString(up.experimentalEnabled ? R.string.hud_on : R.string.hud_off);
        expEnabledBtn.valueText = onOff;
        expEnabledBtn.valueSprite = up.experimentalEnabled ? "val_on" : "val_off";
        expEnabledBtn.setText(getString(R.string.label_exp_enabled) + ": " + onOff);

        String ramLbl = "auto".equals(up.ramProfile) ? getString(R.string.exp_auto) : up.ramProfile.toUpperCase(Locale.ROOT);
        expRamBtn.valueText = ramLbl;
        expRamBtn.valueSprite = null;
        expRamBtn.liveValue = true;
        expRamBtn.setText(getString(R.string.label_exp_ram) + ": " + ramLbl);

        String vramLbl = "auto".equals(up.maxDeviceMemoryMB) ? getString(R.string.exp_auto) : up.maxDeviceMemoryMB + " MB";
        expVramBtn.valueText = vramLbl;
        expVramBtn.valueSprite = null;
        expVramBtn.liveValue = true;
        expVramBtn.setText(getString(R.string.label_exp_vram) + ": " + vramLbl);

        String shLbl = "auto".equals(up.maxSharedMemoryMB) ? getString(R.string.exp_auto) : up.maxSharedMemoryMB + " MB";
        expSharedBtn.valueText = shLbl;
        expSharedBtn.valueSprite = null;
        expSharedBtn.liveValue = true;
        expSharedBtn.setText(getString(R.string.label_exp_shared) + ": " + shLbl);

        String ctLbl = "auto".equals(up.compilerThreads) ? getString(R.string.exp_auto) : up.compilerThreads;
        expCompilerBtn.valueText = ctLbl;
        expCompilerBtn.valueSprite = null;
        expCompilerBtn.liveValue = true;
        expCompilerBtn.setText(getString(R.string.label_exp_compiler) + ": " + ctLbl);

        String plLbl = getString(up.trackPipelineLifetime ? R.string.hud_on : R.string.hud_off);
        expPipeLifeBtn.valueText = plLbl;
        expPipeLifeBtn.valueSprite = up.trackPipelineLifetime ? "val_on" : "val_off";
        expPipeLifeBtn.setText(getString(R.string.label_exp_pipe_life) + ": " + plLbl);

        String mcLbl = up.mesaShaderCacheMB + " MB";
        expMesaBtn.valueText = mcLbl;
        expMesaBtn.valueSprite = null;
        expMesaBtn.liveValue = true;
        expMesaBtn.setText(getString(R.string.label_exp_mesa) + ": " + mcLbl);

        String rtLbl = getString(up.logRenderTargets ? R.string.hud_on : R.string.hud_off);
        expLogRtBtn.valueText = rtLbl;
        expLogRtBtn.valueSprite = up.logRenderTargets ? "val_on" : "val_off";
        expLogRtBtn.setText(getString(R.string.label_exp_log_rt) + ": " + rtLbl);

        String tilLbl = "auto".equals(up.tilerMode) ? getString(R.string.exp_auto)
                : getString("on".equals(up.tilerMode) ? R.string.hud_on : R.string.hud_off);
        expTilerBtn.valueText = tilLbl;
        expTilerBtn.valueSprite = null;
        expTilerBtn.liveValue = true;
        expTilerBtn.setText(getString(R.string.label_exp_tiler) + ": " + tilLbl);

        String relLbl = getString(up.relaxedGraphicsBarriers ? R.string.hud_on : R.string.hud_off);
        expRelaxedBtn.valueText = relLbl;
        expRelaxedBtn.valueSprite = up.relaxedGraphicsBarriers ? "val_on" : "val_off";
        expRelaxedBtn.setText(getString(R.string.label_exp_relaxed) + ": " + relLbl);

        String defLbl = "auto".equals(up.memoryDefrag) ? getString(R.string.exp_auto)
                : getString("on".equals(up.memoryDefrag) ? R.string.hud_on : R.string.hud_off);
        expDefragBtn.valueText = defLbl;
        expDefragBtn.valueSprite = null;
        expDefragBtn.liveValue = true;
        expDefragBtn.setText(getString(R.string.label_exp_defrag) + ": " + defLbl);

        String chkLbl = "auto".equals(up.dxvkChunkSizeMB) ? getString(R.string.exp_auto) : up.dxvkChunkSizeMB + " MB";
        expChunkBtn.valueText = chkLbl;
        expChunkBtn.valueSprite = null;
        expChunkBtn.liveValue = true;
        expChunkBtn.setText(getString(R.string.label_exp_chunk) + ": " + chkLbl);

        expTuAlgoBtn.valueText = up.tuAutotuneAlgo;
        expTuAlgoBtn.valueSprite = null;
        expTuAlgoBtn.liveValue = true;
        expTuAlgoBtn.setText(getString(R.string.label_exp_tu_algo) + ": " + up.tuAutotuneAlgo);

        String tgLbl = getString(up.tuDebugGmem ? R.string.hud_on : R.string.hud_off);
        expTuGmemBtn.valueText = tgLbl;
        expTuGmemBtn.valueSprite = up.tuDebugGmem ? "val_on" : "val_off";
        expTuGmemBtn.setText(getString(R.string.label_exp_tu_gmem) + ": " + tgLbl);

        String dlLbl = getString(up.dxvkLogInfo ? R.string.hud_on : R.string.hud_off);
        expDxvkLogBtn.valueText = dlLbl;
        expDxvkLogBtn.valueSprite = up.dxvkLogInfo ? "val_on" : "val_off";
        expDxvkLogBtn.setText(getString(R.string.label_exp_dxvk_log) + ": " + dlLbl);

        String gplLbl = "auto".equals(up.dxvkGpl) ? getString(R.string.exp_auto)
                : getString("on".equals(up.dxvkGpl) ? R.string.hud_on : R.string.hud_off);
        expGplBtn.valueText = gplLbl;
        expGplBtn.valueSprite = null;
        expGplBtn.liveValue = true;
        expGplBtn.setText(getString(R.string.label_exp_gpl) + ": " + gplLbl);

        String afLbl = "auto".equals(up.samplerAnisotropy) ? getString(R.string.exp_auto) : up.samplerAnisotropy + "x";
        expAfBtn.valueText = afLbl;
        expAfBtn.valueSprite = null;
        expAfBtn.liveValue = true;
        expAfBtn.setText(getString(R.string.label_exp_af) + ": " + afLbl);

        expLodBtn.valueText = up.samplerLodBias;
        expLodBtn.valueSprite = null;
        expLodBtn.liveValue = true;
        expLodBtn.setText(getString(R.string.label_exp_lod) + ": " + up.samplerLodBias);

        String cdLbl = "off".equals(up.cachedDynamicResources) ? getString(R.string.hud_off) : up.cachedDynamicResources;
        expCdynBtn.valueText = cdLbl;
        expCdynBtn.valueSprite = null;
        expCdynBtn.liveValue = true;
        expCdynBtn.setText(getString(R.string.label_exp_cdyn) + ": " + cdLbl);

        String tsLbl = getString(up.allowTessellation ? R.string.hud_on : R.string.hud_off);
        expTessBtn.valueText = tsLbl;
        expTessBtn.valueSprite = up.allowTessellation ? "val_on" : "val_off";
        expTessBtn.setText(getString(R.string.label_exp_tess) + ": " + tsLbl);

        String hrLbl = getString(up.allowPureHair ? R.string.hud_on : R.string.hud_off);
        expHairBtn.valueText = hrLbl;
        expHairBtn.valueSprite = up.allowPureHair ? "val_on" : "val_off";
        expHairBtn.setText(getString(R.string.label_exp_hair) + ": " + hrLbl);

        String tsoLbl = "3".equals(up.tsoMode) ? "t3 (Strict)" : "2".equals(up.tsoMode) ? "t2 (Store-Rel)" : "t1 (Smart)";
        expTsoBtn.valueText = tsoLbl;
        expTsoBtn.valueSprite = null;
        expTsoBtn.liveValue = true;
        expTsoBtn.setText(getString(R.string.label_exp_tso) + ": " + tsoLbl);

        String csLbl = getString(up.cpuGpuSync ? R.string.hud_on : R.string.hud_off);
        expCpuGpuSyncBtn.valueText = csLbl;
        expCpuGpuSyncBtn.valueSprite = up.cpuGpuSync ? "val_on" : "val_off";
        expCpuGpuSyncBtn.setText(getString(R.string.label_exp_cpu_gpu_sync) + ": " + csLbl);

        String mlLbl = "auto".equals(up.maxFrameLatency) ? getString(R.string.exp_auto) : up.maxFrameLatency;
        expMaxLatBtn.valueText = mlLbl;
        expMaxLatBtn.valueSprite = null;
        expMaxLatBtn.liveValue = true;
        expMaxLatBtn.setText(getString(R.string.label_exp_max_lat) + ": " + mlLbl);

        float alpha = up.experimentalEnabled ? 1f : 0.55f;
        for (IceRow r : new IceRow[]{expRamBtn, expVramBtn, expSharedBtn, expCompilerBtn, expPipeLifeBtn, expMesaBtn, expLogRtBtn, expTilerBtn, expRelaxedBtn, expDefragBtn, expChunkBtn, expTuAlgoBtn, expTuGmemBtn, expDxvkLogBtn, expGplBtn, expAfBtn, expLodBtn, expCdynBtn, expTessBtn, expHairBtn, expTsoBtn, expCpuGpuSyncBtn, expMaxLatBtn}) {
            r.setAlpha(alpha);
            r.invalidate();
        }
        expEnabledBtn.invalidate();
        if (camModeBtn != null) {
            boolean tp = "mouse_trackpad".equals(up.cameraMode);
            String cmLbl = getString(tp ? R.string.cam_mode_trackpad : R.string.cam_mode_stick);
            camModeBtn.valueText = cmLbl;
            camModeBtn.valueSprite = null;
            camModeBtn.liveValue = true;
            camModeBtn.setText(getString(R.string.label_cam_mode) + ": " + cmLbl);
            camModeBtn.invalidate();

            String esLbl = String.format(Locale.ROOT, "%.2fx", up.exploreSensitivity);
            exploreSensBtn.valueText = esLbl;
            exploreSensBtn.valueSprite = null;
            exploreSensBtn.liveValue = true;
            exploreSensBtn.setText(getString(R.string.label_explore_sens) + ": " + esLbl);
            exploreSensBtn.setAlpha(tp ? 1f : 0.55f);
            exploreSensBtn.invalidate();

            String asLbl = String.format(Locale.ROOT, "%.2fx", up.aimSensitivity);
            aimSensBtn.valueText = asLbl;
            aimSensBtn.valueSprite = null;
            aimSensBtn.liveValue = true;
            aimSensBtn.setText(getString(R.string.label_aim_sens) + ": " + asLbl);
            aimSensBtn.setAlpha(tp ? 1f : 0.55f);
            aimSensBtn.invalidate();

            String smLbl = up.cameraSmooth <= 0.01f ? getString(R.string.cam_smooth_raw)
                    : up.cameraSmooth <= 0.45f ? getString(R.string.cam_smooth_light)
                    : getString(R.string.cam_smooth_cinematic);
            camSmoothBtn.valueText = smLbl;
            camSmoothBtn.valueSprite = null;
            camSmoothBtn.liveValue = true;
            camSmoothBtn.setText(getString(R.string.label_cam_smooth) + ": " + smLbl);
            camSmoothBtn.setAlpha(tp ? 1f : 0.55f);
            camSmoothBtn.invalidate();

            String psLbl = String.format(Locale.ROOT, "%.2fx", up.cameraPitchScale);
            pitchScaleBtn.valueText = psLbl;
            pitchScaleBtn.valueSprite = null;
            pitchScaleBtn.liveValue = true;
            pitchScaleBtn.setText(getString(R.string.label_pitch_scale) + ": " + psLbl);
            pitchScaleBtn.setAlpha(tp ? 1f : 0.55f);
            pitchScaleBtn.invalidate();

            String dzLbl = String.format(Locale.ROOT, "%.2f dp", up.cameraDeadzoneDp);
            camDzBtn.valueText = dzLbl;
            camDzBtn.valueSprite = null;
            camDzBtn.liveValue = true;
            camDzBtn.setText(getString(R.string.label_cam_dz) + ": " + dzLbl);
            camDzBtn.setAlpha(tp ? 1f : 0.55f);
            camDzBtn.invalidate();

            String acLbl = up.trackpadAccel <= 0.01f ? getString(R.string.hud_off)
                    : String.format(Locale.ROOT, "%.2f", up.trackpadAccel);
            tpAccelBtn.valueText = acLbl;
            tpAccelBtn.valueSprite = null;
            tpAccelBtn.liveValue = true;
            tpAccelBtn.setText(getString(R.string.label_tp_accel) + ": " + acLbl);
            tpAccelBtn.setAlpha(tp ? 1f : 0.55f);
            tpAccelBtn.invalidate();

            boolean gyroOn = !"off".equals(up.gyroMode);
            String gmLbl = getString("aim".equals(up.gyroMode) ? R.string.gyro_aim
                    : "always".equals(up.gyroMode) ? R.string.gyro_always : R.string.gyro_off);
            gyroModeBtn.valueText = gmLbl;
            gyroModeBtn.valueSprite = null;
            gyroModeBtn.liveValue = true;
            gyroModeBtn.setText(getString(R.string.label_gyro_mode) + ": " + gmLbl);
            gyroModeBtn.invalidate();

            String gxLbl = String.format(Locale.ROOT, "%.2fx", up.gyroSensX);
            gyroSensXBtn.valueText = gxLbl;
            gyroSensXBtn.valueSprite = null;
            gyroSensXBtn.liveValue = true;
            gyroSensXBtn.setText(getString(R.string.label_gyro_sens_x) + ": " + gxLbl);
            gyroSensXBtn.setAlpha(gyroOn ? 1f : 0.55f);
            gyroSensXBtn.invalidate();

            String gyLbl = String.format(Locale.ROOT, "%.2fx", up.gyroSensY);
            gyroSensYBtn.valueText = gyLbl;
            gyroSensYBtn.valueSprite = null;
            gyroSensYBtn.liveValue = true;
            gyroSensYBtn.setText(getString(R.string.label_gyro_sens_y) + ": " + gyLbl);
            gyroSensYBtn.setAlpha(gyroOn ? 1f : 0.55f);
            gyroSensYBtn.invalidate();

            String gdLbl = String.format(Locale.ROOT, "%.4f", up.gyroDeadzone);
            gyroDzBtn.valueText = gdLbl;
            gyroDzBtn.valueSprite = null;
            gyroDzBtn.liveValue = true;
            gyroDzBtn.setText(getString(R.string.label_gyro_dz) + ": " + gdLbl);
            gyroDzBtn.setAlpha(gyroOn ? 1f : 0.55f);
            gyroDzBtn.invalidate();

            String tpLbl = getString("claw_3f".equals(up.touchPreset) ? R.string.preset_touch_claw3f : R.string.preset_touch_default);
            touchPresetBtn.valueText = tpLbl;
            touchPresetBtn.valueSprite = null;
            touchPresetBtn.liveValue = true;
            touchPresetBtn.setText(getString(R.string.label_touch_preset) + ": " + tpLbl);
            touchPresetBtn.invalidate();

            String awLbl = getString(up.alwaysShowWeapons ? R.string.hud_on : R.string.hud_off);
            alwaysWeaponsBtn.valueText = awLbl;
            alwaysWeaponsBtn.valueSprite = up.alwaysShowWeapons ? "val_on" : "val_off";
            alwaysWeaponsBtn.setText(getString(R.string.label_always_weapons) + ": " + awLbl);
            alwaysWeaponsBtn.invalidate();

            String atLbl = getString(up.aimToggle ? R.string.aim_mode_toggle : R.string.aim_mode_hold);
            aimToggleBtn.valueText = atLbl;
            aimToggleBtn.valueSprite = null;
            aimToggleBtn.liveValue = true;
            aimToggleBtn.setText(getString(R.string.label_aim_toggle) + ": " + atLbl);
            aimToggleBtn.invalidate();

            String hpLbl = up.touchHapticStrength <= 0.01f ? getString(R.string.hud_off)
                    : String.format(Locale.ROOT, "%d%%", Math.round(up.touchHapticStrength * 100));
            hapticBtn.valueText = hpLbl;
            hapticBtn.valueSprite = null;
            hapticBtn.liveValue = true;
            hapticBtn.setText(getString(R.string.label_touch_haptic) + ": " + hpLbl);
            hapticBtn.invalidate();

            String tiLbl = getString(up.tapAnywhereInteract ? R.string.hud_on : R.string.hud_off);
            tapInteractBtn.valueText = tiLbl;
            tapInteractBtn.valueSprite = up.tapAnywhereInteract ? "val_on" : "val_off";
            tapInteractBtn.setText(getString(R.string.label_tap_interact) + ": " + tiLbl);
            tapInteractBtn.invalidate();
        }
        if (expHintView != null) {
            expHintView.setText(getString(R.string.exp_hint, UserPrefs.fileIn(userDir(this)).getAbsolutePath()));
        }
    }

    /** Gamepad management status: connected hardware pad name(s), live-updated. */
    private void updateGamepadButton() {
        List<InputDevice> pads = PadView.realGamepads();
        if (gamepadBtn == null) return;
        if (pads.isEmpty()) {
            gamepadBtn.setText(getString(R.string.setting_gamepad, getString(R.string.gamepad_none)));
            gamepadBtn.valueText = getString(R.string.gamepad_none);
        } else {
            String name = PadView.gamepadName(pads.get(0));
            if (name == null) name = getString(R.string.gamepad_generic);
            if (pads.size() > 1) name = getString(R.string.gamepad_plus_more, name, pads.size() - 1);
            gamepadBtn.setText(getString(R.string.setting_gamepad, name));
            gamepadBtn.valueText = name;
        }
        gamepadBtn.invalidate();
    }

    // Settings cyclers. dir is +1 (tap / A / Right) or -1 (Left); values
    // and wrap-around are the old tap cycles, so touch is unchanged.
    private void cycleStringPref(String key, String def, String[] values, int dir) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        int i = java.util.Arrays.asList(values).indexOf(p.getString(key, def));
        String next = values[i < 0 ? 0 : Math.floorMod(i + dir, values.length)];
        p.edit().putString(key, next).apply();
        updateSettingButtons();
    }

    private void cyclePreset(int dir) {
        cycleStringPref(PREF_PRESET, defaultPreset(), new String[]{"perfplus", "low", "balanced", "high"}, dir);
    }

    private void cycleRes(int dir) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        int[] panel = panelSize(this);
        String[] modes = RenderRes.resModes(panel[0], panel[1]);
        int i = java.util.Arrays.asList(modes).indexOf(currentResMode(p));
        p.edit().putString(PREF_RES,
                modes[i < 0 ? 0 : Math.floorMod(i + dir, modes.length)]).apply();
        updateSettingButtons();
    }

    private void cycleAa(int dir) {
        // Authoritative AA: Off/FXAA/SMAA only. ROTTR has no TAA and the
        // SSAAQuality enum is unproven, so SSAA is not offered or guessed
        // (direct higher render resolution beats it here anyway).
        cycleStringPref(PREF_AA, "smaa", new String[]{"off", "fxaa", "smaa"}, dir);
    }

    private void cycleUpscale(int dir) {
        cycleStringPref(PREF_UPSCALE, "off", new String[]{"off", "sgsr1", "fsr1"}, dir);
    }

    private void cycleSharpen(int dir) {
        cycleStringPref(PREF_SHARPEN, "default", new String[]{"low", "default", "high"}, dir);
    }

    private void cycleLang(int dir) {
        cycleStringPref(PREF_LANG, "english", GAME_LANGS, dir);
    }

    private void cycleFps(int dir) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        int[] values = {30, 40, 60, 90, 120};
        int cur = p.getInt(PREF_FPS, defaultFps());
        int i = -1;
        for (int k = 0; k < values.length; k++) if (values[k] == cur) i = k;
        p.edit().putInt(PREF_FPS, values[i < 0 ? 0 : Math.floorMod(i + dir, values.length)]).apply();
        updateSettingButtons();
    }

    private void togglePref(String key, boolean def) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        p.edit().putBoolean(key, !p.getBoolean(key, def)).apply();
        updateSettingButtons();
    }

    private void cycleDriver(int dir) {
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        List<String> modes = new ArrayList<>();
        modes.add("auto");
        modes.add("turnip");
        modes.add("system");
        for (VulkanDriverManager.CustomDriver d : VulkanDriverManager.list(this)) {
            modes.add("custom:" + d.id);
        }
        int idx = modes.indexOf(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
        String next = modes.get(idx < 0 ? 0 : Math.floorMod(idx + dir, modes.size()));
        p.edit().putString(VulkanDriverManager.PREF_DRIVER_MODE, next).apply();
        updateSettingButtons();
    }

    private void updateJitCacheButton() {
        if (clearJitBtn == null) return;
        File u = userDir(this);
        long bytes = dirSize(aotCacheDir(this))
                + dirSize(jitCacheDir(this))
                + dirSize(new File(u, "dxvk_cache"))
                + dirSize(new File(u, "mesa_cache"))
                + dirSize(new File(getCacheDir(), "mesa_cache"))
                + dirSize(new File(u, "app_process64.dxvk-cache"))
                + dirSize(new File(u, "vk_pipeline.cache"));
        String sz = bytes <= 0L
                ? getString(R.string.status_jit_cache_empty)
                : String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
        clearJitBtn.setText(getString(R.string.btn_clear_jit_cache, sz));
        clearJitBtn.valueText = sz;
        clearJitBtn.invalidate();
        clearJitBtn.setEnabled(bytes > 0L);
        ensureValidFocus();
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
          .append(hasAot ? ", ARM64 AOT-only rottrjit-v6" : ", AOT-only rottrjit-v6").append(")\n");
        sb.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
          .append(" (Android ").append(Build.VERSION.RELEASE).append(" / API ").append(Build.VERSION.SDK_INT);
        if (Build.VERSION.SDK_INT >= 31 && Build.SOC_MODEL != null && !Build.SOC_MODEL.isEmpty()) {
            sb.append(" / SoC ").append(Build.SOC_MODEL);
        }
        sb.append(")\n");
        int[] diagPanel = panelSize(this);
        String diagRes = currentResMode(p);
        int[] diagRs = RenderRes.renderSize(diagRes, diagPanel[0], diagPanel[1]);
        sb.append("Launcher Settings: res=").append(diagRes)
          .append(" render=").append(diagRs[0]).append('x').append(diagRs[1])
          .append(" panel=").append(diagPanel[0]).append('x').append(diagPanel[1])
          .append(" gfx-clarity-v1 aa=").append(aaMode(p))
          .append(" motionblur=").append(p.getBoolean(PREF_MOTION_BLUR, false) ? 1 : 0)
          .append(" dof=").append(p.getBoolean(PREF_DOF, false) ? 1 : 0)
          .append(" preset=").append(p.getString(PREF_PRESET, defaultPreset()))
          .append(" fps=").append(p.getInt(PREF_FPS, defaultFps()))
          .append(" winfg-v1=").append(p.getBoolean(PREF_WINFG, false) ? "x2" : "off")
          .append(" upscale-v1=").append(upscaleMode(p))
          .append(" sharpen=").append(sharpenMode(p))
          .append(" re2-wiring-v1 lang=").append(gameLang(p))
          .append(" driver=").append(p.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"))
          .append(" touch=always-on")
          .append(" pad_popup=").append(p.getBoolean(PREF_PAD_POPUP, true))
          .append(" core=core-only-v1 load=load-v1 hang=hang-v2\n");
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
        sb.append("Menu: ice-launcher-v2 pad-nav=1 aot-cache-clear=1 launcher-font=teko-600 loaded=")
          .append(fontLauncher != null ? "1" : "0-fallback-sprites").append('\n');
        sb.append("Touch: native-touch-v2 always-on=1 ice-hud=1 ice-popup=1 ice-tap=1 states=nav,game,weapon,aim prompt-badges=1 touch-gamepad-hide-v1 external-pad-hides-touch=1 uinput-xiaomi-kept=1 skip-v2 movie-only=1 corner-hold-back=1 stretch=off-deliberate\n");
        sb.append("TouchEditor: ").append(PadView.touchEditorDiagnostic(p)).append('\n');
        sb.append("GameDir: ").append(gameDir(this).getAbsolutePath()).append('\n');
        sb.append("Saves: saves=private-v1 ").append(saveDir(this).getAbsolutePath()).append('\n');
        String mig = readSmallFile(new File(getFilesDir(), ".saves_private_v1_report"));
        sb.append("SaveMigration: ").append(mig.isEmpty() ? "(not run yet)" : mig).append('\n');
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
            // Tail, not the first 4 KB: the failure is at the end.
            sb.append("\n--- stderr (tail) ---\n");
            appendTailFiltered(sb, errFile, 64L * 1024L, "copy-log");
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

    /** Export straight to Download via MediaStore (no permission, and the
     *  one folder the user can always reach); if that insert/write fails
     *  for any reason, fall back to the system file picker. */
    private void exportRuntimeLog() {
        String ts = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new java.util.Date());
        String name = "rottr-log-" + ts + ".txt";
        new Thread(() -> {
            byte[] payload = buildExportLog().getBytes(StandardCharsets.UTF_8);
            Uri uri = null;
            try {
                android.content.ContentValues values = new android.content.ContentValues();
                values.put(android.provider.MediaStore.Downloads.DISPLAY_NAME, name);
                values.put(android.provider.MediaStore.Downloads.MIME_TYPE, "text/plain");
                values.put(android.provider.MediaStore.Downloads.RELATIVE_PATH,
                        Environment.DIRECTORY_DOWNLOADS);
                values.put(android.provider.MediaStore.Downloads.IS_PENDING, 1);
                uri = getContentResolver().insert(
                        android.provider.MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri == null) throw new java.io.IOException("MediaStore insert returned null");
                try (java.io.OutputStream os = getContentResolver().openOutputStream(uri, "wt")) {
                    if (os == null) throw new java.io.IOException("openOutputStream returned null");
                    os.write(payload);
                    os.flush();
                }
                android.content.ContentValues done = new android.content.ContentValues();
                done.put(android.provider.MediaStore.Downloads.IS_PENDING, 0);
                getContentResolver().update(uri, done, null, null);
                int kb = Math.max(1, (payload.length + 1023) / 1024);
                ui.post(() -> showStatus(getString(R.string.status_log_downloaded, name, kb)));
            } catch (Exception e) {
                if (uri != null) {
                    try { getContentResolver().delete(uri, null, null); } catch (Exception ignored) { }
                }
                ui.post(() -> exportRuntimeLogViaPicker(name));
            }
        }, "log-export").start();
    }

    private void exportRuntimeLogViaPicker(String name) {
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, name);
        try {
            startActivityForResult(i, EXPORT_LOG);
        } catch (Exception e) {
            showStatus(getString(R.string.status_log_export_failed, String.valueOf(e.getMessage())));
        }
    }

    // ---- ice-launcher-v2: the approved concepts themselves ----
    // v1 redrew the concepts with flat Canvas shapes and Rajdhani, and the
    // font visibly changed. v2 uses the concept images directly (see
    // tools/make_ice_launcher_assets.py): the real ice-glass panel and
    // frosted focus row, perspective-straightened and 9-sliced; the exact
    // label, header, icon, chevron, toggle and hint sprites keyed out of
    // the four approved concepts; matched lettering sprites only for
    // finite values the concepts never show (Low, 540p, 120 FPS, ...).
    // Only unknown dynamic text (gamepad name, custom driver, cache size,
    // paths, log status) is live text, in bundled Noto Sans -- the
    // humanist sans the concepts are actually lettered in, never the
    // Android default. No [ < value > ] brackets: values sit right with
    // the concept chevrons. Non-English locales draw the same rows with
    // translated live text instead of the English sprites.
    // Geometry is design px at the 2772x1280 phone (the concepts are
    // 1280 tall too), scaled by uiScale, so the mocks and the device use
    // one set of numbers. Every row is a real Button: nothing is baked.
    private static final int CYAN = Color.rgb(94, 225, 255);
    private static final int ICE = Color.rgb(238, 245, 250);
    private static final int ICE_DIM = Color.rgb(178, 194, 208);
    private static final int CREAM = ICE;
    private static final int CREAM_DIM = ICE_DIM;
    private static final int CAT_GRAPHICS = 0, CAT_CONTROLS = 1, CAT_OPTIONS = 2, CAT_EXPERIMENTAL = 3;
    private static final int NAV_NONE = 0, NAV_UP = 1, NAV_DOWN = 2, NAV_LEFT = 3, NAV_RIGHT = 4;
    private static final int MODE_NONE = 0, MODE_CHEV = 1, MODE_ARROW = 2, MODE_TOGGLE = 3, MODE_RIGHT = 4;

    private int px(float design) { return Math.round(design * uiScale); }

    private android.graphics.Bitmap ice(String name) {
        if (name == null) return null;
        android.graphics.Bitmap b = iceCache.get(name);
        if (b == null && !iceCache.containsKey(name)) {
            try (java.io.InputStream in = getAssets().open("ice/" + name + ".png")) {
                b = android.graphics.BitmapFactory.decodeStream(in);
            } catch (Exception e) {
                android.util.Log.w("ROTTR", "ice asset missing: " + name);
            }
            iceCache.put(name, b);
        }
        return b;
    }

    /** 9-slice a concept texture: cut corners and frosted edges keep their
     *  design size, only the glass between them stretches. */
    private void drawNine(Canvas cv, android.graphics.Bitmap b, int x, int y,
                          int w, int h, int insetX, int insetY, Paint p) {
        if (b == null || w <= 0 || h <= 0) return;
        int ix = Math.min(px(insetX), w / 2), iy = Math.min(px(insetY), h / 2);
        int sx = Math.min(insetX, b.getWidth() / 2), sy = Math.min(insetY, b.getHeight() / 2);
        int[] sxs = {0, sx, b.getWidth() - sx, b.getWidth()};
        int[] sys = {0, sy, b.getHeight() - sy, b.getHeight()};
        int[] dxs = {x, x + ix, x + w - ix, x + w};
        int[] dys = {y, y + iy, y + h - iy, y + h};
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
            if (dxs[i + 1] <= dxs[i] || dys[j + 1] <= dys[j]) continue;
            cv.drawBitmap(b, new Rect(sxs[i], sys[j], sxs[i + 1], sys[j + 1]),
                    new Rect(dxs[i], dys[j], dxs[i + 1], dys[j + 1]), p);
        }
    }

    private class IceDrawable extends android.graphics.drawable.Drawable {
        private final String name;
        private final int insetX, insetY;
        IceDrawable(String name, int insetX, int insetY) {
            this.name = name; this.insetX = insetX; this.insetY = insetY;
        }
        @Override public void draw(Canvas cv) {
            Rect b = getBounds();
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
            drawNine(cv, ice(name), b.left, b.top, b.width(), b.height(), insetX, insetY, p);
        }
        @Override public void setAlpha(int a) { }
        @Override public void setColorFilter(android.graphics.ColorFilter f) { }
        @Override public int getOpacity() { return android.graphics.PixelFormat.TRANSLUCENT; }
    }

    private GradientDrawable rounded(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(Math.max(1, dp(1)), stroke);
        return d;
    }

    private IceDrawable panelDrawable() { return new IceDrawable("panel", 56, 56); }

    /** Draw a design-px sprite left-aligned at x, centred on cy. Returns its width. */
    private int drawSprite(Canvas cv, android.graphics.Bitmap b, int x, float cy, Paint p) {
        if (b == null) return 0;
        int w = px(b.getWidth()), h = px(b.getHeight());
        cv.drawBitmap(b, null, new Rect(x, Math.round(cy - h / 2f), x + w, Math.round(cy + h / 2f)), p);
        return w;
    }

    private void drawCentredText(Canvas cv, String s, float x, float cy, Paint p) {
        Paint.FontMetrics fm = p.getFontMetrics();
        cv.drawText(s, x, cy - (fm.ascent + fm.descent) / 2f, p);
    }

    // Similar open launcher font (2026-12-14): Teko at wght 600, chosen by
    // matched-cap-height comparison for the condensed industrial look the
    // user asked for (GRAPHICS/CONTROLS widths nearest of the OFL
    // candidates; Saira/Barlow/Khand/Oswald narrower and rounder, Chakra
    // Petch/Michroma far wider). Official google/fonts Teko[wght] v2.000,
    // SIL OFL 1.1 (assets/fonts/Teko-OFL.txt). Live text only: the panel,
    // rows, icons, focus and every position stay the approved CI #28
    // design, and the concept label sprites remain solely as the loud
    // fallback if the font asset ever fails to load. Teko cap height is
    // 0.622 em, so a fixed baseline keeps every row on one optical centre
    // (its large ascent/descent would drift with FontMetrics centring).
    private Paint launcherPaint(float designPx, int color) {
        Paint t = new Paint(Paint.ANTI_ALIAS_FLAG);
        t.setTypeface(fontLauncher);
        t.setTextSize(px(designPx));
        t.setLetterSpacing(0.015f);
        t.setColor(color);
        return t;
    }

    private void drawLauncherText(Canvas cv, String s, float x, float cy, Paint p) {
        cv.drawText(s, x, cy + p.getTextSize() * 0.31f, p);
    }

    /** Row label as printed; the driver row keeps its short concept label
     *  (the full "(.zip / .so)" text stays the accessibility text). */
    private String displayLabel(IceRow r) {
        return "lbl_importdrv".equals(r.labelSprite) && enSprites
                ? "Import Vulkan Driver" : r.labelText;
    }

    /** One real menu/setting row, painted from the concept assets. The
     *  Button text is kept for accessibility but never drawn flat. */
    private class IceRow extends Button {
        String icon, labelSprite, labelText = "", valueSprite, valueText = "";
        int mode = MODE_NONE;
        boolean menuRow;
        // gfx-clarity-v1: a value with no sprite (actual pixels, AA)
        // still draws in the launcher font instead of falling back to
        // Noto or reusing a wrong concept sprite.
        boolean liveValue;
        IceRow() { super(Launcher.this); }

        @Override public boolean performClick() {
            if (!isEnabled()) return false;
            playIceTap(); // real row tap and gamepad confirm; scroll drags never click
            return super.performClick();
        }

        @Override protected void onDraw(Canvas cv) {
            boolean focused = this == focusedButton;
            int w = getWidth(), h = getHeight();
            float cy = h / 2f;
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
            if (!isEnabled()) p.setAlpha(140);
            drawNine(cv, ice(focused ? "row_focused" : "row_normal"), 0, 0, w, h, 42, 26, p);
            // Icon fitted into the concept's icon column, never touching the label.
            android.graphics.Bitmap ic = ice(icon);
            if (ic != null) {
                float boxW = px(92), boxH = px(menuRow ? 76 : 66);
                float s = Math.min(boxW / ic.getWidth(), boxH / ic.getHeight());
                int iw = Math.round(ic.getWidth() * s), ih = Math.round(ic.getHeight() * s);
                int x = px(38) + Math.round((boxW - iw) / 2f);
                cv.drawBitmap(ic, null, new Rect(x, Math.round(cy - ih / 2f), x + iw, Math.round(cy + ih / 2f)), p);
            }
            int labelX = px(142);
            int labelEnd = labelX;
            android.graphics.Bitmap lbl = fontLauncher == null && enSprites ? ice(labelSprite) : null;
            if (fontLauncher != null && !displayLabel(this).isEmpty()) {
                String label = displayLabel(this);
                Paint t = launcherPaint(menuRow ? 80 : 70, focused ? Color.WHITE : ICE);
                if (!isEnabled()) t.setAlpha(140);
                t.setShadowLayer(px(6), 0, 0, Color.argb(focused ? 160 : 70, 70, 200, 255));
                drawLauncherText(cv, label, labelX, cy, t);
                labelEnd += (int) t.measureText(label);
            } else if (lbl != null) {
                labelEnd += drawSprite(cv, lbl, labelX, cy, p);
            } else if (!labelText.isEmpty()) {
                Paint t = new Paint(Paint.ANTI_ALIAS_FLAG);
                t.setTypeface(font(true));
                t.setTextSize(px(menuRow ? 52 : 46));
                t.setColor(focused ? Color.WHITE : ICE);
                if (!isEnabled()) t.setAlpha(140);
                t.setShadowLayer(px(6), 0, 0, Color.argb(focused ? 160 : 70, 70, 200, 255));
                drawCentredText(cv, labelText, labelX, cy, t);
                labelEnd += (int) t.measureText(labelText);
            }
            if (mode == MODE_ARROW) {
                android.graphics.Bitmap a = ice("arrow_r");
                if (a != null) drawSprite(cv, a, w - px(70), cy, p);
            } else if (mode == MODE_TOGGLE) {
                android.graphics.Bitmap t = ice(valueSprite);
                if (t != null) drawSprite(cv, t, w - px(38) - px(t.getWidth()), cy, p);
            } else if (mode == MODE_RIGHT && !valueText.isEmpty()) {
                // Unknown dynamic text (pad/driver name, cache size): bundled
                // Noto Medium in the concept's dim cyan, shrunk/ellipsised to
                // the space the label leaves.
                Paint t = new Paint(Paint.ANTI_ALIAS_FLAG);
                t.setTypeface(font(false));
                t.setTextSize(px(38));
                t.setColor(Color.rgb(165, 205, 230));
                if (!isEnabled()) t.setAlpha(140);
                float avail = w - px(42) - labelEnd - px(30);
                CharSequence s = android.text.TextUtils.ellipsize(valueText, new android.text.TextPaint(t),
                        Math.max(avail, px(60)), android.text.TextUtils.TruncateAt.END);
                drawCentredText(cv, s.toString(), w - px(42) - t.measureText(s.toString()), cy, t);
            } else if (mode == MODE_CHEV) {
                boolean tekoValue = fontLauncher != null && (valueSprite != null || liveValue) && !valueText.isEmpty();
                android.graphics.Bitmap v = !tekoValue && !liveValue && enSprites ? ice(valueSprite) : null;
                Paint t = tekoValue ? launcherPaint(62, Color.rgb(205, 232, 245))
                        : new Paint(Paint.ANTI_ALIAS_FLAG);
                if (!tekoValue) {
                    t.setTypeface(font(true));
                    t.setTextSize(px(41));
                    t.setColor(Color.rgb(205, 232, 245));
                }
                if (!isEnabled()) t.setAlpha(140);
                int valueW;
                if (v != null) {
                    valueW = px(v.getWidth());
                } else {
                    // Live value (custom driver, translated): shrink to fit.
                    float avail = w - labelEnd - px(190);
                    while (t.getTextSize() > px(24) && t.measureText(valueText) > avail) {
                        t.setTextSize(t.getTextSize() - px(2));
                    }
                    valueW = (int) t.measureText(valueText);
                }
                android.graphics.Bitmap cl = ice("chev_l"), cr = ice("chev_r");
                int chevW = px(30);
                int x = w - px(38) - (chevW + px(18) + valueW + px(18) + chevW);
                Paint cp = new Paint(p);
                if (!focused && isEnabled()) cp.setAlpha(175);
                drawChevron(cv, cl, x, cy, cp);
                if (v != null) drawSprite(cv, v, x + chevW + px(18), cy, p);
                else if (tekoValue) drawLauncherText(cv, valueText, x + chevW + px(18), cy, t);
                else drawCentredText(cv, valueText, x + chevW + px(18), cy, t);
                drawChevron(cv, cr, x + chevW + px(18) + valueW + px(18), cy, cp);
            }
        }

        private void drawChevron(Canvas cv, android.graphics.Bitmap b, int x, float cy, Paint p) {
            if (b == null) return;
            int h = px(42), w = Math.round(b.getWidth() * (float) h / b.getHeight());
            cv.drawBitmap(b, null, new Rect(x, Math.round(cy - h / 2f), x + w, Math.round(cy + h / 2f)), p);
        }
    }

    private void styleRow(Button b) { if (b != null) b.invalidate(); }

    /** Footer hints exactly as the concepts print them (A/B/LB/RB sprites on
     *  a thin glass strip); translated text in other locales. */
    private class IceHints extends View {
        private final boolean inPanel;
        IceHints(boolean inPanel) { super(Launcher.this); this.inPanel = inPanel; }
        @Override protected void onDraw(Canvas cv) {
            int w = getWidth(), h = getHeight();
            float cy = h / 2f;
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
            drawNine(cv, ice("row_normal"), 0, 0, w, h, 42, 24, p);
            if (!enSprites) {
                Paint t = new Paint(Paint.ANTI_ALIAS_FLAG);
                t.setTypeface(font(false));
                t.setTextSize(px(30));
                t.setColor(ICE_DIM);
                String s = "A  " + getString(inPanel ? R.string.hint_select : R.string.hint_confirm)
                        + (inPanel ? "      LB / RB  " + getString(R.string.hint_section) : "")
                        + "      B  " + getString(R.string.hint_back);
                drawCentredText(cv, s, (w - t.measureText(s)) / 2f, cy, t);
                return;
            }
            drawSprite(cv, ice(inPanel ? "hint_select" : "hint_confirm"), px(30), cy, p);
            if (inPanel) {
                android.graphics.Bitmap s = ice("hint_section");
                if (s != null) drawSprite(cv, s, (w - px(s.getWidth())) / 2, cy, p);
            }
            android.graphics.Bitmap b = ice(inPanel ? "hint_back" : "hint_back_home");
            if (b != null) drawSprite(cv, b, w - px(30) - px(b.getWidth()), cy, p);
        }
    }

    /** native-touch-v2 preview: move stick, weapon chip, camera stick
     *  and the curved action arc, as the real layout draws them. */
    private View touchPreview() {
        ImageView v = new ImageView(this);
        v.setImageBitmap(ice("touch_preview"));
        v.setScaleType(ImageView.ScaleType.FIT_XY);
        v.setContentDescription(getString(R.string.preview_caption));
        return v;
    }

    /** Bundled Noto Sans (OFL, assets/fonts) -- never the default font. */
    private Typeface font(boolean semi) {
        Typeface t = semi ? fontSemi : fontMedium;
        return t != null ? t : Typeface.SANS_SERIF;
    }

    /** One short original synthesized ice/glass tap (assets/audio/
     *  ice_tap.wav, made for this launcher; no game audio). SoundPool
     *  keeps it low-latency, device volume owns loudness, and every
     *  failure is silent so sound can never break the launcher. */
    private void initIceTap() {
        try {
            android.media.AudioAttributes attrs = new android.media.AudioAttributes.Builder()
                    .setUsage(android.media.AudioAttributes.USAGE_GAME)
                    .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SONIFICATION)
                    .build();
            tapPool = new android.media.SoundPool.Builder()
                    .setMaxStreams(2).setAudioAttributes(attrs).build();
            tapPool.setOnLoadCompleteListener((pool, id, status) -> iceTapLoaded = status == 0 && id == iceTapId);
            try (android.content.res.AssetFileDescriptor fd = getAssets().openFd("audio/ice_tap.wav")) {
                iceTapId = tapPool.load(fd, 1);
            }
        } catch (Throwable t) {
            android.util.Log.w("ROTTR", "ice-tap unavailable: " + t);
            tapPool = null; iceTapLoaded = false;
        }
    }

    private void playIceTap() {
        long now = android.os.SystemClock.uptimeMillis();
        if (tapPool == null || !iceTapLoaded || now - lastIceTapMs < 60) return;
        lastIceTapMs = now;
        try { tapPool.play(iceTapId, 0.65f, 0.65f, 1, 0, 1f); } catch (Throwable ignored) { }
    }

    private IceRow featureButton(int textRes, View.OnClickListener l) {
        IceRow b = new IceRow();
        if (textRes != 0) { b.setText(textRes); b.labelText = getString(textRes); }
        b.setAllCaps(false);
        b.setFocusable(false); // custom focus below owns pad/keyboard nav
        b.setBackgroundColor(Color.TRANSPARENT);
        b.setStateListAnimator(null);
        b.setPadding(0, 0, 0, 0);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        if (l != null) b.setOnClickListener(l);
        return b;
    }

    private void setupRow(IceRow b, String icon, String labelSprite, int labelRes, int mode) {
        b.icon = icon;
        b.labelSprite = labelSprite;
        if (labelRes != 0) b.labelText = getString(labelRes);
        b.mode = mode;
    }

    private LinearLayout categoryPage() {
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        return page;
    }

    private void addFeature(LinearLayout page, Button b, int rowDesignPx, int gapDesignPx) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, px(rowDesignPx));
        lp.bottomMargin = px(gapDesignPx);
        page.addView(b, lp);
    }

    // ---- Focus system (shared by touch, D-pad, stick and keyboard) ----

    private boolean usable(Button b) {
        return b != null && b.isEnabled() && b.getVisibility() == View.VISIBLE;
    }

    /** Rows the pad can land on right now. A visible import Cancel is
     *  prepended so Up from the first row reaches it during an import. */
    private List<Button> activeRows() {
        List<Button> out = new ArrayList<>();
        if (usable(cancelBtn)) out.add(cancelBtn);
        List<Button> base = focusInPanel && openCat >= 0 && openCat < pageButtons.size()
                ? pageButtons.get(openCat) : menuButtons;
        for (Button b : base) if (usable(b)) out.add(b);
        return out;
    }

    private void applyFocus() {
        for (Button b : menuButtons) styleRow(b);
        for (List<Button> page : pageButtons) for (Button b : page) styleRow(b);
        if (cancelBtn != null && cancelBtn != focusedButton) {
            cancelBtn.setBackground(rounded(Color.argb(200, 120, 32, 28), Color.argb(200, 220, 90, 80), 10));
            cancelBtn.setTextColor(Color.rgb(255, 210, 200));
        } else if (cancelBtn != null) {
            cancelBtn.setBackground(rounded(Color.argb(235, 150, 42, 36), CYAN, 10));
            cancelBtn.setTextColor(Color.WHITE);
        }
        final Button f = focusedButton;
        if (f != null && focusInPanel) {
            // Keep the pad cursor on screen in the scrolling settings panel.
            f.post(() -> f.requestRectangleOnScreen(
                    new android.graphics.Rect(0, 0, f.getWidth(), f.getHeight()), false));
        }
    }

    private void setFocused(Button b, boolean inPanel) {
        if (b == null) return;
        focusInPanel = inPanel;
        focusedButton = b;
        if (inPanel && openCat >= 0 && b != cancelBtn) rememberedPageFocus[openCat] = b;
        applyFocus();
    }

    /** After a row is hidden/disabled (driver removed, cache cleared,
     *  import started) move the cursor to the nearest usable row. */
    private void ensureValidFocus() {
        if (menuButtons.isEmpty()) return;
        if (focusedButton != null && activeRows().contains(focusedButton)) { applyFocus(); return; }
        if (usable(cancelBtn)) { focusedButton = cancelBtn; applyFocus(); return; }
        List<Button> base = focusInPanel && openCat >= 0 && openCat < pageButtons.size()
                ? pageButtons.get(openCat) : menuButtons;
        int at = Math.max(0, base.indexOf(focusedButton));
        Button target = null;
        for (int i = at; i < base.size() && target == null; i++) if (usable(base.get(i))) target = base.get(i);
        for (int i = Math.min(at, base.size() - 1); i >= 0 && target == null; i--) if (usable(base.get(i))) target = base.get(i);
        if (target == null) { focusInPanel = false; target = play; }
        focusedButton = target;
        applyFocus();
    }

    private Button menuButtonForCat(int cat) {
        return cat == CAT_GRAPHICS ? graphicsBtn : cat == CAT_CONTROLS ? controlsBtn : optionsBtn;
    }

    private void openCategory(int idx) {
        openCat = idx;
        if (contentPanel != null) contentPanel.setVisibility(View.VISIBLE);
        if (menuPanel != null) menuPanel.setVisibility(View.GONE);
        if (catPages != null) {
            for (int i = 0; i < catPages.length; i++) {
                if (catPages[i] != null) catPages[i].setVisibility(i == idx ? View.VISIBLE : View.GONE);
            }
        }
        if (headerHost != null) {
            // Exact concept headers; Options is centred over its real
            // LB/RB section strip, so its header is taller.
            boolean opt = idx == CAT_OPTIONS;
            headerHost.getLayoutParams().height = px(opt && enSprites ? 176 : 118);
            headerHost.requestLayout();
            // Teko heading in the concept header's exact slot (same icon
            // column, Options still centred over its LB/RB strip); the
            // concept header sprite is only the font-failure fallback.
            android.graphics.Bitmap hdr = fontLauncher == null && enSprites && idx != CAT_EXPERIMENTAL
                    ? ice(idx == CAT_GRAPHICS ? "hdr_graphics"
                    : idx == CAT_CONTROLS ? "hdr_controls" : "hdr_options") : null;
            android.graphics.Bitmap hdrIcon = fontLauncher != null && !opt
                    ? ice(idx == CAT_GRAPHICS ? "ic_gear" : idx == CAT_CONTROLS ? "ic_pad" : "ic_sliders") : null;
            headerImg.setImageBitmap(hdr != null ? hdr : hdrIcon);
            headerImg.setVisibility(hdr != null || hdrIcon != null ? View.VISIBLE : View.GONE);
            if (hdr != null) {
                FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(px(hdr.getWidth()), px(hdr.getHeight()));
                lp.topMargin = px(26);
                if (opt) lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                else lp.leftMargin = px(8);
                headerImg.setLayoutParams(lp);
            } else if (hdrIcon != null) {
                FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(px(68), px(68));
                lp.topMargin = px(28);
                lp.leftMargin = px(8);
                headerImg.setLayoutParams(lp);
            }
            headerStrip.setVisibility(opt && enSprites ? View.VISIBLE : View.GONE);
            panelTitle.setText(idx == CAT_GRAPHICS ? R.string.menu_graphics
                    : idx == CAT_CONTROLS ? R.string.menu_controls
                    : idx == CAT_EXPERIMENTAL ? R.string.menu_experimental : R.string.menu_options);
            if (fontLauncher != null) {
                FrameLayout.LayoutParams tp = new FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, px(96));
                tp.topMargin = px(opt ? 8 : 14);
                if (opt) tp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                else tp.leftMargin = px(94);
                panelTitle.setLayoutParams(tp);
            }
            panelTitle.setVisibility(hdr == null ? View.VISIBLE : View.GONE);
        }
        focusInPanel = true;
        Button target = usable(rememberedPageFocus[idx]) ? rememberedPageFocus[idx] : null;
        if (target == null) {
            for (Button b : pageButtons.get(idx)) if (usable(b)) { target = b; break; }
        }
        if (target != null) setFocused(target, true); else ensureValidFocus();
    }

    private void closeCategory() {
        int was = openCat;
        openCat = -1;
        if (contentPanel != null) contentPanel.setVisibility(View.GONE);
        if (menuPanel != null) menuPanel.setVisibility(View.VISIBLE);
        Button back = was >= 0 ? menuButtonForCat(was) : play;
        setFocused(usable(back) ? back : play, false);
    }

    /** Menu tap / A: open the section, or close it if it is already open. */
    private void selectCategory(int idx) {
        if (openCat == idx && contentPanel != null
                && contentPanel.getVisibility() == View.VISIBLE && !focusInPanel) {
            closeCategory();
        } else {
            openCategory(idx);
        }
    }

    private void switchSection(int dir) {
        int next = openCat < 0 ? (dir > 0 ? CAT_GRAPHICS : CAT_EXPERIMENTAL)
                : (openCat + dir + 4) % 4;
        openCategory(next);
    }

    private void moveFocus(int delta) {
        List<Button> rows = activeRows();
        if (rows.isEmpty()) return;
        int i = rows.indexOf(focusedButton);
        if (i < 0) { setFocused(rows.get(0), focusInPanel); return; }
        int next = Math.max(0, Math.min(rows.size() - 1, i + delta)); // clamp, no wrap
        setFocused(rows.get(next), focusInPanel);
    }

    private void navigate(int dir) {
        if (dir == NAV_NONE || padEditorRoot != null) return;
        long now = android.os.SystemClock.uptimeMillis();
        // One step per press even on pads that report the D-pad as both
        // key events and a hat axis, and a sane floor under key repeats.
        if (dir == lastNavDir && now - lastNavTime < 110) return;
        lastNavDir = dir;
        lastNavTime = now;
        ensureValidFocus();
        if (dir == NAV_UP) { moveFocus(-1); return; }
        if (dir == NAV_DOWN) { moveFocus(1); return; }
        if (focusInPanel) {
            java.util.function.IntConsumer cycler = cyclers.get(focusedButton);
            if (cycler != null) {
                cycler.accept(dir == NAV_RIGHT ? 1 : -1);
                playIceTap();
                applyFocus();
            } else if (dir == NAV_LEFT && focusedButton != cancelBtn) {
                // Left on an action row goes back: the settings panel
                // replaced the menu in its slot, so this is B.
                closeCategory();
            }
        } else if (dir == NAV_RIGHT) {
            if (focusedButton == graphicsBtn) openCategory(CAT_GRAPHICS);
            else if (focusedButton == controlsBtn) openCategory(CAT_CONTROLS);
            else if (focusedButton == optionsBtn) openCategory(CAT_OPTIONS);
            else if (openCat >= 0) openCategory(openCat);
        }
    }

    private void confirmFocused() {
        ensureValidFocus();
        if (usable(focusedButton)) focusedButton.performClick();
    }

    /** B: panel -> menu. At the root menu B does nothing (Exit is explicit);
     *  the system Back button still leaves the app. */
    private void backFromPad() {
        if (openCat >= 0) closeCategory();
    }

    private void closePadEditor() {
        if (padEditorRoot == null) return;
        ViewGroup content = findViewById(android.R.id.content);
        if (content != null) content.removeView(padEditorRoot);
        padEditorRoot = null;
        ensureValidFocus();
    }

    private static boolean isPadKey(int code) {
        return code == KeyEvent.KEYCODE_DPAD_UP || code == KeyEvent.KEYCODE_DPAD_DOWN
                || code == KeyEvent.KEYCODE_DPAD_LEFT || code == KeyEvent.KEYCODE_DPAD_RIGHT
                || code == KeyEvent.KEYCODE_DPAD_CENTER
                || (code >= KeyEvent.KEYCODE_BUTTON_A && code <= KeyEvent.KEYCODE_BUTTON_MODE)
                || code == KeyEvent.KEYCODE_BUTTON_THUMBL || code == KeyEvent.KEYCODE_BUTTON_THUMBR;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN;
        boolean up = e.getAction() == KeyEvent.ACTION_UP;
        if (padEditorRoot != null) {
            // Touch editor: B / Back closes without saving, every other pad
            // key is swallowed here so nothing reaches the menu underneath.
            if ((code == KeyEvent.KEYCODE_BUTTON_B || code == KeyEvent.KEYCODE_BACK
                    || code == KeyEvent.KEYCODE_ESCAPE) && down) closePadEditor();
            return isPadKey(code) || code == KeyEvent.KEYCODE_BACK
                    || code == KeyEvent.KEYCODE_ESCAPE || super.dispatchKeyEvent(e);
        }
        if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_ESCAPE) {
            // On down, not up: the up that follows closing the pad editor
            // must not land here and close the panel or the app too.
            if (down && e.getRepeatCount() == 0) { if (openCat >= 0) closeCategory(); else finish(); }
            return true;
        }
        if (!isPadKey(code) && code != KeyEvent.KEYCODE_ENTER
                && code != KeyEvent.KEYCODE_NUMPAD_ENTER && code != KeyEvent.KEYCODE_SPACE) {
            return super.dispatchKeyEvent(e);
        }
        // From here the launcher owns the pad: nothing is left unhandled
        // to beep, move Android focus, or leak into the game activity.
        if (down) {
            switch (code) {
                case KeyEvent.KEYCODE_DPAD_UP: navigate(NAV_UP); break;
                case KeyEvent.KEYCODE_DPAD_DOWN: navigate(NAV_DOWN); break;
                case KeyEvent.KEYCODE_DPAD_LEFT: navigate(NAV_LEFT); break;
                case KeyEvent.KEYCODE_DPAD_RIGHT: navigate(NAV_RIGHT); break;
                case KeyEvent.KEYCODE_BUTTON_B: if (e.getRepeatCount() == 0) backFromPad(); break;
                case KeyEvent.KEYCODE_BUTTON_L1: if (e.getRepeatCount() == 0) switchSection(-1); break;
                case KeyEvent.KEYCODE_BUTTON_R1: if (e.getRepeatCount() == 0) switchSection(1); break;
                case KeyEvent.KEYCODE_BUTTON_A:
                case KeyEvent.KEYCODE_DPAD_CENTER:
                case KeyEvent.KEYCODE_ENTER:
                case KeyEvent.KEYCODE_NUMPAD_ENTER:
                case KeyEvent.KEYCODE_SPACE:
                    if (e.getRepeatCount() == 0) confirmKeyDown = code;
                    break;
                default: break; // X/Y/triggers/start/stick clicks: consumed, unused
            }
        } else if (up && code == confirmKeyDown) {
            // Confirm on release: a held A can never be the first input the
            // game (separate :game process) sees when Start launches it.
            confirmKeyDown = 0;
            confirmFocused();
        }
        return true;
    }

    private final Runnable stickRepeat = new Runnable() {
        @Override public void run() {
            if (stickDir == NAV_NONE) return;
            navigate(stickDir);
            ui.postDelayed(this, 165);
        }
    };

    private void stopStickRepeat() {
        stickDir = NAV_NONE;
        ui.removeCallbacks(stickRepeat);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent e) {
        int source = e.getSource();
        if ((source & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK
                && (source & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD) {
            return super.dispatchGenericMotionEvent(e);
        }
        if (e.getAction() != MotionEvent.ACTION_MOVE) return true;
        if (padEditorRoot != null) { stopStickRepeat(); return true; }
        float hatX = e.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hatY = e.getAxisValue(MotionEvent.AXIS_HAT_Y);
        float x = Math.abs(hatX) > 0.5f ? hatX : e.getAxisValue(MotionEvent.AXIS_X);
        float y = Math.abs(hatY) > 0.5f ? hatY : e.getAxisValue(MotionEvent.AXIS_Y);
        // Engage past 0.55, release under 0.35 (hysteresis, so a resting
        // or drifting stick cannot walk the cursor). Dominant axis only.
        int dir = NAV_NONE;
        float mag = Math.max(Math.abs(x), Math.abs(y));
        if (mag > (stickDir == NAV_NONE ? 0.55f : 0.35f)) {
            dir = Math.abs(y) >= Math.abs(x) ? (y < 0 ? NAV_UP : NAV_DOWN)
                    : (x < 0 ? NAV_LEFT : NAV_RIGHT);
        }
        if (dir != stickDir) {
            ui.removeCallbacks(stickRepeat);
            stickDir = dir;
            if (dir != NAV_NONE) {
                navigate(dir);
                // Held stick: pause, then repeat. A handler, not motion
                // events, because a still stick may stop reporting.
                ui.postDelayed(stickRepeat, 420);
            }
        }
        return true; // launcher owns pad motion; right stick/triggers unused
    }

    /** One-time migration of existing saves into private storage.
     *  Kicked on a worker thread from refresh() so a slow FUSE listing
     *  cannot hang the launcher; startGame()/RottrActivity call the
     *  synchronized migration directly, which waits for that worker, so
     *  the game never starts before migration finished. Newest mtime
     *  wins, an empty file never replaces a real one, a newer private
     *  save is never overwritten by an older media copy, originals are
     *  left untouched, and the marker is only written when nothing
     *  failed (otherwise the next launch retries). */
    private static volatile boolean saveMigrationKicked;

    private void migrateLegacySaves() {
        if (saveMigrationKicked || new File(getFilesDir(), ".saves_private_v1").exists()) return;
        saveMigrationKicked = true;
        new Thread(() -> migrateSavesToPrivate(this), "save-migration").start();
    }

    static synchronized void migrateSavesToPrivate(Activity a) {
        File marker = new File(a.getFilesDir(), ".saves_private_v1");
        if (marker.exists()) return;
        long t0 = System.currentTimeMillis();
        int[] counts = new int[3]; // copied, kept-newer, failed
        File dst = saveDir(a);
        for (File src : legacySaveDirs(a)) {
            if (src.getAbsolutePath().equals(dst.getAbsolutePath())) continue;
            migrateTree(src, dst, 0, counts);
        }
        String report = "saves=private-v1 copied=" + counts[0] + " kept-newer=" + counts[1]
                + " failed=" + counts[2] + " took=" + (System.currentTimeMillis() - t0)
                + "ms dst=" + dst.getAbsolutePath() + " (originals untouched)";
        if (LOG) android.util.Log.i("ROTTRRecomp", "[saves] " + report);
        try {
            java.nio.file.Files.write(new File(a.getFilesDir(), ".saves_private_v1_report").toPath(),
                    report.getBytes(StandardCharsets.UTF_8));
            if (counts[2] == 0) {
                java.nio.file.Files.write(marker.toPath(), report.getBytes(StandardCharsets.UTF_8));
            }
        } catch (Exception e) {
            android.util.Log.w("ROTTRRecomp", "[saves] migration marker write failed: " + e);
        }
    }

    private static void migrateTree(File src, File dst, int depth, int[] counts) {
        if (src == null || depth > 4) return;
        File[] kids = src.listFiles();
        if (kids == null) return;
        for (File k : kids) {
            if (k.isDirectory()) { migrateTree(k, new File(dst, k.getName()), depth + 1, counts); continue; }
            if (!k.isFile() || k.length() <= 0 || ".nomedia".equals(k.getName())) continue;
            File d = new File(dst, k.getName());
            if (!d.exists()) { // FUSE is case-insensitive, private storage is not
                File[] have = dst.listFiles();
                if (have != null) for (File h : have)
                    if (h.getName().equalsIgnoreCase(k.getName())) { d = h; break; }
            }
            if (d.isFile() && d.length() > 0 && d.lastModified() >= k.lastModified()) {
                counts[1]++;
                continue;
            }
            try {
                dst.mkdirs();
                File tmp = new File(dst, k.getName() + ".migrating");
                java.nio.file.Files.copy(k.toPath(), tmp.toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                if (tmp.length() != k.length()) { tmp.delete(); counts[2]++; continue; }
                tmp.setLastModified(k.lastModified());
                java.nio.file.Files.move(tmp.toPath(), d.toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                d.setLastModified(k.lastModified());
                counts[0]++;
            } catch (Exception e) {
                counts[2]++;
                android.util.Log.w("ROTTRRecomp", "[saves] migrate failed " + k + " -> " + d + ": " + e);
            }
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
        try {
            fontMedium = Typeface.createFromAsset(getAssets(), "fonts/NotoSans-Medium.ttf");
            fontSemi = Typeface.createFromAsset(getAssets(), "fonts/NotoSans-SemiBold.ttf");
        } catch (Exception e) {
            android.util.Log.w("ROTTR", "ice-launcher-v2 bundled font failed: " + e);
        }
        try {
            fontLauncher = new Typeface.Builder(getAssets(), "fonts/Teko-wght.ttf")
                    .setFontVariationSettings("'wght' 600").build();
            if (fontLauncher == null) throw new IllegalStateException("Builder returned null");
            if (LOG) android.util.Log.i("ROTTR", "launcher-font=teko-600 loaded=1");
        } catch (Throwable t) {
            // Loud, safe fallback: concept label/header sprites, same layout.
            fontLauncher = null;
            android.util.Log.e("ROTTR", "launcher-font=teko-600 FAILED, concept sprites fallback: " + t);
        }
        enSprites = "en".equals(Locale.getDefault().getLanguage());
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().remove(PREF_TOUCH).apply();
        initIceTap();
        inputManager = (InputManager) getSystemService(INPUT_SERVICE);
        if (inputManager != null) inputManager.registerInputDeviceListener(gamepadListener, ui);
        for (File d : allImportDirs(this)) d.mkdirs();
        userDir(this).mkdirs();

        // Design space is the 2772x1280 phone (concepts are 1280 tall).
        // Narrower screens scale the whole column down instead of
        // reflowing it into a different-looking menu.
        android.util.DisplayMetrics realDm = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(realDm);
        int screenW = Math.max(realDm.widthPixels, realDm.heightPixels);
        int screenH = Math.min(realDm.widthPixels, realDm.heightPixels);
        uiScale = Math.min(screenH / 1280f, screenW / 2200f);

        // Root: full-bleed concept key art (Lara + ice, clean of baked UI).
        // No top bar, no cloud-save, battery or version chrome.
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.rgb(8, 14, 20));
        ImageView bg = new ImageView(this);
        bg.setImageResource(R.drawable.launcher_bg);
        bg.setScaleType(ImageView.ScaleType.CENTER_CROP);
        root.addView(bg, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Exact metallic title sprite above one panel slot: the ice-glass
        // main menu, replaced in place by Graphics / Controls / Options
        // exactly as the approved inner concepts show.
        ImageView title = new ImageView(this);
        title.setImageResource(R.drawable.launcher_title);
        title.setScaleType(ImageView.ScaleType.FIT_XY);
        title.setContentDescription(getString(R.string.title_tomb_raider));
        FrameLayout.LayoutParams titleLp = new FrameLayout.LayoutParams(px(920), px(326));
        titleLp.leftMargin = px(46);
        titleLp.topMargin = px(-8);
        root.addView(title, titleLp);
        FrameLayout panelSlot = new FrameLayout(this);
        FrameLayout.LayoutParams slotLp = new FrameLayout.LayoutParams(px(1090), px(936));
        slotLp.leftMargin = px(56);
        slotLp.topMargin = px(316);
        root.addView(panelSlot, slotLp);
        // No-game-data note lives in the empty sky, not squeezed into the panel.
        menuHint = new TextView(this);
        menuHint.setText(R.string.not_ready);
        menuHint.setTextColor(Color.rgb(180, 225, 248));
        menuHint.setTypeface(font(false));
        menuHint.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(34));
        menuHint.setBackground(new IceDrawable("row_normal", 42, 26));
        menuHint.setPadding(px(36), px(22), px(36), px(22));
        menuHint.setVisibility(View.GONE);
        FrameLayout.LayoutParams hintLp = new FrameLayout.LayoutParams(px(760),
                ViewGroup.LayoutParams.WRAP_CONTENT);
        hintLp.leftMargin = px(1190);
        hintLp.topMargin = px(36);
        root.addView(menuHint, hintLp);

        LinearLayout menuPanelLayout = new LinearLayout(this);
        menuPanelLayout.setOrientation(LinearLayout.VERTICAL);
        menuPanelLayout.setBackground(panelDrawable());
        menuPanelLayout.setPadding(px(46), px(34), px(46), px(24));
        menuPanel = menuPanelLayout;
        panelSlot.addView(menuPanelLayout, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        java.util.function.Function<Integer, IceRow> menuButton = textRes -> {
            IceRow btn = featureButton(textRes, null);
            btn.menuRow = true;
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, px(146));
            lp.bottomMargin = px(13);
            menuPanelLayout.addView(btn, lp);
            menuButtons.add(btn);
            return btn;
        };
        // One Start: a normal boot, always. The game has no proven direct
        // Continue/Load entry, so there are no dead rows pretending to be
        // one; with no game data Start opens Options at the import rows.
        // Order is the approved concept: Start Graphics Controls Options Exit.
        play = menuButton.apply(R.string.menu_start);
        setupRow(play, "ic_play", "lbl_start", 0, MODE_NONE);
        play.setOnClickListener(v -> {
            File saved = savedExternalGameDir(this);
            if (saved != null && !hasAllFilesAccess(this)) {
                pendingStartGame = true;
                promptRegrantStorageAccess(saved);
                return;
            }
            if (GameImporter.installed(gameDir(this))) startGame();
            else { openCategory(CAT_OPTIONS); setFocused(importBtn, true); showStatus(R.string.status_no_data); }
        });
        graphicsBtn = menuButton.apply(R.string.menu_graphics);
        setupRow(graphicsBtn, "ic_gear", "lbl_graphics", 0, MODE_NONE);
        graphicsBtn.setOnClickListener(v -> selectCategory(CAT_GRAPHICS));
        controlsBtn = menuButton.apply(R.string.menu_controls);
        setupRow(controlsBtn, "ic_pad", "lbl_controls", 0, MODE_NONE);
        controlsBtn.setOnClickListener(v -> selectCategory(CAT_CONTROLS));
        optionsBtn = menuButton.apply(R.string.menu_options);
        setupRow(optionsBtn, "ic_sliders", "lbl_options", 0, MODE_NONE);
        optionsBtn.setOnClickListener(v -> selectCategory(CAT_OPTIONS));
        exitBtn = menuButton.apply(R.string.menu_exit);
        setupRow(exitBtn, "ic_gear", "lbl_exit", 0, MODE_NONE);
        exitBtn.setOnClickListener(v -> finish());
        footerHints = new IceHints(false);
        menuPanelLayout.addView(footerHints, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, px(68)));

        // Setting/action rows (same prefs and actions as before).
        importBtn = featureButton(R.string.btn_import_folder, v -> pickFolder());
        manualPathBtn = featureButton(R.string.btn_manual_folder, v -> promptManualGamePath());
        unlinkFolderBtn = featureButton(R.string.btn_unlink_folder, v -> unlinkExternalFolder());
        openExpBtn = featureButton(R.string.btn_open_experimental, v -> openCategory(CAT_EXPERIMENTAL));
        expEnabledBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.experimentalEnabled = !u.experimentalEnabled; saveUserPrefs(); });
        expRamBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.ramProfile = UserPrefs.cycle(u.ramProfile, UserPrefs.RAM_PROFILES, 1); saveUserPrefs(); });
        expVramBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.maxDeviceMemoryMB = UserPrefs.cycle(u.maxDeviceMemoryMB, UserPrefs.VRAM_OPTIONS, 1); saveUserPrefs(); });
        expSharedBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.maxSharedMemoryMB = UserPrefs.cycle(u.maxSharedMemoryMB, UserPrefs.SHARED_OPTIONS, 1); saveUserPrefs(); });
        expCompilerBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.compilerThreads = UserPrefs.cycle(u.compilerThreads, UserPrefs.COMPILER_OPTIONS, 1); saveUserPrefs(); });
        expPipeLifeBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.trackPipelineLifetime = !u.trackPipelineLifetime; saveUserPrefs(); });
        expMesaBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.mesaShaderCacheMB = UserPrefs.cycleInt(u.mesaShaderCacheMB, UserPrefs.MESA_CACHE_OPTIONS, 1); saveUserPrefs(); });
        expLogRtBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.logRenderTargets = !u.logRenderTargets; saveUserPrefs(); });
        expTilerBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.tilerMode = UserPrefs.cycle(u.tilerMode, UserPrefs.TRI_OPTIONS, 1); saveUserPrefs(); });
        expRelaxedBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.relaxedGraphicsBarriers = !u.relaxedGraphicsBarriers; saveUserPrefs(); });
        expDefragBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.memoryDefrag = UserPrefs.cycle(u.memoryDefrag, UserPrefs.TRI_OPTIONS, 1); saveUserPrefs(); });
        expChunkBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.dxvkChunkSizeMB = UserPrefs.cycle(u.dxvkChunkSizeMB, UserPrefs.CHUNK_OPTIONS, 1); saveUserPrefs(); });
        expTuAlgoBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.tuAutotuneAlgo = UserPrefs.cycle(u.tuAutotuneAlgo, UserPrefs.TU_ALGO_OPTIONS, 1); saveUserPrefs(); });
        expTuGmemBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.tuDebugGmem = !u.tuDebugGmem; saveUserPrefs(); });
        expDxvkLogBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.dxvkLogInfo = !u.dxvkLogInfo; saveUserPrefs(); });
        expGplBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.dxvkGpl = UserPrefs.cycle(u.dxvkGpl, UserPrefs.TRI_OPTIONS, 1); saveUserPrefs(); });
        expAfBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.samplerAnisotropy = UserPrefs.cycle(u.samplerAnisotropy, UserPrefs.AF_OPTIONS, 1); saveUserPrefs(); });
        expLodBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.samplerLodBias = UserPrefs.cycle(u.samplerLodBias, UserPrefs.LOD_BIAS_OPTIONS, 1); saveUserPrefs(); });
        expCdynBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cachedDynamicResources = UserPrefs.cycle(u.cachedDynamicResources, UserPrefs.CACHED_DYN_OPTIONS, 1); saveUserPrefs(); });
        expTessBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.allowTessellation = !u.allowTessellation; saveUserPrefs(); });
        expHairBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.allowPureHair = !u.allowPureHair; saveUserPrefs(); });
        expTsoBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.tsoMode = UserPrefs.cycle(u.tsoMode, UserPrefs.TSO_OPTIONS, 1); saveUserPrefs(); });
        expCpuGpuSyncBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cpuGpuSync = !u.cpuGpuSync; saveUserPrefs(); });
        expMaxLatBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.maxFrameLatency = UserPrefs.cycle(u.maxFrameLatency, UserPrefs.LATENCY_OPTIONS, 1); saveUserPrefs(); });
        expResetBtn = featureButton(R.string.btn_exp_reset, v -> {
            userPrefs = UserPrefs.defaults();
            saveUserPrefs();
            showStatus(R.string.exp_reset_done);
        });
        packBtn = featureButton(R.string.btn_import_pack, v -> pickPack());
        presetBtn = featureButton(0, v -> cyclePreset(1));
        resBtn = featureButton(0, v -> cycleRes(1));
        aaBtn = featureButton(0, v -> cycleAa(1));
        motionBlurBtn = featureButton(0, v -> togglePref(PREF_MOTION_BLUR, false));
        dofBtn = featureButton(0, v -> togglePref(PREF_DOF, false));
        fpsBtn = featureButton(0, v -> cycleFps(1));
        winfgBtn = featureButton(0, v -> togglePref(PREF_WINFG, false));
        upscaleBtn = featureButton(0, v -> cycleUpscale(1));
        sharpenBtn = featureButton(0, v -> cycleSharpen(1));
        langBtn = featureButton(0, v -> cycleLang(1));
        hudBtn = featureButton(0, v -> togglePref(PREF_HUD, true));
        drvBtn = featureButton(0, v -> cycleDriver(1));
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
        touchBtn = featureButton(0, v -> showStatus(getString(R.string.setting_touch, getString(R.string.touch_on))));
        camModeBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cameraMode = UserPrefs.cycle(u.cameraMode, UserPrefs.CAMERA_MODES, 1); saveUserPrefs(); });
        exploreSensBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.exploreSensitivity = UserPrefs.cycleFloat(u.exploreSensitivity, UserPrefs.SENS_OPTIONS, 1); saveUserPrefs(); });
        aimSensBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.aimSensitivity = UserPrefs.cycleFloat(u.aimSensitivity, UserPrefs.SENS_OPTIONS, 1); saveUserPrefs(); });
        camSmoothBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cameraSmooth = UserPrefs.cycleFloat(u.cameraSmooth, UserPrefs.SMOOTH_OPTIONS, 1); saveUserPrefs(); });
        pitchScaleBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cameraPitchScale = UserPrefs.cycleFloat(u.cameraPitchScale, UserPrefs.PITCH_OPTIONS, 1); saveUserPrefs(); });
        camDzBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.cameraDeadzoneDp = UserPrefs.cycleFloat(u.cameraDeadzoneDp, UserPrefs.DEADZONE_OPTIONS, 1); saveUserPrefs(); });
        tpAccelBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.trackpadAccel = UserPrefs.cycleFloat(u.trackpadAccel, UserPrefs.ACCEL_OPTIONS, 1); saveUserPrefs(); });
        gyroModeBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.gyroMode = UserPrefs.cycle(u.gyroMode, UserPrefs.GYRO_MODES, 1); saveUserPrefs(); });
        gyroSensXBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.gyroSensX = UserPrefs.cycleFloat(u.gyroSensX, UserPrefs.SENS_OPTIONS, 1); saveUserPrefs(); });
        gyroSensYBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.gyroSensY = UserPrefs.cycleFloat(u.gyroSensY, UserPrefs.SENS_OPTIONS, 1); saveUserPrefs(); });
        gyroDzBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.gyroDeadzone = UserPrefs.cycleFloat(u.gyroDeadzone, UserPrefs.GYRO_DZ_OPTIONS, 1); saveUserPrefs(); });
        touchPresetBtn = featureButton(0, v -> {
            UserPrefs u = prefsFile();
            u.touchPreset = UserPrefs.cycle(u.touchPreset, UserPrefs.TOUCH_PRESETS, 1);
            // Clear saved drag overrides ONLY when the user explicitly switches presets.
            SharedPreferences.Editor e = getSharedPreferences(PREFS, MODE_PRIVATE).edit();
            PadView.clearSavedPositions(e);
            e.apply();
            saveUserPrefs();
        });
        alwaysWeaponsBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.alwaysShowWeapons = !u.alwaysShowWeapons; saveUserPrefs(); });
        aimToggleBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.aimToggle = !u.aimToggle; saveUserPrefs(); });
        hapticBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.touchHapticStrength = UserPrefs.cycleFloat(u.touchHapticStrength, UserPrefs.HAPTIC_OPTIONS, 1); saveUserPrefs(); });
        tapInteractBtn = featureButton(0, v -> { UserPrefs u = prefsFile(); u.tapAnywhereInteract = !u.tapAnywhereInteract; saveUserPrefs(); });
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
        padPopupBtn = featureButton(0, v -> togglePref(PREF_PAD_POPUP, true));
        resetPadBtn = featureButton(R.string.btn_reset_pad, v -> {
            SharedPreferences.Editor e = getSharedPreferences(PREFS, MODE_PRIVATE).edit();
            PadView.clearSavedPositions(e); // touch-editor-v1 dragged positions too
            e.remove(PREF_TOUCH)
                    .remove(PadView.PREF_PAD_CUSTOM)
                    .remove(PadView.PREF_NATIVE_SCALE)
                    .remove(PadView.PREF_PAD_OPACITY)
                    .putBoolean(PREF_PAD_POPUP, true)
                    .apply();
            updateSettingButtons();
            showStatus(R.string.pad_reset_done);
        });
        // Always present: the AOT cache exists in every build flavour.
        clearJitBtn = featureButton(0, v -> {
            File u = userDir(this);
            deleteRecursive(aotCacheDir(this));
            deleteRecursive(jitCacheDir(this));
            deleteRecursive(new File(u, "dxvk_cache"));
            deleteRecursive(new File(u, "mesa_cache"));
            deleteRecursive(new File(getCacheDir(), "mesa_cache"));
            new File(u, "app_process64.dxvk-cache").delete();
            new File(u, "vk_pipeline.cache").delete();
            updateJitCacheButton();
            showStatus(R.string.status_jit_cache_cleared);
        });
        copyLogBtn = featureButton(R.string.btn_copy_log, v -> copyRuntimeLog());
        exportLogBtn = featureButton(R.string.btn_export_log, v -> exportRuntimeLog());

        setupRow(presetBtn, "ic_gear", "lbl_preset", R.string.label_preset, MODE_CHEV);
        setupRow(resBtn, "ic_monitor", "lbl_resolution", R.string.label_resolution, MODE_CHEV);
        // gfx-clarity-v1: no new sprites (CI pins 78); existing icons,
        // live launcher-font labels.
        setupRow(aaBtn, "ic_monitor", null, R.string.label_aa, MODE_CHEV);
        setupRow(motionBlurBtn, "ic_sliders", null, R.string.label_motion_blur, MODE_CHEV);
        setupRow(dofBtn, "ic_sliders", null, R.string.label_dof, MODE_CHEV);
        setupRow(fpsBtn, "ic_gauge", "lbl_framerate", R.string.label_framerate, MODE_CHEV);
        // winfg-v1: no new sprites (CI pins 78); gauge icon reused, label
        // is live launcher-font text, value reuses val_on/val_off.
        setupRow(winfgBtn, "ic_gauge", null, R.string.label_winfg, MODE_CHEV);
        // upscale-v1 / re2-wiring-v1: no new sprites (CI pins 78).
        setupRow(upscaleBtn, "ic_monitor", null, R.string.label_upscale, MODE_CHEV);
        setupRow(sharpenBtn, "ic_sliders", null, R.string.label_sharpen, MODE_CHEV);
        setupRow(langBtn, "ic_info", null, R.string.label_language, MODE_CHEV);
        setupRow(drvBtn, "ic_chip", "lbl_vulkan", R.string.label_vulkan, MODE_CHEV);
        setupRow(hudBtn, "ic_hud", "lbl_hud", R.string.label_hud, MODE_CHEV);
        setupRow(touchBtn, "ic_touch", "lbl_touch", R.string.label_touch, MODE_CHEV);
        setupRow(camModeBtn, "ic_touch", null, R.string.label_cam_mode, MODE_CHEV);
        setupRow(exploreSensBtn, "ic_sliders", null, R.string.label_explore_sens, MODE_CHEV);
        setupRow(aimSensBtn, "ic_sliders", null, R.string.label_aim_sens, MODE_CHEV);
        setupRow(camSmoothBtn, "ic_gauge", null, R.string.label_cam_smooth, MODE_CHEV);
        setupRow(pitchScaleBtn, "ic_sliders", null, R.string.label_pitch_scale, MODE_CHEV);
        setupRow(camDzBtn, "ic_sliders", null, R.string.label_cam_dz, MODE_CHEV);
        setupRow(tpAccelBtn, "ic_gauge", null, R.string.label_tp_accel, MODE_CHEV);
        setupRow(gyroModeBtn, "ic_gauge", null, R.string.label_gyro_mode, MODE_CHEV);
        setupRow(gyroSensXBtn, "ic_sliders", null, R.string.label_gyro_sens_x, MODE_CHEV);
        setupRow(gyroSensYBtn, "ic_sliders", null, R.string.label_gyro_sens_y, MODE_CHEV);
        setupRow(gyroDzBtn, "ic_sliders", null, R.string.label_gyro_dz, MODE_CHEV);
        setupRow(touchPresetBtn, "ic_touch", null, R.string.label_touch_preset, MODE_CHEV);
        setupRow(alwaysWeaponsBtn, "ic_pad", null, R.string.label_always_weapons, MODE_TOGGLE);
        setupRow(aimToggleBtn, "ic_touch", null, R.string.label_aim_toggle, MODE_CHEV);
        setupRow(hapticBtn, "ic_sliders", null, R.string.label_touch_haptic, MODE_CHEV);
        setupRow(tapInteractBtn, "ic_touch", null, R.string.label_tap_interact, MODE_TOGGLE);
        setupRow(gamepadBtn, "ic_pad2", "lbl_gamepad", R.string.label_gamepad, MODE_RIGHT);
        setupRow(padCustomizeBtn, "ic_wrench", "lbl_customize", 0, MODE_ARROW);
        setupRow(padPopupBtn, "ic_popup", "lbl_popup", R.string.label_popup, MODE_TOGGLE);
        setupRow(resetPadBtn, "ic_reset", "lbl_reset", 0, MODE_ARROW);
        setupRow(importBtn, "ic_folder", "lbl_folder", 0, MODE_NONE);
        setupRow(manualPathBtn, "ic_folder", null, R.string.btn_manual_folder, MODE_ARROW);
        setupRow(unlinkFolderBtn, "ic_trash", null, R.string.btn_unlink_folder, MODE_NONE);
        setupRow(openExpBtn, "ic_sliders", null, R.string.btn_open_experimental, MODE_ARROW);
        setupRow(expEnabledBtn, "ic_sliders", null, R.string.label_exp_enabled, MODE_TOGGLE);
        setupRow(expRamBtn, "ic_chip", null, R.string.label_exp_ram, MODE_CHEV);
        setupRow(expVramBtn, "ic_chip", null, R.string.label_exp_vram, MODE_CHEV);
        setupRow(expSharedBtn, "ic_chip", null, R.string.label_exp_shared, MODE_CHEV);
        setupRow(expCompilerBtn, "ic_gauge", null, R.string.label_exp_compiler, MODE_CHEV);
        setupRow(expPipeLifeBtn, "ic_gear", null, R.string.label_exp_pipe_life, MODE_TOGGLE);
        setupRow(expMesaBtn, "ic_archive", null, R.string.label_exp_mesa, MODE_CHEV);
        setupRow(expLogRtBtn, "ic_info", null, R.string.label_exp_log_rt, MODE_TOGGLE);
        setupRow(expTilerBtn, "ic_chip", null, R.string.label_exp_tiler, MODE_CHEV);
        setupRow(expRelaxedBtn, "ic_gauge", null, R.string.label_exp_relaxed, MODE_TOGGLE);
        setupRow(expDefragBtn, "ic_archive", null, R.string.label_exp_defrag, MODE_CHEV);
        setupRow(expChunkBtn, "ic_chip", null, R.string.label_exp_chunk, MODE_CHEV);
        setupRow(expTuAlgoBtn, "ic_chip", null, R.string.label_exp_tu_algo, MODE_CHEV);
        setupRow(expTuGmemBtn, "ic_chip", null, R.string.label_exp_tu_gmem, MODE_TOGGLE);
        setupRow(expDxvkLogBtn, "ic_info", null, R.string.label_exp_dxvk_log, MODE_TOGGLE);
        setupRow(expGplBtn, "ic_gear", null, R.string.label_exp_gpl, MODE_CHEV);
        setupRow(expAfBtn, "ic_monitor", null, R.string.label_exp_af, MODE_CHEV);
        setupRow(expLodBtn, "ic_monitor", null, R.string.label_exp_lod, MODE_CHEV);
        setupRow(expCdynBtn, "ic_archive", null, R.string.label_exp_cdyn, MODE_CHEV);
        setupRow(expTessBtn, "ic_sliders", null, R.string.label_exp_tess, MODE_TOGGLE);
        setupRow(expHairBtn, "ic_sliders", null, R.string.label_exp_hair, MODE_TOGGLE);
        setupRow(expTsoBtn, "ic_gauge", null, R.string.label_exp_tso, MODE_CHEV);
        setupRow(expCpuGpuSyncBtn, "ic_gauge", null, R.string.label_exp_cpu_gpu_sync, MODE_TOGGLE);
        setupRow(expMaxLatBtn, "ic_chip", null, R.string.label_exp_max_lat, MODE_CHEV);
        setupRow(expResetBtn, "ic_reset", null, R.string.btn_exp_reset, MODE_ARROW);
        setupRow(packBtn, "ic_archive", "lbl_pack", 0, MODE_NONE);
        setupRow(importDrvBtn, "ic_chip", "lbl_importdrv", 0, MODE_NONE);
        setupRow(removeDrvBtn, "ic_trash", "lbl_removedrv", 0, MODE_NONE);
        setupRow(clearJitBtn, "ic_trash", "lbl_clearcache", R.string.label_clear_cache, MODE_RIGHT);
        setupRow(copyLogBtn, "ic_archive", "lbl_copylog", 0, MODE_NONE);
        setupRow(exportLogBtn, "ic_download", "lbl_exportlog", 0, MODE_NONE);

        locationView = new TextView(this);
        locationView.setTextColor(CREAM);
        locationView.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(34));
        locationView.setTypeface(font(true));
        locationView.setPadding(px(8), px(14), px(8), px(8));

        helpView = new TextView(this);
        helpView.setTextColor(CREAM_DIM);
        helpView.setTypeface(font(false));
        helpView.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(32));
        helpView.setPadding(px(8), px(12), px(8), px(8));

        // Graphics, approved concept: preset / resolution / frame rate /
        // Vulkan driver / HUD, all Left-Right cyclers. Driver selection
        // and HUD moved here from Options (same prefs, reachable once);
        // importing or removing a custom driver stays in Options.
        LinearLayout pageGfx = categoryPage();
        // gfx-clarity-v1 rows in the same scrolling panel (pad focus
        // scrolls the cursor on screen); 96 px rows like Controls.
        addFeature(pageGfx, presetBtn, 96, 10);
        addFeature(pageGfx, resBtn, 96, 10);
        addFeature(pageGfx, aaBtn, 96, 10);
        addFeature(pageGfx, motionBlurBtn, 96, 10);
        addFeature(pageGfx, dofBtn, 96, 10);
        addFeature(pageGfx, fpsBtn, 96, 10);
        addFeature(pageGfx, winfgBtn, 96, 10);
        addFeature(pageGfx, upscaleBtn, 96, 10);
        addFeature(pageGfx, sharpenBtn, 96, 10);
        addFeature(pageGfx, drvBtn, 96, 10);
        addFeature(pageGfx, hudBtn, 96, 10);

        // Controls: existing real gamepad/touch layout customization.
        LinearLayout pageControls = categoryPage();
        addFeature(pageControls, touchBtn, 96, 10);
        addFeature(pageControls, camModeBtn, 96, 10);
        addFeature(pageControls, exploreSensBtn, 96, 10);
        addFeature(pageControls, aimSensBtn, 96, 10);
        addFeature(pageControls, camSmoothBtn, 96, 10);
        addFeature(pageControls, pitchScaleBtn, 96, 10);
        addFeature(pageControls, camDzBtn, 96, 10);
        addFeature(pageControls, tpAccelBtn, 96, 10);
        addFeature(pageControls, gyroModeBtn, 96, 10);
        addFeature(pageControls, gyroSensXBtn, 96, 10);
        addFeature(pageControls, gyroSensYBtn, 96, 10);
        addFeature(pageControls, gyroDzBtn, 96, 10);
        addFeature(pageControls, touchPresetBtn, 96, 10);
        addFeature(pageControls, alwaysWeaponsBtn, 96, 10);
        addFeature(pageControls, aimToggleBtn, 96, 10);
        addFeature(pageControls, hapticBtn, 96, 10);
        addFeature(pageControls, tapInteractBtn, 96, 10);
        // Dynamic only: real connected pad name(s) or none, never a fake pad.
        addFeature(pageControls, gamepadBtn, 96, 10);
        addFeature(pageControls, padCustomizeBtn, 96, 10);
        addFeature(pageControls, padPopupBtn, 96, 10);
        addFeature(pageControls, resetPadBtn, 96, 10);
        LinearLayout.LayoutParams prevLp = new LinearLayout.LayoutParams(px(800), px(192));
        prevLp.gravity = Gravity.CENTER_HORIZONTAL;
        prevLp.topMargin = px(2);
        pageControls.addView(touchPreview(), prevLp);

        // Options, approved concept order first (scrollable): folder /
        // data pack / import driver / clear cache / logs, then the game
        // location, help and About text below the rows.
        LinearLayout pageOptions = categoryPage();
        addFeature(pageOptions, langBtn, 100, 10);
        addFeature(pageOptions, openExpBtn, 100, 10);
        addFeature(pageOptions, importBtn, 100, 10);
        addFeature(pageOptions, manualPathBtn, 100, 10);
        addFeature(pageOptions, unlinkFolderBtn, 100, 10);
        addFeature(pageOptions, packBtn, 100, 10);
        addFeature(pageOptions, importDrvBtn, 100, 10);
        addFeature(pageOptions, removeDrvBtn, 100, 10);
        if (clearJitBtn != null) addFeature(pageOptions, clearJitBtn, 100, 10);
        addFeature(pageOptions, exportLogBtn, 100, 10);
        addFeature(pageOptions, copyLogBtn, 100, 10);
        if (fontLauncher == null && enSprites && ice("lbl_about") != null) {
            ImageView aboutHdr = new ImageView(this);
            aboutHdr.setImageBitmap(ice("lbl_about"));
            aboutHdr.setScaleType(ImageView.ScaleType.FIT_XY);
            aboutHdr.setContentDescription(getString(R.string.sec_about));
            LinearLayout.LayoutParams ahLp = new LinearLayout.LayoutParams(
                    px(ice("lbl_about").getWidth()), px(ice("lbl_about").getHeight()));
            ahLp.topMargin = px(26); ahLp.leftMargin = px(8); ahLp.bottomMargin = px(6);
            pageOptions.addView(aboutHdr, ahLp);
        } else {
            TextView aboutHdr = new TextView(this);
            aboutHdr.setText(R.string.sec_about);
            aboutHdr.setTextColor(ICE);
            aboutHdr.setTypeface(fontLauncher != null ? fontLauncher : font(true));
            aboutHdr.setIncludeFontPadding(false);
            aboutHdr.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(fontLauncher != null ? 72 : 46));
            aboutHdr.setPadding(px(8), px(26), 0, px(6));
            pageOptions.addView(aboutHdr);
        }
        pageOptions.addView(locationView);
        pageOptions.addView(helpView);
        TextView aboutView = new TextView(this);
        aboutView.setText(getString(R.string.about_text, BuildConfig.VERSION_NAME));
        aboutView.setTextColor(CREAM_DIM);
        aboutView.setTypeface(font(false));
        aboutView.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(32));
        aboutView.setPadding(px(8), px(8), px(8), px(18));
        pageOptions.addView(aboutView);
        repoBtn = featureButton(R.string.btn_repo, v -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW,
                        Uri.parse("https://github.com/Rinto02/rise-of-the-tomb-raider-android-aot")));
            } catch (Exception ignored) { }
        });
        setupRow(repoBtn, "ic_info", "lbl_repo", R.string.label_repo, MODE_RIGHT);
        repoBtn.valueText = "github.com/Rinto02";
        addFeature(pageOptions, repoBtn, 100, 10);

        // Experimental (Phase 1, Commit 1 active keys ONLY — synced with <userDir>/preferences.txt).
        LinearLayout pageExp = categoryPage();
        addFeature(pageExp, expEnabledBtn, 96, 10);
        addFeature(pageExp, expRamBtn, 96, 10);
        addFeature(pageExp, expVramBtn, 96, 10);
        addFeature(pageExp, expSharedBtn, 96, 10);
        addFeature(pageExp, expCompilerBtn, 96, 10);
        addFeature(pageExp, expPipeLifeBtn, 96, 10);
        addFeature(pageExp, expMesaBtn, 96, 10);
        addFeature(pageExp, expLogRtBtn, 96, 10);
        addFeature(pageExp, expTilerBtn, 96, 10);
        addFeature(pageExp, expRelaxedBtn, 96, 10);
        addFeature(pageExp, expDefragBtn, 96, 10);
        addFeature(pageExp, expChunkBtn, 96, 10);
        addFeature(pageExp, expTuAlgoBtn, 96, 10);
        addFeature(pageExp, expTuGmemBtn, 96, 10);
        addFeature(pageExp, expDxvkLogBtn, 96, 10);
        addFeature(pageExp, expGplBtn, 96, 10);
        addFeature(pageExp, expAfBtn, 96, 10);
        addFeature(pageExp, expLodBtn, 96, 10);
        addFeature(pageExp, expCdynBtn, 96, 10);
        addFeature(pageExp, expTessBtn, 96, 10);
        addFeature(pageExp, expHairBtn, 96, 10);
        addFeature(pageExp, expTsoBtn, 96, 10);
        addFeature(pageExp, expCpuGpuSyncBtn, 96, 10);
        addFeature(pageExp, expMaxLatBtn, 96, 10);
        addFeature(pageExp, expResetBtn, 96, 10);
        expHintView = new TextView(this);
        expHintView.setTextColor(CREAM_DIM);
        expHintView.setTypeface(font(false));
        expHintView.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(30));
        expHintView.setPadding(px(8), px(14), px(8), px(16));
        pageExp.addView(expHintView);

        // Left/right on the pad steps these rows; a tap/A is one step
        // forward, exactly as the old buttons behaved.
        cyclers.put(presetBtn, this::cyclePreset);
        cyclers.put(resBtn, this::cycleRes);
        cyclers.put(aaBtn, this::cycleAa);
        cyclers.put(motionBlurBtn, d -> togglePref(PREF_MOTION_BLUR, false));
        cyclers.put(dofBtn, d -> togglePref(PREF_DOF, false));
        cyclers.put(fpsBtn, this::cycleFps);
        cyclers.put(winfgBtn, d -> togglePref(PREF_WINFG, false));
        cyclers.put(upscaleBtn, this::cycleUpscale);
        cyclers.put(sharpenBtn, this::cycleSharpen);
        cyclers.put(langBtn, this::cycleLang);
        cyclers.put(hudBtn, d -> togglePref(PREF_HUD, true));
        cyclers.put(drvBtn, this::cycleDriver);
        cyclers.put(padPopupBtn, d -> togglePref(PREF_PAD_POPUP, true));
        cyclers.put(camModeBtn, d -> { UserPrefs u = prefsFile(); u.cameraMode = UserPrefs.cycle(u.cameraMode, UserPrefs.CAMERA_MODES, d); saveUserPrefs(); });
        cyclers.put(exploreSensBtn, d -> { UserPrefs u = prefsFile(); u.exploreSensitivity = UserPrefs.cycleFloat(u.exploreSensitivity, UserPrefs.SENS_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(aimSensBtn, d -> { UserPrefs u = prefsFile(); u.aimSensitivity = UserPrefs.cycleFloat(u.aimSensitivity, UserPrefs.SENS_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(camSmoothBtn, d -> { UserPrefs u = prefsFile(); u.cameraSmooth = UserPrefs.cycleFloat(u.cameraSmooth, UserPrefs.SMOOTH_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(pitchScaleBtn, d -> { UserPrefs u = prefsFile(); u.cameraPitchScale = UserPrefs.cycleFloat(u.cameraPitchScale, UserPrefs.PITCH_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(camDzBtn, d -> { UserPrefs u = prefsFile(); u.cameraDeadzoneDp = UserPrefs.cycleFloat(u.cameraDeadzoneDp, UserPrefs.DEADZONE_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(tpAccelBtn, d -> { UserPrefs u = prefsFile(); u.trackpadAccel = UserPrefs.cycleFloat(u.trackpadAccel, UserPrefs.ACCEL_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expEnabledBtn, d -> { UserPrefs u = prefsFile(); u.experimentalEnabled = !u.experimentalEnabled; saveUserPrefs(); });
        cyclers.put(expRamBtn, d -> { UserPrefs u = prefsFile(); u.ramProfile = UserPrefs.cycle(u.ramProfile, UserPrefs.RAM_PROFILES, d); saveUserPrefs(); });
        cyclers.put(expVramBtn, d -> { UserPrefs u = prefsFile(); u.maxDeviceMemoryMB = UserPrefs.cycle(u.maxDeviceMemoryMB, UserPrefs.VRAM_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expSharedBtn, d -> { UserPrefs u = prefsFile(); u.maxSharedMemoryMB = UserPrefs.cycle(u.maxSharedMemoryMB, UserPrefs.SHARED_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expCompilerBtn, d -> { UserPrefs u = prefsFile(); u.compilerThreads = UserPrefs.cycle(u.compilerThreads, UserPrefs.COMPILER_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expPipeLifeBtn, d -> { UserPrefs u = prefsFile(); u.trackPipelineLifetime = !u.trackPipelineLifetime; saveUserPrefs(); });
        cyclers.put(expMesaBtn, d -> { UserPrefs u = prefsFile(); u.mesaShaderCacheMB = UserPrefs.cycleInt(u.mesaShaderCacheMB, UserPrefs.MESA_CACHE_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expLogRtBtn, d -> { UserPrefs u = prefsFile(); u.logRenderTargets = !u.logRenderTargets; saveUserPrefs(); });
        cyclers.put(expTilerBtn, d -> { UserPrefs u = prefsFile(); u.tilerMode = UserPrefs.cycle(u.tilerMode, UserPrefs.TRI_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expRelaxedBtn, d -> { UserPrefs u = prefsFile(); u.relaxedGraphicsBarriers = !u.relaxedGraphicsBarriers; saveUserPrefs(); });
        cyclers.put(expDefragBtn, d -> { UserPrefs u = prefsFile(); u.memoryDefrag = UserPrefs.cycle(u.memoryDefrag, UserPrefs.TRI_OPTIONS, d); saveUserPrefs(); });
        cyclers.put(expChunkBtn, d -> { UserPrefs u = prefsFile(); u.dxvkChunkSizeMB = UserPrefs.cycle(u.dxvkChunkSizeMB, UserPrefs.CHUNK_OPTIONS, d); saveUserPrefs(); });

        // Focus order, exactly the rows above. Disabled/hidden rows
        // (empty cache, no custom driver) are skipped live.
        pageButtons.add(new ArrayList<>(java.util.Arrays.asList(presetBtn, resBtn, aaBtn, motionBlurBtn, dofBtn, fpsBtn, winfgBtn, upscaleBtn, sharpenBtn, drvBtn, hudBtn)));
        pageButtons.add(new ArrayList<>(java.util.Arrays.asList(
                touchBtn, camModeBtn, exploreSensBtn, aimSensBtn, camSmoothBtn, pitchScaleBtn,
                camDzBtn, tpAccelBtn, gamepadBtn, padCustomizeBtn, padPopupBtn, resetPadBtn)));
        List<Button> optionRows = new ArrayList<>(java.util.Arrays.asList(
                langBtn, openExpBtn, importBtn, manualPathBtn, unlinkFolderBtn, packBtn, importDrvBtn, removeDrvBtn));
        if (clearJitBtn != null) optionRows.add(clearJitBtn);
        optionRows.add(exportLogBtn);
        optionRows.add(copyLogBtn);
        optionRows.add(repoBtn);
        pageButtons.add(optionRows);
        pageButtons.add(new ArrayList<>(java.util.Arrays.asList(
                expEnabledBtn, expRamBtn, expVramBtn, expSharedBtn, expCompilerBtn,
                expPipeLifeBtn, expMesaBtn, expLogRtBtn,
                expTilerBtn, expRelaxedBtn, expDefragBtn, expChunkBtn, expResetBtn)));

        // Settings panel: same ice-glass slot as the menu, cyan header +
        // touch close (the pad uses B). Hidden until a section is opened.
        contentPanel = new LinearLayout(this);
        contentPanel.setOrientation(LinearLayout.VERTICAL);
        contentPanel.setVisibility(View.GONE);
        contentPanel.setBackground(panelDrawable());
        contentPanel.setPadding(px(46), 0, px(46), px(24));
        headerHost = new FrameLayout(this);
        headerImg = new ImageView(this);
        headerImg.setScaleType(ImageView.ScaleType.FIT_XY);
        headerHost.addView(headerImg);
        headerStrip = new ImageView(this);
        headerStrip.setImageBitmap(ice("opt_strip"));
        headerStrip.setScaleType(ImageView.ScaleType.FIT_XY);
        headerStrip.setVisibility(View.GONE);
        FrameLayout.LayoutParams stripLp = new FrameLayout.LayoutParams(px(958), px(40));
        stripLp.leftMargin = px(20);
        stripLp.topMargin = px(102);
        headerHost.addView(headerStrip, stripLp);
        panelTitle = new TextView(this);
        panelTitle.setTextColor(Color.rgb(140, 235, 255));
        panelTitle.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(fontLauncher != null ? 86 : 52));
        panelTitle.setTypeface(fontLauncher != null ? fontLauncher : font(true));
        panelTitle.setIncludeFontPadding(false);
        panelTitle.setGravity(Gravity.CENTER_VERTICAL);
        if (fontLauncher != null) panelTitle.setLetterSpacing(0.03f);
        panelTitle.setAllCaps(true);
        panelTitle.setShadowLayer(px(10), 0, 0, Color.argb(170, 50, 190, 255));
        panelTitle.setVisibility(View.GONE);
        FrameLayout.LayoutParams ptLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        ptLp.leftMargin = px(8);
        ptLp.topMargin = px(30);
        headerHost.addView(panelTitle, ptLp);
        // Touch close only (the pad uses B); small and dim, as the concepts
        // have no chrome here.
        Button closeBtn = new Button(this);
        closeBtn.setText("\u00d7");
        closeBtn.setTypeface(font(false));
        closeBtn.setFocusable(false);
        closeBtn.setTextColor(Color.argb(170, 178, 205, 225));
        closeBtn.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(48));
        closeBtn.setMinWidth(0);
        closeBtn.setMinimumWidth(0);
        closeBtn.setMinHeight(0);
        closeBtn.setMinimumHeight(0);
        closeBtn.setPadding(0, 0, 0, 0);
        closeBtn.setStateListAnimator(null);
        closeBtn.setBackgroundColor(Color.TRANSPARENT);
        closeBtn.setContentDescription(getString(R.string.btn_close));
        closeBtn.setOnClickListener(v -> { playIceTap(); closeCategory(); });
        FrameLayout.LayoutParams closeLp = new FrameLayout.LayoutParams(px(76), px(76));
        closeLp.gravity = Gravity.TOP | Gravity.END;
        closeLp.topMargin = px(14);
        headerHost.addView(closeBtn, closeLp);
        contentPanel.addView(headerHost, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, px(118)));
        catPages = new View[]{pageGfx, pageControls, pageOptions, pageExp};
        FrameLayout pageHost = new FrameLayout(this);
        for (View page : catPages) {
            ScrollView pageScroll = new ScrollView(this);
            pageScroll.setFillViewport(true);
            pageScroll.setFocusable(false);
            pageScroll.setVerticalScrollBarEnabled(true);
            pageScroll.setScrollBarStyle(View.SCROLLBARS_INSIDE_OVERLAY);
            pageScroll.addView(page);
            pageHost.addView(pageScroll, new FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
        View[] wrappers = new View[catPages.length];
        for (int i = 0; i < wrappers.length; i++) wrappers[i] = pageHost.getChildAt(i);
        catPages = wrappers;
        contentPanel.addView(pageHost, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));
        contentPanel.addView(new IceHints(true), new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, px(68)));
        panelSlot.addView(contentPanel, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Progress / status sheet, added LAST so import progress and
        // results always draw in front of the settings panel (the old
        // panel sat behind it and hid the bar). showStatus/setBusy also
        // bring it to front.
        progressPanel = new LinearLayout(this);
        progressPanel.setVisibility(View.GONE);
        progressPanel.setOrientation(LinearLayout.VERTICAL);
        progressPanel.setPadding(px(46), px(30), px(40), px(32));
        progressPanel.setBackground(panelDrawable());
        LinearLayout statusRow = new LinearLayout(this);
        statusRow.setOrientation(LinearLayout.HORIZONTAL);
        statusRow.setGravity(Gravity.CENTER_VERTICAL);
        status = new TextView(this);
        status.setTextColor(ICE);
        status.setTypeface(font(false));
        status.setTextSize(TypedValue.COMPLEX_UNIT_PX, px(36));
        status.setMaxLines(3);
        status.setEllipsize(android.text.TextUtils.TruncateAt.END);
        statusRow.addView(status, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        cancelBtn = new Button(this);
        cancelBtn.setText(R.string.btn_cancel);
        cancelBtn.setAllCaps(true);
        cancelBtn.setTypeface(font(true));
        cancelBtn.setFocusable(false);
        cancelBtn.setStateListAnimator(null);
        cancelBtn.setVisibility(View.GONE);
        cancelBtn.setOnClickListener(v -> { playIceTap(); if (importer != null) importer.cancel(); });
        LinearLayout.LayoutParams cancelLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, px(84));
        cancelLp.leftMargin = dp(12);
        statusRow.addView(cancelBtn, cancelLp);
        progressPanel.addView(statusRow);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setProgressTintList(android.content.res.ColorStateList.valueOf(CYAN));
        bar.setProgressBackgroundTintList(android.content.res.ColorStateList.valueOf(Color.argb(70, 220, 235, 246)));
        bar.setVisibility(View.GONE);
        LinearLayout.LayoutParams barLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(6));
        barLp.topMargin = dp(10);
        progressPanel.addView(bar, barLp);
        FrameLayout.LayoutParams ppLp = new FrameLayout.LayoutParams(
                Math.min(px(1250), screenW - px(160)), ViewGroup.LayoutParams.WRAP_CONTENT);
        ppLp.gravity = Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL;
        ppLp.bottomMargin = px(36);
        root.addView(progressPanel, ppLp);

        // Touch and pad share one cursor: touching a row moves it there,
        // so picking the pad up mid-settings continues from the same row.
        for (Button row : menuButtons) {
            row.setOnTouchListener((v, e) -> {
                if (e.getAction() == MotionEvent.ACTION_DOWN && usable(row)) setFocused(row, false);
                return false;
            });
        }
        for (List<Button> page : pageButtons) {
            for (Button row : page) {
                row.setOnTouchListener((v, e) -> {
                    if (e.getAction() == MotionEvent.ACTION_DOWN && usable(row)) setFocused(row, true);
                    return false;
                });
            }
        }
        focusedButton = play;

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
        reloadUserPrefs();
        updateJitCacheButton();
        updateSettingButtons();
        if (hasAllFilesAccess(this)) {
            if (pendingPickFolder) {
                pendingPickFolder = false;
                launchFolderPicker();
            } else if (pendingManualPath) {
                pendingManualPath = false;
                promptManualGamePath();
            } else if (pendingStartGame) {
                pendingStartGame = false;
                if (play != null && importer == null) refresh();
                if (GameImporter.installed(gameDir(this))) { startGame(); return; }
            }
        } else {
            File saved = savedExternalGameDir(this);
            if (saved != null && !permPromptedOnResume) {
                permPromptedOnResume = true;
                promptRegrantStorageAccess(saved);
            }
        }
        if (play != null && importer == null) refresh();
    }

    @Override public void onRequestPermissionsResult(int req, String[] perms, int[] results) {
        super.onRequestPermissionsResult(req, perms, results);
        if (req == REQ_STORAGE_PERM) {
            if (hasAllFilesAccess(this)) {
                if (pendingPickFolder) { pendingPickFolder = false; launchFolderPicker(); }
                else if (pendingManualPath) { pendingManualPath = false; promptManualGamePath(); }
                else if (pendingStartGame) {
                    pendingStartGame = false;
                    refresh();
                    if (GameImporter.installed(gameDir(this))) startGame();
                } else {
                    refresh();
                }
            } else {
                pendingPickFolder = false;
                pendingManualPath = false;
                pendingStartGame = false;
                showStatus(R.string.status_perm_needed);
            }
        }
    }

    @Override protected void onPause() {
        // No held stick repeat or half-pressed A survives into the game.
        stopStickRepeat();
        confirmKeyDown = 0;
        super.onPause();
    }

    @Override protected void onDestroy() {
        if (inputManager != null) inputManager.unregisterInputDeviceListener(gamepadListener);
        if (tapPool != null) { tapPool.release(); tapPool = null; }
        super.onDestroy();
    }

    /** Transient message in the bottom status sheet (import progress,
     *  log/driver results). Game location is NOT shown there anymore;
     *  it lives in Options (locationView). Auto-hides when idle. */
    private void showStatus(CharSequence msg) {
        if (status == null) return;
        status.setText(msg);
        if (progressPanel != null) {
            progressPanel.setVisibility(View.VISIBLE);
            progressPanel.bringToFront();
        }
        ui.removeCallbacks(hideStatus);
        if (importer == null) ui.postDelayed(hideStatus, 4000);
    }
    private void showStatus(int res) { showStatus(getString(res)); }
    private final Runnable hideStatus = () -> {
        if (importer == null && progressPanel != null) progressPanel.setVisibility(View.GONE);
    };

    private void refresh() {
        migrateLegacySaves();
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

        File saved = savedExternalGameDir(this);
        boolean permMissing = saved != null && !hasAllFilesAccess(this);
        File found = gameDir(this);
        boolean ok = GameImporter.installed(found);
        List<File> packSearch = new ArrayList<>(allObbDirs(this));
        packSearch.add(GameImporter.HUB_FALLBACK);
        File pack = (ok || permMissing) ? null : GameImporter.findPack(packSearch);
        if (pack != null && importer == null) { unpack(pack, pack::delete); return; }
        play.setEnabled(true);
        play.setAlpha(1f);
        play.setText(R.string.menu_start);
        if (menuHint != null) menuHint.setVisibility((ok && !permMissing) ? View.GONE : View.VISIBLE);
        if (unlinkFolderBtn != null) unlinkFolderBtn.setVisibility(saved != null ? View.VISIBLE : View.GONE);
        ensureValidFocus();
        if (permMissing) {
            locationView.setText(getString(R.string.status_perm_revoked, saved.getAbsolutePath()));
        } else if (ok) {
            String src;
            if (isExternalLinkedDir(this, found)) src = getString(R.string.status_source_external);
            else if (isSdCard(this, found)) src = getString(R.string.status_source_sdcard);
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
        importBtn.setEnabled(!busy);
        if (manualPathBtn != null) manualPathBtn.setEnabled(!busy);
        if (unlinkFolderBtn != null) unlinkFolderBtn.setEnabled(!busy);
        packBtn.setEnabled(!busy);
        if (progressPanel != null) {
            progressPanel.setVisibility(busy ? View.VISIBLE : View.GONE);
            if (busy) progressPanel.bringToFront();
        }
        cancelBtn.setVisibility(busy ? View.VISIBLE : View.GONE);
        bar.setVisibility(busy ? View.VISIBLE : View.GONE);
        ensureValidFocus();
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
        migrateSavesToPrivate(this); // waits for the refresh() worker if running
        stopStickRepeat();
        confirmKeyDown = 0;
        SharedPreferences p = getSharedPreferences(PREFS, MODE_PRIVATE);
        Intent i = new Intent(this, RottrActivity.class);
        i.putExtra("game_dir", gameDir(this).getAbsolutePath());
        i.putExtra("user_dir", userDir(this).getAbsolutePath());
        i.putExtra("save_dir", saveDir(this).getAbsolutePath());
        i.putExtra("res_mode", currentResMode(p));
        i.putExtra("aa_mode", aaMode(p));
        i.putExtra("motion_blur", p.getBoolean(PREF_MOTION_BLUR, false));
        i.putExtra("depth_of_field", p.getBoolean(PREF_DOF, false));
        i.putExtra("gfx_preset", p.getString(PREF_PRESET, defaultPreset()));
        i.putExtra("fps_cap", p.getInt(PREF_FPS, defaultFps()));
        i.putExtra("winfg_x2", p.getBoolean(PREF_WINFG, false));
        i.putExtra("upscale_mode", upscaleMode(p));
        i.putExtra("upscale_sharpen", sharpenMode(p));
        i.putExtra("game_lang", gameLang(p));
        i.putExtra("pad_popup", p.getBoolean(PREF_PAD_POPUP, true));
        i.putExtra("hud_on", p.getBoolean(PREF_HUD, true));
        reloadUserPrefs();
        prefsFile().writeToIntent(i);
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


    /** touch-editor-v1: real per-button positioning. GAME / AIM /
     *  WEAPON / NAV tabs show the controls that state shows in the
     *  game and every one drags with a finger (shared controls have
     *  one position); +/- still resize all touch controls together
     *  and the slider sets opacity. Reset only resets the working
     *  copy, Save is the only writer, and Cancel / Back / B close
     *  without touching the saved layout. */
    private void openPadEditor() {
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.argb(255, 6, 13, 22));
        PadView editor = new PadView(this, 1f);
        UserPrefs upEd = prefsFile();
        editor.setErgonomicsConfig(upEd.touchPreset, upEd.alwaysShowWeapons, upEd.aimToggle, 0f, false);
        editor.setEditMode(true);
        root.addView(editor, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        LinearLayout bar = new LinearLayout(this);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(8), dp(2), dp(8), dp(2));
        bar.setBackground(panelDrawable());
        // State tabs, in PadView EDIT_* order. The old "+/- size"
        // title moved into the editor canvas hint, so the single
        // compact bar still clears the top control row.
        Button[] tabs = new Button[4];
        String[] tabNames = {"GAME", "AIM", "WEAPON", "NAV"};
        for (int i = 0; i < tabs.length; i++) {
            final int tab = i;
            Button b = new Button(this);
            b.setText(tabNames[i]);
            b.setMinWidth(0); b.setMinimumWidth(0);
            b.setPadding(dp(7), 0, dp(7), 0);
            b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            b.setTypeface(font(true));
            b.setTextColor(i == PadView.EDIT_GAME ? CYAN : ICE_DIM);
            b.setBackground(new IceDrawable("row_normal", 42, 26));
            b.setStateListAnimator(null);
            b.setOnClickListener(v -> {
                editor.setEditTab(tab);
                for (int j = 0; j < tabs.length; j++)
                    tabs[j].setTextColor(j == tab ? CYAN : ICE_DIM);
            });
            tabs[i] = b;
            bar.addView(b);
        }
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
        smaller.setOnClickListener(v -> editor.adjustScale(0.9f));
        bar.addView(smaller);
        Button bigger = new Button(this); bigger.setText("+");
        bigger.setMinWidth(0); bigger.setMinimumWidth(0); bigger.setPadding(dp(10), 0, dp(10), 0);
        bigger.setOnClickListener(v -> editor.adjustScale(1.1f));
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
        for (Button e : new Button[]{smaller, bigger, reset, cancel, done}) {
            e.setTypeface(font(true));
            e.setTextColor(ICE);
            e.setBackground(new IceDrawable("row_normal", 42, 26));
            e.setStateListAnimator(null);
        }
        // Compact bar centred at the top, clear of the arc and sticks.
        FrameLayout.LayoutParams barLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        barLp.topMargin = dp(4);
        root.addView(bar, barLp);
        ViewGroup content = findViewById(android.R.id.content);
        content.addView(root, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        padEditorRoot = root;
        stopStickRepeat();
        cancel.setOnClickListener(v -> closePadEditor());
        done.setOnClickListener(v -> {
            editor.saveCustom();
            closePadEditor();
            showStatus(R.string.pad_editor_saved);
        });
    }

    private boolean ensureAllFilesAccess() {
        if (hasAllFilesAccess(this)) return true;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                Intent intent = new Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
                intent.setData(Uri.parse("package:" + getPackageName()));
                startActivity(intent);
            } catch (Exception e) {
                try {
                    startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Exception ignored) { }
            }
        } else {
            requestPermissions(new String[]{ android.Manifest.permission.READ_EXTERNAL_STORAGE }, REQ_STORAGE_PERM);
        }
        showStatus(R.string.status_perm_needed);
        return false;
    }

    private void promptRegrantStorageAccess(File saved) {
        new android.app.AlertDialog.Builder(this)
                .setTitle(R.string.status_perm_regrant_title)
                .setMessage(getString(R.string.status_perm_regrant_msg, saved.getAbsolutePath()))
                .setPositiveButton(R.string.status_perm_regrant_btn, (d, w) -> ensureAllFilesAccess())
                .setNegativeButton(R.string.btn_cancel, (d, w) -> { pendingStartGame = false; })
                .show();
    }

    private void launchFolderPicker() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        startActivityForResult(i, PICK_FOLDER);
    }

    private void pickFolder() {
        if (!ensureAllFilesAccess()) {
            pendingPickFolder = true;
            return;
        }
        launchFolderPicker();
    }

    private void promptManualGamePath() {
        if (!ensureAllFilesAccess()) {
            pendingManualPath = true;
            return;
        }
        File saved = savedExternalGameDir(this);
        android.widget.EditText input = new android.widget.EditText(this);
        input.setSingleLine(true);
        input.setHint(R.string.manual_folder_hint);
        input.setText(saved != null ? saved.getAbsolutePath() : getString(R.string.manual_folder_hint));
        new android.app.AlertDialog.Builder(this)
                .setTitle(R.string.manual_folder_title)
                .setMessage(R.string.manual_folder_msg)
                .setView(input)
                .setPositiveButton(R.string.manual_folder_save, (d, w) -> {
                    String raw = input.getText() != null ? input.getText().toString().trim() : "";
                    if (!raw.isEmpty()) selectInPlaceFolder(new File(raw));
                })
                .setNegativeButton(R.string.btn_cancel, null)
                .show();
    }

    /** SAFETY: Only clears the saved preference — NEVER deletes any files on disk. */
    private void unlinkExternalFolder() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().remove(PREF_GAME_DATA_DIR).apply();
        permPromptedOnResume = false;
        updateSettingButtons();
        refresh();
        showStatus(R.string.status_folder_unlinked);
    }

    /** Validates an existing PC game folder in-place (zero files copied). */
    private void selectInPlaceFolder(File candidate) {
        showStatus(getString(R.string.status_folder_validating, candidate.getAbsolutePath()));
        new Thread(() -> {
            File root = GameImporter.findRootFile(candidate);
            ui.post(() -> {
                if (root == null) {
                    showStatus(R.string.imp_missing_files);
                    return;
                }
                getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                        .putString(PREF_GAME_DATA_DIR, root.getAbsolutePath())
                        .apply();
                permPromptedOnResume = false;
                updateSettingButtons();
                refresh();
                showStatus(getString(R.string.status_folder_linked, root.getAbsolutePath()));
            });
        }, "validate-folder").start();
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
        String path = GameImporter.resolveTreeUriToPath(tree);
        if (path == null) {
            showStatus(R.string.status_saf_unsupported);
            return;
        }
        selectInPlaceFolder(new File(path));
    }
}
