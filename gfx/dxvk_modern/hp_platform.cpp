// hp_platform.cpp - Android platform state + modern DXVK wiring
// (libmain side).
//
// The ANativeWindow lifecycle and present gate are the proven
// DXVK-Native 1.9 hp_wsi.cpp code, unchanged in behaviour:
// acquire/release, render-size buffer geometry, surface generation
// on every window change, a stable fake HWND token for the life of
// the process, and a Present gate that waits while paused or
// surface-less. What changed is only who consumes it: instead of
// DXVK code statically linked into libmain, the DXVK 3.2.1 shared
// libraries read this state through the RottrDxvkHost callback
// table (rottr_dxvk_host.h), registered into BOTH libdxvk_dxgi.so
// and libdxvk_d3d11.so because upstream statically links its core
// into each. The custom-driver vkGetInstanceProcAddr from
// android/native/vk_driver.cpp is forwarded to both the same way.
#include "rottr_dxvk_host.h"

#include <android/native_window.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>

extern "C" {
void w64_log_error(const char* fmt, ...);
void hp_dxvk_log(int level, const char* line);
void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);
void hp_dxvk_sem_release(void* h);
void hp_dxvk_event_set(void* h);
void hp_dxvk_handle_close(void* h);
uint64_t w64_qpc(void);
void w64_native_ranges_init(void);  // runtime/src/native_call.c COM bridge ranges
int w64_user32_mode(int i, int* w, int* h);
// Addresses only: dladdr on these finds each DXVK library exactly
// as the linker loaded it (APK path included), no soname hunting.
void D3D11CreateDevice(void);
void CreateDXGIFactory1(void);
}

// ---- Win-FG GIPA trampoline (winfg-v1) ---------------------------
// gfx/winfg/winfg_presenter.cpp, compiled into libmain and libmain19:
//   extern "C" PFN_vkVoidFunction rottr_winfg_gipa(
//       void* real_gipa, VkInstance inst, const char* name);
// PFN_vkVoidFunction is void (*)() and VkInstance a dispatchable
// handle pointer, so the opaque spelling is the same ABI without
// dragging Vulkan headers into this file. Off is a pure pass-through
// inside rottr_winfg_gipa itself.
using VkVoidFn = void (*)();
extern "C" VkVoidFn rottr_winfg_gipa(void* real_gipa, void* inst,
                                     const char* name);
// System loader entry (libmain links libvulkan): the raw default, so
// System/Auto also goes through the trampoline instead of upstream
// loading bypassing it.
extern "C" VkVoidFn vkGetInstanceProcAddr(void* inst, const char* name);

