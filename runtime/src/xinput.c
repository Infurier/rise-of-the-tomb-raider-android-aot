/*
 * xinput.c - XInput for the recompiled game: up to four pads whose state the platform layer
 * sets (SDL gamepads and the on-screen pad on Android, android_main.c; nothing on the host).
 * Pad 0 is connected from startup and identified as an original wired Xbox
 * controller (Microsoft VID 0x045E / Xbox 360 PID 0x028E, subtype GAMEPAD;
 * see W64_PAD_* in w64.h) so the game picks its Xbox layout/prompts.
 * Windows.Gaming.Input (win_more.c) reads the same state via
 * w64_xinput_snapshot(). ROTTR dynamically loads xinput1_3/1_4/9_1_0.
 */
#include "w64.h"
#include "rumble_v1.h"
#include <pthread.h>

typedef struct {
    int connected;
    uint32_t packet;
    uint16_t buttons;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    uint16_t latched, reported;          /* see hold() */
    uint64_t down_ns[16];                /* monotonic press time per button */
    uint8_t lt_latched, rt_latched;      /* trigger min-hold, same idea */
    uint64_t lt_down_ns, rt_down_ns;
} pad_t;
static pad_t g_pads[4];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* A touch on a pad button can be shorter than a frame at the game's frame
 * rate; the game polls XInput/WGI once per frame and would miss it. Like
 * zwaetschge's far-cry-3/assassins-creed-2 input.c (PAD_MIN_HOLD_NS), a
 * pressed button/trigger is reported for at least PAD_MIN_HOLD_NS of wall
 * time. Time-based, not present-count-based: at dialogs/loading the present
 * counter can stall, which previously dropped the latch entirely. */
#define PAD_MIN_HOLD_NS 120000000ull
static uint16_t hold(pad_t *p)
{
    uint64_t now = w64_now_ns();
    for (int b = 0; b < 16; b++)
        if ((p->latched >> b & 1) && now - p->down_ns[b] >= PAD_MIN_HOLD_NS)
            p->latched &= (uint16_t)~(1u << b);
    if (p->lt_latched && now - p->lt_down_ns >= PAD_MIN_HOLD_NS) p->lt_latched = 0;
    if (p->rt_latched && now - p->rt_down_ns >= PAD_MIN_HOLD_NS) p->rt_latched = 0;
    uint16_t r = p->buttons | p->latched;
    if (r != p->reported) { p->reported = r; p->packet++; }
    return r;
}
static uint8_t hold_lt(pad_t *p) { hold(p); return p->lt > p->lt_latched ? p->lt : p->lt_latched; }
static uint8_t hold_rt(pad_t *p) { hold(p); return p->rt > p->rt_latched ? p->rt : p->rt_latched; }

/* XINPUT_GAMEPAD_* button bits: DPAD_UP 0x1, DOWN 0x2, LEFT 0x4, RIGHT 0x8, START 0x10, BACK 0x20,
 * LEFT_THUMB 0x40, RIGHT_THUMB 0x80, LEFT_SHOULDER 0x100, RIGHT_SHOULDER 0x200, A 0x1000,
 * B 0x2000, X 0x4000, Y 0x8000. Sticks -32768..32767 (up = positive Y), triggers 0..255. */
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry)
{
    if (idx < 0 || idx > 3) return;
    pthread_mutex_lock(&g_mu);
    pad_t *p = &g_pads[idx];
    if (p->connected != connected || p->buttons != buttons || p->lt != lt || p->rt != rt ||
        p->lx != lx || p->ly != ly || p->rx != rx || p->ry != ry) p->packet++;
    uint16_t pressed = (uint16_t)(buttons & ~p->buttons);
    if (pressed) {
        uint64_t now = w64_now_ns();
        for (int b = 0; b < 16; b++) if (pressed >> b & 1) p->down_ns[b] = now;
        p->latched |= pressed;
    }
    if (lt > 30 && p->lt <= 30) { p->lt_latched = lt; p->lt_down_ns = w64_now_ns(); }
    if (rt > 30 && p->rt <= 30) { p->rt_latched = rt; p->rt_down_ns = w64_now_ns(); }
    int newly_connected = (!p->connected && connected);
    p->connected = connected; p->buttons = buttons; p->lt = lt; p->rt = rt;
    p->lx = lx; p->ly = ly; p->rx = rx; p->ry = ry;
    pthread_mutex_unlock(&g_mu);
    if (newly_connected) {
        extern void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
        w64_user32_post_input(0x0219 /* WM_DEVICECHANGE */, 0x0007 /* DBT_DEVNODES_CHANGED */, 0);
    }
}

