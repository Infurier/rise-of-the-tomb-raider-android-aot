/*
 * android_main.c - SDL3 entry on Android for Rise of the Tomb Raider (DX11, AOT only).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <sched.h>
#include <stdio.h>

void *hp_wsi_set_window(ANativeWindow *window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_pause(int paused, int wait_ms);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
#ifndef ROTTR_DXVK19
void rottr_dxvk_modern_init(void);
#endif
void rottrLoadCustomVulkanDriver(const char *tempDir);
const char *rottrGetVulkanDriverSummary(void);
const char *rottrGetDetectedGpu(void);
void w64_user32_set_screen(int w, int h);
void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
void w64_user32_key_state(int vk, int down);
void w64_user32_mouse_pos(int x, int y);
void w64_user32_raw_mouse(int dx, int dy, uint16_t buttons, int16_t wheel);
void w64_user32_raw_mouse_coalesced(int dx, int dy);
void w64_user32_key(int vk, int down);
void w64_user32_mouse_button(int btn, int down);
void w64_user32_mouse_move(int x, int y, int dx, int dy);
void w64_user32_mouse_wheel(int delta);
void w64_rumble_current_motors(uint16_t *left, uint16_t *right);
void w64_user32_click(int x, int y);
void w64_user32_hold_frames(int n);
void w64_user32_clear_input(void);
unsigned long hp_present_count(void);
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

extern __thread uint8_t *w64_teb;
CPU *w64_cpu(void);
const char *w64_current_hostfn(void);
int w64_user32_mode(int i, int *w, int *h);

/* fix-v1 session + crash marker. <userdir>/crash.txt (the Launcher export
 * already picks up crash*) is overwritten with an explicit no-crash marker
 * at every launch, so a stale crash from an earlier build can never read as
 * this session's. Path and prefix are preformatted at startup; the handler
 * itself only open/write/close (async-signal-safe) before the existing
 * best-effort dladdr/log/backtrace, which are not. */
static char g_session[64] = "(unset)";
static char g_crash_path[1200];
static char g_crash_prefix[256];
static size_t g_crash_prefix_len;
static void session_init(void)
{
    snprintf(g_session, sizeof g_session, "%lld-%d", (long long)time(NULL), (int)getpid());
    snprintf(g_crash_path, sizeof g_crash_path, "%s/crash.txt", w64_userdir);
    int n = snprintf(g_crash_prefix, sizeof g_crash_prefix,
                     "crash session=%s fix=fix-v1 signal=", g_session);
    g_crash_prefix_len = n > 0 ? (size_t)n : 0;
    FILE *f = fopen(g_crash_path, "w");
    if (f) { fprintf(f, "no crash session=%s fix=fix-v1\n", g_session); fclose(f); }
}
static void crash_marker_write(int sig)
{
    if (!g_crash_path[0]) return;
    int fd = open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    if (write(fd, g_crash_prefix, g_crash_prefix_len) < 0) {}
    char num[12], rev[12]; int n = 0, r = 0, s = sig > 0 ? sig : 0;
    if (!s) rev[r++] = '0';
    while (s > 0 && r < 10) { rev[r++] = (char)('0' + s % 10); s /= 10; }
    while (r > 0) num[n++] = rev[--r];
    num[n++] = '\n';
    if (write(fd, num, (size_t)n) < 0) {}
    static const char tail[] = "(detail: runtime.log [CRASH] line for this session)\n";
    if (write(fd, tail, sizeof tail - 1) < 0) {}
    close(fd);
}

static void on_fault(int sig, siginfo_t *si, void *uc)
{
    crash_marker_write(sig);   /* async-safe part first, whatever happens below */
    void *hpc = NULL;
    unsigned long long lr = 0, sp = 0;
#if defined(__aarch64__)
    if (uc) {
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        hpc = (void *)(uintptr_t)mc->pc;
        lr = (unsigned long long)mc->regs[30];
        sp = (unsigned long long)mc->sp;
    }
#elif defined(__x86_64__)
    if (uc) hpc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    Dl_info dli;
    memset(&dli, 0, sizeof dli);
    const char *hsym = (hpc && dladdr(hpc, &dli) && dli.dli_sname) ? dli.dli_sname : "?";
    const char *hobj = (hpc && dli.dli_fname) ? dli.dli_fname : "?";
    uint64_t gva = 0;
    size_t goff = 0;
#ifdef W64_LAZY_JIT
    extern uint64_t w64_jit_lookup_host_pc(size_t host_pc, size_t *off_out);
    if (hpc) gva = w64_jit_lookup_host_pc((size_t)(uintptr_t)hpc, &goff);
#endif
    { extern void w64_log_set_force(int); w64_log_set_force(1); }
    w64_log("[CRASH] signal %d addr=%p host_pc=%p (%s in %s) lr=%#llx sp=%#llx guest_fn=%#llx+%#zx last_hostfn=%s",
            sig, si ? si->si_addr : NULL, hpc, hsym, hobj, lr, sp,
            (unsigned long long)gva, goff, w64_current_hostfn());
#ifdef W64_LAZY_JIT
    { void w64_jit_sync_fault(CPU *c); if (w64_teb) w64_jit_sync_fault(w64_cpu()); }
#endif
    if (w64_teb) w64_backtrace(w64_cpu());
    fflush(stderr);
    _exit(128 + sig);
}

void w64_shutdown(int code)
{
    w64_log("[android] exit %d", code);
    _exit(code);
}

static void env_from_property(void)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.rottrrecomp.env", v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        /* loggers-off-v1: debug env echo removed */
    }
    /* Re-evaluate W64_LOG in core.c: nativeTouchLog() may have latched it 0 before SDL_main. */
    w64_log_refresh();
}

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    if (w64_load(w64_gamedir)) { w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    g_rc = w64_run_entry();
    w64_log("[android] game returned %d", g_rc);
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

static void attach_surface(void)
{
    ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    hp_wsi_set_window(nw);
    w64_log("[android] surface %p", (void *)nw);
}

#define WM_ACTIVATEAPP 0x001C
static void clear_held_input(void);   /* defined with the pad state below */
static void stop_hw_rumble(void);

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        /* fix-v1: watchdog dumps/[load] and the 1 kHz GPU sampler pause, and
         * no key/button/stick stays held. Guest threads are NOT suspended:
         * Present already parks in the WSI gate, and freezing guest threads
         * mid-lock is a hang risk for no proven gain. */
        w64_set_backgrounded(1);
        stop_hw_rumble();   /* re2-wiring-v1: no pad rumble in background */
        clear_held_input();
        if (g_astream) {
            SDL_PauseAudioStreamDevice(g_astream);
            SDL_ClearAudioStream(g_astream);
        }
        w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
        hp_wsi_pause(1, 2000);
        hp_wsi_set_window(NULL);
        if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
        w64_log("[android] paused (surface detached)");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        w64_set_backgrounded(0);
        attach_surface();
        hp_wsi_pause(0, 0);
        if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    }
    return true;
}