namespace {
std::mutex g_mu;
uint32_t g_screen_w = 1280, g_screen_h = 720;
uint32_t g_buf_w = 0, g_buf_h = 0;
void* g_handle = nullptr;
uintptr_t g_generation = 0x1000;
ANativeWindow* g_window = nullptr;
bool g_screen_fixed = false;
std::atomic<uint64_t> g_surface_gen{0};

std::mutex g_gate_mu;
std::condition_variable g_gate_cv;
bool g_paused = false, g_presenting = false;
bool target_now() {
  std::lock_guard<std::mutex> l(g_mu);
  return g_window != nullptr;
}
// upscale-v1: only the surface geometry is panel-sized. Java sets
// ROTTR_SURFACE_SIZE (and setFixedSize) when an upscaler is on; the
// game screen, DXGI modes and window size stay internal. Off/unset is
// the exact stock behaviour.
bool surface_size(uint32_t* w, uint32_t* h) {
  const char* e = std::getenv("ROTTR_SURFACE_SIZE");
  unsigned sw = 0, sh = 0;
  if (!e || std::sscanf(e, "%ux%u", &sw, &sh) != 2 || !sw || !sh)
    return false;
  *w = sw; *h = sh;
  return true;
}
void notify_gate() {
  std::lock_guard<std::mutex> l(g_gate_mu);
  g_gate_cv.notify_all();
}
// Opt-in SurfaceFlinger frame-rate hint (API 30+, dynamically resolved).
// FIXED_SOURCE when capped (30/40/60/90/120), 0.0f / DEFAULT when uncapped.
void apply_surface_frame_rate(ANativeWindow* win) {
  if (!win) return;
  const char* sync_e = std::getenv("ROTTR_CPU_GPU_SYNC");
  if (!sync_e || std::atoi(sync_e) != 1) return;
  using SetRateFn = int32_t (*)(ANativeWindow*, float, int8_t);
  static SetRateFn fn = nullptr;
  static bool looked_up = false;
  if (!looked_up) {
    looked_up = true;
    fn = reinterpret_cast<SetRateFn>(dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate"));
  }
  if (!fn) return;
  const char* e = std::getenv("W64_FPS_CAP");
  int cap = (e && *e) ? std::atoi(e) : 0;
  float rate = (cap == 30 || cap == 40 || cap == 60 || cap == 90 || cap == 120) ? float(cap) : 0.0f;
  int8_t compat = (rate > 0.0f) ? 1 /* FIXED_SOURCE */ : 0 /* DEFAULT */;
  int32_t rc = fn(win, rate, compat);
  static bool logged = false;
  if (!logged) {
    logged = true;
    w64_log_error("[adpf] ANativeWindow_setFrameRate(%.1f, compat=%d) -> %d", rate, int(compat), int(rc));
  }
}
}  // namespace

extern "C" {

void hp_wsi_get_screen(uint32_t* w, uint32_t* h) {
  std::lock_guard<std::mutex> l(g_mu);
  if (w) *w = g_screen_w;
  if (h) *h = g_screen_h;
}
void* hp_wsi_window_handle(void) {
  std::lock_guard<std::mutex> l(g_mu);
  return g_handle;
}
uint64_t hp_wsi_surface_gen(void) {
  return g_surface_gen.load(std::memory_order_acquire);
}
int hp_wsi_has_window(void) {
  std::lock_guard<std::mutex> l(g_mu);
  return g_window != nullptr;
}
// The game's screen (render size): DXGI's output modes and the
// window size come from it, and the surface buffers are given that
// size. Without it the surface could still report the display size
// when the game starts, and the game then rendered into part of a
// bigger back buffer.
void hp_wsi_set_screen(uint32_t w, uint32_t h) {
  std::lock_guard<std::mutex> l(g_mu);
  g_screen_w = w;
  g_screen_h = h;
  g_screen_fixed = true;
  uint32_t gw = w, gh = h;
  surface_size(&gw, &gh);  // upscale-v1 panel surface, internal screen
  if (g_window)
    ANativeWindow_setBuffersGeometry(g_window, (int32_t)gw, (int32_t)gh, 0);
}
void* hp_wsi_set_window(ANativeWindow* window) {
  {
    std::lock_guard<std::mutex> l(g_mu);
    if (window == g_window) return g_handle;
    if (window) {
      ANativeWindow_acquire(window);
      if (g_screen_fixed) {
        uint32_t gw = g_screen_w, gh = g_screen_h;
        surface_size(&gw, &gh);
        ANativeWindow_setBuffersGeometry(window, (int32_t)gw, (int32_t)gh, 0);
      }
      else {
        g_screen_w = (uint32_t)ANativeWindow_getWidth(window);
        g_screen_h = (uint32_t)ANativeWindow_getHeight(window);
      }
      apply_surface_frame_rate(window);
    }
    if (g_window) ANativeWindow_release(g_window);
    g_window = window;
    g_buf_w = g_buf_h = 0;
    g_surface_gen.fetch_add(1, std::memory_order_release);
    // The HWND token stays the same for the life of the process: the
    // swap chain keeps it, and a new surface after a pause must
    // still be "its" window.
    if (window && !g_handle)
      g_handle = reinterpret_cast<void*>(++g_generation);
  }
  if (window) notify_gate();
  return g_handle;
}

// ---- present gate --------------------------------------------------
// While the app is paused or has no surface, the game's Present
// call waits here (with the machine lock released by the caller)
// instead of presenting to a window that is going away.
// hp_wsi_pause(1, ms) returns once no Present is in flight, or
// after ms milliseconds.
void hp_wsi_present_begin(void) {
  std::unique_lock<std::mutex> l(g_gate_mu);
  while (g_paused || !target_now())
    g_gate_cv.wait_for(l, std::chrono::milliseconds(100));
  g_presenting = true;
}
void hp_wsi_present_end(void) {
  std::lock_guard<std::mutex> l(g_gate_mu);
  g_presenting = false;
  g_gate_cv.notify_all();
}
void hp_wsi_pause(int paused, int wait_ms) {
  std::unique_lock<std::mutex> l(g_gate_mu);
  g_paused = paused != 0;
  g_gate_cv.notify_all();
  if (paused && wait_ms > 0)
    g_gate_cv.wait_for(l, std::chrono::milliseconds(wait_ms),
                       [] { return !g_presenting; });
}

}  // extern "C"

namespace {

void cb_runtime_log(const char* line) { w64_log_error("%s", line); }
void* cb_native_window() {
  std::lock_guard<std::mutex> l(g_mu);
  return g_window;
}
void cb_window_size(uint32_t* w, uint32_t* h) {
  std::lock_guard<std::mutex> l(g_mu);
  bool ok = g_window != nullptr;
  if (w) *w = ok ? (g_buf_w ? g_buf_w : g_screen_w) : 0;
  if (h) *h = ok ? (g_buf_h ? g_buf_h : g_screen_h) : 0;
}
int cb_resize(uint32_t w, uint32_t h) {
  std::lock_guard<std::mutex> l(g_mu);
  // upscale-v1: DXVK asks for the internal size; record it (the window
  // size stays internal) but re-apply the panel surface geometry.
  uint32_t gw = w, gh = h;
  surface_size(&gw, &gh);
  if (g_window && ANativeWindow_setBuffersGeometry(
                      g_window, (int32_t)gw, (int32_t)gh, 0) == 0) {
    g_buf_w = w;
    g_buf_h = h;
    return 1;
  }
  return 0;
}

const RottrDxvkHost kHost = {
    1,          hp_dxvk_log,   cb_runtime_log, cb_native_window,
    hp_wsi_has_window, hp_wsi_surface_gen, hp_wsi_get_screen,
    cb_window_size,    cb_resize,     w64_user32_mode,
    hp_dxvk_sem_create, hp_dxvk_sem_release, hp_dxvk_event_set,
    hp_dxvk_handle_close, w64_qpc,
};

struct DxvkLib {
  const char* name;
  void* entry;  // a symbol libmain is DT_NEEDED-linked against
  void (*set_gipa)(void*);
  int registered;
};
DxvkLib g_libs[] = {
    {"libdxvk_dxgi.so", (void*)&CreateDXGIFactory1, nullptr, 0},
    {"libdxvk_d3d11.so", (void*)&D3D11CreateDevice, nullptr, 0},
};
int g_init_done = 0;

// Raw driver entry point under the trampoline: system
// vkGetInstanceProcAddr until vk_driver.cpp proves a custom/Turnip
// driver and dxvkAndroidSetInstanceProcAddr swaps it. Atomic because
// the trampoline is registered into both DXVK libraries before driver
// selection; no DXVK Vulkan call runs in between, so the hook first
// captures the final raw entry.
std::atomic<void*> g_raw_gipa{
    reinterpret_cast<void*>(&vkGetInstanceProcAddr)};

VkVoidFn winfg_gipa_trampoline(void* inst, const char* name) {
  return rottr_winfg_gipa(g_raw_gipa.load(std::memory_order_acquire),
                          inst, name);
}

void* open_lib(DxvkLib& lib) {
  Dl_info info{};
  if (dladdr(lib.entry, &info) && info.dli_fname) {
    if (void* h = dlopen(info.dli_fname, RTLD_NOW | RTLD_LOCAL))
      return h;
  }
  return dlopen(lib.name, RTLD_NOW | RTLD_LOCAL);
}

}  // namespace

extern "C" void rottr_dxvk_modern_init(void) {
  if (g_init_done) return;
  g_init_done = 1;
  // dxvk-modern-v2: register libmain + both DXVK libraries with
  // the guest COM bridge before anything can hand the guest a
  // DXVK interface pointer (CI #36 crashed on the first one).
  w64_native_ranges_init();
  setenv("DXVK_WSI_DRIVER", "Android", 0);
  int ok = 0;
  for (DxvkLib& lib : g_libs) {
    void* h = open_lib(lib);
    auto reg = h ? (void (*)(const RottrDxvkHost*))dlsym(
                       h, "rottr_dxvk_register_host")
                 : nullptr;
    lib.set_gipa = h ? (void (*)(void*))dlsym(
                           h, "rottr_dxvk_set_instance_proc_addr")
                     : nullptr;
    if (reg && lib.set_gipa) {
      reg(&kHost);
      // Always the trampoline, never a raw driver entry: upstream's
      // loader then uses it for System and custom drivers alike, and
      // dxvkAndroidSetInstanceProcAddr only swaps the raw underneath.
      // Same trampoline in both libraries, so the two static DXVK
      // cores share one Win-FG state in libmain.
      lib.set_gipa(reinterpret_cast<void*>(&winfg_gipa_trampoline));
      lib.registered = 1;
      ok++;
    } else {
      // Loud, never a silent no-op: without this the WSI has no
      // window and DXVK would fail later with no named cause.
      w64_log_error(
          "[dxvk] dxvk-modern-v1 FAILED to wire %s (handle=%p "
          "register=%p gipa=%p err=%s)",
          lib.name, h, (void*)reg, (void*)lib.set_gipa,
          dlerror() ? dlerror() : "?");
    }
  }
  w64_log_error(
      "[dxvk] dxvk-modern-v2 DXVK 3.2.1 libs-wired=%d/2 "
      "cutscene=missing gpu-profiler=dropped cache=dxvk321",
      ok);
}

// android/native/vk_driver.cpp: custom/Turnip driver entry point.
// Upstream DXVK's loader only tries libvulkan.so, so a proven
// adrenotools vkGetInstanceProcAddr becomes the raw entry under the
// Win-FG trampoline both libraries already hold; System (or a failed
// custom probe) never calls this and the raw stays the system entry.
extern "C" void dxvkAndroidSetInstanceProcAddr(void* entry) {
  if (!entry) return;
  g_raw_gipa.store(entry, std::memory_order_release);
  rottr_dxvk_modern_init();  // no-op when android_main.c already wired it
  int n = 0;
  for (DxvkLib& lib : g_libs)
    if (lib.set_gipa) {
      lib.set_gipa(reinterpret_cast<void*>(&winfg_gipa_trampoline));
      n++;
    }
  w64_log_error("[dxvk] winfg-v1 custom-driver gipa under trampoline in "
                "%d/2 libraries",
                n);
}
