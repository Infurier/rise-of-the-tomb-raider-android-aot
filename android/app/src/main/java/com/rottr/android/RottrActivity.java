package com.rottr.android;

import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Process;
import android.os.Build;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.hardware.input.InputManager;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PixelCopy;
import android.view.SurfaceHolder;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.RelativeLayout;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;

/**
 * Runs Rise of the Tomb Raider via clean-room Cranelift AOT precompile (no JIT during gameplay):
 * SDL3 hosts the Vulkan surface, input and audio; libmain.so hosts the Win64 runtime,
 * Cranelift ARM64 AOT code cache, WASAPI audio sink, libadrenotools Vulkan loader, and Direct3D 11 via DXVK Native.
 */
public class RottrActivity extends SDLActivity {
    private PadView padView;
    private GyroAim gyroAim;
    private HudView hudView;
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
            // Notification path unchanged (uinput-xiaomi included);
            // visibility is classified separately in PadView.
            if (PadView.isRealGamepad(d)) {
                String name = PadView.gamepadName(d);
                if (name == null) name = getString(R.string.gamepad_generic);
                knownPads.put(deviceId, name);
                showPadPopup(getString(R.string.gamepad_connected, name));
            }
            refreshTouchVisibility("device-added-" + deviceId);
        }
        @Override public void onInputDeviceRemoved(int deviceId) {
            String name = knownPads.remove(deviceId);
            if (name != null) showPadPopup(getString(R.string.gamepad_disconnected, name));
            refreshTouchVisibility("device-removed-" + deviceId);
        }
        @Override public void onInputDeviceChanged(int deviceId) {
            refreshTouchVisibility("device-changed-" + deviceId);
        }
    };
    /* One delayed startup confirmation, not polling: SDL_main opens
     * runtime.log after onCreate, so this guarantees the initial
     * classification lands in the log the user returns. */
    private final Runnable touchStartupConfirm = () -> refreshTouchVisibility("startup-confirm");

    private void touchLog(String s) {
        if (Launcher.LOG) Log.i("ROTTRRecomp", s);
        try { nativeTouchLog(s); } catch (Throwable ignored) { }
    }

    /** touch-gamepad-hide-v1: event-driven (start, add/remove/change,
     *  resume, focus gained), no polling. Hide while at least one
     *  real external pad is present; HUD and ice notification are
     *  separate views and stay. Every candidate's Android properties
     *  and the decision go to runtime.log. */
    private void refreshTouchVisibility(String why) {
        if (padView == null) return;
        int externalPads = 0;
        for (InputDevice d : PadView.touchVisibilityCandidates()) {
            if (PadView.hidesTouch(d)) externalPads++;
            touchLog("[touch] touch-gamepad-hide-v1 device " + PadView.touchDeviceDiagnostic(d)
                    + " reason=" + why);
        }
        padView.setHiddenForGamepad(externalPads > 0, why);
        if (gyroAim != null) gyroAim.setHiddenForGamepad(externalPads > 0);
        touchLog("[touch] touch-gamepad-hide-v1 decision reason=" + why
                + " external-pads=" + externalPads
                + " touch=" + (externalPads > 0 ? "hidden" : "visible")
                + " state=" + padView.stateName());
    }

    /** Gamepad connected/disconnected name popup, top-right under the HUD pill. */
    private void showPadPopup(String text) {
        if (!padPopup || padPopupView == null) return;
        padPopupView.setText(text);
        padPopupView.setVisibility(View.VISIBLE);
        padPopupView.bringToFront();
        movieResumed = false;
        if (movieHandler != null) movieHandler.removeCallbacks(moviePoll);
        if (movieThread != null) movieThread.quitSafely();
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

    /* dual-dxvk-v1: two complete game libraries ship in the APK.
     *   libmain.so   = DXVK 3.2.1, only for an imported custom driver
     *   libmain19.so = DXVK native 1.9, for System / Auto / bundled Turnip
     *                  (3.2.1 shows a black scene on the Qualcomm driver)
     * Decided once, before the libraries load; the :game process is killed
     * in onDestroy, so a changed driver takes effect on the next start. */
    private Boolean modernDxvk;

    private boolean useModernDxvk() {
        if (modernDxvk == null) {
            android.content.Intent in = getIntent();
            String vkMode = in != null ? in.getStringExtra("vk_driver") : null;
            modernDxvk = vkMode != null ? "custom".equals(vkMode)
                    : VulkanDriverManager.findSelected(this,
                            getSharedPreferences(Launcher.PREFS, MODE_PRIVATE)) != null;
            if (Launcher.LOG) Log.i("ROTTRRecomp", "[driver] dual-dxvk-v1 backend="
                    + (modernDxvk ? "dxvk-3.2.1" : "dxvk-native-1.9"));
        }
        return modernDxvk;
    }

    @Override protected String[] getLibraries() {
        /* loggers-off-v2: the graphics backend logger is a static
         * instance constructed when the .so loads, so the native
         * setenv in SDL_main was too late -- the 2026-12-15 device log
         * had 12,827 "Presenter: Report queue overflow" warnings in
         * the exported stderr tail alone. SDL calls getLibraries()
         * before loading anything, so set the level here, both
         * backends. W64_LOG=1 debugging keeps info. */
        try {
            android.content.Intent inLib = getIntent();
            String uLib = inLib != null ? inLib.getStringExtra("user_dir") : null;
            File userDirLib = uLib != null ? new File(uLib) : Launcher.userDir(this);
            UserPrefs upLib = UserPrefs.fromIntent(inLib, UserPrefs.fileIn(userDirLib));
            boolean dxvkInfo = Launcher.LOG || (upLib.experimentalEnabled && upLib.dxvkLogInfo);
            android.system.Os.setenv("DXVK_LOG_LEVEL", dxvkInfo ? "info" : "none", true);
        } catch (Throwable ignored) { }
        return new String[] { "SDL3", useModernDxvk() ? "main" : "main19" };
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
        // fix-v1: native w64_jit_setup reads <userdir>/aot_cache; seeding
        // jit_cache meant a bundled AOT cache was never found.
        seedBundledAotCache(this, new File(userPath, "aot_cache"));
        return new String[] {
            g != null ? g : Launcher.gameDir(this).getAbsolutePath(),
            userPath
        };
    }

    /** Steam spelling -> ISO 639-1 for the runtime locale shim. */
    private static String isoLang(String steam) {
        switch (steam) {
            case "french": return "fr";
            case "italian": return "it";
            case "german": return "de";
            case "spanish": return "es";
            case "dutch": return "nl";
            case "polish": return "pl";
            case "brazilian": return "pt";
            case "russian": return "ru";
            case "japanese": return "ja";
            case "schinese": case "tchinese": return "zh";
            case "koreana": return "ko";
            case "arabic": return "ar";
            default: return "en";
        }
    }

    static native void nativeSetPad(int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    static native void nativeTap(float x, float y);
    static native void nativeKey(int vk, boolean down);
    static native void nativeMouseDelta(int dx, int dy);
    static native long[] nativeBootStats();
    static native long[] nativeHudStats();
    static native int nativeRumbleAmplitude();
    static native void nativeRumbleInit(int present, int amplitude, int sdk);
    static native void nativeTouchLog(String line);

    /* ---- rumble-v3: gamepad motors -> phone vibrator ------------------
     * Native keeps only atomic motor state (xinput.c, XInput + WGI); this
     * activity owns the Vibrator. A 25 ms main-looper poll (one JNI call,
     * atomic loads -- nothing against 61-79 ms game frames, and the
     * guest thread never attaches to the JVM or blocks on a binder call)
     * turns it into vibration:
     *  - bounded 200 ms one-shots renewed at 100 ms while the motors stay
     *    nonzero, so if this poller or the process stops the effect ends
     *    within the one-shot, and renewal lands before the effect ends;
     *  - re-issued early only when the amplitude moves by 8/255 or more,
     *    so a game calling XInputSetState every frame with a slow ramp
     *    does not restart the actuator every frame (smaller moves are
     *    picked up at the next renewal);
     *  - zero motors cancel on the next poll (<=25 ms); pause, focus loss
     *    and destroy cancel synchronously, and nothing vibrates while
     *    backgrounded or unfocused even if the game left motors nonzero.
     * v3 heavy-only (user: too much, even small things vibrate): native
     * ignores raw amplitude below 128 completely, no floor/boost, and
     * rescales 128..255 -> 80..255; counters/maxima in runtime.log.
     * 200 ms one-shots renewed at 100 ms, and zero/below-threshold
     * cancels on the next 25 ms poll, so duration follows the game.
     * No amplitude control: same on/off behaviour at DEFAULT_AMPLITUDE.
     * No vibrator or any failure: logged once, rumble off, never a crash. */
    private static final long RUMBLE_POLL_MS = 25;
    private static final long RUMBLE_ONESHOT_MS = 200;
    private static final long RUMBLE_RENEW_MS = 100;
    private static final int RUMBLE_REISSUE_DELTA = 8;
    private Vibrator vibrator;
    private boolean rumbleAmplitude;
    private boolean rumbleResumed;
    private boolean rumbleFocused = true;
    private boolean rumbleErrorLogged;
    private boolean rumbleFirstLogged;
    private int rumbleCurrent;          // amplitude now playing, 0 = off
    private long rumbleIssuedMs;
    private final Handler rumbleHandler = new Handler(Looper.getMainLooper());
    private final Runnable rumblePoll = new Runnable() {
        @Override public void run() {
            rumbleTick();
            if (rumbleResumed) rumbleHandler.postDelayed(this, RUMBLE_POLL_MS);
        }
    };

    private void initRumble() {
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager vm = (VibratorManager) getSystemService(VIBRATOR_MANAGER_SERVICE);
                vibrator = vm != null ? vm.getDefaultVibrator() : null;
            } else {
                vibrator = (Vibrator) getSystemService(VIBRATOR_SERVICE);
            }
            if (vibrator != null && !vibrator.hasVibrator()) vibrator = null;
            rumbleAmplitude = vibrator != null && vibrator.hasAmplitudeControl();
        } catch (Throwable t) {
            vibrator = null;
            Log.w("ROTTRRecomp", "[rumble] rumble-v3 vibrator lookup failed: " + t);
        }
        if (Launcher.LOG) Log.i("ROTTRRecomp", "[rumble] rumble-v3 vibrator=" + (vibrator != null ? 1 : 0)
                + " amplitude-control=" + (rumbleAmplitude ? 1 : 0)
                + " heavy-only threshold=128");
        try {
            nativeRumbleInit(vibrator != null ? 1 : 0, rumbleAmplitude ? 1 : 0,
                    Build.VERSION.SDK_INT);
        } catch (Throwable t) {
            Log.w("ROTTRRecomp", "[rumble] rumble-v3 native init failed: " + t);
        }
    }

    private void stopRumble() {
        rumbleCurrent = 0;
        if (vibrator == null) return;
        try { vibrator.cancel(); } catch (Throwable ignored) { }
    }

    private void rumbleTick() {
        if (vibrator == null) return;
        if (!rumbleResumed || !rumbleFocused) {
            if (rumbleCurrent != 0) stopRumble();
            return;
        }
        int amp;
        try {
            amp = nativeRumbleAmplitude();
        } catch (Throwable t) {
            if (!rumbleErrorLogged) {
                rumbleErrorLogged = true;
                Log.w("ROTTRRecomp", "[rumble] rumble-v3 native poll failed, rumble off: " + t);
            }
            stopRumble();
            vibrator = null;
            return;
        }
        if (amp < 0) amp = 0;
        if (amp > 255) amp = 255;
        int nativeAmp = amp;
        // Native already applied heavy-only threshold/scale; on/off
        // actuators keep one level so a ramp cannot churn re-issues.
        if (amp > 0 && !rumbleAmplitude) amp = 255;
        if (nativeAmp > 0 && !rumbleFirstLogged) {
            rumbleFirstLogged = true;
            if (Launcher.LOG) Log.i("ROTTRRecomp", "[rumble] rumble-v3 first nonzero native-amplitude="
                    + nativeAmp + " phone-amplitude=" + amp
                    + " amplitude-control=" + (rumbleAmplitude ? 1 : 0)
                    + " (raw motors in runtime.log first nonzero line)");
        }
        if (amp == 0) {
            if (rumbleCurrent != 0) stopRumble();
            return;
        }
        long now = SystemClock.uptimeMillis();
        if (rumbleCurrent != 0
                && Math.abs(amp - rumbleCurrent) < RUMBLE_REISSUE_DELTA
                && now - rumbleIssuedMs < RUMBLE_RENEW_MS) return;
        try {
            vibrator.vibrate(VibrationEffect.createOneShot(RUMBLE_ONESHOT_MS,
                    rumbleAmplitude ? amp : VibrationEffect.DEFAULT_AMPLITUDE));
            rumbleCurrent = amp;
            rumbleIssuedMs = now;
        } catch (Throwable t) {
            if (!rumbleErrorLogged) {
                rumbleErrorLogged = true;
                Log.w("ROTTRRecomp", "[rumble] rumble-v3 vibrate failed, rumble off: " + t);
            }
            stopRumble();
            vibrator = null;
        }
    }


    /* ---- skip-v2: movie-only SKIP ----------------------------------
     * CI44 shipped SKIP always visible in NAV and the user rejected
     * it on device. Now the clean game SurfaceView (PixelCopy of the
     * SurfaceView copies only its own buffer; PadView/HUD are sibling
     * views and never pollute it) is sampled about every 200 ms on a
     * background thread, one copy in flight, capped at 960 px wide,
     * and MovieBarDetector looks for the movie's symmetric pure-black
     * pillarbox bars. Same Java code on both graphics backends, no
     * native present-path changes, stretch stays off. Any copy error
     * skips that sample and never shows SKIP. Transitions (and frame
     * class changes) go to runtime.log so a returned log proves what
     * the detector saw; no per-sample logger spam. */
    private static final long MOVIE_POLL_MS = 200;
    private HandlerThread movieThread;
    private Handler movieHandler;
    private volatile boolean movieResumed;
    private volatile int movieGeneration;
    private boolean movieCopyInFlight, movieErrorLogged, movieFirstLogged;
    private long movieLastPresents = -1;
    private Bitmap movieBitmap;
    private int[] moviePixels;
    private final MovieBarDetector.Latch movieLatch = new MovieBarDetector.Latch();
    private MovieBarDetector.Frame movieLastFrame;
    private final Runnable moviePoll = new Runnable() {
        @Override public void run() {
            movieTick();
            if (movieResumed && movieHandler != null)
                movieHandler.postDelayed(this, MOVIE_POLL_MS);
        }
    };

    private void initMovieDetector() {
        movieThread = new HandlerThread("rottr-movie-detector");
        movieThread.start();
        movieHandler = new Handler(movieThread.getLooper());
        // Second callback beside SDL's own: a destroyed surface
        // invalidates any copy still in flight and hides SKIP.
        mSurface.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder h) { }
            @Override public void surfaceChanged(SurfaceHolder h, int f, int w, int ht) { }
            @Override public void surfaceDestroyed(SurfaceHolder h) {
                movieGeneration++;
                clearMovieState("surface-destroyed");
            }
        });
    }

    private void clearMovieState(String why) {
        if (movieHandler != null) movieHandler.post(() -> {
            movieLatch.reset();
            movieLastFrame = null;
            movieLastPresents = -1;
        });
        padHandler.post(() -> { if (padView != null) padView.setMovieDetected(false); });
        touchLog("[skip] skip-v2 movie-only=1 hidden (" + why + ")");
    }

    private void movieTick() {
        if (!movieResumed || !rumbleFocused || movieCopyInFlight) return;
        if (mSurface == null || !mSurface.mIsSurfaceReady) return;
        SurfaceHolder holder = mSurface.getHolder();
        if (holder == null || holder.getSurface() == null || !holder.getSurface().isValid()) return;
        // No new presented frame = boot/AOT precompile/static: skip.
        long presents;
        try {
            long[] st = nativeBootStats();
            if (st == null || st.length < 3) return;
            presents = st[2];
        } catch (Throwable t) { return; }
        if (presents <= 0 || presents == movieLastPresents) return;
        Rect frame = holder.getSurfaceFrame();
        int sw = frame != null ? frame.width() : 0, sh = frame != null ? frame.height() : 0;
        if (sw < 320 || sh < 160 || sw <= sh) return;
        int w = Math.min(960, sw);
        int h = Math.max(64, Math.round((float) sh * w / sw));
        if (movieBitmap == null || movieBitmap.getWidth() != w || movieBitmap.getHeight() != h) {
            movieBitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            moviePixels = new int[w * h];
        }
        final int gen = movieGeneration;
        final Bitmap bmp = movieBitmap;
        final int bw = w, bh = h, fsw = sw, fsh = sh;
        movieLastPresents = presents;
        movieCopyInFlight = true;
        try {
            PixelCopy.request(mSurface, bmp, result -> {
                movieCopyInFlight = false;
                if (gen != movieGeneration || !movieResumed) return;
                if (result != PixelCopy.SUCCESS) {
                    if (!movieErrorLogged) {
                        movieErrorLogged = true;
                        touchLog("[skip] skip-v2 PixelCopy failed result=" + result
                                + " (sample skipped, SKIP stays hidden)");
                    }
                    return;
                }
                try {
                    bmp.getPixels(moviePixels, 0, bw, 0, 0, bw, bh);
                } catch (Throwable t) { return; }
                MovieBarDetector.Result d = MovieBarDetector.classify(
                        MovieBarDetector.gridFromArgb(moviePixels, bw, bh));
                if (!movieFirstLogged) {
                    movieFirstLogged = true;
                    touchLog("[skip] skip-v2 movie-only=1 first sample surface="
                            + fsw + "x" + fsh + " copy=" + bw + "x" + bh + " " + d);
                }
                if (d.frame != movieLastFrame) {
                    movieLastFrame = d.frame;
                    touchLog("[skip] skip-v2 frame " + d);
                }
                if (movieLatch.feed(d.frame)) {
                    final boolean on = movieLatch.isOn();
                    touchLog("[skip] skip-v2 SKIP " + (on ? "shown" : "hidden") + " " + d);
                    padHandler.post(() -> { if (padView != null) padView.setMovieDetected(on); });
                }
            }, movieHandler);
        } catch (Throwable t) {
            movieCopyInFlight = false;
            if (!movieErrorLogged) {
                movieErrorLogged = true;
                touchLog("[skip] skip-v2 PixelCopy request failed: " + t);
            }
        }
    }

    /* driver-cache-v1: cache namespace for an explicitly selected
     * non-System driver, or null for the legacy Auto/System location.
     * A custom import lives in filesDir/drivers/drv_<import time>/, so
     * its directory name is already a stable, unique per-import id:
     * re-importing a driver gets a fresh cache instead of trusting a
     * blob an earlier build of it wrote. */
    private static String driverCacheKey(String mode, String customDir) {
        if ("turnip".equals(mode)) return "bundled-turnip";
        if (!"custom".equals(mode)) return null;
        String base = customDir != null ? new File(customDir).getName() : "";
        base = base.replaceAll("[^A-Za-z0-9._-]", "_");
        if (base.isEmpty() || ".".equals(base) || "..".equals(base)) {
            base = Integer.toHexString(String.valueOf(customDir).hashCode());
        }
        return "custom-" + base;
    }

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        if (mSurface == null) return;
        initRumble();   // rumble-v3; polling starts in onResume
        initMovieDetector(); // skip-v2; polling starts in onResume
        android.content.Intent in = getIntent();
        SharedPreferences prefs = getSharedPreferences(Launcher.PREFS, MODE_PRIVATE);
        padPopup = (in != null && in.hasExtra("pad_popup")) ? in.getBooleanExtra("pad_popup", true)
                : prefs.getBoolean(Launcher.PREF_PAD_POPUP, true);
        if (mLayout != null) {
            padView = new PadView(this, 1f); // visible unless a real external pad is proven below
            {
                String userExtra0 = in != null ? in.getStringExtra("user_dir") : null;
                File user0 = userExtra0 != null ? new File(userExtra0) : Launcher.userDir(this);
                UserPrefs up0 = UserPrefs.fromIntent(in, UserPrefs.fileIn(user0));
                padView.setCameraConfig("mouse_trackpad".equals(up0.cameraMode),
                        up0.exploreSensitivity, up0.aimSensitivity,
                        up0.cameraSmooth, up0.cameraPitchScale,
                        up0.cameraDeadzoneDp, up0.trackpadAccel);
                padView.setErgonomicsConfig(up0.touchPreset, up0.alwaysShowWeapons,
                        up0.aimToggle, up0.touchHapticStrength, up0.tapAnywhereInteract);
                gyroAim = new GyroAim(this, padView);
                gyroAim.setConfig(up0.gyroMode, up0.gyroSensX, up0.gyroSensY, up0.gyroDeadzone);
            }
            if (Launcher.LOG) Log.i("ROTTRRecomp", "[touch] native-touch-v2 touch-gamepad-hide-v1 ice-hud=1 ice-popup=1");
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
             * (default on, launcher toggle; tap = FPS-only, long-press = hide). */
            boolean hudOn = (in != null && in.hasExtra("hud_on")) ? in.getBooleanExtra("hud_on", true)
                    : prefs.getBoolean(Launcher.PREF_HUD, true);
            if (hudOn) {
                hudView = new HudView(this);
                RelativeLayout.LayoutParams hlp = new RelativeLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                hlp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
                hlp.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
                hlp.topMargin = Math.round(6 * getResources().getDisplayMetrics().density);
                hlp.rightMargin = Math.round(12 * getResources().getDisplayMetrics().density);
                mLayout.addView(hudView, hlp);
                hudView.start();
            }

            /* Gamepad name popup: top-right, under the HUD pill, auto-hides. */
            float dens = getResources().getDisplayMetrics().density;
            padPopupView = new TextView(this);
            padPopupView.setTextColor(Color.rgb(238, 245, 250));
            padPopupView.setTextSize(13f);
            try {
                android.graphics.Typeface noto = android.graphics.Typeface.createFromAsset(
                        getAssets(), "fonts/NotoSans-SemiBold.ttf");
                if (noto != null) padPopupView.setTypeface(noto);
            } catch (Throwable ignored) { }
            padPopupView.setPadding(Math.round(12 * dens), Math.round(5 * dens),
                    Math.round(14 * dens), Math.round(5 * dens));
            padPopupView.setGravity(Gravity.CENTER_VERTICAL);
            try (InputStream iconIn = getAssets().open("ice/ic_pad2.png")) {
                android.graphics.Bitmap icon = android.graphics.BitmapFactory.decodeStream(iconIn);
                if (icon != null) {
                    int ih = Math.round(18 * dens);
                    int iw = Math.max(1, Math.round(icon.getWidth() * (float) ih / icon.getHeight()));
                    android.graphics.drawable.BitmapDrawable d =
                            new android.graphics.drawable.BitmapDrawable(getResources(),
                                    android.graphics.Bitmap.createScaledBitmap(icon, iw, ih, true));
                    padPopupView.setCompoundDrawablesWithIntrinsicBounds(d, null, null, null);
                    padPopupView.setCompoundDrawablePadding(Math.round(8 * dens));
                }
            } catch (Throwable ignored) { }
            // ROTTR ice glass, same deep blue / cyan frost as the launcher.
            GradientDrawable popBg = new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
                    new int[]{Color.argb(218, 20, 48, 72), Color.argb(228, 7, 20, 38)});
            popBg.setCornerRadius(16 * dens);
            popBg.setStroke(Math.max(1, Math.round(dens)), Color.argb(205, 120, 215, 250));
            padPopupView.setBackground(popBg);
            padPopupView.setElevation(4 * dens);
            padPopupView.setVisibility(View.GONE);
            padPopupView.setClickable(false);
            padPopupView.setFocusable(false);
            RelativeLayout.LayoutParams plp = new RelativeLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            plp.addRule(RelativeLayout.ALIGN_PARENT_TOP);
            plp.addRule(RelativeLayout.ALIGN_PARENT_RIGHT);
            plp.topMargin = Math.round(32 * dens);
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
            refreshTouchVisibility("game-start");
            padHandler.postDelayed(touchStartupConfirm, 1500);
        }

        /* saves=private-v1: app-private internal storage, never the old
         * Android/media FUSE folder (the Continue/New Game freeze). Always
         * resolved here, not from an intent extra an old build may have
         * filled with the media path; migration must be done first. */
        Launcher.migrateSavesToPrivate(this);
        nativeSetenv("W64_SAVEDIR", Launcher.saveDir(this).getAbsolutePath());

        /* Graphics preset & FPS cap */
        String preset = (in != null && in.hasExtra("gfx_preset")) ? in.getStringExtra("gfx_preset") : prefs.getString(Launcher.PREF_PRESET, "balanced");
        int fpsCap = (in != null && in.hasExtra("fps_cap")) ? in.getIntExtra("fps_cap", 60) : prefs.getInt(Launcher.PREF_FPS, 60);
        nativeSetenv("W64_GFX_PRESET", preset);
        nativeSetenv("W64_FPS_CAP", String.valueOf(fpsCap));
        /* winfg-v1: always set, on or off, so a stale env can never
         * enable FG; native reads it lazily at the first Vulkan call. */
        boolean winfg = (in != null && in.hasExtra("winfg_x2"))
                ? in.getBooleanExtra("winfg_x2", false)
                : prefs.getBoolean(Launcher.PREF_WINFG, false);
        nativeSetenv("ROTTR_WINFG", winfg ? "2" : "0");
        /* gfx-clarity-v1: authoritative AA + blur toggles, always set
         * (rottr_compat.c applies them to the real registry after the
         * preset, only when they or the preset changed). */
        String aa = (in != null && in.hasExtra("aa_mode")) ? in.getStringExtra("aa_mode")
                : Launcher.aaMode(prefs);
        if (!"off".equals(aa) && !"fxaa".equals(aa)) aa = "smaa";
        boolean motionBlur = (in != null && in.hasExtra("motion_blur"))
                ? in.getBooleanExtra("motion_blur", false)
                : prefs.getBoolean(Launcher.PREF_MOTION_BLUR, false);
        boolean dof = (in != null && in.hasExtra("depth_of_field"))
                ? in.getBooleanExtra("depth_of_field", false)
                : prefs.getBoolean(Launcher.PREF_DOF, false);
        nativeSetenv("W64_AA_MODE", aa);
        nativeSetenv("W64_MOTION_BLUR", motionBlur ? "1" : "0");
        nativeSetenv("W64_DOF", dof ? "1" : "0");
        /* upscale-v1 + re2-wiring-v1: always explicit, on or off, so a
         * stale env can never enable an upscaler or a language. */
        String upscale = (in != null && in.hasExtra("upscale_mode")) ? in.getStringExtra("upscale_mode")
                : Launcher.upscaleMode(prefs);
        if (!"sgsr1".equals(upscale) && !"fsr1".equals(upscale)) upscale = "off";
        String sharpen = (in != null && in.hasExtra("upscale_sharpen")) ? in.getStringExtra("upscale_sharpen")
                : Launcher.sharpenMode(prefs);
        if (!"low".equals(sharpen) && !"high".equals(sharpen)) sharpen = "default";
        nativeSetenv("ROTTR_UPSCALE", upscale);
        nativeSetenv("ROTTR_UPSCALE_SHARP", sharpen);
        String gameLang = (in != null && in.hasExtra("game_lang")) ? in.getStringExtra("game_lang")
                : Launcher.gameLang(prefs);
        boolean langOk = false;
        for (String l : Launcher.GAME_LANGS) langOk |= l.equals(gameLang);
        if (!langOk) gameLang = "english";
        nativeSetenv("ROTTR_STEAM_LANG", gameLang);
        nativeSetenv("W64_LANG", isoLang(gameLang));
        if (Launcher.LOG) android.util.Log.i("ROTTR", "winfg-v1 Win-FG x2=" + (winfg ? "on" : "off")
                + " cap=" + fpsCap);
        /* core-only-v1: no perf/gfx/ZeroFG env; DXVK and game defaults. */
        android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
        /* Most 120 Hz OLED panels reject 30/40 Hz; request 60 Hz for 30 FPS (2x) and 120 Hz for 40 FPS (3x). */
        /* FG on: the panel must show both frames, so request twice the
         * real cap (30 -> 60 Hz, 40 -> 80/120 Hz, 60 -> 120 Hz), never over 120. */
        lp.preferredRefreshRate = winfg ? (fpsCap == 40 ? 120f : (float) Math.min(120, fpsCap * 2))
                : (fpsCap <= 30) ? 60f : (fpsCap == 40) ? 120f : (float) fpsCap;
        getWindow().setAttributes(lp);

        /* Vulkan driver selection (Auto / Bundled Turnip / System / Custom .zip/.so) */
        File vkTmp = new File(getCacheDir(), "adrenotools");
        vkTmp.mkdirs();
        nativeSetenv("ROTTR_VK_TEMP_DIR", vkTmp.getAbsolutePath());
        String vkMode = (in != null && in.hasExtra("vk_driver")) ? in.getStringExtra("vk_driver") : null;
        String selectedMode;
        String customDir = null;
        if ("custom".equals(vkMode)) {
            selectedMode = "custom";
            customDir = in.getStringExtra("vk_dir");
            nativeSetenv("ROTTR_VK_DRIVER", "custom");
            nativeSetenv("ROTTR_VK_DRIVER_DIR", customDir);
            nativeSetenv("ROTTR_VK_DRIVER_LIB", in.getStringExtra("vk_lib"));
            nativeSetenv("ROTTR_VK_DRIVER_NAME", in.getStringExtra("vk_name"));
        } else if (vkMode != null) {
            selectedMode = vkMode;
            nativeSetenv("ROTTR_VK_DRIVER", vkMode);
        } else {
            VulkanDriverManager.CustomDriver cd = VulkanDriverManager.findSelected(this, prefs);
            if (cd != null) {
                selectedMode = "custom";
                customDir = cd.dirPath;
                nativeSetenv("ROTTR_VK_DRIVER", "custom");
                nativeSetenv("ROTTR_VK_DRIVER_DIR", cd.dirPath);
                nativeSetenv("ROTTR_VK_DRIVER_LIB", cd.libName);
                nativeSetenv("ROTTR_VK_DRIVER_NAME", cd.name);
            } else {
                selectedMode = prefs.getString(VulkanDriverManager.PREF_DRIVER_MODE, "auto");
                nativeSetenv("ROTTR_VK_DRIVER", selectedMode);
            }
        }
        /* driver-cache-v1: one vk_pipeline.cache + DXVK state cache in the
         * user dir was shared by every driver, and the pipeline-cache save
         * renames over that single file -- so trying a custom driver handed
         * it the System driver's opaque blob and then destroyed the System
         * cache it would return to (17 MB on the 2026-12-15 device log).
         * Vulkan says a driver must ignore an incompatible cache header, so
         * this is not claimed as the Turnip glitch cause; it is the proven
         * cache-loss/foreign-blob bug, and separating it also makes the
         * next custom-driver test clean evidence either way.
         * Explicit Turnip/custom get user/dxvk_cache/<key>/ plus their own
         * mesa_cache/<key>/ (both already covered by Clear Cache); DXVK log
         * and config stay in the user dir. Auto/System deliberately keep
         * the legacy paths, so the proven-clean System cache is not thrown
         * away or recompiled. DXVK_STATE_CACHE_PATH is set explicitly on
         * every launch, legacy user dir included (native only defaults it
         * when unset): onDestroy kills the :game process, but even a
         * somehow-reused process can then never retain a previous custom
         * driver's cache path into an Auto/System launch. Residual:
         * selection is known here, the loaded driver only natively, so a
         * custom driver that fails its native probe and falls back to
         * System writes into its own namespace, never into the legacy
         * System cache. */
        /* dxvk-modern-v1: DXVK 3.2.1 gets its own versioned namespace
         * under every driver key, System included. The 1.9 state /
         * vk_pipeline caches are never read, reused or poisoned, and
         * going back to a 1.9 build finds its caches untouched.
         * 3.2.1's cache env is DXVK_SHADER_CACHE_PATH (there is no
         * DXVK_STATE_CACHE_PATH any more). Mesa's own cache is
         * driver-versioned by Mesa itself and keeps its path. */
        String cacheKey = driverCacheKey(selectedMode, customDir);
        File mesaCache = cacheKey == null ? new File(getCacheDir(), "mesa_cache")
                : new File(new File(getCacheDir(), "mesa_cache"), cacheKey);
        mesaCache.mkdirs();
        nativeSetenv("ROTTR_MESA_CACHE_DIR", mesaCache.getAbsolutePath());
        String userExtra = in != null ? in.getStringExtra("user_dir") : null;
        File user = userExtra != null ? new File(userExtra) : Launcher.userDir(this);
        UserPrefs up = UserPrefs.fromIntent(in, UserPrefs.fileIn(user));
        nativeSetenv("ROTTR_EXP_ENABLED", up.experimentalEnabled ? "1" : "0");
        nativeSetenv("ROTTR_RAM_PROFILE", up.ramProfile);
        nativeSetenv("ROTTR_MAX_VRAM_MB", up.maxDeviceMemoryMB);
        nativeSetenv("ROTTR_MAX_SHARED_MB", up.maxSharedMemoryMB);
        nativeSetenv("ROTTR_COMPILER_THREADS", up.compilerThreads);
        nativeSetenv("ROTTR_TRACK_PIPELINE_LIFETIME", up.trackPipelineLifetime ? "1" : "0");
        nativeSetenv("ROTTR_MESA_CACHE_MB", String.valueOf(up.mesaShaderCacheMB));
        nativeSetenv("ROTTR_LOG_RT", (up.experimentalEnabled && up.logRenderTargets) ? "1" : "0");
        nativeSetenv("ROTTR_TILER_MODE", up.tilerMode);
        nativeSetenv("ROTTR_RELAXED_BARRIERS", up.relaxedGraphicsBarriers ? "1" : "0");
        nativeSetenv("ROTTR_MEM_DEFRAG", up.memoryDefrag);
        nativeSetenv("ROTTR_CHUNK_MB", up.dxvkChunkSizeMB);
        nativeSetenv("ROTTR_TESSELLATION", (up.experimentalEnabled && up.allowTessellation) ? "1" : "0");
        nativeSetenv("ROTTR_PUREHAIR", (up.experimentalEnabled && up.allowPureHair) ? "1" : "0");
        nativeSetenv("ROTTR_DXVK_GPL", up.dxvkGpl);
        nativeSetenv("ROTTR_SAMPLER_AF", up.samplerAnisotropy);
        nativeSetenv("ROTTR_SAMPLER_LOD", up.samplerLodBias);
        nativeSetenv("ROTTR_CACHED_DYN", up.cachedDynamicResources);
        /* Turnip GMEM autotuner (TU_AUTOTUNE_ALGO=bandwidth|profiled); TU_DEBUG=gmem strictly opt-in, never sysmem. */
        nativeSetenv("TU_AUTOTUNE_ALGO", (up.experimentalEnabled && "profiled".equals(up.tuAutotuneAlgo)) ? "profiled" : "bandwidth");
        nativeSetenv("TU_DEBUG", (up.experimentalEnabled && up.tuDebugGmem) ? "gmem" : "");
        /* CPU track: SE64_JIT_TSO defaults safely to 3; cache.rs isolates -t{tso} cache files. */
        nativeSetenv("SE64_JIT_TSO", up.experimentalEnabled ? up.tsoMode : "3");
        /* CPU/GPU clock sync + ADPF + dxgi.maxFrameLatency (strictly opt-in under ExperimentalEnabled=1). */
        nativeSetenv("ROTTR_CPU_GPU_SYNC", (up.experimentalEnabled && up.cpuGpuSync) ? "1" : "0");
        nativeSetenv("ROTTR_MAX_FRAME_LATENCY", up.maxFrameLatency);
        /* dual-dxvk-v1: each backend keeps its own cache location and env
         * name; 1.9 uses the same paths as the main branch. */
        File dxvkCache;
        if (useModernDxvk()) {
            dxvkCache = new File(new File(new File(user, "dxvk_cache"),
                    cacheKey != null ? cacheKey : "auto-system"), "dxvk321");
        } else {
            dxvkCache = cacheKey == null ? user
                    : new File(new File(user, "dxvk_cache"), cacheKey);
        }
        dxvkCache.mkdirs();
        nativeSetenv(useModernDxvk() ? "DXVK_SHADER_CACHE_PATH" : "DXVK_STATE_CACHE_PATH",
                dxvkCache.getAbsolutePath());
        if (Launcher.LOG) Log.i("ROTTRRecomp", "[driver] driver-cache-v1 dxvk-modern-v1 cache=dxvk321 mode=" + selectedMode
                + " modern=" + useModernDxvk()
                + " key=" + (cacheKey != null ? cacheKey : "auto-system")
                + " dxvk=" + dxvkCache.getAbsolutePath()
                + " mesa=" + mesaCache.getAbsolutePath());

        /* gfx-clarity-v1: internal render resolution from RenderRes,
         * the same single source the launcher label prints. A size
         * equal to the panel keeps the exact old native path (no fixed
         * surface, no W64_RENDER_SIZE, SDL reports the real window). */
        String resMode = (in != null && in.hasExtra("res_mode")) ? in.getStringExtra("res_mode") : prefs.getString(Launcher.PREF_RES, "720");
        int[] panel = Launcher.panelSize(this);
        int[] rs = RenderRes.renderSize(resMode, panel[0], panel[1]);
        boolean upscaling = !"off".equals(upscale);
        if (upscaling) {
            /* upscale-v1: only the surface is panel-sized. The game,
             * DXGI, registry, modes and window size stay internal
             * (W64_RENDER_SIZE); DXVK blits 1:1 top-left and the
             * presenter hook upscales that rect over the panel. */
            mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            mSurface.getHolder().setFixedSize(panel[0], panel[1]);
            nativeSetenv("ROTTR_SURFACE_SIZE", panel[0] + "x" + panel[1]);
            if (rs[0] != panel[0] || rs[1] != panel[1])
                nativeSetenv("W64_RENDER_SIZE", rs[0] + "x" + rs[1]);
        } else {
            nativeSetenv("ROTTR_SURFACE_SIZE", "");
            if (rs[0] != panel[0] || rs[1] != panel[1]) {
                mSurface.setLayoutParams(new RelativeLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
                mSurface.getHolder().setFixedSize(rs[0], rs[1]);
                nativeSetenv("W64_RENDER_SIZE", rs[0] + "x" + rs[1]);
            }
        }
        // Mouse/pen positions map to render pixels, not the panel surface.
        SDLSurface.setRenderSize(rs[0], rs[1]);
        if (Launcher.LOG) android.util.Log.i("ROTTR", "gfx-clarity-v1 res=" + RenderRes.normalizeResMode(resMode)
                + " render=" + rs[0] + "x" + rs[1]
                + " panel=" + panel[0] + "x" + panel[1]
                + " aa=" + aa + " motionblur=" + (motionBlur ? 1 : 0)
                + " dof=" + (dof ? 1 : 0)
                + " upscale-v1=" + upscale + " sharpen=" + sharpen
                + " surface=" + (upscaling ? panel[0] + "x" + panel[1] : "render")
                + " re2-wiring-v1 lang=" + gameLang);
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        int kc = event.getKeyCode();
        // hw-pad-xinput-only-v1: only the PHONE system back sends Esc.
        // A gamepad-source BACK/B (some pads report View or B as
        // KEYCODE_BACK) must fall through to SDL as a pad button, or it
        // would pause the game instead of / as well as its XInput bit.
        int src = event.getSource();
        InputDevice dev = event.getDevice();
        int devSrc = dev != null ? dev.getSources() : 0;
        boolean padSource = ((src | devSrc) & (InputDevice.SOURCE_GAMEPAD
                | InputDevice.SOURCE_JOYSTICK)) != 0;
        if (kc == KeyEvent.KEYCODE_BACK && !padSource) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) nativeKey(0x1B /* VK_ESCAPE */, true);
            else if (event.getAction() == KeyEvent.ACTION_UP) nativeKey(0x1B /* VK_ESCAPE */, false);
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override protected void onResume() {
        super.onResume();
        if (padView != null) padView.setHostPaused(false);
        if (gyroAim != null) gyroAim.setActive(true);
        // rumble-v3: poll only while resumed; tick() also gates on focus.
        rumbleResumed = true;
        rumbleHandler.removeCallbacks(rumblePoll);
        rumbleHandler.post(rumblePoll);
        movieResumed = true;
        if (movieHandler != null) {
            movieHandler.removeCallbacks(moviePoll);
            movieHandler.post(moviePoll);
        }
        refreshTouchVisibility("resume");
    }

    @Override protected void onPause() {
        if (gyroAim != null) gyroAim.setActive(false);
        if (padView != null) padView.setHostPaused(true);
        // native-touch-v2: backgrounding must never leave a stick,
        // trigger or button held in the game.
        if (padView != null) padView.clearInput("activity pause");
        // rumble-v3: no vibration in the background, whatever the motors say.
        rumbleResumed = false;
        rumbleHandler.removeCallbacks(rumblePoll);
        stopRumble();
        movieResumed = false;
        if (movieHandler != null) movieHandler.removeCallbacks(moviePoll);
        clearMovieState("pause");
        super.onPause();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus && padView != null) padView.clearInput("window focus loss");
        if (hasFocus) refreshTouchVisibility("focus-gained");
        rumbleFocused = hasFocus;          // rumble-v3
        if (!hasFocus) stopRumble();
    }

    @Override protected void onDestroy() {
        if (gyroAim != null) gyroAim.destroy();
        bootHandler.removeCallbacks(bootPoll);
        rumbleResumed = false;             // rumble-v3
        rumbleHandler.removeCallbacks(rumblePoll);
        stopRumble();
        movieResumed = false;
        if (movieHandler != null) movieHandler.removeCallbacks(moviePoll);
        if (movieThread != null) movieThread.quitSafely();
        padHandler.removeCallbacks(hidePadPopup);
        padHandler.removeCallbacks(touchStartupConfirm);
        if (inputManager != null) inputManager.unregisterInputDeviceListener(gamepadListener);
        if (hudView != null) hudView.stop();
        super.onDestroy();
        /* Clean native process teardown so relaunch never hits SDL single-window state */
        Process.killProcess(Process.myPid());
    }
}