/* ---- audio: WASAPI -> single smooth SDL3 stereo float stream ---- */
static int g_dev_frames = 1024;
int w64_audio_sink_open(int rate, int channels)
{
    pthread_mutex_lock(&g_audio_mu);
    if (g_astream) {
        pthread_mutex_unlock(&g_audio_mu);
        return 0;
    }
    const char *ll_env = getenv("W64_AUDIO_LL");
    int low_latency = (ll_env && *ll_env) ? atoi(ll_env) : 1;
    SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency ? "1" : "0");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, low_latency ? "512" : "1024");
    SDL_AudioSpec spec = { SDL_AUDIO_F32, channels, rate };
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!g_astream && low_latency) {
        low_latency = 0;
        SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, "0");
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
        g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    }
    if (!g_astream) {
        w64_log("[android] audio: %s", SDL_GetError());
        pthread_mutex_unlock(&g_audio_mu);
        return -1;
    }
    g_ach = channels;
    SDL_AudioSpec dev_spec = { 0 };
    int dev_frames = 0;
    SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(g_astream);
    if (dev_id && SDL_GetAudioDeviceFormat(dev_id, &dev_spec, &dev_frames) && dev_frames > 0)
        g_dev_frames = dev_frames;
    w64_log("[android] audio opened: driver=%s dev=%dHz %dch frames=%d (req=%dHz %dch) ll=%d",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
            dev_spec.freq, dev_spec.channels, g_dev_frames, rate, channels, low_latency);
    SDL_ResumeAudioStreamDevice(g_astream);
    pthread_mutex_unlock(&g_audio_mu);
    return 0;
}
void w64_audio_sink_write(const float *frames, int n) { if (g_astream) SDL_PutAudioStreamData(g_astream, frames, n * g_ach * (int)sizeof(float)); }
int w64_audio_sink_queued(void) { return g_astream ? SDL_GetAudioStreamQueued(g_astream) / (g_ach * (int)sizeof(float)) : 0; }
int w64_audio_sink_dev_frames(void) { return g_dev_frames; }

/* ---- gamepads -> XInput pad 0 (up to 4 SDL hardware gamepads merged + on-screen PadView) ---- */
#define MAX_HW_PADS 4
typedef struct { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } pad_state_t;
static SDL_Gamepad *g_pads[MAX_HW_PADS];
static pad_state_t  g_hw_pads[MAX_HW_PADS];
static pad_state_t  g_vpad;
static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sw, g_sh;

static int is_phantom_gamepad_name(const char *name)
{
    if (!name || !*name) return 0;
    static const char *const kBad[] = {
        "uinput-fpc", "fingerprint", "fpc", "goodix", "gpio-keys", "touchscreen",
        "synaptics", "focaltech", "atmel", "elan", "sensor", "virtual", "qwerty"
    };
    for (size_t i = 0; i < sizeof kBad / sizeof kBad[0]; i++) {
        if (strcasestr(name, kBad[i])) return 1;
    }
    return 0;
}

static int16_t pick_axis(int16_t a, int16_t b)
{
    int aa = a < 0 ? -(int)a : (int)a;
    int bb = b < 0 ? -(int)b : (int)b;
    return bb > aa ? b : a;
}

static void pad_publish(void)
{
    { static int logged; if (!logged) { logged = 1;
        w64_log("[xinput] pad 0 connected (touch + hardware merged): %s VID=%04x PID=%04x subtype=GAMEPAD",
                W64_PAD_NAME, W64_PAD_VID, W64_PAD_PID); } }
    pthread_mutex_lock(&g_pad_mu);
    pad_state_t hw = { 0 };
    for (int i = 0; i < MAX_HW_PADS; i++) {
        if (!g_pads[i]) continue;
        hw.buttons |= g_hw_pads[i].buttons;
        if (g_hw_pads[i].lt > hw.lt) hw.lt = g_hw_pads[i].lt;
        if (g_hw_pads[i].rt > hw.rt) hw.rt = g_hw_pads[i].rt;
        hw.lx = pick_axis(hw.lx, g_hw_pads[i].lx);
        hw.ly = pick_axis(hw.ly, g_hw_pads[i].ly);
        hw.rx = pick_axis(hw.rx, g_hw_pads[i].rx);
        hw.ry = pick_axis(hw.ry, g_hw_pads[i].ry);
    }
    #define PICK(f) (g_vpad.f ? g_vpad.f : hw.f)
    w64_xinput_set(0, 1, hw.buttons | g_vpad.buttons,
                   hw.lt > g_vpad.lt ? hw.lt : g_vpad.lt,
                   hw.rt > g_vpad.rt ? hw.rt : g_vpad.rt,
                   PICK(lx), PICK(ly), PICK(rx), PICK(ry));
    #undef PICK
    pthread_mutex_unlock(&g_pad_mu);
}

static uint16_t xbutton(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x1000; case SDL_GAMEPAD_BUTTON_EAST: return 0x2000;
    case SDL_GAMEPAD_BUTTON_WEST: return 0x4000; case SDL_GAMEPAD_BUTTON_NORTH: return 0x8000;
    case SDL_GAMEPAD_BUTTON_BACK: return 0x20; case SDL_GAMEPAD_BUTTON_START: return 0x10;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x40; case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x80;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0x100; case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0x200;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x1; case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x2;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x4; case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x8;
    }
    return 0;
}

static int16_t inv(int16_t v) { return v == -32768 ? 32767 : (int16_t)-v; }