/* Snapshot for Windows.Gaming.Input: same latched-button view XInputGetState
 * reports, so a short touch tap is visible to both APIs. */
int w64_xinput_snapshot(int idx, w64_pad_state_t *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (idx < 0 || idx > 3) return 0;
    pthread_mutex_lock(&g_mu);
    out->buttons = hold(&g_pads[idx]);
    out->connected = g_pads[idx].connected;
    out->packet = g_pads[idx].packet;
    out->lt = hold_lt(&g_pads[idx]); out->rt = hold_rt(&g_pads[idx]);
    out->lx = g_pads[idx].lx; out->ly = g_pads[idx].ly;
    out->rx = g_pads[idx].rx; out->ry = g_pads[idx].ry;
    pthread_mutex_unlock(&g_mu);
    return out->connected;
}

/* ---- rumble-v1: pad-0 motors -> phone vibrator --------------------------
 * Guest threads never touch Java here. Each rumble source (XInput
 * XInputSetState, Windows.Gaming.Input Gamepad.Vibration in win_more.c)
 * stores its two motor speeds in one atomic u32; the Android activity
 * polls w64_rumble_current_amplitude() every 25 ms on the main looper
 * and owns the Vibrator, rate limiting and lifecycle (RottrActivity).
 * Per-source state, combined by component-wise max, so one API sending
 * zeros every frame cannot cancel the other's effect. Pad 0 is the only
 * connected pad (touch + hardware merged), so there is exactly one
 * rumble target and it is the phone. Motors persist until set to zero,
 * exactly like a real pad; no invented expiry watchdog. */
static uint32_t g_rumble_motors[2];      /* atomic: left << 16 | right */
static int g_xinput_enabled = 1;         /* atomic; XInputEnable, default on */

void w64_rumble_set(int source, uint16_t left, uint16_t right)
{
    if (source != W64_RUMBLE_XINPUT && source != W64_RUMBLE_WGI) return;
    __atomic_store_n(&g_rumble_motors[source],
                     ((uint32_t)left << 16) | right, __ATOMIC_RELAXED);
    /* Loud once per source, never per call (a game may call per frame):
     * the first call proves which API the game drives at all, the first
     * nonzero proves a real effect reached us. w64_log_error so the
     * markers survive the errors-only log window. */
    static int seen_call[2], seen_nonzero[2];
    const char *name = source == W64_RUMBLE_WGI ? "wgi" : "xinput";
    if (!__atomic_exchange_n(&seen_call[source], 1, __ATOMIC_RELAXED))
        w64_log_error("[rumble] rumble-v3 first %s rumble call left=%u right=%u",
                      name, left, right);
    if ((left || right) &&
        !__atomic_exchange_n(&seen_nonzero[source], 1, __ATOMIC_RELAXED))
        w64_log_error("[rumble] rumble-v3 first nonzero %s left=%u right=%u amplitude=%d",
                      name, left, right, w64_rumble_amplitude(left, right));
}

static void rumble_combined(uint16_t *left, uint16_t *right)
{
    *left = *right = 0;
    for (int i = 0; i < 2; i++) {
        /* XInputEnable(FALSE): XInput motors registered but not sent. */
        if (i == W64_RUMBLE_XINPUT &&
            !__atomic_load_n(&g_xinput_enabled, __ATOMIC_RELAXED)) continue;
        uint32_t m = __atomic_load_n(&g_rumble_motors[i], __ATOMIC_RELAXED);
        if ((uint16_t)(m >> 16) > *left) *left = (uint16_t)(m >> 16);
        if ((uint16_t)m > *right) *right = (uint16_t)m;
    }
}

/* re2-wiring-v1: physical-pad motors, same heavy-only gate as the phone
 * (below threshold = stopped, above = the game's own motor speeds). */
void w64_rumble_current_motors(uint16_t *left, uint16_t *right)
{
    rumble_combined(left, right);
    if (!w64_rumble_heavy_amplitude(w64_rumble_amplitude(*left, *right)))
        *left = *right = 0;
}

