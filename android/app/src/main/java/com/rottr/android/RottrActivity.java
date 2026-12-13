package com.rottr.android;

import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.hardware.input.InputManager;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.RelativeLayout;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/**
 * Runs Rise of the Tomb Raider via clean-room Cranelift AOT precompile (no JIT during gameplay):
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 AOT code cache, WASAPI audio sink, libadrenotools Vulkan loader, and Direct3D 11 via DXVK Native.
 */
public class RottrActivity extends SDLActivity {
    /** Split perf switch: intent extra wins, else saved pref (inheriting legacy master). */
    private static boolean perfExtra(android.content.Intent in, SharedPreferences prefs,
                                     String extra, String prefKey) {
        if (in != null && in.hasExtra(extra)) return in.getBooleanExtra(extra, true);
        return Launcher.perfPref(prefs, prefKey);
    }
    private PadView padView;
    private HudView hudView;
    private String touchMode = "auto";
    private boolean padPopup = true;
    private TextView padPopupView;
    private InputManager inputManager;
    private final java.util.Map<Integer, String> knownPads = new java.util.HashMap<>();
    private final Handler padHandler = new Handler(Looper.getMainLooper());
    private final Runnable hidePadPopup = () -> {
        if (padPopupView != null) padPopupView.setVisibility(View.GONE);
    };
    private final InputManager.InputDeviceListener gamepadListener = new InputManager.InputDeviceListener() {
        @Override public void onInputDeviceAdded(int deviceId) {
            InputDevice d = InputDevice.getDevice(deviceId);
            if (!PadView.isRealGamepad(d)) return;
            String name = PadView.gamepadName(d);
            if (name == null) name = getString(R.string.gamepad_generic);
            knownPads.put(deviceId, name);
            if ("auto".equals(touchMode) && padView != null) padView.hideForGamepad();
            showPadPopup(getString(R.string.gamepad_connected, name));
        }
        @Override public void onInputDeviceRemoved(int deviceId) {
            String name = knownPads.remove(deviceId);
            if (name == null) return;
            if (PadView.realGamepads().isEmpty() && padView != null) padView.showForNoGamepad();
            showPadPopup(getString(R.string.gamepad_disconnected, name));
        }
        @Override public void onInputDeviceChanged(int deviceId) { }
    };

    /** Gamepad connected/disconnected name popup, top-right under the HUD pill. */
    private void showPadPopup(String text) {
        if (!padPopup || padPopupView == null) return;
        padPopupView.setText(text);
        padPopupView.setVisibility(View.VISIBLE);
        padPopupView.bringToFront();
        padHandler.removeCallbacks(hidePadPopup);
        padHandler.postDelayed(hidePadPopup, 4000);
    }
    private LinearLayout bootOverlay;
    private TextView bootTitleView, bootSubView;
    private final long bootStartMs = System.currentTimeMillis();
    private final Handler bootHandler = new Handler(Looper.getMainLooper());
    private final Runnable bootPoll = new Runnable() {
        @Override public void run() {
            if (bootOverlay == null) return;
            long[] st = null;
            try { st = nativeBootStats(); } catch (Throwable ignored) { }
            if (st != null && st.length >= 3) {
                if (st[2] > 0) {
                    bootOverlay.setVisibility(View.GONE);
                    return;
                }
                long comp = st[0], cached = st[1];
                long waitedS = (System.currentTimeMillis() - bootStartMs) / 1000;
                if (comp > 0) {
                    bootSubView.setText(getString(R.string.boot_jit_compiling, comp, cached));
                } else if (cached > 0 && waitedS > 90) {
                    bootSubView.setText(getString(R.string.boot_stuck_hint, cached, waitedS));
                } else if (cached > 0) {
                    bootSubView.setText(getString(R.string.boot_jit_cached, cached));
                }
            }
            bootHandler.postDelayed(this, 400);
        }
    };