/* hw-pad-xinput-only-v1: a hardware pad is XInput bits/axes ONLY.
 * The old hw_pad_key() keyboard mirror (A/Menu=Enter B=Esc X=R Y=Tab
 * LB=Q RB=E LS=Shift RS=C View=M) made one press do two jobs on device
 * 2026-12-15: holding B to swim faster also sent Esc (pause menu), Y to
 * kick a wall also sent Tab (map). No exception is needed: the NxApp
 * launcher is auto-Enter pulsed in user32.c, and the game itself polls
 * XInput (Xbox prompts, pad menus). Touch NAV keeps its own Enter/Esc. */

static void clear_held_input(void)
{
    pthread_mutex_lock(&g_pad_mu);
    memset(&g_vpad, 0, sizeof g_vpad);
    memset(g_hw_pads, 0, sizeof g_hw_pads);
    pthread_mutex_unlock(&g_pad_mu);
    w64_user32_clear_input();
    pad_publish();   /* XInput pad 0 neutral */
}

static int find_pad_slot(SDL_JoystickID id)
{
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) return i;
    return -1;
}

static void gamepad_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED: {
        const char *gname = SDL_GetGamepadNameForID(e->gdevice.which);
        if (is_phantom_gamepad_name(gname)) {
            w64_log("[android] ignoring phantom OEM gamepad '%s'", gname ? gname : "?");
            return;
        }
        if (find_pad_slot(e->gdevice.which) >= 0) return;
        for (int i = 0; i < MAX_HW_PADS; i++) {
            if (!g_pads[i]) {
                SDL_Gamepad *p = SDL_OpenGamepad(e->gdevice.which);
                if (p) {
                    const char *nm = SDL_GetGamepadName(p);
                    if (is_phantom_gamepad_name(nm)) {
                        w64_log("[android] closing phantom OEM gamepad '%s'", nm ? nm : "?");
                        SDL_CloseGamepad(p);
                        return;
                    }
                    pthread_mutex_lock(&g_pad_mu);
                    g_pads[i] = p;
                    memset(&g_hw_pads[i], 0, sizeof g_hw_pads[i]);
                    pthread_mutex_unlock(&g_pad_mu);
                    w64_log("[android] gamepad[%d] '%s' opened (merged -> XInput 0)", i, nm ? nm : "?");
                }
                break;
            }
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_REMOVED: {
        int s = find_pad_slot(e->gdevice.which);
        if (s >= 0) {
            pthread_mutex_lock(&g_pad_mu);
            SDL_RumbleGamepad(g_pads[s], 0, 0, 0);
            SDL_CloseGamepad(g_pads[s]);
            g_pads[s] = NULL;
            memset(&g_hw_pads[s], 0, sizeof g_hw_pads[s]);
            pthread_mutex_unlock(&g_pad_mu);
        }
        break;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        int s = find_pad_slot(e->gbutton.which);
        if (s < 0) return;
        uint16_t m = xbutton(e->gbutton.button);
        pthread_mutex_lock(&g_pad_mu);
        if (e->gbutton.down) g_hw_pads[s].buttons |= m; else g_hw_pads[s].buttons &= (uint16_t)~m;
        pthread_mutex_unlock(&g_pad_mu);
        { static unsigned n; if (m && n++ < 256)
            w64_log("[input] hw-pad-xinput-only-v1 bit=%#x down=%d (no keyboard mirror)", m, e->gbutton.down ? 1 : 0); }
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int s = find_pad_slot(e->gaxis.which);
        if (s < 0) return;
        int16_t v = e->gaxis.value;
        pthread_mutex_lock(&g_pad_mu);
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: g_hw_pads[s].lx = v; break;
        case SDL_GAMEPAD_AXIS_LEFTY: g_hw_pads[s].ly = inv(v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: g_hw_pads[s].rx = v; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: g_hw_pads[s].ry = inv(v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: g_hw_pads[s].lt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: g_hw_pads[s].rt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        }
        pthread_mutex_unlock(&g_pad_mu);
        break;
    }
    default: return;
    }
    pad_publish();
}

static void stop_hw_rumble(void)
{
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i]) SDL_RumbleGamepad(g_pads[i], 0, 0, 0);
    pthread_mutex_unlock(&g_pad_mu);
}

/* re2-wiring-v1: external mouse. SDL positions are already RENDER pixels
 * (SDLSurface maps view -> render size, upscale-v1), so this only clamps
 * and forwards: cursor pos + WM_MOUSEMOVE + raw input, buttons, wheel.
 * Touch-synthesized and pen mouse ids are ignored (touch is the pad). */
static int mouse_is_real(SDL_MouseID which)
{
    if (which == SDL_TOUCH_MOUSEID) return 0;
#ifdef SDL_PEN_MOUSEID
    if (which == SDL_PEN_MOUSEID) return 0;
#endif
    return 1;
}
static int clampi(int v, int hi) { return v < 0 ? 0 : hi > 0 && v >= hi ? hi - 1 : v; }
static void mouse_event(const SDL_Event *e)
{
    static int logged;
    if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if (!mouse_is_real(e->motion.which)) return;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            w64_log_error("[input] re2-wiring-v1 external mouse id=%u render=%dx%d",
                          (unsigned)e->motion.which, g_sw, g_sh);
        w64_user32_mouse_move(clampi((int)e->motion.x, g_sw),
                              clampi((int)e->motion.y, g_sh),
                              (int)e->motion.xrel, (int)e->motion.yrel);
    } else if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
               e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        if (!mouse_is_real(e->button.which)) return;
        w64_user32_mouse_pos(clampi((int)e->button.x, g_sw),
                             clampi((int)e->button.y, g_sh));
        int vk = e->button.button == SDL_BUTTON_RIGHT ? 2
               : e->button.button == SDL_BUTTON_MIDDLE ? 4
               : e->button.button == SDL_BUTTON_X1 ? 5
               : e->button.button == SDL_BUTTON_X2 ? 6 : 1;
        w64_user32_mouse_button(vk, e->button.down ? 1 : 0);
    } else if (e->type == SDL_EVENT_MOUSE_WHEEL) {
        if (!mouse_is_real(e->wheel.which)) return;
        float y = e->wheel.y;
        if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) y = -y;
        w64_user32_mouse_wheel((int)(y * 120.0f));
    }
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeSetPad(JNIEnv *env, jclass cls, jint buttons, jint lt, jint rt,
                                                                       jint lx, jint ly, jint rx, jint ry)
{
    (void)env; (void)cls;
    { static int prev_buttons, prev_lt, prev_rt, logged;
      if (!logged) { logged = 1; w64_log("[input] native-touch-v2 always-on=1 touch pad active"); }
      if (buttons != prev_buttons || lt != prev_lt || rt != prev_rt) {
        prev_buttons = buttons; prev_lt = lt; prev_rt = rt;
        w64_log("[input] native-touch-v2 buttons=%#x lt=%d rt=%d", buttons, lt, rt); } }
    pthread_mutex_lock(&g_pad_mu);
    g_vpad.buttons = (uint16_t)buttons; g_vpad.lt = (uint8_t)lt; g_vpad.rt = (uint8_t)rt;
    g_vpad.lx = (int16_t)lx; g_vpad.ly = (int16_t)ly; g_vpad.rx = (int16_t)rx; g_vpad.ry = (int16_t)ry;
    pthread_mutex_unlock(&g_pad_mu);
    pad_publish();
}