int w64_rumble_current_amplitude(void)
{
    uint16_t left, right;
    rumble_combined(&left, &right);
    int raw = w64_rumble_amplitude(left, right);
    int out = w64_rumble_heavy_amplitude(raw);
    /* rumble-v3 tuning counters (poll thread only, 25 ms): cumulative
     * suppressed-nonzero vs passed polls and maxima, logged every 400
     * polls (~10 s) when they changed, so the returned log shows what
     * the game actually sends and whether 128 is the right threshold. */
    static unsigned long suppressed, passed, polls, logged_total;
    static int max_raw, max_suppressed;
    static uint16_t max_left, max_right;
    if (raw > 0 && out == 0) { suppressed++; if (raw > max_suppressed) max_suppressed = raw; }
    if (out > 0) passed++;
    if (raw > max_raw) max_raw = raw;
    if (left > max_left) max_left = left;
    if (right > max_right) max_right = right;
    if (++polls % 400 == 0 && suppressed + passed != logged_total) {
        logged_total = suppressed + passed;
        w64_log_error("[rumble] rumble-v3 heavy-only threshold=%d suppressed-polls=%lu passed-polls=%lu max-raw=%d max-suppressed=%d max-left=%u max-right=%u",
                      W64_RUMBLE_HEAVY_THRESHOLD, suppressed, passed,
                      max_raw, max_suppressed, max_left, max_right);
    }
    return out;
}

#define ERROR_DEVICE_NOT_CONNECTED 1167u
#define ERROR_EMPTY_ 4306u

/* XInputGetState(idx, XINPUT_STATE*): packet 0, buttons 4, lt 6, rt 7, lx 8, ly 10, rx 12, ry 14 */
static void XInputGetState_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3) RET(ERROR_DEVICE_NOT_CONNECTED);
    pthread_mutex_lock(&g_mu);
    uint16_t buttons = hold(&g_pads[i]);
    pad_t p = g_pads[i];
    p.lt = hold_lt(&g_pads[i]); p.rt = hold_rt(&g_pads[i]);
    pthread_mutex_unlock(&g_mu);
    if (!p.connected) {
        static int logged_dc;
        if (!logged_dc) { logged_dc = 1; w64_log("[xinput] GetState pad %u -> NOT_CONNECTED", i); }
        RET(ERROR_DEVICE_NOT_CONNECTED);
    }
    { static int logged; static uint16_t prev_btn; static unsigned nlog;
      if (!logged && i == 0) { logged = 1;
          w64_log("[xinput] pad 0 polled (connected=1, %s VID=%04x PID=%04x subtype=GAMEPAD)",
                  W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID); }
      if (i == 0 && buttons != prev_btn) { prev_btn = buttons;
          if (nlog++ < 200) w64_log("[xinput] GetState buttons=%#x lt=%u rt=%u packet=%u",
                                    buttons, p.lt, p.rt, p.packet); } }
    uint64_t s = A(1);
    wr32(s, p.packet); wr16(s + 4, buttons); wr8(s + 6, p.lt); wr8(s + 7, p.rt);
    wr16(s + 8, (uint16_t)p.lx); wr16(s + 10, (uint16_t)p.ly); wr16(s + 12, (uint16_t)p.rx); wr16(s + 14, (uint16_t)p.ry);
    RET(0);
}
/* XInputSetState(idx, XINPUT_VIBRATION* {u16 wLeftMotorSpeed,
 * u16 wRightMotorSpeed}): rumble-v1. Was a success stub that never read
 * the motors, which is why the phone never vibrated. While
 * XInputEnable(FALSE) is in force the request is still registered but
 * w64_rumble_current_amplitude() does not send it, per Microsoft's
 * XInputEnable documentation. */