    @Override protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }

    static boolean hasBundledAot(android.content.Context ctx) {
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list != null) {
                for (String f : list) {
                    if (f != null && f.endsWith(".bin")) return true;
                }
            }
        } catch (Throwable ignored) { }
        return false;
    }

    static void seedBundledAotCache(android.content.Context ctx, File cacheDir) {
        if (ctx == null || cacheDir == null) return;
        try {
            String[] list = ctx.getAssets().list("aot");
            if (list == null || list.length == 0) return;
            if (!cacheDir.exists()) cacheDir.mkdirs();
            byte[] buf = new byte[262144];
            for (String name : list) {
                if (name == null || !name.endsWith(".bin")) continue;
                File out = new File(cacheDir, name);
                long assetLen = -1;
                try (android.content.res.AssetFileDescriptor afd = ctx.getAssets().openFd("aot/" + name)) {
                    assetLen = afd.getLength();
                } catch (Throwable ignored) { }
                if (out.exists() && assetLen > 0 && out.length() >= assetLen) continue;
                File tmp = new File(cacheDir, name + ".tmp");
                try (InputStream is = ctx.getAssets().open("aot/" + name);
                     FileOutputStream fos = new FileOutputStream(tmp)) {
                    int n;
                    while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                }
                if (out.exists()) out.delete();
                if (tmp.renameTo(out)) {
                }
            }
        } catch (Throwable t) {
            Log.w("ROTTRRecomp", "seedBundledAotCache failed: " + t);
        }
    }

    @Override protected String[] getArguments() {
        String g = getIntent() != null ? getIntent().getStringExtra("game_dir") : null;
        String u = getIntent() != null ? getIntent().getStringExtra("user_dir") : null;
        String userPath = u != null ? u : Launcher.userDir(this).getAbsolutePath();
        seedBundledAotCache(this, new File(userPath, "jit_cache"));
        return new String[] {
            g != null ? g : Launcher.gameDir(this).getAbsolutePath(),
            userPath
        };
    }

    static native void nativeSetPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    static native void nativeTap(float x, float y);
    static native void nativeLook(float dx, float dy);
    static native void nativeKey(int vk, boolean down);
    static native int nativeInputContext();
    static native void nativeMouseButton(int btn, boolean down);
    static native long[] nativeBootStats();
    static native long[] nativeHudStats();
    static native String nativeHudBadge();

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (mSurface == null) return;
        android.content.Intent in = getIntent();
        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        touchMode = (in != null && in.hasExtra("touch_mode")) ? in.getStringExtra("touch_mode") : prefs.getString(Launcher.PREF_TOUCH, "auto");
        padPopup = (in != null && in.hasExtra("pad_popup")) ? in.getBooleanExtra("pad_popup", true)
                : prefs.getBoolean(Launcher.PREF_PAD_POPUP, true);
        if (mLayout != null) {
            padView = new PadView(this, touchMode, 1f);
            mLayout.addView(padView,
                    new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

            /* Non-blocking first-boot AOT precompile indicator; hides automatically on first Vulkan Present */
            bootOverlay = new LinearLayout(this);
            bootOverlay.setOrientation(LinearLayout.HORIZONTAL);
            bootOverlay.setGravity(Gravity.CENTER_VERTICAL);
            bootOverlay.setClickable(false);
            bootOverlay.setFocusable(false);
            int padH = Math.round(18 * getResources().getDisplayMetrics().density);
            int padV = Math.round(12 * getResources().getDisplayMetrics().density);
            bootOverlay.setPadding(padH, padV, padH, padV);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(Color.argb(205, 14, 16, 22));
            bg.setCornerRadius(14 * getResources().getDisplayMetrics().density);
            bg.setStroke(2, Color.argb(120, 218, 56, 58));
            bootOverlay.setBackground(bg);

            ProgressBar spinner = new ProgressBar(this);
            int spSize = Math.round(28 * getResources().getDisplayMetrics().density);
            LinearLayout.LayoutParams spLp = new LinearLayout.LayoutParams(spSize, spSize);
            spLp.rightMargin = Math.round(14 * getResources().getDisplayMetrics().density);
            bootOverlay.addView(spinner, spLp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            bootTitleView = new TextView(this);
            bootTitleView.setText(R.string.boot_jit_title);
            bootTitleView.setTextColor(Color.WHITE);
            bootTitleView.setTextSize(14f);
            bootSubView = new TextView(this);
            bootSubView.setText(R.string.boot_jit_init);
            bootSubView.setTextColor(Color.argb(210, 200, 205, 215));
            bootSubView.setTextSize(12f);
            col.addView(bootTitleView);
            col.addView(bootSubView);
            bootOverlay.addView(col);

            RelativeLayout.LayoutParams olp = new RelativeLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            olp.addRule(RelativeLayout.CENTER_IN_PARENT);
            mLayout.addView(bootOverlay, olp);
            bootHandler.postDelayed(bootPoll, 500);

            /* Small top-right HUD pill: FPS / CPU / GPU / battery temp only
             * (default on, launcher toggle; tap = FPS-only, long-press = hide).
             * Right margin clears the PadView "Pad" toggle in the corner. */
            boolean hudOn = (in != null && in.hasExtra("hud_on")) ? in.getBooleanExtra("hud_on", true)
                    : prefs.getBoolean(Launcher.PREF_HUD, true);
            if (hudOn) {
                hudView = new HudView(this);
                RelativeLayout.LayoutParams hlp = new RelativeLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                hlp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
                hlp.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
                hlp.topMargin = Math.round(4 * getResources().getDisplayMetrics().density);
                hlp.rightMargin = Math.round(72 * getResources().getDisplayMetrics().density);
                mLayout.addView(hudView, hlp);
                hudView.start();
            }

            /* Gamepad name popup: top-right, under the HUD pill, auto-hides. */
            float dens = getResources().getDisplayMetrics().density;
            padPopupView = new TextView(this);
            padPopupView.setTextColor(Color.rgb(243, 236, 222));
            padPopupView.setTextSize(13f);
            padPopupView.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);
            padPopupView.setPadding(Math.round(14 * dens), Math.round(7 * dens),
                    Math.round(14 * dens), Math.round(7 * dens));
            GradientDrawable popBg = new GradientDrawable();
            popBg.setColor(Color.argb(205, 14, 16, 12));
            popBg.setCornerRadius(20 * dens);
            popBg.setStroke(Math.max(1, Math.round(dens)), Color.argb(180, 232, 178, 84));
            padPopupView.setBackground(popBg);
            padPopupView.setVisibility(View.GONE);
            padPopupView.setClickable(false);
            padPopupView.setFocusable(false);
            RelativeLayout.LayoutParams plp = new RelativeLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            plp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
            plp.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
            plp.topMargin = Math.round(40 * dens);
            plp.rightMargin = Math.round(12 * dens);
            mLayout.addView(padPopupView, plp);

            /* Live gamepad connect/disconnect + initial connected name. */
            inputManager = (InputManager) getSystemService(INPUT_SERVICE);
            if (inputManager != null) inputManager.registerInputDeviceListener(gamepadListener, padHandler);
            for (InputDevice d : PadView.realGamepads()) {
                String name = PadView.gamepadName(d);
                if (name == null) name = getString(R.string.gamepad_generic);
                knownPads.put(d.getId(), name);
            }
            if (!knownPads.isEmpty()) {
                String first = knownPads.values().iterator().next();
                padHandler.postDelayed(() -> showPadPopup(getString(R.string.gamepad_connected, first)), 900);
            }
        }

        /* Accessible saves in Android/media/<pkg>/saves */
        String saveDir = (in != null && in.hasExtra("save_dir")) ? in.getStringExtra("save_dir") : Launcher.saveDir(this).getAbsolutePath();
        nativeSetenv("W64_SAVEDIR", saveDir);

        /* Graphics preset & FPS cap */
        String preset = (in != null && in.hasExtra("gfx_preset")) ? in.getStringExtra("gfx_preset") : prefs.getString(Launcher.PREF_PRESET, "balanced");
        int fpsCap = (in != null && in.hasExtra("fps_cap")) ? in.getIntExtra("fps_cap", 60) : prefs.getInt(Launcher.PREF_FPS, 60);
        nativeSetenv("W64_GFX_PRESET", preset);
        nativeSetenv("W64_FPS_CAP", String.valueOf(fpsCap));
        /* Split perf switches: each feature its own env, unset inherits legacy master. */
        boolean perfAsync = perfExtra(in, prefs, "perf_async", Launcher.PREF_PERF_ASYNC);
        boolean perfAffinity = perfExtra(in, prefs, "perf_affinity", Launcher.PREF_PERF_AFFINITY);
        boolean perfLatency = perfExtra(in, prefs, "perf_latency", Launcher.PREF_PERF_LATENCY);
        boolean perfCache = perfExtra(in, prefs, "perf_cache", Launcher.PREF_PERF_CACHE);
        boolean perfLight = perfExtra(in, prefs, "perf_light", Launcher.PREF_PERF_LIGHT);
        nativeSetenv("W64_PERF_ASYNC", perfAsync ? "1" : "0");
        nativeSetenv("W64_PERF_AFFINITY", perfAffinity ? "1" : "0");
        nativeSetenv("W64_PERF_LATENCY", perfLatency ? "1" : "0");
        nativeSetenv("W64_PERF_CACHE", perfCache ? "1" : "0");
        nativeSetenv("W64_PERF_LIGHT", perfLight ? "1" : "0");
        /* Graphics compression switches: each its own env, native forces the
         * matching game registry value at launch (see rottr_apply_gfx_switches). */
        nativeSetenv("W64_GFX_SCALE", String.valueOf(
                (in != null && in.hasExtra("gfx_scale")) ? in.getIntExtra("gfx_scale", 100)
                        : prefs.getInt(Launcher.PREF_GFX_SCALE, 100)));
        String[][] gfxSwitches = {
            {"gfx_tex_low", Launcher.PREF_GFX_TEX_LOW, "W64_GFX_TEX_LOW"},
            {"gfx_shadow_low", Launcher.PREF_GFX_SHADOW_LOW, "W64_GFX_SHADOW_LOW"},
            {"gfx_contact_off", Launcher.PREF_GFX_CONTACT_OFF, "W64_GFX_CONTACT_OFF"},
            {"gfx_ao_off", Launcher.PREF_GFX_AO_OFF, "W64_GFX_AO_OFF"},
            {"gfx_aa_smaa", Launcher.PREF_GFX_AA_SMAA, "W64_GFX_AA_SMAA"},
            {"gfx_aniso_tri", Launcher.PREF_GFX_ANISO_TRI, "W64_GFX_ANISO_TRI"},
            {"gfx_cas", Launcher.PREF_GFX_CAS, "W64_GFX_CAS"},
            {"gfx_vol_off", Launcher.PREF_GFX_VOL_OFF, "W64_GFX_VOL_OFF"},
            {"gfx_tess_off", Launcher.PREF_GFX_TESS_OFF, "W64_GFX_TESS_OFF"},
            {"gfx_ssr_off", Launcher.PREF_GFX_SSR_OFF, "W64_GFX_SSR_OFF"},
            {"gfx_lod_low", Launcher.PREF_GFX_LOD_LOW, "W64_GFX_LOD_LOW"},
        };
        for (String[] g : gfxSwitches) {
            boolean on = (in != null && in.hasExtra(g[0]))
                    ? in.getBooleanExtra(g[0], true) : Launcher.gfxPref(prefs, g[1]);
            nativeSetenv(g[2], on ? "1" : "0");
        }
        /* ZeroFG frame generation multiplier (0=off, 2/3/4); native presenter
         * hook in gfx/dxvk/zerofg_presenter.cpp, default off. */
        nativeSetenv("ROTTR_ZEROFG", String.valueOf(
                (in != null && in.hasExtra("zerofg")) ? in.getIntExtra("zerofg", 0)
                        : prefs.getInt(Launcher.PREF_ZEROFG, 0)));
        nativeSetenv("W64_PERF_TWEAKS",
                (perfAsync || perfAffinity || perfLatency || perfCache || perfLight) ? "1" : "0");
        android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
        /* Most 120 Hz OLED panels reject 30 Hz and fall back to 120 Hz; request 60 Hz (exact 2x divider) for 30 FPS. */
        lp.preferredRefreshRate = (fpsCap <= 30) ? 60f : (float) fpsCap;
        getWindow().setAttributes(lp);

        /* Vulkan driver selection (Auto / Bundled Turnip / System / Custom .zip/.so) */
        File vkTmp = new File(getCacheDir(), "adrenotools");
        vkTmp.mkdirs();
        nativeSetenv("ROTTR_VK_TEMP_DIR", vkTmp.getAbsolutePath());
        File mesaCache = new File(getCacheDir(), "mesa_cache");
        mesaCache.mkdirs();
        nativeSetenv("ROTTR_MESA_CACHE_DIR", mesaCache.getAbsolutePath());
        String vkMode = (in != null && in.hasExtra("vk_driver")) ? in.getStringExtra("vk_driver") : null;
        if ("custom".equals(vkMode)) {
            nativeSetenv("ROTTR_VK_DRIVER", "custom");
            nativeSetenv("ROTTR_VK_DRIVER_DIR", in.getStringExtra("vk_dir"));
            nativeSetenv("ROTTR_VK_DRIVER_LIB", in.getStringExtra("vk_lib"));
            nativeSetenv("ROTTR_VK_DRIVER_NAME", in.getStringExtra("vk_name"));
        } else if (vkMode != null) {
            nativeSetenv("ROTTR_VK_DRIVER", vkMode);
        } else {
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, prefs);
            if (cd != null) {
                nativeSetenv("ROTTR_VK_DRIVER", "custom");
                nativeSetenv("ROTTR_VK_DRIVER_DIR", cd.dirPath);
                nativeSetenv("ROTTR_VK_DRIVER_LIB", cd.libName);
                nativeSetenv("ROTTR_VK_DRIVER_NAME", cd.name);
            } else {
                nativeSetenv("ROTTR_VK_DRIVER", prefs.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto"));
            }
        }

        /* Internal render resolution scaling (preserving exact device aspect ratio) */
        String resMode = (in != null && in.hasExtra("res_mode")) ? in.getStringExtra("res_mode") : prefs.getString(Launcher.PREF_RES, "720");
        if (!"native".equals(resMode)) {
            int maxW = "540".equals(resMode) ? 960 : "900".equals(resMode) ? 1600 : "1080".equals(resMode) ? 1920 : 1280;
            DisplayMetrics dm = new DisplayMetrics();
            getWindowManager().getDefaultDisplay().getRealMetrics(dm);
            int w = Math.max(dm.widthPixels, dm.heightPixels), h = Math.min(dm.widthPixels, dm.heightPixels);
            if (w > maxW) {
                int sw = maxW, sh = Math.round((float) h * maxW / w / 16f) * 16;
                mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
                mSurface.getHolder().setFixedSize(sw, sh);
                nativeSetenv("W64_RENDER_SIZE", sw + "x" + sh);
            }
        }
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int kc = event.getKeyCode();
        if (kc == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) nativeKey(0x1B /* VK_ESCAPE */, true);
            else if (event.getAction() == KeyEvent.ACTION_UP) nativeKey(0x1B /* VK_ESCAPE */, false);
            return true;
        }
        if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && kc != KeyEvent.KEYCODE_VOLUME_UP && kc != KeyEvent.KEYCODE_VOLUME_DOWN && kc != KeyEvent.KEYCODE_VOLUME_MUTE) {
            if (PadView.isRealGamepad(event.getDevice())) {
                padView.hideForGamepad();
            }
        }
        return super.dispatchKeyEvent(event);
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if ("auto".equals(touchMode) && padView != null && event.getDeviceId() > 0
                && (event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                && PadView.isRealGamepad(event.getDevice())) {
            padView.hideForGamepad();
        }
        return super.dispatchGenericMotionEvent(event);
    }

    @Override protected void onDestroy() {
        bootHandler.removeCallbacks(bootPoll);
        padHandler.removeCallbacks(hidePadPopup);
        if (inputManager != null) inputManager.unregisterInputDeviceListener(gamepadListener);
        if (hudView != null) hudView.stop();
        super.onDestroy();
        /* Clean native process teardown so relaunch never hits SDL single-window state */
        Process.killProcess(Process.myPid());
    }
}
