package com.rottr.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.util.SparseArray;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.View;

/**
 * Xbox gamepad layout overlay for Rise of the Tomb Raider: LT/LB and
 * RT/RB shoulders, D-pad, left/right sticks, coloured A/B/X/Y, View/Menu.
 * The game prompts A/B at its dialogs ("A YES / B NO"), so A/B here are
 * the confirm/cancel buttons. Internally every button drives XInput
 * pad 0 + Windows.Gaming.Input (the game sees its original Xbox
 * controller) AND, for most buttons, a matching keyboard key (A=Enter
 * and B=Esc at dialogs; A=Enter again and B=C crouch in gameplay --
 * jump is the XInput A bit itself, no Space is sent), because the
 * game also asks for keyboard input and only reads keys via raw
 * input. The D-pad is the exception: XInput bits only, never arrow
 * keys, and the sticks are axes only, never D-pad bits -- stick,
 * D-pad and buttons stay fully separate inputs. No keyboard grid.
 * Drag anywhere else = camera look; a real hardware gamepad still works
 * alongside (merged in native code) and hides this overlay.
 */
public class PadView extends View {
    static final int DPAD_UP = 0x1, DPAD_DOWN = 0x2, DPAD_LEFT = 0x4, DPAD_RIGHT = 0x8;
    static final int START = 0x10, BACK = 0x20, LS = 0x40, RS = 0x80, LB = 0x100, RB = 0x200;
    static final int A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000;
    static final int LT = 1 << 16, RT = 1 << 17;

    private static final int GAME = 0, ALWAYS = 2;

