package com.rottr.android;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.util.SparseArray;
import android.view.Choreographer;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

/**
 * native-touch-v2: semantic ice-glass touch controls for Rise of the
 * Tomb Raider, NOT an Xbox pad drawn on the screen.
 *
 * States (dynamic, never everything at once):
 *  - NAV (initial, so the game menus work from the first second):
 *    separate glass arrow circles, CONFIRM, BACK, both sticks (axes
 *    only, map pan / menu stick), tap-empty = mouse click, and a PLAY
 *    pill to gameplay. No cursor/context signal gates anything: that
 *    signal is unreliable (menus may hide the cursor, no cutscene /
 *    combat / weapon signal), so the user switches state explicitly.
 *  - Normal gameplay: move stick, camera stick, a curved arc around
 *    the camera stick (big JUMP nearest the thumb, then DODGE,
 *    INTERACT, AIM, small MELEE and INSTINCT), small SPRINT above the
 *    move stick, one small weapon chip beside the move stick, and
 *    small NAV / HEAL / MAP / PAUSE under the top-right HUD pill.
 *  - Weapon bar: tapping the chip opens BOW / PISTOL / SHOTGUN /
 *    RIFLE (original Canvas icons + labels, no game art, no fake
 *    ammo); a tap switches and the bar auto-hides (also on timeout).
 *    The chip says WEAPON until the first tap, because the truly
 *    equipped weapon cannot be known here; after that it shows the
 *    last-selected weapon only.
 *  - Combat: holding AIM swaps the arc to big FIRE + RELOAD +
 *    SPECIAL + ZOOM; releasing AIM hides them and clears any of
 *    those pointers still down, so RT can never stick.
 *
 * Verified mapping (official Xbox manual / Stella / Prima), XInput
 * pad 0 is primary for every action:
 *   Bow D-pad Up, Pistol Down, Rifle Right, Shotgun Left (XInput
 *   bits only, never arrow keys); Jump A; Interact X; Reload X while
 *   aiming; Dodge B; Melee Y; Aim hold LT; Fire RT; Special ammo RB
 *   while aiming; Heal hold LB; Map View/Back; Pause Menu/Start;
 *   Survival Instinct R3; Sprint L3; Zoom R3 while aiming.
 * Keyboard is sent ONLY where it is proven useful and safe: NAV
 * CONFIRM also Enter, NAV BACK also Esc. The old semantic-wrong
 * mirrors (LB=Shift, Y=Tab, RB=F, Back=M, B=C, ...) are gone, and
 * aim/fire send no mouse buttons (that could flip the game to
 * keyboard/mouse prompts and double-send the trigger).
 * skip-v2: device screenshot 2026-12-15 proves the game's own
 * cutscene prompt is the Xbox Back/View icon + SKIP (hidden under
 * the move stick). SKIP is HIDDEN by default in menu, gameplay and
 * NAV (CI44's always-on NAV button was rejected on device). It
 * appears only while MovieBarDetector sees the movie's symmetric
 * pure-black pillarbox bars on the clean game surface, in the free
 * bottom-right corner, in either touch state, and holds exactly
 * the View/Back bit while touched, with none of MAP's state-switch
 * side effects. Stretch stays off: a button arriving a fraction
 * of a second into a movie is fine, a visible stretch was not.
 *
 * touch-gamepad-hide-v1: no top-of-screen toggle and no Auto/Off
 * setting. Touch is on from the start unless a real EXTERNAL
 * physical gamepad is connected; then only this overlay hides and
 * its held state clears. Internal/virtual devices never hide it.
 * In particular uinput-xiaomi stays accessible, keeps its existing
 * notification path, and can never hide touch (the CI27 failure).
 * Disconnecting the last external pad restores the same NAV/GAME
 * state. The launcher editor is always visible.
 * Multitouch: one pointer owns one control, one pointer per stick,
 * pointer up clears exactly its control, cancel / pause / focus
 * loss clears everything. No free-drag mouse look in gameplay (the
 * camera stick owns the camera); NAV keeps tap-to-click only.
 *
 * touch-editor-v1: the launcher editor has GAME / AIM / WEAPON /
 * NAV tabs and drags every control those states can show (both
 * sticks, every button, the weapon chip, each weapon cell and the
 * PLAY pill). A control shared by states has ONE id and one saved
 * position, so moving MAP in NAV also moves it in gameplay. Saved
 * centres are normalized to the view size and clamped fully
 * on-screen on every layout, so no saved or default control can be
 * lost off an edge.
 */
public class PadView extends View {
    static final int DPAD_UP = 0x1, DPAD_DOWN = 0x2, DPAD_LEFT = 0x4, DPAD_RIGHT = 0x8;
    static final int START = 0x10, BACK = 0x20, LS = 0x40, RS = 0x80, LB = 0x100, RB = 0x200;
    static final int A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000;
    static final int LT = 1 << 16, RT = 1 << 17;
    static final String MARKER = "native-touch-v2";

    // Old Xbox-layout coords are deliberately never read again.
    static final String PREF_PAD_CUSTOM = "pad_custom";
    static final String PREF_PAD_OPACITY = "pad_opacity"; // 20..100 %
    static final String PREF_NATIVE_SCALE = "native_touch_v1_scale"; // 80..120 %
    // touch-editor-v1: one float pair per moved control,
    // native_touch_v2_pos_<id>_x / _y, centre as a fraction of the
    // view width/height (0..1). Absent id = fixed default position.
    private static final String PREF_POS_PREFIX = "native_touch_v2_pos_";
    private static final String[] POSITION_IDS = {
        "move", "camera", "jump", "dodge", "interact", "aim", "melee",
        "instinct", "sprint", "fire", "reload", "special", "zoom",
        "nav", "heal", "map", "pause", "up", "down", "left", "right",
        "confirm", "back", "chip", "weapon0", "weapon1", "weapon2",
        "weapon3", "play", "skip_movie",
    };
    // Editor tabs, in launcher button order.
    static final int EDIT_GAME = 0, EDIT_AIM = 1, EDIT_WEAPON = 2, EDIT_NAV = 3;

    private static final int STATE_NAV = 0, STATE_GAME = 1;
    // Owner codes: >=0 = control index, these are the rest.
    private static final int OWN_EMPTY = -2, OWN_MOVE = -1, OWN_CAMERA = -4,
            OWN_CHIP = -5, OWN_PLAY = -6, OWN_WEAPON0 = -10; // -10..-13 weapon cells

    private static final class Ctrl {
        final String id, label, icon;
        final int bits, vk;
        float cx, cy, r;
        Ctrl(String id, String label, String icon, int bits, int vk) {
            this.id = id; this.label = label; this.icon = icon; this.bits = bits; this.vk = vk;
        }
    }