static void XInputSetState_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3 || !g_pads[i].connected) RET(ERROR_DEVICE_NOT_CONNECTED);
    if (!A(1)) RET(160u /* ERROR_BAD_ARGUMENTS */);
    w64_rumble_set(W64_RUMBLE_XINPUT, rd16(A(1)), rd16(A(1) + 2));
    RET(0);
}
/* XINPUT_CAPABILITIES: Type 0, SubType 1, Flags 2, Gamepad 4 (12 bytes), Vibration 16 (4) */
static void fill_caps(uint64_t s)
{
    memset((void *)(uintptr_t)s, 0, 20);
    wr8(s, 1 /* XINPUT_DEVTYPE_GAMEPAD */); wr8(s + 1, 1 /* XINPUT_DEVSUBTYPE_GAMEPAD */);
    /* Flags: wired (no XINPUT_CAPS_WIRELESS), voice like a real pad, and
     * rumble-v1 XINPUT_CAPS_FFB_SUPPORTED -- it was missing, so a game
     * that checks the flag before vibrating would never call
     * XInputSetState at all, however good the Vibration speeds below. */
    wr16(s + 2, 0x0001 /* XINPUT_CAPS_FFB_SUPPORTED */ |
                0x0004 /* XINPUT_CAPS_VOICE_SUPPORTED */);
    wr16(s + 4, 0xF3FF); wr8(s + 6, 255); wr8(s + 7, 255);
    wr16(s + 8, 0xFFC0); wr16(s + 10, 0xFFC0); wr16(s + 12, 0xFFC0); wr16(s + 14, 0xFFC0);
    wr16(s + 16, 0xFFFF); wr16(s + 18, 0xFFFF);   /* Vibration: full left/right motor speed */
}
static void XInputGetCapabilities_(CPU *c)
{
    uint32_t i = AU(0);
    if (i > 3 || !g_pads[i].connected) RET(ERROR_DEVICE_NOT_CONNECTED);
    { static int logged; if (!logged) { logged = 1;
        w64_log("[xinput] GetCapabilities pad %u connected=1 type=GAMEPAD subtype=GAMEPAD (%s VID=%04x PID=%04x)",
                i, W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID); } }
    if (A(2)) fill_caps(A(2));
    RET(0);
}
/* Undocumented ordinal 108, XInputGetCapabilitiesEx(reserved=1, idx, flags,
 * XINPUT_CAPABILITIES_EX*): Capabilities(20) + VendorId/ProductId/
 * VersionNumber/unk1 (u16 each) + unk2 (u32). Games use it to identify the
 * controller model; report the original Xbox pad. */
static void XInputGetCapabilitiesEx_(CPU *c)
{
    uint32_t i = AU(1);
    if (i > 3 || !g_pads[i].connected) RET(ERROR_DEVICE_NOT_CONNECTED);
    { static int logged; if (!logged) { logged = 1;
        w64_log("[xinput] GetCapabilitiesEx pad %u -> VID=%04x PID=%04x (%s)", i, W64_PAD_VID, W64_PAD_PID, W64_PAD_NAME); } }
    uint64_t s = A(3);
    if (s) {
        memset((void *)(uintptr_t)s, 0, 32);
        fill_caps(s);
        wr16(s + 20, W64_PAD_VID); wr16(s + 22, W64_PAD_PID); wr16(s + 24, 0x0114 /* version */);
    }
    RET(0);
}
/* XInputEnable(BOOL): Microsoft documents FALSE as neutral XInputGetState
 * data plus vibration stopped, with XInputSetState calls registered but
 * not sent until TRUE passes the last request. The rumble half is
 * implemented exactly that way (the gate is in
 * w64_rumble_current_amplitude). The neutral-input half is deliberately
 * not: this was a no-op stub while touch input was device-verified, the
 * activity already clears held input on pause/focus loss, and newly
 * neutralising the only pad on an unobserved call pattern is an input
 * regression risk this rumble change does not need. */
static void XInputEnable_(CPU *c)
{
    int on = AU(0) != 0;
    int was = __atomic_exchange_n(&g_xinput_enabled, on, __ATOMIC_RELAXED);
    if (was != on) {
        static unsigned n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 8)
            w64_log_error("[rumble] rumble-v3 XInputEnable(%d)%s", on,
                          on ? "" : ": xinput motors stopped");
    }
    RETV();
}
/* XInputGetKeystroke(idx, reserved, XINPUT_KEYSTROKE* {u16 VirtualKey, wchar Unicode, u16 Flags,
 * u8 UserIndex, u8 HidCode}): report queued button presses as VK_PAD_* so games that poll
 * keystrokes instead of GetState still see A/B/X/Y. */