static void *tap_thread(void *arg)
{
    uint64_t packed = (uint64_t)(uintptr_t)arg;
    int px = (int)(uint32_t)(packed & 0xFFFFFFFFu);
    int py = (int)(uint32_t)(packed >> 32);
    w64_user32_click(px, py);
    return NULL;
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeTap(JNIEnv *env, jclass cls, jfloat x, jfloat y)
{
    (void)env; (void)cls;
    int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
    int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
    uint64_t packed = (uint64_t)(uint32_t)px | ((uint64_t)(uint32_t)py << 32);
    pthread_t th;
    if (pthread_create(&th, NULL, tap_thread, (void *)(uintptr_t)packed) == 0) pthread_detach(th);
}


extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out) __attribute__((weak));
extern uint64_t hp_native_present_count(void) __attribute__((weak));
extern void hp_frame_stats(uint64_t *frames, uint64_t *interval_us, int64_t *age_ms) __attribute__((weak));

JNIEXPORT jlongArray JNICALL Java_com_rottr_android_RottrActivity_nativeBootStats(JNIEnv *env, jclass cls)
{
    (void)cls;
    uint64_t comp = 0, cached = 0;
    if (w64_jit_stats) w64_jit_stats(&comp, &cached);
    uint64_t presents = hp_native_present_count ? hp_native_present_count() : 0;
    jlong vals[3] = { (jlong)comp, (jlong)cached, (jlong)presents };
    jlongArray out = (*env)->NewLongArray(env, 3);
    if (out) (*env)->SetLongArrayRegion(env, out, 0, 3, vals);
    return out;
}


/* GPU busy % for the HUD. kgsl sysfs load nodes are blocked for apps on the
 * test device (Redmi Turbo 4 Pro / Adreno 825), so sample the KGSL memstore
 * instead, the approach Winlator Ludashi 5.0 / Bannerlator use (proven in the
 * ROTTR port on this device: 73-95% under load): any client may map the
 * memstore read-only (KGSL_PROP_DEVICE_SHADOW); each context entry holds
 * start/end-of-pipe timestamps, start != end means work is on the GPU.
 * A 1 ms sampler thread turns that into a busy share. -1 when unavailable. */
struct kgsl_shadowprop { unsigned long gpuaddr; size_t size; unsigned int flags; };
struct kgsl_getproperty { unsigned int type; void *value; size_t sizebytes; };
static _Atomic uint64_t g_gpu_busy_samples, g_gpu_samples;
static _Atomic int g_gpu_sampler_state; /* 0 untried, 1 running, -1 unavailable */

static void *gpu_sampler_thread(void *arg)
{
    (void)arg;
    int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { atomic_store(&g_gpu_sampler_state, -1); return NULL; }
    struct kgsl_shadowprop shadow = {0};
    struct kgsl_getproperty prop = { 2 /* KGSL_PROP_DEVICE_SHADOW */, &shadow, sizeof(shadow) };
    if (ioctl(fd, _IOWR(0x09, 0x02, struct kgsl_getproperty), &prop) != 0 || shadow.size == 0) {
        close(fd); atomic_store(&g_gpu_sampler_state, -1); return NULL;
    }
    void *map = mmap(NULL, shadow.size, PROT_READ, MAP_SHARED, fd, (off_t)shadow.gpuaddr);
    if (map == MAP_FAILED) {
        close(fd); atomic_store(&g_gpu_sampler_state, -1); return NULL;
    }
    /* Entries are 10 words; word 0 = start-of-pipe, word 2 = end-of-pipe.
     * Ringbuffer entries sit at the end; context entries below them
     * (hardware-scheduled gen8 kernels only write the context entries). */
    const size_t entry_words = 10;
    const size_t entries = shadow.size / (entry_words * sizeof(uint32_t));
    if (entries < 8) { atomic_store(&g_gpu_sampler_state, -1); return NULL; }
    const volatile uint32_t *mem = (const volatile uint32_t *)map;
    const size_t first_ring = entries - 6;
    int live[96];
    int n_live = 0, until_scan = 0;
    for (;;) {
        if (w64_backgrounded()) {
            /* fix-v1: 1000 samples/s for a HUD nobody can see. Samples are
             * not counted while backgrounded, so the first HUD read after
             * resume measures foreground only (it needs >=50 new samples). */
            struct timespec bg = { 0, 250000000 };
            nanosleep(&bg, NULL);
            continue;
        }
        if (until_scan-- <= 0) {
            n_live = 0;
            for (size_t id = 1; id < entries && n_live < 96; id++) {
                const volatile uint32_t *e = mem + id * entry_words;
                if (e[0] != 0 || id >= first_ring) live[n_live++] = (int)id;
            }
            until_scan = 40; /* 5 ms samples: same ~200 ms context rescan */
        }
        int busy = 0;
        for (int i = 0; i < n_live; i++) {
            const volatile uint32_t *e = mem + (size_t)live[i] * entry_words;
            if (e[0] != e[2]) { busy = 1; break; }
        }
        if (busy) atomic_fetch_add_explicit(&g_gpu_busy_samples, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_gpu_samples, 1, memory_order_relaxed);
        struct timespec ts = { 0, 5000000 }; /* 5 ms: ~100 samples per 500 ms HUD poll, 5x fewer wakeups than 1 kHz */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static int gpu_busy_percent(void)
{
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_gpu_sampler_state, &expected, 1)) {
        pthread_t th;
        if (pthread_create(&th, NULL, gpu_sampler_thread, NULL) == 0) pthread_detach(th);
        else atomic_store(&g_gpu_sampler_state, -1);
    }
    if (atomic_load(&g_gpu_sampler_state) < 0) return -1;
    static uint64_t last_busy, last_samples;
    uint64_t busy = atomic_load_explicit(&g_gpu_busy_samples, memory_order_relaxed);
    uint64_t samples = atomic_load_explicit(&g_gpu_samples, memory_order_relaxed);
    uint64_t d = samples - last_samples;
    if (d < 50) return -1;
    int pct = (int)((busy - last_busy) * 100 / d);
    last_busy = busy;
    last_samples = samples;
    return pct;
}

