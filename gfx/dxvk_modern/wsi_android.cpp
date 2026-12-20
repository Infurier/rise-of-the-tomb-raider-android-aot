// wsi_android.cpp - DXVK 3.2.1 Android WSI backend for ROTTR.
//
// Copied into the fetched DXVK tree by tools/build_dxvk_android.sh
// as src/wsi/android/wsi_android.cpp. Adapted from this repo's
// earlier 3.2.1 backend (1fa8436, CI-built, never device-loaded),
// but with the lifecycle the proven DXVK-Native 1.9 hp_wsi.cpp had,
// which that first version lacked:
//   - the ANativeWindow is owned/acquired/released by libmain
//     (gfx/dxvk_modern/hp_platform.cpp) and read through the host
//     callback table, so both DXVK libraries see the same window;
//   - buffer geometry is fixed to the render size by libmain, and
//     resizeWindow really applies ANativeWindow_setBuffersGeometry;
//   - one monitor, 0x10001 (the same HMONITOR as runtime user32.c,
//     so the game can pair the DXGI output with MonitorFromWindow),
//     modes from w64_user32_mode (the EnumDisplaySettings list),
//     refresh from W64_FPS_CAP;
//   - the guest HWND is only a token (stable for the life of the
//     process, libmain side); any non-null HWND is "the" window,
//     because the runtime has exactly one surface.
// Surface recreation after pause/resume is driven by the surface
// generation check patched into dxvk_presenter.cpp.
#if defined(DXVK_WSI_ANDROID)

// DXVK's vulkan_loader.h always expects the Win32 surface types;
// define both platforms (native windows.h supplies HWND/HINSTANCE).
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include "../wsi_platform.h"
#include "../../util/rottr_dxvk_host.h"

#include <android/native_window.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

const RottrDxvkHost* host() { return rottr_dxvk_host(); }

HMONITOR monitor() {
  return reinterpret_cast<HMONITOR>(uintptr_t{0x10001});
}

uint32_t refresh() {
  const char* e = std::getenv("W64_FPS_CAP");
  int v = e ? std::atoi(e) : 60;
  return (v == 30 || v == 40 || v == 60 || v == 90 || v == 120) ? uint32_t(v) : 60u;
}

void screen(uint32_t* w, uint32_t* h) {
  *w = 1280;
  *h = 720;
  if (const RottrDxvkHost* p = host(); p && p->screen) p->screen(w, h);
}

}  // namespace

namespace dxvk::wsi {

class AndroidWsiDriver final : public WsiDriver {
 public:
  std::vector<const char*> getInstanceExtensions() override {
    return {VK_KHR_SURFACE_EXTENSION_NAME,
            VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
  }

  HMONITOR getDefaultMonitor() override { return monitor(); }
  HMONITOR enumMonitors(uint32_t index) override {
    return index ? nullptr : monitor();
  }
  HMONITOR enumMonitors(const LUID*[], uint32_t,
                        uint32_t index) override {
    return enumMonitors(index);
  }
  bool getDisplayName(HMONITOR h, WCHAR (&Name)[32]) override {
    if (h != monitor()) return false;
    const wchar_t d[] = L"\\\\.\\DISPLAY1";
    std::fill(std::begin(Name), std::end(Name), WCHAR(0));
    std::copy(std::begin(d), std::end(d), Name);
    return true;
  }
  bool getDesktopCoordinates(HMONITOR h, RECT* r) override {
    if (h != monitor() || !r) return false;
    uint32_t w, hh;
    screen(&w, &hh);
    *r = {0, 0, LONG(w), LONG(hh)};
    return true;
  }
  bool getDisplayMode(HMONITOR h, uint32_t i, WsiMode* m) override {
    if (h != monitor() || !m) return false;
    const RottrDxvkHost* p = host();
    int w = 0, hh = 0;
    if (!p || !p->mode || !p->mode(int(i), &w, &hh)) return false;
    *m = {uint32_t(w), uint32_t(hh), {refresh(), 1}, 32, false};
    return true;
  }
  bool getCurrentDisplayMode(HMONITOR h, WsiMode* m) override {
    if (h != monitor() || !m) return false;
    uint32_t w, hh;
    screen(&w, &hh);
    *m = {w, hh, {refresh(), 1}, 32, false};
    return true;
  }
  bool getDesktopDisplayMode(HMONITOR h, WsiMode* m) override {
    return getCurrentDisplayMode(h, m);
  }
  WsiEdidData getMonitorEdid(HMONITOR) override { return {}; }

  void getWindowSize(HWND window, uint32_t* w, uint32_t* h) override {
    uint32_t ww = 0, hh = 0;
    const RottrDxvkHost* p = host();
    if (window && p && p->window_size) p->window_size(&ww, &hh);
    if (w) *w = ww;
    if (h) *h = hh;
  }
  void resizeWindow(HWND window, DxvkWindowState*, uint32_t w,
                    uint32_t h) override {
    const RottrDxvkHost* p = host();
    int applied = (window && p && p->resize) ? p->resize(w, h) : 0;
    // fix-v1 parity: actual ANativeWindow buffer geometry DXVK asked
    // for, sparse and always emitted, so the render size is proven
    // by the log and not assumed.
    if (p && p->runtime_log) {
      char line[128];
      std::snprintf(line, sizeof line,
                    "[wsi] resizeWindow %ux%u applied=%d", w, h,
                    applied);
      p->runtime_log(line);
    }
  }
  bool setWindowMode(HMONITOR h, HWND window, DxvkWindowState*,
                     const WsiMode&) override {
    return h == monitor() && isWindow(window);
  }
  bool enterFullscreenMode(HMONITOR h, HWND window, DxvkWindowState*,
                           bool) override {
    return h == monitor() && isWindow(window);
  }
  bool leaveFullscreenMode(HWND window, DxvkWindowState*) override {
    return isWindow(window);
  }
  void saveWindowState(HWND, DxvkWindowState*, bool) override {}
  void restoreWindowState(HWND, DxvkWindowState*, bool) override {}
  bool restoreDisplayMode() override { return true; }
  HMONITOR getWindowMonitor(HWND window) override {
    return isWindow(window) ? monitor() : nullptr;
  }
  bool isWindow(HWND window) override {
    const RottrDxvkHost* p = host();
    return window != nullptr && p && p->has_window && p->has_window();
  }
  bool isMinimized(HWND) override { return false; }
  bool isOccluded(HWND) override { return false; }
  void updateFullscreenWindow(HMONITOR, HWND, bool) override {}

  VkResult createSurface(HWND, PFN_vkGetInstanceProcAddr pfn,
                         VkInstance instance,
                         VkSurfaceKHR* pSurface) override {
    const RottrDxvkHost* p = host();
    void* window = (p && p->native_window) ? p->native_window()
                                           : nullptr;
    if (!window) return VK_ERROR_SURFACE_LOST_KHR;
    auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
        pfn(instance, "vkCreateAndroidSurfaceKHR"));
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkAndroidSurfaceCreateInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    info.window = reinterpret_cast<ANativeWindow*>(window);
    return create(instance, &info, nullptr, pSurface);
  }
};

static bool createAndroidWsiDriver(WsiDriver** driver) {
  *driver = new AndroidWsiDriver();
  return true;
}

WsiBootstrap AndroidWSI = {"Android", createAndroidWsiDriver};

}  // namespace dxvk::wsi

#endif  // DXVK_WSI_ANDROID