    static final String PREF_PAD_CUSTOM = "pad_custom"; // id:fx,fy,size;... normalized
    static final String PREF_PAD_OPACITY = "pad_opacity"; // 20..100 %
    private static final class Btn {
        final String id;
        final String glyph, label;
        float customFx = -1, customFy = -1, customSize = 1f, defR;
        final int bits, vk, kind;
        final RectF r = new RectF();
        Btn(String id, String glyph, String label, int bits, int kind) {
            this.id = id; this.glyph = glyph; this.label = label; this.bits = bits; this.vk = 0; this.kind = kind;
        }
    }

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), stroke = new Paint(Paint.ANTI_ALIAS_FLAG),
            text = new Paint(Paint.ANTI_ALIAS_FLAG), small = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Btn[] btns = {
        // Xbox layout: shoulders, face buttons, dpad, stick clicks, view/menu
        new Btn("LT","LT", "", LT, GAME),
        new Btn("LB","LB", "", LB, GAME),
        new Btn("RT","RT", "", RT, GAME),
        new Btn("RB","RB", "", RB, GAME),
        new Btn("Y","Y", "", Y, GAME),
        new Btn("X","X", "", X, GAME),
        new Btn("B","B", "", B, GAME),
        new Btn("A","A", "", A, GAME),
        new Btn("DU","▲", "", DPAD_UP, GAME),
        new Btn("DD","▼", "", DPAD_DOWN, GAME),
        new Btn("DL","◀", "", DPAD_LEFT, GAME),
        new Btn("DR","▶", "", DPAD_RIGHT, GAME),
        new Btn("L3","L3", "", LS, GAME),
        new Btn("R3","R3", "", RS, GAME),
        new Btn("VIEW","⧉", "VIEW", BACK, GAME),
        new Btn("MENU","☰", "MENU", START, GAME),
    };
    private final RectF toggle = new RectF();
    private boolean shown, contextMode, editMode;
    private float opacity = 1f;
    private int selected = -1; // btn index, -1 = left stick, -4 = right stick
    private float stickFx = -1, stickFy = -1, stickSize = 1f, defStickR;
    private float rStickFx = -1, rStickFy = -1, rStickSize = 1f;
    private boolean hasSavedLayout, hasSavedRStick, layoutAMigrated;
    private float dragOffX, dragOffY, pinchDist;
    // Editor group drag: D-pad (btns 8..11) is bound as one cross.
    // The joystick is separate: drag/resize each independently.
    private float dragStartX, dragStartY, snapStickX, snapStickY, snapRStickX, snapRStickY;
    private final float[] snapX = new float[16], snapY = new float[16];
    private boolean dpadNormalized;
    private boolean dragActive; // only drag when touch started on an element
    private static boolean isDpad(int i) { return i >= 8 && i <= 11; }
    private final String touchMode;
    private float scale = 1f;
    private int lastW, lastH;
    private float lookX, lookY;
    static final float LOOK_GAIN = 1.0f;
    private final SparseArray<Integer> owner = new SparseArray<>();
    private float stickCx, stickCy, stickR, lx, ly, rsX0, rsY0;
    private float rStickCx, rStickCy, rStickR, rx, ry;
    private long rsT0;
    private boolean rsMoved;
    private int held;
    private final boolean[] vkDown = new boolean[256];
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable contextPoll = new Runnable() {
        @Override public void run() {
            {
                try {
                    int ctx = RottrActivity.nativeInputContext();
                    boolean want = (ctx & 3) != 0; // cursor shown or profile prompt
                    if (want != contextMode) {
                        contextMode = want;
                        // Re-map any currently held buttons under the new
                        // context right away; invalidate() alone left the
                        // old context's keys down until the next touch.
                        if (editMode) invalidate(); else recompute();
                    }
                } catch (Throwable ignored) { }
            }
            handler.postDelayed(this, 400);
        }
    };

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

    static String gamepadName(InputDevice d) {
        if (d == null) return null;
        String n = d.getName();
        return (n != null && !n.trim().isEmpty()) ? n.trim() : null;
    }

    private static boolean hasHardwareGamepad() {
        return !realGamepads().isEmpty();
    }

    public void hideForGamepad() {
        if (shown) {
            shown = false;
            release();
            invalidate();
        }
    }

    /** Hardware pad unplugged: in Auto mode the touch controller comes back. */
    public void showForNoGamepad() {
        if ("auto".equals(touchMode) && !shown) {
            shown = true;
            invalidate();
        }
    }

    /** Resizable on-screen controller: 0.70 (small) .. 1.20 (large), 1.0 default. */
    public void setScale(float s) {
        scale = Math.max(0.70f, Math.min(1.20f, s));
        if (lastW > 0 && lastH > 0) layoutPad(lastW, lastH);
        invalidate();
    }

    public PadView(Context c, String touchMode) {
        this(c, touchMode, 1f);
    }

    public PadView(Context c, String touchMode, float scale) {
        super(c);
        this.touchMode = touchMode;
        this.scale = Math.max(0.70f, Math.min(1.20f, scale));
        if ("on".equals(touchMode)) shown = true;
        else if ("off".equals(touchMode)) shown = false;
        else shown = !hasHardwareGamepad();
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeWidth(1.6f);
        stroke.setColor(Color.argb(110, 255, 255, 255));
        text.setColor(Color.argb(240, 255, 255, 255));
        text.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        text.setTextAlign(Paint.Align.CENTER);
        small.setColor(Color.argb(220, 255, 255, 255));
        small.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD));
        small.setTextAlign(Paint.Align.CENTER);
        loadCustom();
        handler.postDelayed(contextPoll, 600);
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        handler.removeCallbacks(contextPoll); // never two polls
        handler.postDelayed(contextPoll, 600);
    }

    @Override protected void onDetachedFromWindow() {
        // Stop the 400 ms poll for good: it otherwise kept this view
        // (and, in the launcher editor, the whole activity) alive.
        handler.removeCallbacks(contextPoll);
        super.onDetachedFromWindow();
    }

    private void place(int i, float cx, float cy, float r) {
        btns[i].defR = r;
        // Size always applies: gating it on a custom position made the
        // editor's +/- and pinch do nothing on a button never dragged.
        r = r * btns[i].customSize;
        if (btns[i].customFx >= 0 && lastW > 0) {
            cx = btns[i].customFx * lastW; cy = btns[i].customFy * lastH;
        }
        btns[i].r.set(cx - r, cy - r, cx + r, cy + r);
    }
    private int alpha(int a) { return Math.max(0, Math.min(255, Math.round(a * opacity))); }
    private int argb(int a, int r, int g, int b) { return Color.argb(alpha(a), r, g, b); }
    public void setEditMode(boolean e) { editMode = e; shown = true; invalidate(); }
    public String selectedName() { return selected == -4 ? "Right Joystick" : selected < 0 ? "Left Joystick" : isDpad(selected) ? "D-Pad" : btns[selected].id; }
    public float getOpacity() { return opacity; }
    public void setOpacity(float o) { opacity = Math.max(0.2f, Math.min(1f, o)); invalidate(); }
    public void adjustSelectedSize(float f) {
        if (selected == -4) {
            rStickSize = Math.max(0.4f, Math.min(2.2f, rStickSize * f));
        } else if (selected < 0) {
            // Left joystick only: D-pad/right stick untouched.
            stickSize = Math.max(0.4f, Math.min(2.2f, stickSize * f));
        } else if (isDpad(selected)) {
            // D-pad only: all four buttons + cross spacing scale
            // together, never one button alone, joystick untouched.
            float cx = 0, cy = 0;
            for (int i = 8; i <= 11; i++) { cx += btns[i].r.centerX(); cy += btns[i].r.centerY(); }
            cx /= 4f; cy /= 4f;
            for (int i = 8; i <= 11; i++) {
                float nx = cx + (btns[i].r.centerX() - cx) * f;
                float ny = cy + (btns[i].r.centerY() - cy) * f;
                if (lastW > 0) { btns[i].customFx = nx / lastW; btns[i].customFy = ny / lastH; }
                btns[i].customSize = Math.max(0.4f, Math.min(2.2f, btns[i].customSize * f));
            }
        } else {
            btns[selected].customSize = Math.max(0.4f, Math.min(2.2f, btns[selected].customSize * f));
        }
        if (lastW > 0) layoutPad(lastW, lastH);
        invalidate();
    }
    public void resetCustom() {
        for (Btn b : btns) { b.customFx = b.customFy = -1; b.customSize = 1f; }
        stickFx = stickFy = -1; stickSize = 1f; rStickFx = rStickFy = -1; rStickSize = 1f; opacity = 1f;
        if (lastW > 0) layoutPad(lastW, lastH);
        invalidate();
    }
    private void loadCustom() {
        try {
            android.content.SharedPreferences p = getContext().getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE);
            opacity = Math.max(0.2f, Math.min(1f, p.getInt(PREF_PAD_OPACITY, 100) / 100f));
            String v = p.getString(PREF_PAD_CUSTOM, "");
            if (v == null || v.isEmpty()) return;
            hasSavedLayout = true;
            for (String part : v.split(";")) {
                String[] kv = part.split(":");
                if (kv.length != 2) continue;
                String[] n = kv[1].split(",");
                if (n.length != 3) continue;
                float fx = Float.parseFloat(n[0]), fy = Float.parseFloat(n[1]), sz = Float.parseFloat(n[2]);
                if ("STICK".equals(kv[0])) { stickFx = fx; stickFy = fy; stickSize = sz; continue; }
                if ("RSTICK".equals(kv[0])) { rStickFx = fx; rStickFy = fy; rStickSize = sz; hasSavedRStick = true; continue; }
                for (Btn b : btns) if (b.id.equals(kv[0])) { b.customFx = fx; b.customFy = fy; b.customSize = sz; }
            }
        } catch (Exception ignored) { }
    }
    public void saveCustom() {
        StringBuilder sb = new StringBuilder();
        // Save every element (even untouched) so editor layout is exact in game.
        for (Btn b : btns) {
            float fx = b.customFx >= 0 ? b.customFx : (lastW > 0 ? b.r.centerX() / lastW : 0);
            float fy = b.customFy >= 0 ? b.customFy : (lastH > 0 ? b.r.centerY() / lastH : 0);
            sb.append(b.id).append(':').append(fx).append(',').append(fy).append(',').append(b.customSize).append(';');
        }
        float sfx = stickFx >= 0 ? stickFx : (lastW > 0 ? stickCx / lastW : 0);
        float sfy = stickFy >= 0 ? stickFy : (lastH > 0 ? stickCy / lastH : 0);
        sb.append("STICK:").append(sfx).append(',').append(sfy).append(',').append(stickSize).append(';');
        float rsfx = rStickFx >= 0 ? rStickFx : (lastW > 0 ? rStickCx / lastW : 0);
        float rsfy = rStickFy >= 0 ? rStickFy : (lastH > 0 ? rStickCy / lastH : 0);
        sb.append("RSTICK:").append(rsfx).append(',').append(rsfy).append(',').append(rStickSize);
        getContext().getSharedPreferences(Launcher.PREFS, Context.MODE_PRIVATE).edit()
            .putString(PREF_PAD_CUSTOM, sb.toString())
            .putInt(PREF_PAD_OPACITY, Math.round(opacity * 100)).apply();
    }

    @Override protected void onSizeChanged(int w, int h, int ow, int oh) {
        lastW = w; lastH = h;
        layoutPad(w, h);
    }

    private void layoutPad(int w, int h) {
        if (!dpadNormalized && w > 0) {
            dpadNormalized = true;
            boolean any = false; float cx = 0, cy = 0, sz = 0; int n = 0;
            for (int i = 8; i <= 11; i++) if (btns[i].customFx >= 0) {
                any = true; cx += btns[i].customFx * w; cy += btns[i].customFy * h; sz += btns[i].customSize; n++;
            }
            if (any && n > 0) {
                // Old saves could have the four D-pad buttons scattered
                // (dragged one by one). Re-form the bound cross around
                // their centre so the group starts intact.
                cx /= n; cy /= n; sz /= n;
                float dd = Math.min(w, h) / 12f * scale * 1.02f * sz;
                float[][] off = {{0, -dd}, {0, dd}, {-dd, 0}, {dd, 0}};
                for (int i = 8; i <= 11; i++) {
                    btns[i].customFx = (cx + off[i - 8][0]) / w;
                    btns[i].customFy = (cy + off[i - 8][1]) / h;
                    btns[i].customSize = sz;
                }
            }
        }
        // Controller scaling (Tweaks): one unit drives every button,
        // stick and anchor, so the whole pad grows/shrinks together.
        if (!layoutAMigrated) {
            layoutAMigrated = true;
            if (hasSavedLayout && !hasSavedRStick) {
                // Layout A migration: old saves have ABXY/R3 where the
                // right (camera) joystick now lives. Reset only those
                // to Layout A defaults; every other custom element and
                // the left stick/D-pad stay exactly as saved.
                for (int i : new int[]{4, 5, 6, 7, 13}) {
                    btns[i].customFx = btns[i].customFy = -1; btns[i].customSize = 1f;
                }
            }
        }
        float u = Math.min(w, h) / 12f * scale;
        defStickR = u * 1.75f; stickR = defStickR * stickSize; stickCx = u * 2.45f; stickCy = h - u * 2.65f;
        if (stickFx >= 0) { stickCx = stickFx * w; stickCy = stickFy * h; }
        rStickR = defStickR * rStickSize; rStickCx = w - u * 2.45f; rStickCy = h - u * 2.65f;
        if (rStickFx >= 0) { rStickCx = rStickFx * w; rStickCy = rStickFy * h; }
        // All four shoulders EXACTLY the same size (RT looked smaller)
        // and on the same top level: LB first then LT on its side at
        // top-left, RB then RT top-right (below the HUD pill), per
        // user layout 2026-12-12.
        float shR = u * 0.74f;
        place(1, u * 1.7f, u * 2.35f, shR);                 // LB first (top-left)
        place(0, u * 3.6f, u * 2.35f, shR);                 // LT on its side
        place(3, w - u * 3.6f, u * 2.35f, shR);             // RB
        place(2, w - u * 1.7f, u * 2.35f, shR);             // RT
        // ABXY diamond right side
        float fx = w - u * 3.1f, fy = h - u * 6.35f, fr = u * 0.82f, fd = u * 1.55f; // ABXY above right stick (Layout A)
        place(4, fx, fy - fd, fr);                          // Y
        place(5, fx - fd, fy, fr);                          // X
        place(6, fx + fd, fy, fr);                          // B
        place(7, fx, fy + fd, fr);                          // A
        // D-pad cross where L3 used to be, a little higher. Default
        // anchor is fixed (not the joystick centre) so moving or
        // resizing the joystick never drags the D-pad with it.
        float dx = u * 2.45f, dy = h - u * 5.95f, dr = u * 0.58f, dd = u * 1.02f;
        place(8, dx, dy - dd, dr); place(9, dx, dy + dd, dr);
        place(10, dx - dd, dy, dr); place(11, dx + dd, dy, dr);
        // Stick clicks on the same bottom level, mirror-symmetric:
        // L3 left-inner, R3 right-inner, identical size and height.
        place(12, u * 7.6f, h - u * 1.7f, u * 0.58f);       // L3 (same level as R3)
        place(13, w - u * 7.6f, h - u * 1.7f, u * 0.58f);  // R3
        place(14, w / 2f - u * 1.7f, h - u * 1.35f, u * 0.72f); // VIEW
        place(15, w / 2f + u * 1.7f, h - u * 1.35f, u * 0.72f); // MENU
        toggle.set(w / 2f - u * 0.95f, u * 0.25f, w / 2f + u * 0.95f, u * 0.95f);
        text.setTextSize(u * 0.52f);
        small.setTextSize(u * 0.30f);
    }

    private void drawStick(Canvas cv, float cx, float cy, float r, float ax, float ay) {
        fill.setColor(argb(34, 255, 255, 255));
        cv.drawCircle(cx, cy, r, fill);
        cv.drawCircle(cx, cy, r, stroke);
        small.setTextSize(r * 0.24f);
        cv.drawText("▲", cx, cy - r * 0.72f, small);
        cv.drawText("▼", cx, cy + r * 0.88f, small);
        cv.drawText("◀", cx - r * 0.82f, cy + small.getTextSize() / 3, small);
        cv.drawText("▶", cx + r * 0.82f, cy + small.getTextSize() / 3, small);
        fill.setColor(argb(130, 255, 255, 255));
        cv.drawCircle(cx + ax * r * 0.55f, cy - ay * r * 0.55f, r * 0.40f, fill);
    }

    private boolean visible(Btn b) {
        return shown;
    }

    @Override protected void onDraw(Canvas cv) {
        if (editMode) { cv.drawColor(Color.argb(190, 8, 18, 12)); }
        if (!editMode) {
            fill.setColor(argb(70, 0, 0, 0));
            cv.drawRoundRect(toggle, toggle.height() / 2, toggle.height() / 2, fill);
            small.setTextSize(Math.max(22f, toggle.height() * 0.42f));
            cv.drawText(shown ? "Touch ✕" : "Touch", toggle.centerX(), toggle.centerY() + small.getTextSize() / 3, small);
        }
        if (!shown) return;
        stroke.setAlpha(alpha(110)); small.setAlpha(alpha(220));
        drawStick(cv, stickCx, stickCy, stickR, lx, ly);
        drawStick(cv, rStickCx, rStickCy, rStickR, rx, ry);
        for (Btn b : btns) {
            if (!visible(b)) continue;
            boolean down = (b.bits != 0 && (held & b.bits) != 0) || (b.vk != 0 && vkDown[b.vk]);
            fill.setColor(down ? argb(130, 255, 255, 255) : argb(46, 0, 0, 0));
            RectF r = b.r;
            if (b.bits == LT || b.bits == RT || b.bits == LB || b.bits == RB) {
                // Shoulders are rectangles, not circles (user 2026-12-12):
                // wide rect, only slightly rounded corners.
                float cr = r.height() * 0.12f;
                RectF rect = new RectF(r);
                rect.inset(-r.width() * 0.14f, r.height() * 0.10f); // wider than tall
                cv.drawRoundRect(rect, cr, cr, fill);
                cv.drawRoundRect(rect, cr, cr, stroke);
            } else {
                cv.drawOval(r, fill);
                cv.drawOval(r, stroke);
            }
            float gs = Math.min(r.width(), r.height()) * 0.44f;
            text.setTextSize(gs);
            float gy = b.label.isEmpty() ? r.centerY() + gs / 3 : r.centerY() + gs * 0.18f;
            int tc = argb(240, 255, 255, 255);
            if (b.bits == A) tc = argb(255, 90, 220, 110);
            else if (b.bits == B) tc = argb(255, 240, 90, 90);
            else if (b.bits == X) tc = argb(255, 90, 160, 255);
            else if (b.bits == Y) tc = argb(255, 250, 210, 80);
            text.setColor(tc);
            cv.drawText(b.glyph, r.centerX(), gy, text);
            text.setColor(argb(240, 255, 255, 255));
            if (!b.label.isEmpty()) {
                small.setTextSize(Math.min(r.width(), r.height()) * 0.20f);
                cv.drawText(b.label, r.centerX(), r.centerY() + r.height() * 0.34f, small);
            }
        }
        if (editMode) {
            Paint ring = new Paint(Paint.ANTI_ALIAS_FLAG);
            ring.setStyle(Paint.Style.STROKE); ring.setStrokeWidth(4f);
            ring.setColor(Color.argb(255, 232, 178, 84));
            if (selected == -4) {
                cv.drawCircle(rStickCx, rStickCy, rStickR + 6, ring);
            } else if (selected < 0) {
                cv.drawCircle(stickCx, stickCy, stickR + 6, ring);
            } else if (isDpad(selected)) {
                // D-pad group only: ring the whole cross.
                RectF g = new RectF(btns[8].r);
                for (int i = 9; i <= 11; i++) g.union(btns[i].r);
                g.inset(-6, -6);
                cv.drawRoundRect(g, g.height() * 0.25f, g.height() * 0.25f, ring);
            } else if (selected <= 3) {
                RectF r = new RectF(btns[selected].r);
                r.inset(-r.width() * 0.14f - 6, r.height() * 0.10f - 6);
                cv.drawRoundRect(r, r.height() * 0.12f, r.height() * 0.12f, ring);
            } else cv.drawOval(btns[selected].r, ring);
        }
    }

    private int hit(float x, float y) {
        if (toggle.contains(x, y)) return -3;
        if (!shown) return -2;
        int best = -2; float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < btns.length; i++) {
            if (!visible(btns[i])) continue;
            RectF r = new RectF(btns[i].r);
            r.inset(-r.width() * 0.30f, -r.height() * 0.30f);
            if (!r.contains(x, y)) continue;
            float ddx = x - btns[i].r.centerX(), ddy = y - btns[i].r.centerY();
            float dist = ddx * ddx + ddy * ddy;
            if (dist < bestDist) { bestDist = dist; best = i; }
        }
        if (best >= 0) return best;
        float dx = x - stickCx, dy = y - stickCy;
        float lDist = dx * dx + dy * dy;
        float rdx = x - rStickCx, rdy = y - rStickCy;
        float rDist = rdx * rdx + rdy * rdy;
        // 1.1R hit radius (1.21 squared), not the old 1.45R: that reached
        // past the D-pad-down / A centres (1.30R / 1.28R away at default
        // layout), so near-misses beside those buttons grabbed the stick.
        // Buttons are still tested first above and always win their area.
        boolean lHit = lDist < stickR * stickR * 1.21f;
        boolean rHit = rDist < rStickR * rStickR * 1.21f;
        if (lHit && rHit) return lDist <= rDist ? -1 : -4;
        if (rHit) return -4;
        if (lHit) return -1;
        return -2;
    }

    @Override public boolean onTouchEvent(MotionEvent e) {
        int a = e.getActionMasked(), idx = e.getActionIndex(), id = e.getPointerId(idx);
        if (editMode) return editTouch(e, a, idx);
        switch (a) {
        case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_POINTER_DOWN: {
            int h = hit(e.getX(idx), e.getY(idx));
            if (!shown && h != -3) return false;
            if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
            if (h == -3) { shown = !shown; release(); invalidate(); return true; }
            owner.put(id, h);
            if (h == -2) { rsX0 = lookX = e.getX(idx); rsY0 = lookY = e.getY(idx); rsT0 = e.getEventTime(); rsMoved = false; }
            recompute();
            move(e);
            return true;
        }
        case MotionEvent.ACTION_MOVE:
            move(e);
            return true;
        case MotionEvent.ACTION_UP: case MotionEvent.ACTION_POINTER_UP: case MotionEvent.ACTION_CANCEL: {
            Integer h = owner.get(id);
            owner.remove(id);
            if (a == MotionEvent.ACTION_CANCEL || a == MotionEvent.ACTION_UP) owner.clear();
            if (h != null && h == -2 && !rsMoved && e.getEventTime() - rsT0 < 600)
                RottrActivity.nativeTap(e.getX(idx) / getWidth(), e.getY(idx) / getHeight());
            if (h != null && h == -1) { lx = ly = 0; }
            if (h != null && h == -4) { rx = ry = 0; }
            if (owner.size() == 0) { lx = ly = rx = ry = 0; }
            recompute();
            return true;
        }
        }
        return true;
    }

    private static float clamp01(float v) { return Math.max(0f, Math.min(1f, v)); }

    private boolean editTouch(MotionEvent e, int a, int idx) {
        if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
        if (e.getPointerCount() == 2) {
            float d = (float) Math.hypot(e.getX(0) - e.getX(1), e.getY(0) - e.getY(1));
            if (a == MotionEvent.ACTION_POINTER_DOWN) pinchDist = d;
            else if (a == MotionEvent.ACTION_POINTER_UP) {
                // Pinch ended: remaining finger must not resume the old
                // drag snapshot (it would jump the selected element).
                pinchDist = 0; dragActive = false;
            }
            else if (a == MotionEvent.ACTION_MOVE && pinchDist > 0) {
                adjustSelectedSize(d / pinchDist); pinchDist = d;
            }
            return true;
        }
        float x = e.getX(idx), y = e.getY(idx);
        if (a == MotionEvent.ACTION_DOWN) {
            int h = hit(x, y);
            dragActive = (h >= 0 || h == -1 || h == -4);
            if (h == -3) return true;
            if (h >= 0) selected = h;
            else if (h == -1 || h == -4) selected = h;
            // Snapshot every centre; the drag applies one shared delta.
            dragStartX = x; dragStartY = y;
            snapStickX = stickCx; snapStickY = stickCy; snapRStickX = rStickCx; snapRStickY = rStickCy;
            for (int i = 0; i < btns.length; i++) { snapX[i] = btns[i].r.centerX(); snapY[i] = btns[i].r.centerY(); }
            invalidate();
        } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
            dragActive = false; pinchDist = 0;
        } else if (a == MotionEvent.ACTION_MOVE && dragActive) {
            float dx = x - dragStartX, dy = y - dragStartY;
            if (selected == -4) {
                rStickFx = clamp01((snapRStickX + dx) / lastW);
                rStickFy = clamp01((snapRStickY + dy) / lastH);
            } else if (selected < 0) {
                // Left joystick only: D-pad/right stick stay.
                stickFx = clamp01((snapStickX + dx) / lastW);
                stickFy = clamp01((snapStickY + dy) / lastH);
            } else if (isDpad(selected)) {
                // Bound group: all four D-pad buttons move together,
                // cross shape preserved, joystick stays where it is.
                for (int i = 8; i <= 11; i++) {
                    btns[i].customFx = clamp01((snapX[i] + dx) / lastW);
                    btns[i].customFy = clamp01((snapY[i] + dy) / lastH);
                }
            } else {
                btns[selected].customFx = clamp01((snapX[selected] + dx) / lastW);
                btns[selected].customFy = clamp01((snapY[selected] + dy) / lastH);
            }
            layoutPad(lastW, lastH); invalidate();
        }
        return true;
    }

    private void move(MotionEvent e) {
        boolean changed = false;
        for (int i = 0; i < e.getPointerCount(); i++) {
            Integer h = owner.get(e.getPointerId(i));
            if (h == null) continue;
            float x = e.getX(i), y = e.getY(i);
            if (h == -1) {
                float dx = (x - stickCx) / stickR, dy = (y - stickCy) / stickR, m = (float) Math.hypot(dx, dy);
                if (m > 1) { dx /= m; dy /= m; }
                if (dx != lx || -dy != ly) { lx = dx; ly = -dy; changed = true; }
            } else if (h == -4) {
                // Right joystick = camera (XInput RX/RY).
                float dx = (x - rStickCx) / rStickR, dy = (y - rStickCy) / rStickR, m = (float) Math.hypot(dx, dy);
                if (m > 1) { dx /= m; dy /= m; }
                if (dx != rx || -dy != ry) { rx = dx; ry = -dy; changed = true; }
            } else if (h == -2) {
                if (Math.hypot(x - rsX0, y - rsY0) > Math.max(stickR * 0.15f, 12f)) rsMoved = true;
                if (rsMoved) RottrActivity.nativeLook((x - lookX) * LOOK_GAIN / getWidth(), (y - lookY) * LOOK_GAIN / getHeight());
                lookX = x; lookY = y;
            }
        }
        // Sticks are axes only, in menus too: the old contextMode
        // stick->D-pad bits made one stick push arrive as axis + XInput
        // D-pad + arrow key, lit the D-pad on screen, and could stick
        // down (ACTION_UP never cleared them). The D-pad buttons are
        // the D-pad; menu stick navigation is the game's own axis read.
        if (changed) recompute();
    }

    private void release() { owner.clear(); lx = ly = rx = ry = 0; recompute(); }

    /* Most buttons also send a keyboard key; the D-pad deliberately
     * does not (XInput bits only -- the old arrow keys, plus H on Up,
     * double-sent every D-pad press). At dialogs/menus (contextMode:
     * cursor shown or profile prompt) A sends ONLY Enter and B ONLY
     * Esc - extra gameplay keys sent alongside before could
     * cancel/toggle the YES/NO choice. In gameplay A=Enter (confirm;
     * jump is the XInput A bit -- no Space, that would be a second
     * jump input), B=C (crouch), X=E, Y=Tab, LB=Shift, RB=F, LT/RMB
     * aim, RT/LMB bow, L3=Shift sprint, R3=Q instinct, View=M map,
     * Menu=Esc. */
    private static final int[][] KEY_MAP_DIALOG = {
        {A, 0x0D}, {B, 0x1B}, {START, 0x0D}, {BACK, 0x1B},
    };
    private static final int[][] KEY_MAP_GAME = {
        {A, 0x0D}, {B, 0x43}, {START, 0x1B}, {BACK, 0x4D},
        {X, 0x45}, {Y, 0x09}, {LB, 0x10}, {RB, 0x46}, {LS, 0x10}, {RS, 0x51},
        {LT, 0x02}, {RT, 0x01},
    };
    private void recompute() {
        held = 0; // touch owners only: sticks contribute axes, never bits
        boolean[] want = new boolean[256];
        for (int i = 0; i < owner.size(); i++) {
            Integer oh = owner.valueAt(i);
            if (oh == null || oh < 0) continue;
            held |= btns[oh].bits;
            if (btns[oh].vk != 0) want[btns[oh].vk] = true;
        }
        for (int[] m : (contextMode ? KEY_MAP_DIALOG : KEY_MAP_GAME)) if ((held & m[0]) != 0) want[m[1]] = true;
        // A is Enter in BOTH maps on purpose: privacy/menu prompts show
        // no cursor, so contextMode is false there and a gameplay-only
        // key was ignored (device log 2026-12-12). Enter is harmless in
        // gameplay, and jump comes from the XInput A bit itself.
        for (int vk = 0; vk < 256; vk++) {
            if (want[vk] != vkDown[vk]) {
                vkDown[vk] = want[vk];
                try {
                    if (vk == 0x01 || vk == 0x02) RottrActivity.nativeMouseButton(vk, want[vk]);
                    else RottrActivity.nativeKey(vk, want[vk]);
                } catch (Throwable ignored) { }
            }
        }
        RottrActivity.nativeSetPad(held & 0xFFFF, (held & LT) != 0 ? 255 : 0, (held & RT) != 0 ? 255 : 0,
                (int) (lx * 32767), (int) (ly * 32767), (int) (rx * 32767), (int) (ry * 32767));
        invalidate();
    }
}