extern void rottr_winfg_stats(uint64_t *input, uint64_t *output, int *state);
/* HUD stats: {frames, EMA frame interval us, age of last present ms, GPU busy % (-1 = n/a),
 * winfg-v1 measured input presents, measured output presents, FG state 0/1/2} */
JNIEXPORT jlongArray JNICALL Java_com_rottr_android_RottrActivity_nativeHudStats(JNIEnv *env, jclass cls)
{
    (void)cls;
    uint64_t frames = 0, interval_us = 0;
    int64_t age_ms = -1;
    if (hp_frame_stats) hp_frame_stats(&frames, &interval_us, &age_ms);
    uint64_t fg_in = 0, fg_out = 0; int fg_state = 0;
    rottr_winfg_stats(&fg_in, &fg_out, &fg_state);
    jlong vals[7] = { (jlong)frames, (jlong)interval_us, (jlong)age_ms, (jlong)gpu_busy_percent(),
                      (jlong)fg_in, (jlong)fg_out, (jlong)fg_state };
    jlongArray out = (*env)->NewLongArray(env, 7);
    if (out) (*env)->SetLongArrayRegion(env, out, 0, 7, vals);
    return out;
}


/* re2-wiring-v1: uncalled nativeLook/nativeMouseButton/nativeInputContext/
 * nativeHudBadge JNI deleted (zero Java callers; mouse is the SDL loop). */

/* rumble-v1: the activity polls this every 25 ms on the main looper --
 * atomic loads and the amplitude mapping, nothing else -- so guest
 * threads never attach to the JVM or block on the Vibrator service. */
JNIEXPORT jint JNICALL Java_com_rottr_android_RottrActivity_nativeRumbleAmplitude(JNIEnv *env, jclass cls)
{
    (void)env; (void)cls;
    int amp = w64_rumble_current_amplitude();   /* counters either way */
    /* re2-wiring-v1: a real hardware pad rumbles itself (heavy-only
     * motor speeds, renewed by this 25 ms poll) and the phone stays
     * silent; no pad = the proven phone vibrator path unchanged. */
    uint16_t left, right;
    w64_rumble_current_motors(&left, &right);
    int hw = 0;
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < MAX_HW_PADS; i++)
        if (g_pads[i]) {
            hw = 1;
            SDL_RumbleGamepad(g_pads[i], left, right,
                              (left || right) ? 100 : 0);
        }
    pthread_mutex_unlock(&g_pad_mu);
    if (hw && (left || right)) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            w64_log_error("[rumble] re2-wiring-v1 physical-pad rumble left=%u right=%u (phone silent)",
                          left, right);
    }
    return hw ? 0 : amp;
}

/* rumble-v1 init marker into runtime.log (the log the user returns), not
 * just logcat: proves the build, the vibrator and amplitude support. */
JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeRumbleInit(JNIEnv *env, jclass cls,
                                                                             jint present, jint amplitude, jint sdk)
{
    (void)env; (void)cls;
    w64_log_error("[rumble] rumble-v3 heavy-only threshold=128 vibrator=%d amplitude-control=%d sdk=%d poll=25ms sources=xinput+wgi",
                  (int)present, (int)amplitude, (int)sdk);
}

/* touch-gamepad-hide-v1: Java input-device classification into
 * runtime.log (the exported log), not only logcat. Sparse event
 * lines only: start, add/remove/change, resume, focus gained. */
JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeTouchLog(JNIEnv *env, jclass cls, jstring line)
{
    (void)cls;
    if (!line) return;
    const char *s = (*env)->GetStringUTFChars(env, line, NULL);
    if (s) {
        w64_log_error("%s", s);
        (*env)->ReleaseStringUTFChars(env, line, s);
    }
}

JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeKey(JNIEnv *env, jclass cls, jint vk, jboolean down)
{
    (void)env; (void)cls;
    w64_log("[input] nativeKey vk=%#x down=%d", vk, down ? 1 : 0);
    if (vk) w64_user32_key((int)vk, down ? 1 : 0);
}

/* Hybrid touch trackpad / future gyro: coalesced raw mouse deltas into WM_INPUT + DirectInput SysMouse.
 * w64_user32_raw_mouse_coalesced() is atomic/mutex safe across Android UI and guest threads. */
JNIEXPORT void JNICALL Java_com_rottr_android_RottrActivity_nativeMouseDelta(JNIEnv *env, jclass cls, jint dx, jint dy)
{
    (void)env; (void)cls;
    if (dx || dy) w64_user32_raw_mouse_coalesced((int)dx, (int)dy);
}

static int vk_from_scancode(int sc)
{
    if (sc >= 4 && sc <= 29) return 'A' + (sc - 4);
    if (sc >= 30 && sc <= 38) return '1' + (sc - 30);
    if (sc == 39) return '0';
    if (sc >= 58 && sc <= 69) return 0x70 + (sc - 58);
    switch (sc) {
    case 40: return 0x0D; case 41: return 0x1B; case 42: return 0x08; case 43: return 0x09; case 44: return 0x20;
    case 45: return 0xBD; case 46: return 0xBB; case 47: return 0xDB; case 48: return 0xDD; case 49: return 0xDC;
    case 51: return 0xBA; case 52: return 0xDE; case 53: return 0xC0; case 54: return 0xBC; case 55: return 0xBE;
    case 56: return 0xBF; case 57: return 0x14;
    case 73: return 0x2D; case 74: return 0x24; case 75: return 0x21; case 76: return 0x2E; case 77: return 0x23;
    case 78: return 0x22; case 79: return 0x27; case 80: return 0x25; case 81: return 0x28; case 82: return 0x26;
    case 224: case 228: return 0x11;
    case 225: case 229: return 0x10;
    case 226: case 230: return 0x12;
    }
    return 0;
}

