// DXVK-Native Android WSI backend (ROTTR AOT port).
//
// Copied into the pinned DXVK tree by tools/build_dxvk_android.sh
// as src/wsi/android/wsi_android.cpp. HWND is the guest window
// token from the HLE layer, not an ANativeWindow, so the launcher
// hands the real ANativeWindow to rottr_dxvk_set_native_window()
// (resolved by the DXVK bridge after dlopen) before the game
// creates its swapchain. Display mode comes from the launcher via
// ROTTR_DISPLAY_WIDTH/HEIGHT/REFRESH env, defaulting to
// 1920x1080@60; the panel is the only monitor.
#if defined(DXVK_WSI_ANDROID)

// DXVK's vulkan_loader.h always expects the Win32 surface types;
// define both platforms (native windows.h supplies HWND/HINSTANCE).
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include "../wsi_platform.h"

#include <android/native_window.h>
#include <cstdlib>
#include <cstring>

namespace {

ANativeWindow* g_native_window = nullptr;

uint32_t env_u32(const char* name, uint32_t fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    long parsed = std::strtol(value, nullptr, 10);
    return parsed > 0 ? uint32_t(parsed) : fallback;
}

}  // namespace

extern "C" void rottr_dxvk_set_native_window(void* window) {
    g_native_window = reinterpret_cast<ANativeWindow*>(window);
}

namespace dxvk::wsi {

class AndroidWsiDriver final : public WsiDriver {
  public:
    std::vector<const char*> getInstanceExtensions() override {
        return {VK_KHR_SURFACE_EXTENSION_NAME,
                VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    }

    HMONITOR getDefaultMonitor() override {
        return reinterpret_cast<HMONITOR>(uintptr_t(1));
    }
    HMONITOR enumMonitors(uint32_t index) override {
        return index == 0 ? getDefaultMonitor() : nullptr;
    }
    HMONITOR enumMonitors(const LUID*[], uint32_t,
                          uint32_t index) override {
        return enumMonitors(index);
    }
    bool getDisplayName(HMONITOR, WCHAR (&Name)[32]) override {
        const char* name = "\\\\.\\DISPLAY1";
        for (size_t i = 0; i < 32; ++i)
            Name[i] = name[i] ? WCHAR(name[i]) : 0;
        return true;
    }
    bool getDesktopCoordinates(HMONITOR, RECT* pRect) override {
        if (!pRect) return false;
        pRect->left = 0;
        pRect->top = 0;
        pRect->right = LONG(display_width());
        pRect->bottom = LONG(display_height());
        return true;
    }
    bool getDisplayMode(HMONITOR, uint32_t modeNumber,
                        WsiMode* pMode) override {
        if (modeNumber != 0 || !pMode) return false;
        *pMode = current_mode();
        return true;
    }
    bool getCurrentDisplayMode(HMONITOR, WsiMode* pMode) override {
        if (!pMode) return false;
        *pMode = current_mode();
        return true;
    }
    bool getDesktopDisplayMode(HMONITOR, WsiMode* pMode) override {
        return getCurrentDisplayMode(nullptr, pMode);
    }
    WsiEdidData getMonitorEdid(HMONITOR) override { return {}; }

    void getWindowSize(HWND, uint32_t* pWidth,
                       uint32_t* pHeight) override {
        uint32_t width = display_width();
        uint32_t height = display_height();
        if (g_native_window) {
            int32_t w = ANativeWindow_getWidth(g_native_window);
            int32_t h = ANativeWindow_getHeight(g_native_window);
            if (w > 0) width = uint32_t(w);
            if (h > 0) height = uint32_t(h);
        }
        if (pWidth) *pWidth = width;
        if (pHeight) *pHeight = height;
    }
    void resizeWindow(HWND, DxvkWindowState*, uint32_t,
                      uint32_t) override {
        // The Android surface size is owned by the launcher;
        // swapchain recreation handles the new extent.
    }
    bool setWindowMode(HMONITOR, HWND, DxvkWindowState*,
                       const WsiMode&) override {
        return true;  // fullscreen panel, mode is fixed
    }
    bool enterFullscreenMode(HMONITOR, HWND, DxvkWindowState*,
                             bool) override {
        return true;
    }
    bool leaveFullscreenMode(HWND, DxvkWindowState*) override {
        return true;
    }
    void saveWindowState(HWND, DxvkWindowState*, bool) override {
        // DXVK 3.x WSI: Android surface state is launcher-owned.
    }
    void restoreWindowState(HWND, DxvkWindowState*, bool) override {
    }
    bool restoreDisplayMode() override { return true; }
    HMONITOR getWindowMonitor(HWND) override {
        return getDefaultMonitor();
    }
    bool isWindow(HWND) override { return g_native_window != nullptr; }
    bool isMinimized(HWND) override { return false; }
    bool isOccluded(HWND) override { return false; }
    void updateFullscreenWindow(HMONITOR, HWND, bool) override {}

    VkResult createSurface(HWND,
                           PFN_vkGetInstanceProcAddr pfn,
                           VkInstance instance,
                           VkSurfaceKHR* pSurface) override {
        if (!g_native_window) return VK_ERROR_INITIALIZATION_FAILED;
        auto create = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
            pfn(instance, "vkCreateAndroidSurfaceKHR"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkAndroidSurfaceCreateInfoKHR info = {};
        info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        info.window = g_native_window;
        return create(instance, &info, nullptr, pSurface);
    }

  private:
    uint32_t display_width() const {
        return env_u32("ROTTR_DISPLAY_WIDTH", 1920);
    }
    uint32_t display_height() const {
        return env_u32("ROTTR_DISPLAY_HEIGHT", 1080);
    }
    WsiMode current_mode() const {
        WsiMode mode = {};
        mode.width = display_width();
        mode.height = display_height();
        mode.refreshRate = {env_u32("ROTTR_DISPLAY_REFRESH", 60), 1};
        mode.bitsPerPixel = 32;
        mode.interlaced = false;
        return mode;
    }
};

static bool createAndroidWsiDriver(WsiDriver** driver) {
    *driver = new AndroidWsiDriver();
    return true;
}

WsiBootstrap AndroidWSI = {"Android", createAndroidWsiDriver};

}  // namespace dxvk::wsi

#endif  // DXVK_WSI_ANDROID