    // Index order is used by layoutPad()/visible(); keep in sync.
    private static final int C_JUMP = 0, C_DODGE = 1, C_INTERACT = 2, C_AIM = 3,
            C_MELEE = 4, C_INSTINCT = 5, C_SPRINT = 6, C_FIRE = 7, C_RELOAD = 8,
            C_SPECIAL = 9, C_ZOOM = 10, C_NAV = 11, C_HEAL = 12, C_MAP = 13,
            C_PAUSE = 14, C_UP = 15, C_DOWN = 16, C_LEFT = 17, C_RIGHT = 18,
            C_CONFIRM = 19, C_BACK = 20, C_SKIP = 21;
    private final Ctrl[] ctrls = {
        new Ctrl("jump", "JUMP", "jump", A, 0),
        new Ctrl("dodge", "DODGE", "dodge", B, 0),
        new Ctrl("interact", "INTERACT", "interact", X, 0),
        new Ctrl("aim", "AIM", "aim", LT, 0),
        new Ctrl("melee", "MELEE", "melee", Y, 0),
        new Ctrl("instinct", "INSTINCT", "eye", RS, 0),
        new Ctrl("sprint", "SPRINT", "sprint", LS, 0),
        new Ctrl("fire", "FIRE", "fire", RT, 0),
        new Ctrl("reload", "RELOAD", "reload", X, 0),
        new Ctrl("special", "SPECIAL", "special", RB, 0),
        new Ctrl("zoom", "ZOOM", "zoom", RS, 0),
        new Ctrl("nav", "NAV", "nav", 0, 0),
        new Ctrl("heal", "HEAL", "heal", LB, 0),
        new Ctrl("map", "MAP", "map", BACK, 0),
        new Ctrl("pause", "PAUSE", "pause", START, 0),
        new Ctrl("up", "", "up", DPAD_UP, 0),
        new Ctrl("down", "", "down", DPAD_DOWN, 0),
        new Ctrl("left", "", "left", DPAD_LEFT, 0),
        new Ctrl("right", "", "right", DPAD_RIGHT, 0),
        new Ctrl("confirm", "CONFIRM", "check", A, 0x0D), // + Enter
        new Ctrl("back", "BACK", "back", B, 0x1B),        // + Esc
        new Ctrl("skip_movie", "SKIP", "skip", BACK, 0), // hold = game SKIP prompt
    };
    private static final String[] WEAPONS = {"BOW", "PISTOL", "SHOTGUN", "RIFLE"};
    private static final int[] WEAPON_BITS = {DPAD_UP, DPAD_DOWN, DPAD_LEFT, DPAD_RIGHT};

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG),
            stroke = new Paint(Paint.ANTI_ALIAS_FLAG),
            text = new Paint(Paint.ANTI_ALIAS_FLAG),
            line = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean editMode, firstTouchLogged, hiddenForGamepad;
    private boolean movieDetected; // skip-v2, main thread only
    private String touchPreset = "default";
    private boolean alwaysShowWeapons, aimToggle, aimToggled;
    private boolean tapAnywhereInteract = true;
    private float hapticStrength = 0.50f;
    private Vibrator vibrator;
    private boolean vibratorAmp;
    private int editTab = EDIT_GAME;
    // Moved centres only, normalized {x, y}; empty = all defaults.
    // In the editor this is the unsaved working copy: Cancel/Back
    // simply throws the whole view away, Save is the only writer.
    private final java.util.HashMap<String, float[]> customPos = new java.util.HashMap<>();
    private String selectedId, dragId;
    private int dragPointer = -1;
    private float dragDx, dragDy; // control centre minus finger, so a grab never jumps
    private int state = STATE_NAV;
    private boolean weaponOpen;
    private int lastWeapon = -1; // unknown until the user picks one
    private float opacity = 1f, scale = 1f, unit = 1f;
    private int lastW, lastH;
    private float moveCx, moveCy, moveR, lx, ly;
    private float camCx, camCy, camR, rx, ry;
    private final RectF chip = new RectF(), play = new RectF();
    private final RectF[] weaponCells = {new RectF(), new RectF(), new RectF(), new RectF()};
    private final SparseArray<Integer> owner = new SparseArray<>();
    private final SparseArray<float[]> emptyStart = new SparseArray<>(); // NAV tap tracking, per pointer
    // Hybrid mouse_trackpad mode (gameplay only; NAV keeps tap-to-click):
    // Track last X/Y per pointerId, normalize by density (dp), consume historical
    // points losslessly, and pace through Choreographer adaptive smoothing.
    private static final float DP_TO_COUNT = 2.0f;
    private boolean trackpadMode, hostPaused, vsyncActive;
    private float exploreSens = 1.0f, aimSens = 0.75f;
    private float cameraSmooth = 0.35f, cameraPitchScale = 0.80f;
    private float cameraDeadzoneDp = 0.40f, trackpadAccel = 0.0f;
    private float pendingDpX, pendingDpY, trackRemX, trackRemY;
    private long lastFrameNs;
    private final SparseArray<float[]> lastTrackPos = new SparseArray<>();
    private final Choreographer.FrameCallback cameraTick = new Choreographer.FrameCallback() {
        @Override public void doFrame(long frameTimeNanos) {
            vsyncActive = false;
            if (!canRunCameraTick()) { stopCameraTick(true); return; }
            float dtSec = lastFrameNs > 0
                    ? Math.max(0.004f, Math.min(0.05f, (frameTimeNanos - lastFrameNs) / 1e9f))
                    : 1f / 60f;
            lastFrameNs = frameTimeNanos;
            flushCameraFrame(dtSec);
            if (Math.abs(pendingDpX) > 0.001f || Math.abs(pendingDpY) > 0.001f) {
                scheduleCameraTick();
            } else {
                pendingDpX = pendingDpY = 0f;
                lastFrameNs = 0;
            }
        }
    };
    private int held, pulseBits;

    void setCameraConfig(boolean trackpad, float explore, float aim,
                         float smooth, float pitchScale, float deadzoneDp, float accel) {
        this.trackpadMode = trackpad;
        this.exploreSens = Math.max(0.25f, Math.min(3.0f, explore));
        this.aimSens = Math.max(0.25f, Math.min(3.0f, aim));
        this.cameraSmooth = Math.max(0.0f, Math.min(1.0f, smooth));
        this.cameraPitchScale = Math.max(0.5f, Math.min(1.0f, pitchScale));
        this.cameraDeadzoneDp = Math.max(0.0f, Math.min(1.5f, deadzoneDp));
        this.trackpadAccel = Math.max(0.0f, Math.min(1.5f, accel));
        if (trackpad) { rx = ry = 0; }
        stopCameraTick(true);
        lastTrackPos.clear();
        invalidate();
    }

    void setHostPaused(boolean paused) {
        this.hostPaused = paused;
        if (paused) {
            aimToggled = false;
            interactPulse = 0;
            handler.removeCallbacks(interactPulseClear);
            stopCameraTick(true);
        }
    }

    void setErgonomicsConfig(String preset, boolean alwaysWeapons, boolean aimTgl, float haptic, boolean tapInteract) {
        this.touchPreset = "claw_3f".equals(preset) ? "claw_3f" : "default";
        this.alwaysShowWeapons = alwaysWeapons;
        this.aimToggle = aimTgl;
        if (!aimTgl) this.aimToggled = false;
        this.hapticStrength = Math.max(0.0f, Math.min(0.75f, haptic));
        this.tapAnywhereInteract = tapInteract;
        if (lastW > 0) layoutPad(lastW, lastH);
        recompute();
    }

    boolean isInGameState() {
        return state == STATE_GAME && !editMode && !hiddenForGamepad && !hostPaused;
    }

    boolean isAimingActive() {
        return aiming();
    }

    private boolean isClaw() {
        return "claw_3f".equals(touchPreset);
    }

    private void initHaptics(Context c) {
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager vm = (VibratorManager) c.getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                vibrator = vm != null ? vm.getDefaultVibrator() : null;
            } else {
                vibrator = (Vibrator) c.getSystemService(Context.VIBRATOR_SERVICE);
            }
            if (vibrator != null && !vibrator.hasVibrator()) vibrator = null;
            vibratorAmp = vibrator != null && Build.VERSION.SDK_INT >= 26 && vibrator.hasAmplitudeControl();
        } catch (Throwable ignored) {
            vibrator = null;
        }
    }

    private void tickHaptic() {
        if (editMode || hiddenForGamepad || hapticStrength <= 0.01f || vibrator == null) return;
        try {
            if (Build.VERSION.SDK_INT >= 26) {
                int amp = vibratorAmp ? Math.max(1, Math.min(255, Math.round(40 + hapticStrength * 140)))
                        : VibrationEffect.DEFAULT_AMPLITUDE;
                vibrator.vibrate(VibrationEffect.createOneShot(12, amp));
            } else {
                vibrator.vibrate(12);
            }
        } catch (Throwable ignored) { }
    }

    private boolean canRunCameraTick() {
        return trackpadMode && state == STATE_GAME && !editMode
                && !hiddenForGamepad && !hostPaused && isAttachedToWindow();
    }

    private void scheduleCameraTick() {
        if (vsyncActive || !canRunCameraTick()) return;
        vsyncActive = true;
        Choreographer.getInstance().postFrameCallback(cameraTick);
    }

    private void stopCameraTick(boolean resetPending) {
        if (vsyncActive) {
            vsyncActive = false;
            Choreographer.getInstance().removeFrameCallback(cameraTick);
        }
        lastFrameNs = 0;
        if (resetPending) {
            pendingDpX = pendingDpY = 0f;
            trackRemX = trackRemY = 0f;
        }
    }

    private boolean canTrackPointer(int h, float x) {
        if (!trackpadMode || state != STATE_GAME) return false;
        if (h == OWN_CAMERA || h == C_AIM || h == C_FIRE) return true;
        return h == OWN_EMPTY && getWidth() > 0 && x >= getWidth() * 0.45f;
    }
    private final boolean[] vkDown = new boolean[256];
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable weaponTimeout = () -> {
        if (weaponOpen) { weaponOpen = false; log("weapon bar auto-hide"); invalidate(); }
    };
    private final Runnable pulseClear = () -> { pulseBits = 0; recompute(); };
    private int interactPulse;
    private final Runnable interactPulseClear = () -> { interactPulse = 0; recompute(); };

    private static void log(String s) { if (!Launcher.LOG) return; Log.i("ROTTRRecomp", "[touch] " + MARKER + " " + s); }

    static boolean isRealGamepad(InputDevice d) {
        if (d == null || d.isVirtual()) return false;
        int src = d.getSources();
        boolean hasPad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
        if (!hasPad) return false;
        String name = d.getName();
        if (name != null) {
            String lo = name.toLowerCase(java.util.Locale.ROOT);
            if (lo.contains("uinput-fpc") || lo.contains("fingerprint") || lo.contains("fpc")
                    || lo.contains("goodix") || lo.contains("gpio-keys") || lo.contains("touchscreen")
                    || lo.contains("synaptics") || lo.contains("focaltech") || lo.contains("atmel")
                    || lo.contains("elan") || lo.contains("sensor") || lo.contains("virtual")
                    || lo.contains("qwerty")) {
                return false;
            }
        }
        return true;
    }

    /** All connected real hardware gamepads (touchscreen/sensor fakes filtered out). */
    static java.util.List<InputDevice> realGamepads() {
        java.util.List<InputDevice> out = new java.util.ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (isRealGamepad(d)) out.add(d);
        }
        return out;
    }

    private static boolean hasGamepadSources(InputDevice d) {
        if (d == null) return false;
        int src = d.getSources();
        return (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    /** touch-gamepad-hide-v1, VISIBILITY ONLY. isRealGamepad() above
     *  is deliberately unchanged, so notification, launcher status
     *  and every input-access path keep their CI33 behaviour.
     *  A device may hide touch only when Android reports it external
     *  and non-virtual and it passes the existing gamepad/joystick
     *  source + known-fake checks. Vendor/product are logged but not
     *  gated on: some generic Bluetooth pads report zero IDs.
     *  Belt-and-braces exact-name guard: no device log has ever
     *  captured uinput-xiaomi's external flag, and CI27 proved what
     *  happens if it is misclassified, so that exact internal device
     *  can never hide touch even if a ROM reports it external. This
     *  does not remove, filter or disable its input or notification. */
    static boolean hidesTouch(InputDevice d) {
        if (d == null || d.isVirtual() || !d.isExternal() || !isRealGamepad(d)) return false;
        String name = d.getName();
        return name == null || !"uinput-xiaomi".equalsIgnoreCase(name.trim());
    }

    /** Every gamepad/joystick-source device, including internal and
     *  virtual ones, so the returned log proves the classification
     *  of both the real pad and uinput-xiaomi. */
    static java.util.List<InputDevice> touchVisibilityCandidates() {
        java.util.List<InputDevice> out = new java.util.ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (hasGamepadSources(d)) out.add(d);
        }
        return out;
    }

    static String touchDeviceDiagnostic(InputDevice d) {
        String name = d.getName() != null ? d.getName().trim() : "";
        name = name.replace('\n', ' ').replace('\r', ' ').replace('"', '\'');
        return "id=" + d.getId() + " name=\"" + name + "\""
                + " external=" + (d.isExternal() ? 1 : 0)
                + " virtual=" + (d.isVirtual() ? 1 : 0)
                + " sources=0x" + Integer.toHexString(d.getSources())
                + " vendor=0x" + Integer.toHexString(d.getVendorId())
                + " product=0x" + Integer.toHexString(d.getProductId())
                + " notification-pad=" + (isRealGamepad(d) ? 1 : 0)
                + " hides-touch=" + (hidesTouch(d) ? 1 : 0);
    }

    String stateName() { return state == STATE_NAV ? "nav" : "game"; }

    /** Hide/show only this overlay. Hiding first publishes neutral
     *  touch state (native merge keeps hardware pads separate, so
     *  physical input is untouched); showing preserves NAV/GAME,
     *  with no owners, sticks, pulses or weapon bar left held. */
    void setHiddenForGamepad(boolean hidden, String why) {
        if (editMode) {
            hiddenForGamepad = false;
            setVisibility(VISIBLE); setEnabled(true); setClickable(true);
            return;
        }
        if (hidden) clearInput("real external gamepad (" + why + ")");
        boolean changed = hiddenForGamepad != hidden;
        hiddenForGamepad = hidden;
        setVisibility(hidden ? GONE : VISIBLE);
        setEnabled(!hidden);
        setClickable(!hidden);
        if (!hidden) recompute(); // neutral touch pad, preserved state
        if (changed) log("touch-gamepad-hide-v1 touch=" + (hidden ? "hidden" : "visible")
                + " state=" + stateName() + " (" + why + ")");
        invalidate();
    }

    static String gamepadName(InputDevice d) {
        if (d == null) return null;
        String n = d.getName();
        return (n != null && !n.trim().isEmpty()) ? n.trim() : null;
    }

    public PadView(Context c, float scale) {
        super(c);
        this.scale = Math.max(0.80f, Math.min(1.20f, scale));
        // Visible until RottrActivity proves a real external pad;
        // no saved mode or toggle can leave touch dead at start.
        setVisibility(VISIBLE);
        setEnabled(true);
        setClickable(true);
        setFocusable(false);
        stroke.setStyle(Paint.Style.STROKE);
        line.setStyle(Paint.Style.STROKE);
        line.setStrokeCap(Paint.Cap.ROUND);
        line.setStrokeJoin(Paint.Join.ROUND);
        text.setTextAlign(Paint.Align.CENTER);
        // Bundled Noto Sans, same as the launcher; system sans only if
        // the asset cannot be read.
        try {
            Typeface t = Typeface.createFromAsset(c.getAssets(), "fonts/NotoSans-SemiBold.ttf");
            if (t != null) text.setTypeface(t);
        } catch (Throwable ignored) { }
        if (text.getTypeface() == null) text.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        loadPrefs();
        initHaptics(c);
        log("touch-gamepad-hide-v1 state=nav scale=" + this.scale);
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        // Attach must not resurrect touch over a real external pad
        // (activity may classify before this callback), nor hide the
        // editor. No external pad = visible exactly as CI33.
        boolean hidden = hiddenForGamepad && !editMode;
        setVisibility(hidden ? GONE : VISIBLE);
        setEnabled(!hidden);
        setClickable(!hidden);
        if (editMode) {
            log("touch-editor-v1 editor=1 custom=" + (customPos.isEmpty() ? 0 : 1)
                    + " count=" + customPos.size() + " tabs=game,aim,weapon,nav");
        } else {
            log("attached touch-gamepad-hide-v1 touch=" + (hidden ? "hidden" : "visible")
                    + " state=" + stateName() + " touch-editor-v1 custom="
                    + (customPos.isEmpty() ? 0 : 1) + " count=" + customPos.size());
            recompute(); // neutral touch state either way; hardware stays separate
        }
    }

    @Override protected void onDetachedFromWindow() {
        stopCameraTick(true);
        handler.removeCallbacks(weaponTimeout);
        handler.removeCallbacks(pulseClear);
        handler.removeCallbacks(interactPulseClear);
        super.onDetachedFromWindow();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus && !editMode) clearInput("focus loss");
    }

    // ---- touch-editor-v1: real per-button dragging. GAME / AIM /
    // WEAPON / NAV tabs show exactly what that state shows in the
    // game; shared controls keep one id, so there is no per-state
    // copy to drift. Global size + opacity stay, Reset returns the
    // working copy to the fixed defaults, and only Save writes.
    public void setEditMode(boolean e) {
        editMode = e;
        if (e) {
            hiddenForGamepad = false;
            setVisibility(VISIBLE); setEnabled(true); setClickable(true);
            state = STATE_GAME; weaponOpen = false; owner.clear();
            editTab = EDIT_GAME; selectedId = null; dragId = null; dragPointer = -1;
        }
        invalidate();
    }
    public void setEditTab(int tab) {
        editTab = Math.max(EDIT_GAME, Math.min(EDIT_NAV, tab));
        selectedId = null; dragId = null; dragPointer = -1;
        invalidate();
    }
    public float getOpacity() { return opacity; }
    public void setOpacity(float o) { opacity = Math.max(0.2f, Math.min(1f, o)); invalidate(); }
    public void adjustScale(float f) {
        scale = Math.max(0.80f, Math.min(1.20f, scale * f));
        // layoutPad reapplies the normalized custom centres, so a
        // size change never throws a dragged control back home.
        if (lastW > 0) layoutPad(lastW, lastH);
        invalidate();
    }
    public void resetCustom() {
        scale = 1f; opacity = 1f;
        customPos.clear();
        selectedId = null; dragId = null; dragPointer = -1;
        if (lastW > 0) layoutPad(lastW, lastH);
        invalidate();
    }

    /** One saved centre, or null for "use the default". A half-written,
     *  wrong-typed, non-finite or out-of-range pair is corrupt: say so
     *  loudly and fall back to that control's default, never crash and
     *  never lose the other controls. */
    private static float[] readSavedPosition(SharedPreferences p, String id) {
        String kx = PREF_POS_PREFIX + id + "_x", ky = PREF_POS_PREFIX + id + "_y";
        if (!p.contains(kx) && !p.contains(ky)) return null;
        try {
            if (!p.contains(kx) || !p.contains(ky)) throw new IllegalStateException("half a pair");
            float x = p.getFloat(kx, -1f), y = p.getFloat(ky, -1f);
            if (Float.isNaN(x) || Float.isInfinite(x) || Float.isNaN(y) || Float.isInfinite(y)
                    || x < 0f || x > 1f || y < 0f || y > 1f)
                throw new IllegalStateException("x=" + x + " y=" + y);
            return new float[]{x, y};
        } catch (Exception e) {
            Log.w("ROTTRRecomp", "[touch] touch-editor-v1 CORRUPT saved position id=" + id
                    + " (" + e + "), fallback=default");
            return null;
        }
    }

    /** Launcher diagnostic line: proves the editor build and whether a
     *  custom layout is really saved, without opening the game. */
    static String touchEditorDiagnostic(SharedPreferences p) {
        int count = 0;
        try {
            for (String id : POSITION_IDS) if (readSavedPosition(p, id) != null) count++;
        } catch (Exception e) {
            Log.w("ROTTRRecomp", "[touch] touch-editor-v1 diagnostic failed (" + e + ")");
        }
        return "touch-editor-v1 custom=" + (count > 0 ? 1 : 0) + " count=" + count
                + " tabs=game,aim,weapon,nav";
    }

    static void clearSavedPositions(SharedPreferences.Editor e) {
        for (String id : POSITION_IDS) {
            e.remove(PREF_POS_PREFIX + id + "_x");
            e.remove(PREF_POS_PREFIX + id + "_y");
        }
    }

    private void loadPrefs() {
        SharedPreferences p;
        try {
            p = getContext().getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE);
        } catch (Exception e) {
            Log.w("ROTTRRecomp", "[touch] touch-editor-v1 prefs unavailable (" + e + "), fallback=defaults");
            return;
        }
        try {
            opacity = Math.max(0.2f, Math.min(1f, p.getInt(PREF_PAD_OPACITY, 100) / 100f));
            scale = Math.max(0.80f, Math.min(1.20f, p.getInt(PREF_NATIVE_SCALE, 100) / 100f));
        } catch (Exception e) {
            Log.w("ROTTRRecomp", "[touch] touch-editor-v1 CORRUPT scale/opacity (" + e + "), fallback=defaults");
            opacity = 1f; scale = 1f;
        }
        for (String id : POSITION_IDS) {
            float[] pos = readSavedPosition(p, id);
            if (pos != null) customPos.put(id, pos);
        }
    }

    public void saveCustom() {
        SharedPreferences.Editor e = getContext()
                .getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE).edit();
        // Remove every position first: after Reset, Save must not leave
        // a stale moved control behind.
        clearSavedPositions(e);
        for (java.util.Map.Entry<String, float[]> en : customPos.entrySet()) {
            e.putFloat(PREF_POS_PREFIX + en.getKey() + "_x", en.getValue()[0]);
            e.putFloat(PREF_POS_PREFIX + en.getKey() + "_y", en.getValue()[1]);
        }
        e.putInt(PREF_NATIVE_SCALE, Math.round(scale * 100))
                .putInt(PREF_PAD_OPACITY, Math.round(opacity * 100))
                .remove(PREF_PAD_CUSTOM).apply();
        log("touch-editor-v1 saved custom=" + (customPos.isEmpty() ? 0 : 1)
                + " count=" + customPos.size());
    }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        lastW = w; lastH = h;
        layoutPad(w, h);
    }

    private void place(int i, float cx, float cy, float r) { ctrls[i].cx = cx; ctrls[i].cy = cy; ctrls[i].r = r; }

    /**
     * One geometry for device and mocks. u = min(w,h)/12 * scale
     * (106.7 px at 2772x1280, scale 1). The arc is a real curve
     * around the camera stick, not a row: centres sweep up and
     * inwards, sizes shrink with distance.
     *
     * touch-editor-v1 default fix (2026-12-15 screenshots): JUMP
     * had 19 px and DODGE 27 px of right-edge margin at 2772x1280,
     * right in the thumb/gesture edge. The whole right cluster
     * moved in together (same arc, same sizes, same look), so the
     * rightmost defaults now keep 0.58u = 61.9 px from the right
     * edge and the stick labels stay above the bottom edge.
     * clampControl() below uses each control's measured drawn
     * bounding box (button circle and prompt badge, stick and its
     * label, or rect), so defaults and saved positions stay fully
     * on-screen whenever the view is at least as big as the control.
     */
    private void layoutPad(int w, int h) {
        float u = Math.min(w, h) / 12f * scale;
        unit = u;
        moveR = u * 1.55f; moveCx = u * 2.35f; moveCy = h - u * 2.55f;
        camR = u * 1.55f; camCx = w - u * 3.85f; camCy = h - u * 2.55f;
        if (isClaw()) {
            // 3-Finger Claw preset: large semi-transparent top-left FIRE,
            // left MOVE/SPRINT/INSTINCT, right-thumb arc with AIM/SPECIAL/
            // INTERACT(X)/DODGE/JUMP/MELEE/ZOOM (+RELOAD swap), top-right row.
            place(C_FIRE,     u * 1.65f,     u * 2.15f,     u * 1.10f);
            place(C_SPRINT,   u * 2.35f,     h - u * 5.05f, u * 0.58f);
            place(C_INSTINCT, u * 4.15f,     h - u * 4.75f, u * 0.58f);
            place(C_JUMP,     w - u * 1.45f, h - u * 3.55f, u * 0.88f);
            place(C_DODGE,    w - u * 1.30f, h - u * 5.55f, u * 0.68f);
            place(C_INTERACT, w - u * 2.65f, h - u * 6.95f, u * 0.74f);
            place(C_RELOAD,   w - u * 2.65f, h - u * 6.95f, u * 0.74f);
            place(C_SPECIAL,  w - u * 4.45f, h - u * 7.15f, u * 0.64f);
            place(C_MELEE,    w - u * 6.10f, h - u * 6.30f, u * 0.60f);
            place(C_ZOOM,     w - u * 6.15f, h - u * 4.55f, u * 0.56f);
            place(C_AIM,      w - u * 4.50f, h - u * 3.35f, u * 0.86f);
        } else {
            // Arc, normal. JUMP biggest, nearest the camera thumb.
            place(C_JUMP,     w - u * 1.50f, h - u * 3.85f, u * 0.92f);
            place(C_DODGE,    w - u * 1.30f, h - u * 5.80f, u * 0.70f);
            place(C_INTERACT, w - u * 2.50f, h - u * 7.20f, u * 0.77f);
            place(C_AIM,      w - u * 4.45f, h - u * 7.65f, u * 0.85f);
            place(C_MELEE,    w - u * 6.15f, h - u * 6.75f, u * 0.62f);
            place(C_INSTINCT, w - u * 6.85f, h - u * 5.05f, u * 0.58f);
            place(C_SPRINT,   u * 2.35f,     h - u * 5.05f, u * 0.58f);
            // Arc, combat (AIM held): same curve, FIRE biggest.
            place(C_FIRE,     w - u * 1.56f, h - u * 3.85f, u * 0.98f);
            place(C_RELOAD,   w - u * 1.32f, h - u * 5.80f, u * 0.72f);
            place(C_SPECIAL,  w - u * 2.50f, h - u * 7.20f, u * 0.77f);
            place(C_ZOOM,     w - u * 6.15f, h - u * 6.75f, u * 0.62f);
        }
        // Small top row below the ice HUD pill AND the gamepad
        // notification under it, so neither overlaps a control.
        float ty = u * 2.45f, tr = u * 0.58f;
        place(C_PAUSE, w - u * 1.20f, ty, tr);
        place(C_MAP,   w - u * 2.60f, ty, tr);
        place(C_HEAL,  w - u * 4.00f, ty, tr);
        place(C_NAV,   w - u * 5.40f, ty, tr);
        // NAV: separate glass arrow circles beside the move stick,
        // CONFIRM/BACK on the arc slots, PLAY pill bottom centre.
        float ax = u * 6.40f, ay = h - u * 3.20f, ar = u * 0.62f, ad = u * 1.38f;
        place(C_UP, ax, ay - ad, ar); place(C_DOWN, ax, ay + ad, ar);
        place(C_LEFT, ax - ad, ay, ar); place(C_RIGHT, ax + ad, ay, ar);
        place(C_CONFIRM, w - u * 1.50f, h - u * 3.85f, u * 0.92f);
        place(C_BACK,    w - u * 1.30f, h - u * 5.80f, u * 0.70f);
        // skip-v2: free bottom-right corner (camera stick ends at
        // w-2.3u, JUMP/CONFIRM bottom at h-2.93u, HUD is top-right).
        place(C_SKIP,    w - u * 1.20f, h - u * 1.20f, u * 0.72f);
        play.set(w / 2f - u * 1.45f, h - u * 1.55f, w / 2f + u * 1.45f, h - u * 0.55f);
        // Weapon chip beside the move stick; bar grows from the same spot (or bottom-center when AlwaysShowWeapons=1).
        chip.set(u * 4.30f, moveCy - u * 0.52f, u * 7.05f, moveCy + u * 0.52f);
        if (alwaysShowWeapons) {
            float bw = u * 1.70f, bx = w / 2f - 2f * bw, by = h - u * 1.65f;
            for (int i = 0; i < 4; i++)
                weaponCells[i].set(bx + i * bw, by, bx + (i + 1) * bw - u * 0.08f, by + u * 1.35f);
        } else {
            float bw = u * 1.82f, bx = u * 4.30f, by = moveCy - u * 0.72f;
            for (int i = 0; i < 4; i++)
                weaponCells[i].set(bx + i * bw, by, bx + (i + 1) * bw - u * 0.08f, by + u * 1.45f);
        }
        // Saved editor centres over the defaults, then everything
        // (default or custom) is clamped fully on-screen.
        for (String id : POSITION_IDS) {
            float[] pos = customPos.get(id);
            if (pos != null) setCentre(id, pos[0] * w, pos[1] * h);
        }
        for (String id : POSITION_IDS) clampControl(id, w, h);
    }

    // ---- touch-editor-v1 geometry by id (sticks, buttons, rects) ----
    private Ctrl ctrlFor(String id) {
        for (Ctrl c : ctrls) if (c.id.equals(id)) return c;
        return null;
    }
    private RectF rectFor(String id) {
        if ("chip".equals(id)) return chip;
        if ("play".equals(id)) return play;
        if (id.startsWith("weapon") && id.length() == 7)
            return weaponCells[id.charAt(6) - '0'];
        return null;
    }
    private float[] centreFor(String id) {
        if ("move".equals(id)) return new float[]{moveCx, moveCy};
        if ("camera".equals(id)) return new float[]{camCx, camCy};
        RectF r = rectFor(id);
        if (r != null) return new float[]{r.centerX(), r.centerY()};
        Ctrl c = ctrlFor(id);
        return c == null ? null : new float[]{c.cx, c.cy};
    }
    private void setCentre(String id, float cx, float cy) {
        if ("move".equals(id)) { moveCx = cx; moveCy = cy; return; }
        if ("camera".equals(id)) { camCx = cx; camCy = cy; return; }
        RectF r = rectFor(id);
        if (r != null) { r.offsetTo(cx - r.width() / 2f, cy - r.height() / 2f); return; }
        Ctrl c = ctrlFor(id);
        if (c != null) { c.cx = cx; c.cy = cy; }
    }
    private static float clampValue(float v, float lo, float hi) {
        // Control wider than the view (tiny window): centre it rather
        // than pinning it to one edge.
        return hi < lo ? (lo + hi) / 2f : Math.max(lo, Math.min(hi, v));
    }
    /** Drawn x/y extent of a button from its centre, from the actual
     *  drawPromptBadge() coordinates: the badge (JUMP/DODGE/INTERACT/
     *  RELOAD/MELEE only) is centred at +0.64r,-0.64r with radius
     *  max(0.20u, 0.27r). Measured at u=106.7 its bounding box is
     *  inside the button's box on every badged control -- tightest
     *  MELEE, badge extent 63.7 px (+1.1 px half-stroke) vs r 66.1 px
     *  -- even though the badge crosses the circle's curve
     *  diagonally, which cannot clip a straight screen edge. Taking
     *  the max here keeps the clamp correct if either size changes. */
    private float buttonExtent(String id, Ctrl c) {
        float extent = c.r + Math.max(1.5f, unit * 0.022f) / 2f; // circle stroke
        if ("jump".equals(id) || "dodge".equals(id) || "interact".equals(id)
                || "reload".equals(id) || "melee".equals(id)) {
            float badge = c.r * 0.64f + Math.max(unit * 0.20f, c.r * 0.27f)
                    + Math.max(1.5f, unit * 0.02f) / 2f;
            extent = Math.max(extent, badge);
        }
        return extent;
    }

    /** Keep the whole drawn control visible: button + prompt badge,
     *  stick + its MOVE/CAMERA label below, or the full rect. */
    private void clampControl(String id, int w, int h) {
        float m = Math.max(4f, unit * 0.04f);
        if ("move".equals(id) || "camera".equals(id)) {
            boolean mv = "move".equals(id);
            float r = mv ? moveR : camR;
            float cx = clampValue(mv ? moveCx : camCx, r + m, w - r - m);
            float cy = clampValue(mv ? moveCy : camCy, r + m, h - r - unit * 0.52f - m);
            setCentre(id, cx, cy);
            return;
        }
        RectF r = rectFor(id);
        if (r != null) {
            r.offsetTo(clampValue(r.left, m, w - r.width() - m),
                    clampValue(r.top, m, h - r.height() - m));
            return;
        }
        Ctrl c = ctrlFor(id);
        if (c != null) {
            float e = buttonExtent(id, c);
            c.cx = clampValue(c.cx, e + m, w - e - m);
            c.cy = clampValue(c.cy, e + m, h - e - m);
        }
    }
    private RectF boundsFor(String id) {
        if ("move".equals(id)) return new RectF(moveCx - moveR, moveCy - moveR, moveCx + moveR, moveCy + moveR);
        if ("camera".equals(id)) return new RectF(camCx - camR, camCy - camR, camCx + camR, camCy + camR);
        RectF r = rectFor(id);
        if (r != null) return new RectF(r);
        Ctrl c = ctrlFor(id);
        return c == null ? null : new RectF(c.cx - c.r, c.cy - c.r, c.cx + c.r, c.cy + c.r);
    }
    private boolean editorIdVisible(String id) {
        if ("move".equals(id) || "camera".equals(id)) return true;
        if ("chip".equals(id)) return editTab == EDIT_GAME && !alwaysShowWeapons;
        if ("play".equals(id)) return editTab == EDIT_NAV;
        if (id.startsWith("weapon")) return editTab == EDIT_WEAPON || (alwaysShowWeapons && editTab != EDIT_NAV);
        for (int i = 0; i < ctrls.length; i++)
            if (ctrls[i].id.equals(id)) return visible(i);
        return false;
    }
    private String editorName(String id) {
        if ("chip".equals(id)) return "WEAPON CHIP";
        if (id.startsWith("weapon") && id.length() == 7) return WEAPONS[id.charAt(6) - '0'];
        Ctrl c = ctrlFor(id);
        if (c != null && !c.label.isEmpty()) return c.label;
        return id.toUpperCase(java.util.Locale.ROOT);
    }

    private boolean aiming() {
        if (aimToggle) return aimToggled;
        for (int i = 0; i < owner.size(); i++) {
            Integer o = owner.valueAt(i);
            if (o != null && o == C_AIM) return true;
        }
        return false;
    }

    /** skip-v2: detector state from RottrActivity, main thread.
     *  Turning off drops a finger still holding SKIP, so the
     *  View/Back bit can never stick after the movie ends. */
    void setMovieDetected(boolean on) {
        if (movieDetected == on) return;
        movieDetected = on;
        if (!on) pruneHidden();
        recompute();
        invalidate();
    }

    private boolean visible(int i) {
        // SKIP is never part of a touch state: movie only (the
        // editor NAV tab still shows it so it can be dragged).
        if (i == C_SKIP) return editMode ? editTab == EDIT_NAV : movieDetected;
        if (editMode) {
            // Each tab mirrors the real state below it, so what the
            // user drags is what the game shows.
            if (editTab == EDIT_NAV) return i >= C_UP || i == C_MAP || i == C_PAUSE;
            if (isClaw()) {
                if (editTab == EDIT_AIM) return i != C_INTERACT && i <= C_PAUSE;
                return i != C_RELOAD && i <= C_PAUSE;
            }
            if (editTab == EDIT_AIM) return i == C_AIM || (i >= C_FIRE && i <= C_PAUSE);
            return i <= C_SPRINT || (i >= C_NAV && i <= C_PAUSE); // GAME and WEAPON
        }
        if (state == STATE_NAV)
            return i >= C_UP || i == C_MAP || i == C_PAUSE;
        if (isClaw()) {
            if (aiming()) return i != C_INTERACT && i <= C_PAUSE;
            return i != C_RELOAD && i <= C_PAUSE;
        }
        if (aiming())
            return i == C_AIM || (i >= C_FIRE && i <= C_PAUSE);
        return i <= C_SPRINT || (i >= C_NAV && i <= C_PAUSE);
    }

    private int alpha(int a) { return Math.max(0, Math.min(255, Math.round(a * opacity))); }
    private int argb(int a, int r, int g, int b) { return Color.argb(alpha(a), r, g, b); }

    private void glassCircle(Canvas cv, float cx, float cy, float r, boolean down, boolean warm) {
        fill.setColor(down ? argb(175, 45, 110, 140)
                : warm ? argb(88, 90, 45, 38) : argb(72, 16, 34, 52));
        cv.drawCircle(cx, cy, r, fill);
        stroke.setStrokeWidth(Math.max(1.5f, unit * 0.022f));
        stroke.setColor(down ? argb(240, 220, 245, 255)
                : warm ? argb(200, 255, 170, 140) : argb(175, 170, 220, 245));
        cv.drawCircle(cx, cy, r, stroke);
        stroke.setColor(argb(70, 220, 245, 255));
        cv.drawCircle(cx, cy, r * 0.86f, stroke);
    }

    private void fitLabel(Canvas cv, String s, float cx, float cy, float maxW, float size) {
        text.setTextSize(size);
        float m = text.measureText(s);
        if (m > maxW && m > 0) text.setTextSize(size * maxW / m);
        cv.drawText(s, cx, cy, text);
    }

    private void drawStick(Canvas cv, float cx, float cy, float r, float ax, float ay, String label) {
        glassCircle(cv, cx, cy, r, false, false);
        stroke.setColor(argb(55, 200, 235, 255));
        cv.drawCircle(cx, cy, r * 0.62f, stroke);
        fill.setColor(argb(135, 205, 235, 250));
        cv.drawCircle(cx + ax * r * 0.52f, cy - ay * r * 0.52f, r * 0.38f, fill);
        stroke.setColor(argb(200, 230, 250, 255));
        cv.drawCircle(cx + ax * r * 0.52f, cy - ay * r * 0.52f, r * 0.38f, stroke);
        text.setColor(argb(215, 215, 238, 250));
        fitLabel(cv, label, cx, cy + r + unit * 0.38f, r * 1.8f, unit * 0.27f);
    }

    /** Small original line icons; s = half-size. */
    private void drawIcon(Canvas cv, String icon, float cx, float cy, float s, boolean warm) {
        line.setStrokeWidth(Math.max(2f, s * 0.14f));
        line.setColor(warm ? argb(245, 255, 190, 160) : argb(240, 220, 245, 255));
        fill.setColor(line.getColor());
        Path p = new Path();
        switch (icon) {
        case "jump":
            cv.drawLine(cx, cy + s, cx, cy - s, line);
            cv.drawLine(cx - s * 0.65f, cy - s * 0.35f, cx, cy - s, line);
            cv.drawLine(cx + s * 0.65f, cy - s * 0.35f, cx, cy - s, line);
            break;
        case "dodge":
            cv.drawArc(new RectF(cx - s, cy - s, cx + s, cy + s), 140, 230, false, line);
            cv.drawLine(cx + s * 0.72f, cy - s * 0.72f, cx + s * 0.15f, cy - s * 0.78f, line);
            cv.drawLine(cx + s * 0.72f, cy - s * 0.72f, cx + s * 0.78f, cy - s * 0.12f, line);
            break;
        case "interact": // open hand, simplified: palm + fingers
            cv.drawArc(new RectF(cx - s * 0.7f, cy - s * 0.1f, cx + s * 0.7f, cy + s * 1.05f), 0, 180, false, line);
            for (int i = -1; i <= 1; i++)
                cv.drawLine(cx + i * s * 0.42f, cy + s * 0.35f, cx + i * s * 0.5f, cy - s * (i == 0 ? 1f : 0.8f), line);
            break;
        case "aim": case "fire":
            cv.drawCircle(cx, cy, s * 0.72f, line);
            cv.drawLine(cx - s, cy, cx - s * 0.35f, cy, line);
            cv.drawLine(cx + s * 0.35f, cy, cx + s, cy, line);
            cv.drawLine(cx, cy - s, cx, cy - s * 0.35f, line);
            cv.drawLine(cx, cy + s * 0.35f, cx, cy + s, line);
            cv.drawCircle(cx, cy, s * 0.14f, fill);
            break;
        case "melee": // axe slash
            cv.drawLine(cx - s * 0.8f, cy + s * 0.9f, cx + s * 0.55f, cy - s * 0.45f, line);
            p.moveTo(cx + s * 0.1f, cy - s); p.quadTo(cx + s, cy - s * 0.9f, cx + s * 0.95f, cy);
            p.quadTo(cx + s * 0.45f, cy - s * 0.25f, cx + s * 0.1f, cy - s); p.close();
            cv.drawPath(p, fill);
            break;
        case "eye":
            p.moveTo(cx - s, cy); p.quadTo(cx, cy - s * 1.05f, cx + s, cy);
            p.quadTo(cx, cy + s * 1.05f, cx - s, cy); p.close();
            cv.drawPath(p, line);
            cv.drawCircle(cx, cy, s * 0.3f, fill);
            break;
        case "sprint":
            for (int i = 0; i < 2; i++) {
                float x = cx - s * 0.75f + i * s * 0.8f;
                cv.drawLine(x, cy - s * 0.75f, x + s * 0.65f, cy, line);
                cv.drawLine(x + s * 0.65f, cy, x, cy + s * 0.75f, line);
            }
            break;
        case "heal":
            cv.drawLine(cx - s * 0.8f, cy, cx + s * 0.8f, cy, line);
            cv.drawLine(cx, cy - s * 0.8f, cx, cy + s * 0.8f, line);
            break;
        case "map":
            cv.drawCircle(cx, cy, s * 0.85f, line);
            p.moveTo(cx, cy - s * 0.7f); p.lineTo(cx + s * 0.28f, cy + s * 0.28f);
            p.lineTo(cx, cy + s * 0.7f); p.lineTo(cx - s * 0.28f, cy - s * 0.28f); p.close();
            cv.drawPath(p, fill);
            break;
        case "pause":
            cv.drawLine(cx - s * 0.38f, cy - s * 0.8f, cx - s * 0.38f, cy + s * 0.8f, line);
            cv.drawLine(cx + s * 0.38f, cy - s * 0.8f, cx + s * 0.38f, cy + s * 0.8f, line);
            break;
        case "nav":
            cv.drawCircle(cx, cy - s * 0.68f, s * 0.18f, fill);
            cv.drawCircle(cx, cy + s * 0.68f, s * 0.18f, fill);
            cv.drawCircle(cx - s * 0.68f, cy, s * 0.18f, fill);
            cv.drawCircle(cx + s * 0.68f, cy, s * 0.18f, fill);
            break;
        case "reload":
            cv.drawArc(new RectF(cx - s * 0.85f, cy - s * 0.85f, cx + s * 0.85f, cy + s * 0.85f), -40, 290, false, line);
            cv.drawLine(cx + s * 0.65f, cy - s * 0.55f, cx + s * 0.1f, cy - s * 0.6f, line);
            cv.drawLine(cx + s * 0.65f, cy - s * 0.55f, cx + s * 0.6f, cy - s * 0.02f, line);
            break;
        case "special": // arrowhead / special round
            cv.drawLine(cx - s * 0.85f, cy + s * 0.85f, cx + s * 0.45f, cy - s * 0.45f, line);
            p.moveTo(cx + s * 0.95f, cy - s * 0.95f); p.lineTo(cx + s * 0.25f, cy - s * 0.8f);
            p.lineTo(cx + s * 0.8f, cy - s * 0.25f); p.close();
            cv.drawPath(p, fill);
            cv.drawLine(cx - s * 0.85f, cy + s * 0.4f, cx - s * 0.4f, cy + s * 0.85f, line);
            break;
        case "zoom":
            cv.drawCircle(cx - s * 0.18f, cy - s * 0.18f, s * 0.62f, line);
            cv.drawLine(cx + s * 0.3f, cy + s * 0.3f, cx + s * 0.9f, cy + s * 0.9f, line);
            cv.drawLine(cx - s * 0.48f, cy - s * 0.18f, cx + s * 0.12f, cy - s * 0.18f, line);
            cv.drawLine(cx - s * 0.18f, cy - s * 0.48f, cx - s * 0.18f, cy + s * 0.12f, line);
            break;
        case "skip": // fast-forward: two triangles + bar
            for (int i = 0; i < 2; i++) {
                float x = cx - s * 0.95f + i * s * 0.72f;
                p.reset(); p.moveTo(x, cy - s * 0.75f); p.lineTo(x + s * 0.65f, cy);
                p.lineTo(x, cy + s * 0.75f); p.close(); cv.drawPath(p, fill);
            }
            cv.drawLine(cx + s * 0.85f, cy - s * 0.75f, cx + s * 0.85f, cy + s * 0.75f, line);
            break;
        case "check":
            cv.drawLine(cx - s * 0.85f, cy + s * 0.05f, cx - s * 0.25f, cy + s * 0.7f, line);
            cv.drawLine(cx - s * 0.25f, cy + s * 0.7f, cx + s * 0.9f, cy - s * 0.7f, line);
            break;
        case "back":
            cv.drawLine(cx + s * 0.9f, cy, cx - s * 0.9f, cy, line);
            cv.drawLine(cx - s * 0.25f, cy - s * 0.65f, cx - s * 0.9f, cy, line);
            cv.drawLine(cx - s * 0.25f, cy + s * 0.65f, cx - s * 0.9f, cy, line);
            break;
        default: { // arrow triangles up/down/left/right
            float dx = "left".equals(icon) ? -1 : "right".equals(icon) ? 1 : 0;
            float dy = "up".equals(icon) ? -1 : "down".equals(icon) ? 1 : 0;
            p.moveTo(cx + dx * s, cy + dy * s);
            p.lineTo(cx - dx * s * 0.7f - dy * s * 0.75f, cy - dy * s * 0.7f - dx * s * 0.75f);
            p.lineTo(cx - dx * s * 0.7f + dy * s * 0.75f, cy - dy * s * 0.7f + dx * s * 0.75f);
            p.close();
            cv.drawPath(p, fill);
        }
        }
    }

    /** Original weapon silhouettes, drawn in a w x h box centred cx,cy. */
    private void drawWeapon(Canvas cv, int wIdx, float cx, float cy, float w, float h) {
        line.setStrokeWidth(Math.max(2f, h * 0.055f));
        line.setColor(argb(245, 225, 246, 255));
        fill.setColor(line.getColor());
        Path p = new Path();
        float x0 = cx - w / 2, x1 = cx + w / 2;
        if (wIdx == 0) { // bow: limbs, string, arrow
            p.moveTo(cx + w * 0.05f, cy - h * 0.48f);
            p.quadTo(cx + w * 0.42f, cy, cx + w * 0.05f, cy + h * 0.48f);
            cv.drawPath(p, line);
            cv.drawLine(cx + w * 0.05f, cy - h * 0.48f, cx + w * 0.05f, cy + h * 0.48f, line);
            cv.drawLine(x0, cy, cx + w * 0.38f, cy, line);
            p.reset(); p.moveTo(cx + w * 0.48f, cy); p.lineTo(cx + w * 0.30f, cy - h * 0.10f);
            p.lineTo(cx + w * 0.30f, cy + h * 0.10f); p.close(); cv.drawPath(p, fill);
            cv.drawLine(x0, cy, x0 + w * 0.10f, cy - h * 0.14f, line);
            cv.drawLine(x0, cy, x0 + w * 0.10f, cy + h * 0.14f, line);
        } else if (wIdx == 1) { // pistol
            p.moveTo(cx - w * 0.30f, cy - h * 0.28f); p.lineTo(cx + w * 0.42f, cy - h * 0.28f);
            p.lineTo(cx + w * 0.42f, cy - h * 0.05f); p.lineTo(cx + w * 0.05f, cy - h * 0.05f);
            p.lineTo(cx - w * 0.02f, cy + h * 0.42f); p.lineTo(cx - w * 0.24f, cy + h * 0.42f);
            p.lineTo(cx - w * 0.20f, cy - h * 0.05f); p.lineTo(cx - w * 0.30f, cy - h * 0.05f); p.close();
            cv.drawPath(p, fill);
            cv.drawArc(new RectF(cx, cy - h * 0.06f, cx + w * 0.22f, cy + h * 0.22f), 0, 180, false, line);
        } else if (wIdx == 2) { // shotgun: long barrel, pump, stock
            cv.drawLine(cx - w * 0.18f, cy - h * 0.18f, x1, cy - h * 0.18f, line);
            cv.drawLine(cx - w * 0.05f, cy - h * 0.02f, cx + w * 0.38f, cy - h * 0.02f, line);
            p.moveTo(cx + w * 0.08f, cy - h * 0.10f); p.lineTo(cx + w * 0.30f, cy - h * 0.10f);
            p.lineTo(cx + w * 0.30f, cy + h * 0.08f); p.lineTo(cx + w * 0.08f, cy + h * 0.08f); p.close();
            cv.drawPath(p, fill);
            p.reset(); p.moveTo(cx - w * 0.18f, cy - h * 0.20f); p.lineTo(x0, cy + h * 0.02f);
            p.lineTo(x0 + w * 0.04f, cy + h * 0.34f); p.lineTo(cx - w * 0.22f, cy + h * 0.10f);
            p.lineTo(cx - w * 0.16f, cy + h * 0.34f); p.lineTo(cx - w * 0.05f, cy + h * 0.30f);
            p.lineTo(cx - w * 0.08f, cy - h * 0.02f); p.close(); cv.drawPath(p, fill);
        } else { // rifle: barrel, sight, magazine, stock
            cv.drawLine(cx - w * 0.15f, cy - h * 0.16f, x1, cy - h * 0.16f, line);
            cv.drawLine(cx + w * 0.38f, cy - h * 0.16f, cx + w * 0.38f, cy - h * 0.34f, line);
            p.moveTo(cx - w * 0.20f, cy - h * 0.22f); p.lineTo(cx + w * 0.22f, cy - h * 0.22f);
            p.lineTo(cx + w * 0.22f, cy - h * 0.02f); p.lineTo(cx + w * 0.10f, cy - h * 0.02f);
            p.lineTo(cx + w * 0.16f, cy + h * 0.40f); p.lineTo(cx + w * 0.02f, cy + h * 0.42f);
            p.lineTo(cx - w * 0.02f, cy + h * 0.05f); p.lineTo(cx - w * 0.10f, cy + h * 0.32f);
            p.lineTo(cx - w * 0.20f, cy + h * 0.28f); p.close(); cv.drawPath(p, fill);
            p.reset(); p.moveTo(cx - w * 0.20f, cy - h * 0.20f); p.lineTo(x0, cy);
            p.lineTo(x0 + w * 0.03f, cy + h * 0.30f); p.lineTo(cx - w * 0.20f, cy + h * 0.08f); p.close();
            cv.drawPath(p, fill);
        }
    }

    private void glassRect(Canvas cv, RectF r, boolean down) {
        float cr = r.height() * 0.28f;
        fill.setColor(down ? argb(175, 45, 110, 140) : argb(78, 16, 34, 52));
        cv.drawRoundRect(r, cr, cr, fill);
        stroke.setStrokeWidth(Math.max(1.5f, unit * 0.022f));
        stroke.setColor(argb(185, 170, 220, 245));
        cv.drawRoundRect(r, cr, cr, stroke);
    }

    /** Small prompt-letter badge (2026-12-14 device video: the game
     *  prompts Xbox letters, the native buttons only said the action,
     *  and the user fell four times before finding INTERACT=X and
     *  JUMP=A). Action name and arc stay native; the letter is a tiny
     *  ice-glass badge inside the same circle, no control moved. */
    private String promptLetter(int i) {
        switch (i) {
            case C_JUMP: return "A";
            case C_DODGE: return "B";
            case C_INTERACT: case C_RELOAD: return "X";
            case C_MELEE: return "Y";
            default: return null;
        }
    }

    private void drawBadge(Canvas cv, float cx, float cy, float r) {
        fill.setColor(argb(225, 10, 30, 48));
        cv.drawCircle(cx, cy, r, fill);
        stroke.setStrokeWidth(Math.max(1.5f, unit * 0.02f));
        stroke.setColor(argb(240, 120, 225, 255));
        cv.drawCircle(cx, cy, r, stroke);
    }

    private void drawPromptBadge(Canvas cv, Ctrl c, String letter) {
        float r = Math.max(unit * 0.20f, c.r * 0.27f);
        float cx = c.cx + c.r * 0.64f, cy = c.cy - c.r * 0.64f;
        drawBadge(cv, cx, cy, r);
        text.setColor(argb(255, 240, 250, 255));
        text.setTextSize(r * 1.25f);
        cv.drawText(letter, cx, cy + r * 0.44f, text);
    }

    private boolean owned(int code) {
        for (int i = 0; i < owner.size(); i++) {
            Integer o = owner.valueAt(i);
            if (o != null && o == code) return true;
        }
        return false;
    }

    @Override protected void onDraw(Canvas cv) {
        if (hiddenForGamepad && !editMode) return;
        if (editMode) cv.drawColor(Color.argb(190, 8, 18, 28));
        drawStick(cv, moveCx, moveCy, moveR, lx, ly, "MOVE");
        if (editMode || state != STATE_GAME || !trackpadMode)
            drawStick(cv, camCx, camCy, camR, rx, ry, "CAMERA");
        for (int i = 0; i < ctrls.length; i++) {
            if (!visible(i)) continue;
            Ctrl c = ctrls[i];
            boolean down = owned(i) || (i == C_AIM && aimToggle && aimToggled);
            boolean warm = i == C_FIRE;
            float savedOpacity = opacity;
            if (warm && isClaw() && !down) opacity *= 0.72f;
            glassCircle(cv, c.cx, c.cy, c.r, down, warm);
            boolean arrow = c.label.isEmpty();
            drawIcon(cv, c.icon, c.cx, arrow ? c.cy : c.cy - c.r * 0.24f,
                    c.r * (arrow ? 0.42f : 0.34f), warm);
            if (!arrow) {
                text.setColor(warm ? argb(245, 255, 205, 185) : argb(240, 225, 246, 255));
                fitLabel(cv, c.label, c.cx, c.cy + c.r * 0.62f, c.r * 1.52f,
                        Math.min(unit * 0.30f, c.r * 0.40f));
            }
            String letter = promptLetter(i);
            if (letter != null) drawPromptBadge(cv, c, letter);
            opacity = savedOpacity;
        }
        if (editMode) {
            if (editTab == EDIT_NAV) drawPlay(cv);
            else if (editTab == EDIT_WEAPON || (alwaysShowWeapons && editTab == EDIT_GAME)) drawWeaponBar(cv);
            else if (editTab == EDIT_GAME) drawChip(cv);
            else if (alwaysShowWeapons && editTab == EDIT_AIM) drawWeaponBar(cv);
            drawEditorOverlay(cv);
            return;
        }
        if (state == STATE_NAV) { drawPlay(cv); return; }
        if (alwaysShowWeapons) { drawWeaponBar(cv); return; }
        if (aiming()) return; // combat: no weapon chip
        if (weaponOpen) drawWeaponBar(cv); else drawChip(cv);
    }

    private void drawPlay(Canvas cv) {
        glassRect(cv, play, owned(OWN_PLAY));
        text.setColor(argb(245, 225, 246, 255));
        fitLabel(cv, "PLAY", play.centerX(), play.centerY() + unit * 0.13f,
                play.width() * 0.85f, unit * 0.38f);
    }

    private void drawWeaponBar(Canvas cv) {
        for (int i = 0; i < 4; i++) {
            RectF r = weaponCells[i];
            glassRect(cv, r, owned(OWN_WEAPON0 - i) || i == lastWeapon);
            drawWeapon(cv, i, r.centerX(), r.top + r.height() * 0.38f,
                    r.width() * 0.72f, r.height() * 0.52f);
            text.setColor(argb(245, 225, 246, 255));
            fitLabel(cv, WEAPONS[i], r.centerX(), r.bottom - r.height() * 0.10f,
                    r.width() * 0.9f, unit * 0.30f);
            // Weapons are the D-pad keys (WEAPON_BITS: BOW Up, PISTOL
            // Down, SHOTGUN Left, RIFLE Right); tiny direction badge,
            // weapon image and name unchanged.
            float br = unit * 0.19f;
            float bx = r.right - br - unit * 0.06f, by = r.top + br + unit * 0.06f;
            drawBadge(cv, bx, by, br);
            drawIcon(cv, i == 0 ? "up" : i == 1 ? "down" : i == 2 ? "left" : "right",
                    bx, by, br * 0.58f, false);
        }
    }

    private void drawChip(Canvas cv) {
        glassRect(cv, chip, owned(OWN_CHIP));
        drawWeapon(cv, lastWeapon >= 0 ? lastWeapon : 0,
                chip.left + chip.width() * 0.26f, chip.centerY(),
                chip.width() * 0.40f, chip.height() * 0.72f);
        text.setColor(argb(245, 225, 246, 255));
        fitLabel(cv, lastWeapon >= 0 ? WEAPONS[lastWeapon] : "WEAPON",
                chip.left + chip.width() * 0.72f, chip.centerY() + unit * 0.11f,
                chip.width() * 0.50f, unit * 0.30f);
    }

    /** Editor-only: bright selection ring (never faded by the opacity
     *  slider, and itself kept on-screen) plus a plain hint. */
    private void drawEditorOverlay(Canvas cv) {
        if (selectedId != null && editorIdVisible(selectedId)) {
            RectF b = boundsFor(selectedId);
            if (b != null) {
                float pad = unit * 0.09f;
                b.inset(-pad, -pad);
                b.left = Math.max(2f, b.left); b.top = Math.max(2f, b.top);
                b.right = Math.min(getWidth() - 2f, b.right);
                b.bottom = Math.min(getHeight() - 2f, b.bottom);
                stroke.setStrokeWidth(Math.max(3f, unit * 0.035f));
                stroke.setColor(Color.rgb(94, 225, 255));
                float cr = Math.min(b.width(), b.height()) * 0.30f;
                cv.drawRoundRect(b, cr, cr, stroke);
            }
        }
        text.setTextAlign(Paint.Align.LEFT);
        text.setColor(Color.rgb(190, 232, 250));
        text.setTextSize(unit * 0.30f);
        cv.drawText("DRAG ANY CONTROL", unit * 0.35f, unit * 0.55f, text);
        text.setColor(Color.rgb(140, 180, 205));
        text.setTextSize(unit * 0.25f);
        cv.drawText(selectedId == null ? "+/- size · slider opacity"
                        : "Selected: " + editorName(selectedId),
                unit * 0.35f, unit * 0.98f, text);
        text.setTextAlign(Paint.Align.CENTER);
    }

    private int hit(float x, float y) {
        if (state == STATE_NAV) {
            if (play.contains(x, y)) return OWN_PLAY;
        } else if (alwaysShowWeapons) {
            for (int i = 0; i < 4; i++) if (weaponCells[i].contains(x, y)) return OWN_WEAPON0 - i;
        } else if (!aiming()) {
            if (weaponOpen) {
                for (int i = 0; i < 4; i++) if (weaponCells[i].contains(x, y)) return OWN_WEAPON0 - i;
            } else if (chip.contains(x, y)) return OWN_CHIP;
        }
        int best = OWN_EMPTY; float bestD = Float.MAX_VALUE;
        for (int i = 0; i < ctrls.length; i++) {
            if (!visible(i)) continue;
            Ctrl c = ctrls[i];
            float dx = x - c.cx, dy = y - c.cy, d = dx * dx + dy * dy;
            float rr = c.r * 1.18f;
            if (d < rr * rr && d < bestD) { bestD = d; best = i; }
        }
        if (best != OWN_EMPTY) return best;
        float dx = x - moveCx, dy = y - moveCy;
        if (dx * dx + dy * dy < moveR * moveR * 1.21f) return OWN_MOVE;
        if (!trackpadMode || state != STATE_GAME) {
            dx = x - camCx; dy = y - camCy;
            if (dx * dx + dy * dy < camR * camR * 1.21f) return OWN_CAMERA;
        }
        return OWN_EMPTY;
    }

    private void setState(int s, String why) {
        if (state == s) return;
        state = s; weaponOpen = false; aimToggled = false;
        handler.removeCallbacks(weaponTimeout);
        handler.removeCallbacks(interactPulseClear);
        owner.clear(); emptyStart.clear(); lastTrackPos.clear(); stopCameraTick(true);
        lx = ly = rx = ry = 0; pulseBits = 0; interactPulse = 0;
        log("state=" + (s == STATE_NAV ? "nav" : "game") + " (" + why + ")");
        recompute();
    }

    /** Drop owners whose control just hid (aim swap), keep the rest. */
    private void pruneHidden() {
        for (int i = owner.size() - 1; i >= 0; i--) {
            Integer o = owner.valueAt(i);
            if (o != null && o >= 0 && !visible(o)) {
                int pid = owner.keyAt(i);
                owner.put(pid, OWN_EMPTY);
                lastTrackPos.remove(pid);
            }
        }
    }

    public void clearInput(String why) {
        boolean was = held != 0 || owner.size() > 0 || aimToggled || interactPulse != 0;
        owner.clear(); emptyStart.clear(); lastTrackPos.clear(); stopCameraTick(true);
        lx = ly = rx = ry = 0; pulseBits = 0; interactPulse = 0; aimToggled = false;
        weaponOpen = false;
        handler.removeCallbacks(weaponTimeout);
        handler.removeCallbacks(pulseClear);
        handler.removeCallbacks(interactPulseClear);
        if (was) log("clear all (" + why + ")");
        recompute();
    }

    /** Editor hit test for the current tab: nearest visible button
     *  first (same 1.18r grab area as the game), then the visible
     *  rect, then a stick -- so a button parked over a stick or the
     *  chip can still be picked back up. */
    private String editorHit(float x, float y) {
        String best = null; float bestD = Float.MAX_VALUE;
        for (int i = 0; i < ctrls.length; i++) {
            if (!visible(i)) continue;
            Ctrl c = ctrls[i];
            float dx = x - c.cx, dy = y - c.cy, d = dx * dx + dy * dy;
            float rr = c.r * 1.18f;
            if (d < rr * rr && d < bestD) { bestD = d; best = c.id; }
        }
        if (best != null) return best;
        if (editTab == EDIT_NAV && play.contains(x, y)) return "play";
        if (editTab == EDIT_GAME && !alwaysShowWeapons && chip.contains(x, y)) return "chip";
        if (editTab == EDIT_WEAPON || (alwaysShowWeapons && editTab != EDIT_NAV))
            for (int i = 0; i < 4; i++)
                if (weaponCells[i].contains(x, y)) return "weapon" + i;
        float dx = x - moveCx, dy = y - moveCy;
        if (dx * dx + dy * dy < moveR * moveR * 1.21f) return "move";
        dx = x - camCx; dy = y - camCy;
        if (dx * dx + dy * dy < camR * camR * 1.21f) return "camera";
        return null;
    }

    /** One finger drags one control. The working copy is updated in
     *  normalized centres on every move; nothing reaches
     *  SharedPreferences until the launcher's Save. */
    private boolean onEditorTouch(MotionEvent e) {
        if (lastW <= 0 || lastH <= 0) return true;
        int a = e.getActionMasked(), idx = e.getActionIndex();
        switch (a) {
        case MotionEvent.ACTION_DOWN: {
            if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
            float x = e.getX(idx), y = e.getY(idx);
            String id = editorHit(x, y);
            selectedId = id;
            dragId = id;
            dragPointer = id == null ? -1 : e.getPointerId(idx);
            if (id != null) {
                float[] c = centreFor(id);
                dragDx = c[0] - x; dragDy = c[1] - y;
            }
            invalidate();
            return true;
        }
        case MotionEvent.ACTION_MOVE: {
            if (dragId == null || dragPointer < 0) return true;
            int i = e.findPointerIndex(dragPointer);
            if (i < 0) return true;
            setCentre(dragId, e.getX(i) + dragDx, e.getY(i) + dragDy);
            clampControl(dragId, lastW, lastH);
            float[] c = centreFor(dragId);
            customPos.put(dragId, new float[]{c[0] / lastW, c[1] / lastH});
            invalidate();
            return true;
        }
        case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP:
            if (e.getPointerId(idx) == dragPointer) { dragId = null; dragPointer = -1; }
            invalidate();
            return true;
        case MotionEvent.ACTION_CANCEL:
            dragId = null; dragPointer = -1;
            invalidate();
            return true;
        default:
            return true; // extra fingers never steal the drag
        }
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        if (editMode) return onEditorTouch(e);
        if (hiddenForGamepad) return false; // GONE normally; never consume touch
        int a = e.getActionMasked(), idx = e.getActionIndex(), id = e.getPointerId(idx);
        switch (a) {
        case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_POINTER_DOWN: {
            if (!firstTouchLogged) {
                firstTouchLogged = true;
                log("first touch received state=" + (state == STATE_NAV ? "nav" : "game"));
            }
            if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
            float x = e.getX(idx), y = e.getY(idx);
            int h = hit(x, y);
            if (h != OWN_EMPTY && owned(h)) h = OWN_EMPTY; // one pointer per control/stick
            if (h == OWN_EMPTY) emptyStart.put(id, new float[]{x, y, e.getEventTime(), 0f});
            owner.put(id, h);
            if (h != OWN_EMPTY) tickHaptic();
            if (canTrackPointer(h, x)) lastTrackPos.put(id, new float[]{x, y});
            if (h == OWN_CHIP) {
                weaponOpen = true;
                handler.removeCallbacks(weaponTimeout);
                handler.postDelayed(weaponTimeout, 4000);
                log("weapon bar open");
            } else if (h <= OWN_WEAPON0 && h >= OWN_WEAPON0 - 3) {
                int wi = OWN_WEAPON0 - h;
                lastWeapon = wi;
                // XInput D-pad bit only, held at least 180 ms so a
                // quick tap cannot fall between game polls; the
                // runnable (or any clear) always releases it.
                pulseBits = WEAPON_BITS[wi];
                handler.removeCallbacks(pulseClear);
                handler.postDelayed(pulseClear, 180);
                log("weapon=" + WEAPONS[wi]);
            } else if (h == C_AIM) {
                if (aimToggle) {
                    aimToggled = !aimToggled;
                    log("aim toggle=" + (aimToggled ? 1 : 0));
                }
                weaponOpen = false;
                handler.removeCallbacks(weaponTimeout);
                pruneHidden();
                if (!aimToggle) log("aim held, combat shown");
            }
            moveSticks(e);
            recompute();
            return true;
        }
        case MotionEvent.ACTION_MOVE:
            for (int i = 0; i < e.getPointerCount(); i++) {
                float[] st0 = emptyStart.get(e.getPointerId(i));
                if (st0 != null) {
                    float d = (float) Math.hypot(e.getX(i) - st0[0], e.getY(i) - st0[1]);
                    if (d > st0[3]) st0[3] = d;
                }
            }
            boolean stickChanged = moveSticks(e);
            if (trackpadMode && state == STATE_GAME) emitTrackpadDeltas(e);
            if (stickChanged) recompute();
            return true;
        case MotionEvent.ACTION_CANCEL:
            clearInput("touch cancel");
            return true;
        case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP: {
            Integer h = owner.get(id);
            float[] st = emptyStart.get(id);
            owner.remove(id); emptyStart.remove(id); lastTrackPos.remove(id);
            if (h == null) { recompute(); return true; }
            if (h == OWN_MOVE) lx = ly = 0;
            else if (h == OWN_CAMERA) rx = ry = 0;
            else if (h == C_AIM) { if (!aimToggle) { pruneHidden(); log("aim released, combat hidden"); } }
            else if (h <= OWN_WEAPON0 && h >= OWN_WEAPON0 - 3) {
                if (!alwaysShowWeapons) { weaponOpen = false; handler.removeCallbacks(weaponTimeout); }
            } else if (h == OWN_PLAY) { setState(STATE_GAME, "PLAY"); return true; }
            else if (h == C_NAV) { setState(STATE_NAV, "NAV"); return true; }
            else if (h == C_PAUSE && state == STATE_GAME) { recompute(); setState(STATE_NAV, "pause"); return true; }
            else if (h == C_MAP && state == STATE_GAME) { recompute(); setState(STATE_NAV, "map"); return true; }
            else if (h == OWN_EMPTY && state == STATE_GAME && tapAnywhereInteract && st != null
                    && !aiming() && !owned(C_FIRE)
                    && e.getEventTime() - st[2] <= 200) {
                float dens = Math.max(1f, getResources().getDisplayMetrics().density);
                float maxPx = 12f * dens;
                float endTravel = (float) Math.hypot(e.getX(idx) - st[0], e.getY(idx) - st[1]);
                if (st[3] <= maxPx && endTravel <= maxPx) {
                    interactPulse = X;
                    handler.removeCallbacks(interactPulseClear);
                    handler.postDelayed(interactPulseClear, 100);
                    tickHaptic();
                    log("tap-anywhere X pulse");
                }
            } else if (h == OWN_EMPTY && state == STATE_NAV && st != null
                    && e.getEventTime() - st[2] < 600
                    && Math.hypot(e.getX(idx) - st[0], e.getY(idx) - st[1]) < unit * 0.35f) {
                // NAV tap-to-click only; gameplay has no free-drag look.
                try { RottrActivity.nativeTap(e.getX(idx) / getWidth(), e.getY(idx) / getHeight()); }
                catch (Throwable ignored) { }
            }
            recompute();
            return true;
        }
        }
        return true;
    }

    private boolean moveSticks(MotionEvent e) {
        boolean changed = false;
        for (int i = 0; i < e.getPointerCount(); i++) {
            Integer h = owner.get(e.getPointerId(i));
            if (h == null || (h != OWN_MOVE && h != OWN_CAMERA)) continue;
            if (h == OWN_CAMERA && trackpadMode && state == STATE_GAME) continue;
            boolean mv = h == OWN_MOVE;
            float cx = mv ? moveCx : camCx, cy = mv ? moveCy : camCy, r = mv ? moveR : camR;
            float dx = (e.getX(i) - cx) / r, dy = (e.getY(i) - cy) / r;
            float m = (float) Math.hypot(dx, dy);
            if (m > 1) { dx /= m; dy /= m; }
            if (mv) { if (dx != lx || -dy != ly) { lx = dx; ly = -dy; changed = true; } }
            else if (dx != rx || -dy != ry) { rx = dx; ry = -dy; changed = true; }
        }
        return changed;
    }

    /** Accumulate linear dp-normalized deltas across historical + current touch samples per pointerId. */
    private void emitTrackpadDeltas(MotionEvent e) {
        float density = getResources().getDisplayMetrics().density;
        if (density <= 0f) density = 1f;
        float sumDpX = 0f, sumDpY = 0f;
        int hist = e.getHistorySize();
        for (int i = 0; i < e.getPointerCount(); i++) {
            int pid = e.getPointerId(i);
            float[] prev = lastTrackPos.get(pid);
            if (prev == null) continue;
            for (int h = 0; h < hist; h++) {
                float hx = e.getHistoricalX(i, h), hy = e.getHistoricalY(i, h);
                sumDpX += (hx - prev[0]) / density;
                sumDpY += (hy - prev[1]) / density;
                prev[0] = hx;
                prev[1] = hy;
            }
            float x = e.getX(i), y = e.getY(i);
            sumDpX += (x - prev[0]) / density;
            sumDpY += (y - prev[1]) / density;
            prev[0] = x;
            prev[1] = y;
        }
        if (sumDpX == 0f && sumDpY == 0f) return;
        pendingDpX += sumDpX;
        pendingDpY += sumDpY;
        if (cameraSmooth <= 0.001f) {
            flushCameraFrame(1f / 60f);
        } else {
            scheduleCameraTick();
        }
    }

    /** VSync-paced adaptive low-pass smoothing + micro-deadzone + pitch damping + remainder preservation. */
    private void flushCameraFrame(float dtSec) {
        float mag = (float) Math.hypot(pendingDpX, pendingDpY);
        if (mag <= 0.0001f) return;
        float speedDp = mag / dtSec;
        if (cameraDeadzoneDp > 0f && mag < cameraDeadzoneDp && speedDp < 30f) {
            return; // hold tiny capacitive rest jitter without losing real movement once it breaks free
        }
        float blend = Math.max(0f, Math.min(1f, (speedDp - 80f) / 320f));
        float tau = cameraSmooth * (0.045f * (1f - blend) + 0.008f * blend);
        float alpha = (tau <= 0.0005f) ? 1f : (1f - (float) Math.exp(-dtSec / tau));
        float sendDpX = pendingDpX * alpha;
        float sendDpY = pendingDpY * alpha;
        pendingDpX -= sendDpX;
        pendingDpY -= sendDpY;

        boolean aim = aiming();
        float sens = (aim ? aimSens : exploreSens) * DP_TO_COUNT;
        if (!aim && trackpadAccel > 0f) {
            float accelBoost = Math.min(2.0f, 1f + trackpadAccel * Math.max(0f, (speedDp - 120f) / 480f));
            sens *= accelBoost;
        }
        trackRemX += sendDpX * sens;
        trackRemY += sendDpY * sens * cameraPitchScale;
        int ix = (int) trackRemX;
        int iy = (int) trackRemY;
        if (ix != 0 || iy != 0) {
            trackRemX -= ix;
            trackRemY -= iy;
            try { RottrActivity.nativeMouseDelta(ix, iy); } catch (Throwable ignored) { }
        }
    }

    private void recompute() {
        held = pulseBits | interactPulse; // sticks contribute axes only, never bits
        if (aimToggle && aimToggled && state == STATE_GAME) held |= LT;
        boolean[] want = new boolean[256];
        for (int i = 0; i < owner.size(); i++) {
            Integer o = owner.valueAt(i);
            if (o == null || o < 0) continue;
            held |= ctrls[o].bits;
            if (ctrls[o].vk != 0) want[ctrls[o].vk] = true;
        }
        if (!editMode) {
            for (int vk = 0; vk < 256; vk++) {
                if (want[vk] != vkDown[vk]) {
                    vkDown[vk] = want[vk];
                    try { RottrActivity.nativeKey(vk, want[vk]); } catch (Throwable ignored) { }
                }
            }
            try {
                RottrActivity.nativeSetPad(held & 0xFFFF, (held & LT) != 0 ? 255 : 0,
                        (held & RT) != 0 ? 255 : 0, (int) (lx * 32767), (int) (ly * 32767),
                        (int) (rx * 32767), (int) (ry * 32767));
            } catch (Throwable ignored) { }
        }
        invalidate();
    }
}