static void key(const SDL_KeyboardEvent *k)
{
    int vk = vk_from_scancode(k->scancode);
    if (vk) w64_user32_key(vk, k->type == SDL_EVENT_KEY_DOWN);
}

static void mkdirs(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(buf, 0777); *p = '/'; }
    }
    mkdir(buf, 0777);
}

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(w64_gamedir, sizeof w64_gamedir, "%s", argc > 1 ? argv[1] : "/sdcard/Android/data/com.rottr.android/files/game");
    snprintf(w64_userdir, sizeof w64_userdir, "%s", argc > 2 ? argv[2] : "/sdcard/Android/data/com.rottr.android/files/user");
    mkdir(w64_userdir, 0777);
    { extern void rottr_reg_defaults(void); rottr_reg_defaults(); } /* real registry.dat, now that userdir is known */
    session_init();   /* crash.txt = no-crash for THIS session, before anything can fault */
    /* dxvk-modern-v1: 3.2.1 has no DXVK_STATE_CACHE_PATH (that was
     * 1.9); its shader cache is DXVK_SHADER_CACHE_PATH, set by Java
     * to the versioned per-driver dxvk321 namespace. Log level info
     * because device compatibility ("Found device" / "Skipping:
     * <reason>") is Logger::info in 3.2.1 and must be visible in
     * the exported log on the first device test; hp_dxvk_log
     * forwards the sparse identity/compat/presenter info lines plus
     * warn/error, so gameplay does not flush shader chatter.
     * GPU profiler dropped in this build (it was DXVK-1.9-internal),
     * so no HP_GPU_PROF default and no 1-in-300 hitch. */
#ifdef ROTTR_DXVK19
    setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_LEVEL", "none", 0); /* loggers-off-v1 */
    /* loggers-off-v1: no HP_GPU_PROF default (opt-in only) */
    setenv("HP_DXVK_IMPLICIT_FLUSH", "0", 0);
#else
    setenv("DXVK_SHADER_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_LEVEL", "none", 0); /* loggers-off-v1 */
    setenv("ROTTR_DXVK_EXE_PATH", "ROTTR/ROTTR.exe", 0);