static uint16_t g_ks_queue[64]; static int g_ks_h, g_ks_n; static uint16_t g_ks_prev;
static void ks_push(uint16_t vk) { if (g_ks_n < 64) { g_ks_queue[(g_ks_h + g_ks_n) % 64] = vk; g_ks_n++; } }
static void XInputGetKeystroke_(CPU *c) {
    uint32_t i = AU(0);
    if (i > 3 || !g_pads[i].connected) RET(ERROR_DEVICE_NOT_CONNECTED);
    pthread_mutex_lock(&g_mu);
    uint16_t b = hold(&g_pads[i]);
    uint16_t pressed = (uint16_t)(b & ~g_ks_prev); g_ks_prev = b;
    static const struct { uint16_t bit, vk; } map[] = {
        {0x1000,0x5800},{0x2000,0x5801},{0x4000,0x5802},{0x8000,0x5803}, /* A B X Y */
        {0x0100,0x5804},{0x0200,0x5805},{0x0010,0x5814},{0x0020,0x5815}, /* LB RB START BACK */
        {0x0001,0x5810},{0x0002,0x5811},{0x0004,0x5812},{0x0008,0x5813}, /* DPAD */
        {0x0040,0x5816},{0x0080,0x5817} };
    for (unsigned k = 0; k < sizeof map / sizeof *map; k++) if (pressed & map[k].bit) ks_push(map[k].vk);
    if (!g_ks_n) { pthread_mutex_unlock(&g_mu); RET(ERROR_EMPTY_); }
    uint16_t vk = g_ks_queue[g_ks_h]; g_ks_h = (g_ks_h + 1) % 64; g_ks_n--;
    pthread_mutex_unlock(&g_mu);
    uint64_t s = A(2);
    if (s) { memset((void *)(uintptr_t)s, 0, 8); wr16(s, vk); wr16(s + 4, 1 /* XINPUT_KEYSTROKE_KEYDOWN */); wr8(s + 6, (uint8_t)i); }
    w64_log("[xinput] keystroke vk=%#x", vk);
    RET(0);
}
/* XINPUT_BATTERY_INFORMATION: type 0 (WIRED 1), level 1 (FULL 3) */
static void XInputGetBatteryInformation_(CPU *c) { uint32_t i = AU(0); if (i > 3 || !g_pads[i].connected) RET(ERROR_DEVICE_NOT_CONNECTED); wr8(A(2), 1); wr8(A(2) + 1, 3); RET(0); }

#define XI(dll) \
    { dll, "XInputGetState", XInputGetState_ }, { dll, "XInputSetState", XInputSetState_ }, \
    { dll, "XInputGetCapabilities", XInputGetCapabilities_ }, { dll, "XInputEnable", XInputEnable_ }, \
    { dll, "XInputGetKeystroke", XInputGetKeystroke_ }, { dll, "XInputGetBatteryInformation", XInputGetBatteryInformation_ }, \
    { dll, "#2", XInputGetState_ }, { dll, "#3", XInputSetState_ }, { dll, "#4", XInputGetCapabilities_ }, \
    { dll, "#5", XInputEnable_ }, { dll, "#6", XInputGetKeystroke_ }, { dll, "#7", XInputGetBatteryInformation_ }, \
    { dll, "XInputGetCapabilitiesEx", XInputGetCapabilitiesEx_ }, \
    { dll, "#100", XInputGetState_ },       /* XInputGetStateEx (guide button) */ \
    { dll, "#108", XInputGetCapabilitiesEx_ }
static const w64_export_t xinput_exports[] = {
    XI("xinput1_4.dll"), XI("xinput1_3.dll"), XI("xinput9_1_0.dll"), XI("xinput1_2.dll"), XI("xinput1_1.dll"),
    { 0 }
};
__attribute__((constructor(102))) static void xinput_init(void)
{
    w64_register(xinput_exports);
    /* Pad 0 (touch overlay merged with any hardware pad) is connected from
     * startup, before the game first polls: android_main pad_publish() also
     * runs before the game thread, but a poll racing it must not see a
     * disconnected pad and latch "no controller" for the session. */
    g_pads[0].connected = 1;
    w64_log("[xinput] pad 0 connected at startup: %s VID=%04x PID=%04x subtype=GAMEPAD (wired)",
            W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID);
}