#endif
    int exp_on = getenv("ROTTR_EXP_ENABLED") && !strcmp(getenv("ROTTR_EXP_ENABLED"), "1");
    int mesa_mb = 256;
    if (exp_on) {
        const char *mcb = getenv("ROTTR_MESA_CACHE_MB");
        int v = mcb ? atoi(mcb) : 256;
        if (v == 128 || v == 256 || v == 512) mesa_mb = v;
    }
    {
        const char *mcache_env = getenv("ROTTR_MESA_CACHE_DIR");
        char mcache[1200];
        if (mcache_env && *mcache_env)
            snprintf(mcache, sizeof mcache, "%s", mcache_env);
        else
            snprintf(mcache, sizeof mcache, "%s/mesa_cache", w64_userdir);
        mkdirs(mcache);
        setenv("MESA_SHADER_CACHE_DIR", mcache, 0);
        setenv("XDG_CACHE_HOME", mcache, 0);
        char msz[32];
        snprintf(msz, sizeof msz, "%dM", mesa_mb);
        setenv("MESA_SHADER_CACHE_MAX_SIZE", msz, 0);
    }
    /* HP_DXVK_IMPLICIT_FLUSH was a 1.9 local patch; 3.2.1 dynamic
     * rendering owns its own submission boundaries. */
    {
        char errp[1200];
        snprintf(errp, sizeof errp, "%s/stderr.log", w64_userdir);
        /* Append, never truncate: a second launch in the same export
         * window used to erase the first launch's evidence (2026-12-13
         * log: two launches, only the second one's marker survived). */
        if (freopen(errp, "a", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
    }
    fprintf(stderr, "===== launch =====\n[core] core-only-v1 load-v1 hang-v2 fix=fix-v1 loggers-off-v2 session=%s (invalid semaphore rejected like Windows, full harvest)\n", g_session);
    fflush(stderr);
    /* Boot verbose until first Present (core.c); freeze watchdog stays armed after. */
    {
        static uint8_t altstack[1 << 16];
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
        sigaction(SIGFPE, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
    }
    char logp[1200];
    snprintf(logp, sizeof logp, "%s/runtime.log", w64_userdir);
    /* Append with separator instead of unlink: keep previous launch. */
    { FILE *lf = fopen(logp, "a"); if (lf) { fputs("===== launch =====\n", lf); fclose(lf); } }
    setenv("W64_LOGFILE", logp, 0);
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
    if (chdir(w64_gamedir)) {}

    /* Load selected Vulkan driver (Auto Adreno-6xx Turnip / System / Custom user .zip/.so) BEFORE DXVK init. */
    const char *vk_tmp = getenv("ROTTR_VK_TEMP_DIR");
#ifndef ROTTR_DXVK19
    rottr_dxvk_modern_init();   /* wire both DXVK 3.2.1 libraries before driver selection */
#endif
    rottrLoadCustomVulkanDriver(vk_tmp ? vk_tmp : w64_userdir);
    int is_panvk = (rottrGetVulkanDriverSummary() && strcasestr(rottrGetVulkanDriverSummary(), "panvk"))
                || (rottrGetDetectedGpu() && strcasestr(rottrGetDetectedGpu(), "panvk"));
    if (is_panvk) {
        setenv("ROTTR_PANVK", "1", 1);
        w64_log("[diag] PanVK detected: capping VRAM budget to 1536 MiB, low-RAM textures & 32 MiB DXVK chunks");
    }

    {
        long pages0 = sysconf(_SC_PHYS_PAGES), ps0 = sysconf(_SC_PAGESIZE);
        uint64_t ram0 = (pages0 > 0 && ps0 > 0) ? (uint64_t)pages0 * (uint64_t)ps0 : (8ull << 30);
        unsigned long long ram_mb = (unsigned long long)(ram0 >> 20);
        const char *tier = (ram0 <= ((13ull << 30) / 2)) ? "6gb"
                         : (ram0 <= (9ull << 30)) ? "8gb" : "12gb";
        if (exp_on) {
            const char *rp = getenv("ROTTR_RAM_PROFILE");
            if (rp && (!strcmp(rp, "6gb") || !strcmp(rp, "8gb") || !strcmp(rp, "12gb"))) tier = rp;
        }
        int is_6gb = !strcmp(tier, "6gb");
        int is_8gb = !strcmp(tier, "8gb");
        int vram_mb = is_panvk ? 1536 : is_6gb ? 1536 : is_8gb ? 2048 : 0;
        int shared_mb = vram_mb;
        int comp_threads = is_6gb ? 2 : is_8gb ? 3 : 0;
        int track_pipe = (is_6gb || is_8gb) ? 1 : 0;
        int chunk_mb = is_6gb ? 32 : is_8gb ? 64 : 0;
        const char *tiler_mode = "auto";
        int relaxed_barriers = 0;
        const char *mem_defrag = "auto";
        const char *dxvk_gpl = "auto";
        const char *sampler_af = "auto";
        const char *sampler_lod = "0.0";
        const char *cached_dyn = "off";
        const char *max_lat = "auto";
        int cpu_gpu_sync = (exp_on && getenv("ROTTR_CPU_GPU_SYNC") && !strcmp(getenv("ROTTR_CPU_GPU_SYNC"), "1")) ? 1 : 0;
        const char *tu_algo = (exp_on && getenv("TU_AUTOTUNE_ALGO") && !strcmp(getenv("TU_AUTOTUNE_ALGO"), "profiled")) ? "profiled" : "bandwidth";
        int tu_gmem = (exp_on && getenv("TU_DEBUG") && !strcmp(getenv("TU_DEBUG"), "gmem")) ? 1 : 0;
        const char *tso_mode = (getenv("SE64_JIT_TSO") && (!strcmp(getenv("SE64_JIT_TSO"), "1") || !strcmp(getenv("SE64_JIT_TSO"), "2"))) ? getenv("SE64_JIT_TSO") : "3";
        if (exp_on && !is_panvk) {
            const char *ve = getenv("ROTTR_MAX_VRAM_MB");
            if (ve && strcmp(ve, "auto")) {
                int v = atoi(ve);
                if (v == 1536 || v == 1792 || v == 2048 || v == 2351) { vram_mb = v; shared_mb = v; }
            }
            const char *se = getenv("ROTTR_MAX_SHARED_MB");
            if (se && strcmp(se, "auto")) {
                int v = atoi(se);
                if (v == 1536 || v == 2048 || v == 2304) shared_mb = v;
            }
            const char *ce = getenv("ROTTR_COMPILER_THREADS");
            if (ce && strcmp(ce, "auto")) {
                int v = atoi(ce);
                if (v == 2 || v == 3 || v == 4) comp_threads = v;
            }
            const char *te = getenv("ROTTR_TRACK_PIPELINE_LIFETIME");
            if (te && (!strcmp(te, "0") || !strcmp(te, "1"))) track_pipe = atoi(te);
            const char *ke = getenv("ROTTR_CHUNK_MB");
            if (ke && strcmp(ke, "auto")) {
                int v = atoi(ke);
                if (v == 32 || v == 64 || v == 128) chunk_mb = v;
            }
            const char *tm = getenv("ROTTR_TILER_MODE");
            if (tm && (!strcmp(tm, "on") || !strcmp(tm, "off"))) tiler_mode = tm;
            const char *rb = getenv("ROTTR_RELAXED_BARRIERS");
            if (rb && !strcmp(rb, "1")) relaxed_barriers = 1;
            const char *md = getenv("ROTTR_MEM_DEFRAG");
            if (md && (!strcmp(md, "on") || !strcmp(md, "off"))) mem_defrag = md;
            const char *ge = getenv("ROTTR_DXVK_GPL");
            if (ge && (!strcmp(ge, "on") || !strcmp(ge, "off"))) dxvk_gpl = ge;
            const char *af = getenv("ROTTR_SAMPLER_AF");
            if (af && (!strcmp(af, "4") || !strcmp(af, "8") || !strcmp(af, "16"))) sampler_af = af;
            const char *ld = getenv("ROTTR_SAMPLER_LOD");
            if (ld && (!strcmp(ld, "-0.5") || !strcmp(ld, "0.5") || !strcmp(ld, "1.0"))) sampler_lod = ld;
            const char *cd = getenv("ROTTR_CACHED_DYN");
            if (cd && (!strcmp(cd, "c") || !strcmp(cd, "cv") || !strcmp(cd, "cvi"))) cached_dyn = cd;
            const char *ml = getenv("ROTTR_MAX_FRAME_LATENCY");
            if (ml && (!strcmp(ml, "1") || !strcmp(ml, "2"))) max_lat = ml;
        }
        if (chunk_mb > 0) {
            char cbuf[16];
            snprintf(cbuf, sizeof cbuf, "%d", chunk_mb);
            setenv("HP_DXVK_CHUNK_MB", cbuf, 0); /* env-overridable; read by DXVK 1.9 & 3.2.1 */
        }
        int log_rt = (exp_on && getenv("ROTTR_LOG_RT") && !strcmp(getenv("ROTTR_LOG_RT"), "1")) ? 1 : 0;
        if (!getenv("DXVK_CONFIG_FILE")) {
            char confp[1200];
            snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
            FILE *cf = fopen(confp, "w");
            if (cf) {
                /* Phase 1A/1B: RAM-tiered memory caps, compiler threads & DXVK 3.2.1 options.
                 * Rewritten every launch so stale entries never linger. */
                if (vram_mb > 0) fprintf(cf, "dxgi.maxDeviceMemory = %d\n", vram_mb);
                if (shared_mb > 0) fprintf(cf, "dxgi.maxSharedMemory = %d\n", shared_mb);
                if (comp_threads > 0) fprintf(cf, "dxvk.numCompilerThreads = %d\n", comp_threads);
                if (track_pipe) fprintf(cf, "dxvk.trackPipelineLifetime = True\n");
                if (strcmp(tiler_mode, "auto"))
                    fprintf(cf, "dxvk.tilerMode = %s\n", !strcmp(tiler_mode, "on") ? "True" : "False");
                if (relaxed_barriers)
                    fprintf(cf, "d3d11.relaxedGraphicsBarriers = True\n");
                if (strcmp(mem_defrag, "auto"))
                    fprintf(cf, "dxvk.enableMemoryDefrag = %s\n", !strcmp(mem_defrag, "on") ? "True" : "False");
                if (strcmp(dxvk_gpl, "auto"))
                    fprintf(cf, "dxvk.enableGraphicsPipelineLibrary = %s\n", !strcmp(dxvk_gpl, "on") ? "True" : "False");
                if (strcmp(sampler_af, "auto"))
                    fprintf(cf, "d3d11.samplerAnisotropy = %s\n", sampler_af);
                if (strcmp(sampler_lod, "0.0"))
                    fprintf(cf, "d3d11.samplerLodBias = %s\n", sampler_lod);
                if (strcmp(cached_dyn, "off"))
                    fprintf(cf, "d3d11.cachedDynamicResources = %s\n", cached_dyn);
                if (strcmp(max_lat, "auto"))
                    fprintf(cf, "dxgi.maxFrameLatency = %s\n", max_lat);
                fclose(cf);
                setenv("DXVK_CONFIG_FILE", confp, 0);
            }
        }
        w64_log_always("[mem] ram-mb=%llu tier=%s exp=%d vram-mb=%d shared-mb=%d compiler-threads=%d track-pipe=%d mesa-cache-mb=%d log-rt=%d chunk-mb=%d tiler=%s relaxed-barriers=%d defrag=%s gpl=%s af=%s lod=%s cdyn=%s tu-algo=%s tu-gmem=%d tso=%s lat=%s adpf=%d",
                       ram_mb, tier, exp_on, vram_mb, shared_mb, comp_threads, track_pipe, mesa_mb, log_rt, chunk_mb, tiler_mode, relaxed_barriers, mem_defrag, dxvk_gpl, sampler_af, sampler_lod, cached_dyn, tu_algo, tu_gmem, tso_mode, max_lat, cpu_gpu_sync);
    }

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { w64_log("[android] SDL_Init: %s", SDL_GetError()); return 1; }
    g_win = SDL_CreateWindow("Rise of the Tomb Raider", 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!g_win) { w64_log("[android] SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    SDL_GetWindowSizeInPixels(g_win, &g_sw, &g_sh);
    const char *rs = getenv("W64_RENDER_SIZE");
    if (rs) sscanf(rs, "%dx%d", &g_sw, &g_sh);
    if (g_sw < g_sh) { int t = g_sw; g_sw = g_sh; g_sh = t; }
    const char *fps_env = getenv("W64_FPS_CAP");
    int fps_cap = fps_env ? atoi(fps_env) : 60;
    if (fps_cap != 30 && fps_cap != 40 && fps_cap != 60 && fps_cap != 90 && fps_cap != 120) fps_cap = 60;
    const char *preset = getenv("W64_GFX_PRESET");
    if (!preset || !*preset) preset = "balanced";
    w64_user32_set_screen(g_sw, g_sh);
    hp_wsi_set_screen((uint32_t)g_sw, (uint32_t)g_sh);
    char scr[32];
    snprintf(scr, sizeof scr, "%dx%d", g_sw, g_sh);
    setenv("W64_SCREEN", scr, 1);
    { extern void w64_reg_dump_game(const char *); w64_reg_dump_game("boot"); }
    { extern void rottr_purge_forced_gfx(void); rottr_purge_forced_gfx(); }
    { extern void rottr_apply_gfx_preset(const char *, int, int); rottr_apply_gfx_preset(preset, g_sw, g_sh); } /* gfx-real-v1 */
    { extern void w64_seed_profile(void); w64_seed_profile(); }
    /* Continue/New Game freeze fix: scan the FUSE saves dir for Steam
     * RemoteStorage NOW, on a worker thread, long before the menu can be
     * clicked. #18/#19 at click time are memory lookups. */
    w64_log_error("[saves] saves=private-v1 dir=%s", getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    { extern void w64_remote_storage_prewarm(const char *); w64_remote_storage_prewarm("native-start"); }

    /* Self-describing startup diagnostic header (also persisted for 1-Tap Copy Log). */
    /* fix-v1: one always-emitted session line (the w64_log diag lines below
     * vanish under W64_LOG=0), so every exported log names its build batch,
     * session, render size, cap, CPU count and driver. */
    w64_log_error("[diag] fix=fix-v1 session=%s render=%dx%d preset=%s cap=%d cpus=%ld gpu=%s driver=%s",
                  g_session, g_sw, g_sh, preset, fps_cap, sysconf(_SC_NPROCESSORS_ONLN),
                  rottrGetDetectedGpu() ? rottrGetDetectedGpu() : "?",
                  rottrGetVulkanDriverSummary() ? rottrGetVulkanDriverSummary() : "?");
    w64_log("[diag] GPU: %s", rottrGetDetectedGpu());
    w64_log("[diag] %s", rottrGetVulkanDriverSummary());
    w64_log("[diag] Render: %dx%d | Preset: %s | FPS cap: %d | AOT cache: rottrjit-v6", g_sw, g_sh, preset, fps_cap);
    w64_log("[diag] Game: %s | User: %s | Saves: %s", w64_gamedir, w64_userdir,
            getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    {
        char diagp[1200];
        snprintf(diagp, sizeof diagp, "%s/last_diag.txt", w64_userdir);
        FILE *df = fopen(diagp, "w");
        if (df) {
            fprintf(df, "GPU: %s\n%s\nRender: %dx%d | Preset: %s | FPS: %d | AOT cache: rottrjit-v6 | fix=fix-v1 session=%s\n",
                    rottrGetDetectedGpu(), rottrGetVulkanDriverSummary(), g_sw, g_sh, preset, fps_cap, g_session);
            fclose(df);
        }
    }
    attach_surface();
    SDL_AddEventWatch(app_lifecycle_watch, NULL);
    pad_publish();

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, NULL)) { w64_log("[android] pthread_create failed"); return 1; }

    for (;;) {
        SDL_Event e;
        if (!SDL_WaitEvent(&e)) break;
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            key(&e.key);
            break;
        case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            gamepad_event(&e);
            break;
        case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: case SDL_EVENT_MOUSE_WHEEL:
            mouse_event(&e);
            break;
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_EXPOSED:
            if (!hp_wsi_has_window()) {
                attach_surface();
                if (hp_wsi_has_window()) {
                    w64_set_backgrounded(0);   /* resume without DID_ENTER_FOREGROUND */
                    hp_wsi_pause(0, 0);
                    w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
                }
            }
            break;
        case SDL_EVENT_TERMINATING:
        case SDL_EVENT_QUIT:
            w64_shutdown(0);
            break;
        default:
            break;
        }
    }
    return 0;
}
