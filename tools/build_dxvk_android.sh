#!/bin/sh
# Cross-build modern DXVK v3.2.1 (pinned 83247ae) for Android
# ARM64 and stage its shared libraries into build/dxvk-modern/lib.
#
# Adapted from this repo's earlier 3.2.1 script (1fa8436: Meson +
# NDK clang + 8 WSI-registration patches, CI-built but never
# connected or device-loaded). Added here, each anchored and
# failing loudly if upstream text moves:
#   - host callback table in src/util (window lifecycle, present
#     state, guest waitable handles, QPC, runtime log)
#   - Android WSI with the proven 1.9 lifecycle semantics
#   - custom-driver vkGetInstanceProcAddr hook (upstream loader
#     only tries libvulkan.so)
#   - logger -> runtime Download log
#   - VK_SUBOPTIMAL_KHR treated as success (Android identity
#     pre-transform presents SUBOPTIMAL every frame; 3.2.1 would
#     otherwise recreate the swapchain every frame)
#   - surface-generation recreation after pause/resume
#   - Win32 semaphore/event stubs -> guest handles (frame-latency
#     waitable object, Flush1, fence events)
#   - GetFrameStatistics SyncQPCTime on the guest 10 MHz QPC clock
#   - no versioned sonames (Android APK libraries), 16-KiB pages
# Deliberately NOT ported from the 1.9 patch set: see
# docs/DXVK_MODERN.md (cutscene stretch, GPU profiler, TBDR
# render-pass patches, async compile, and the rest, with reasons).
#
# Usage: sh tools/build_dxvk_android.sh [dxvk_src] [ndk_dir]
# The fetched tree is reset to the pinned commit first, so a cached
# third_party can never carry stale patches into a build.
set -eu

SRC="${1:-third_party/dxvk-3.2.1}"
NDK="${2:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
ROOT="$(pwd)"
API=29
DXVK_COMMIT="83247ae03db742faee609d31619a86dcdbfe0a3e"

if [ -z "$NDK" ] || [ ! -d "$NDK/toolchains/llvm" ]; then
    echo "Android NDK not found (pass as arg 2 or set ANDROID_NDK_HOME)" >&2
    exit 1
fi
test -f "$SRC/meson.build"
git config --global --add safe.directory '*' 2>/dev/null || true
ACTUAL="$(git -C "$SRC" rev-parse HEAD)"
if [ "$ACTUAL" != "$DXVK_COMMIT" ]; then
    echo "DXVK pin mismatch: expected $DXVK_COMMIT got $ACTUAL" >&2
    exit 1
fi
# Pristine pinned tree every build (cached third_party trap).
git -C "$SRC" checkout -q -- .
rm -rf "$SRC/src/wsi/android" "$SRC/build-android-arm64" \
       "$SRC/src/util/rottr_dxvk_host.h" "$SRC/src/util/rottr_dxvk_host.cpp"

# Meson is not in the builder image; a pip install inside the CI
# container is far cheaper than rebuilding the GHCR builder (NDK
# download) for one tool. Pinned; DXVK needs >=0.58, dxbc-spirv >=1.0.
if ! command -v meson >/dev/null 2>&1; then
    pip3 install --quiet --break-system-packages "meson==1.7.2" \
      || pip3 install --quiet "meson==1.7.2"
fi
meson --version

# --- Project sources copied into the fetched tree -------------------
mkdir -p "$SRC/src/wsi/android"
cp gfx/dxvk_modern/wsi_android.cpp "$SRC/src/wsi/android/"
cp gfx/dxvk_modern/rottr_dxvk_host.h gfx/dxvk_modern/rottr_dxvk_host.cpp \
   "$SRC/src/util/"

python3 - "$SRC" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1])

def patch(rel, old, new, count=1):
    p = src / rel
    text = p.read_text()
    n = text.count(old)
    if n != count:
        raise SystemExit(
            f"DXVK patch anchor in {rel}: found {n}, expected {count}: {old[:80]!r}")
    p.write_text(text.replace(old, new))

# ---- Root meson: Android WSI define, NDK libc++, plain sonames ----
patch("meson.build",
      "  lib_sdl3 = dependency('sdl3', required: get_option('native_sdl3'))",
      "  if host_machine.system() == 'android'\n"
      "    compiler_args += ['-DDXVK_WSI_ANDROID']\n"
      "  endif\n"
      "  lib_sdl3 = dependency('sdl3', required: get_option('native_sdl3'))")
patch("meson.build",
      "  link_args += [\n"
      "    '-static-libgcc',\n"
      "    '-static-libstdc++',\n"
      "  ]",
      "  if host_machine.system() != 'android'\n"
      "    link_args += [\n"
      "      '-static-libgcc',\n"
      "      '-static-libstdc++',\n"
      "    ]\n"
      "  endif")
# Versioned sonames (libdxvk_dxgi.so.0) cannot live in an APK
# jniLibs directory and would break DT_NEEDED loading.
patch("meson.build",
      "  dxvk_so_version = {'version': dxvk_abi_version + '.' + dxvk_version[0] + dxvk_version[1] + dxvk_version[2]}",
      "  dxvk_so_version = host_machine.system() == 'android' ? {} : {'version': dxvk_abi_version + '.' + dxvk_version[0] + dxvk_version[1] + dxvk_version[2]}")

# ---- WSI + util sources ---------------------------------------------
patch("src/wsi/meson.build",
      "  'xcb/wsi_platform_xcb.cpp',\n]",
      "  'xcb/wsi_platform_xcb.cpp',\n"
      "  'android/wsi_android.cpp',\n]")
patch("src/wsi/meson.build",
      "wsi_lib = static_library('wsi', wsi_src,",
      "if host_machine.system() == 'android'\n"
      "  wsi_deps += [cpp.find_library('android'), cpp.find_library('log')]\n"
      "endif\n\n"
      "wsi_lib = static_library('wsi', wsi_src,")
patch("src/util/meson.build",
      "  'util_env.cpp',",
      "  'rottr_dxvk_host.cpp',\n  'util_env.cpp',")
patch("src/wsi/wsi_platform.h",
      "#if defined(DXVK_WSI_GLFW)\n  extern WsiBootstrap GlfwWSI;\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n  extern WsiBootstrap GlfwWSI;\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n  extern WsiBootstrap AndroidWSI;\n#endif")
patch("src/wsi/wsi_platform.cpp",
      "#if defined(DXVK_WSI_GLFW)\n    &GlfwWSI,\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n    &GlfwWSI,\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n    &AndroidWSI,\n#endif")
patch("src/wsi/wsi_platform.cpp",
      "#if defined(DXVK_WSI_WIN32)\n        hint = \"Win32\";",
      "#if defined(DXVK_WSI_ANDROID)\n        hint = \"Android\";\n"
      "#elif defined(DXVK_WSI_WIN32)\n        hint = \"Win32\";")
patch("src/wsi/wsi_window.h",
      "#if defined(DXVK_WSI_GLFW)\n    // Nothing to store\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n    // Nothing to store\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n    // Nothing to store\n#endif")

# ---- Export the host wiring from both libraries ---------------------
for sym in ("src/dxgi/dxgi.sym", "src/d3d11/d3d11.sym"):
    patch(sym, "  local:",
          "    rottr_dxvk_register_host;\n"
          "    rottr_dxvk_set_instance_proc_addr;\n\n"
          "  local:")

# ---- Logger -> runtime Download log ---------------------------------
patch("src/util/log/log.cpp", '#include "log.h"\n',
      '#include "log.h"\n#include "../rottr_dxvk_host.h"\n')
patch("src/util/log/log.cpp", "          std::cerr << adjusted;\n",
      "          std::cerr << adjusted;\n"
      "          if (const RottrDxvkHost* hp = rottr_dxvk_host(); hp && hp->log_line)\n"
      "            hp->log_line(int(level), line.c_str());\n")

# ---- Custom-driver GIPA (adrenotools Turnip/custom) -----------------
patch("src/vulkan/vulkan_loader.cpp", '#include "../util/log/log.h"',
      '#include "../util/log/log.h"\n#include "../util/rottr_dxvk_host.h"')
patch("src/vulkan/vulkan_loader.cpp",
      "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n",
      "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n"
      "    // ROTTR: System/Turnip/custom selection is libmain's\n"
      "    // (vk_driver.cpp). A registered entry point is the\n"
      "    // adrenotools driver; unset means upstream libvulkan.so.\n"
      "    if (void* gipa = rottr_dxvk_instance_proc_addr()) {\n"
      "      Logger::info(\"Vulkan: Using host-registered vkGetInstanceProcAddr (custom driver)\");\n"
      "      return std::make_pair(HMODULE(nullptr),\n"
      "        reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa));\n"
      "    }\n")

# ---- Game identity (not /system/bin/app_process64) ------------------
patch("src/util/util_env.cpp",
      "#elif defined(__linux__)\n    std::array<char, PATH_MAX> exePath = {};",
      "#elif defined(__linux__)\n"
      "    if (const char* hp = std::getenv(\"ROTTR_DXVK_EXE_PATH\"); hp && *hp)\n"
      "      return std::string(hp);\n"
      "    std::array<char, PATH_MAX> exePath = {};")

# ---- Win32 waitable objects as guest handles ------------------------
# Upstream native stubs return nullptr/FALSE: the frame-latency
# waitable object would be NULL (the game waits on it), Flush1 and
# fence events would never signal. Guest handles are small
# multiples of 4 (runtime core.c); anything else is left alone.
W = "src/util/util_win32_compat.h"
patch(W, '#include "log/log.h"',
      '#include "log/log.h"\n#include "rottr_dxvk_host.h"\n\n'
      'inline bool rottrGuestHandle(HANDLE h) {\n'
      '  uintptr_t v = reinterpret_cast<uintptr_t>(h);\n'
      '  return v >= 64 && v < 262144 && (v & 3) == 0;\n'
      '}')
patch(W, '  dxvk::Logger::warn("CreateSemaphoreA not implemented.");\n  return nullptr;',
      '  (void)lpSemaphoreAttributes; (void)lpName;\n'
      '  const RottrDxvkHost* hp = rottr_dxvk_host();\n'
      '  if (!hp || !hp->sem_create) return nullptr;\n'
      '  return hp->sem_create(lInitialCount > 0 ? uint32_t(lInitialCount) : 0u,\n'
      '                        lMaximumCount > 0 ? uint32_t(lMaximumCount) : 16u);')
patch(W, '  dxvk::Logger::warn("ReleaseSemaphore not implemented.");\n  return FALSE;',
      '  (void)lpPreviousCount;\n'
      '  const RottrDxvkHost* hp = rottr_dxvk_host();\n'
      '  if (!hp || !hp->sem_release || !rottrGuestHandle(hSemaphore)) return FALSE;\n'
      '  for (LONG i = 0; i < lReleaseCount; i++) hp->sem_release(hSemaphore);\n'
      '  return TRUE;')
patch(W, '  dxvk::Logger::warn("SetEvent not implemented.");\n  return FALSE;',
      '  const RottrDxvkHost* hp = rottr_dxvk_host();\n'
      '  if (!hp || !hp->event_set || !rottrGuestHandle(hEvent)) return FALSE;\n'
      '  hp->event_set(hEvent);\n'
      '  return TRUE;')
# Same guest handle, not a counted duplicate: the runtime handle
# table has no refcounts, and the proven 1.9 build also handed the
# game the swap chain's own waitable handle.
patch(W, '  dxvk::Logger::warn("DuplicateHandle not implemented.");\n  return FALSE;',
      '  (void)hSourceProcessHandle; (void)hTargetProcessHandle;\n'
      '  (void)dwDesiredAccess; (void)bInheritHandle; (void)dwOptions;\n'
      '  if (!lpTargetHandle || !rottrGuestHandle(hSourceHandle)) return FALSE;\n'
      '  *lpTargetHandle = hSourceHandle;\n'
      '  return TRUE;')
patch(W, '  dxvk::Logger::warn("CloseHandle not implemented.");\n  return FALSE;',
      '  const RottrDxvkHost* hp = rottr_dxvk_host();\n'
      '  if (!hp || !hp->handle_close || !rottrGuestHandle(hObject)) return FALSE;\n'
      '  hp->handle_close(hObject);\n'
      '  return TRUE;')
patch(W, '  dxvk::Logger::warn("GetCurrentProcess not implemented.");\n  return nullptr;',
      '  return reinterpret_cast<HANDLE>(intptr_t(-1));')

# ---- GetFrameStatistics on the guest QPC clock -----------------------
# 3.2.1 fills SyncQPCTime natively, but from CLOCK_MONOTONIC
# nanoseconds; the guest QueryPerformanceFrequency is 10 MHz, so
# the raw value reads 100x too fast. Refresh counts keep DXVK's
# internal clock; only the value handed to the game is replaced.
patch("src/dxgi/dxgi_swapchain.cpp", '#include "../util/util_misc.h"',
      '#include "../util/util_misc.h"\n#include "../util/rottr_dxvk_host.h"')
patch("src/dxgi/dxgi_swapchain.cpp",
      "    pStats->SyncQPCTime.QuadPart  = frameStatistics.PresentQPCTime;",
      "    pStats->SyncQPCTime.QuadPart  = frameStatistics.PresentQPCTime;\n"
      "    if (const RottrDxvkHost* hp = rottr_dxvk_host(); hp && hp->qpc)\n"
      "      pStats->SyncQPCTime.QuadPart = int64_t(hp->qpc());")

# ---- Presenter: SUBOPTIMAL + resume surface generation --------------
P = "src/dxvk/dxvk_presenter.cpp"
patch(P, '#include "../wsi/wsi_window.h"',
      '#include "../wsi/wsi_window.h"\n'
      '#include "../util/rottr_dxvk_host.h"\n\n'
      'namespace {\n'
      '// Android: identity pre-transform on a landscape surface\n'
      '// returns VK_SUBOPTIMAL_KHR from acquire and present every\n'
      '// frame (proven in the 1.9 port). It is a successful\n'
      '// acquire/present with a valid image; 3.2.1 treats any\n'
      '// non-SUCCESS as recreate-the-swapchain, i.e. every frame.\n'
      'VkResult rottrSuboptimalOk(VkResult r) {\n'
      '  return r == VK_SUBOPTIMAL_KHR ? VK_SUCCESS : r;\n'
      '}\n'
      '}  // namespace')
patch(P, "m_acquireStatus = m_vkd->vkAcquireNextImageKHR(",
      "m_acquireStatus = rottrSuboptimalOk(m_vkd->vkAcquireNextImageKHR(",
      count=3)
patch(P, "&m_imageIndex);", "&m_imageIndex));", count=3)
patch(P,
      "    VkResult status = m_vkd->vkQueuePresentKHR(\n"
      "      m_device->queues().graphics.queueHandle, &info);",
      "    VkResult status = rottrSuboptimalOk(m_vkd->vkQueuePresentKHR(\n"
      "      m_device->queues().graphics.queueHandle, &info));")
patch("src/dxvk/dxvk_presenter.h",
      "    bool                        m_dirtySwapchain = false;",
      "    uint64_t                    m_rottrSurfaceGen = 0;\n"
      "    bool                        m_dirtySwapchain = false;")
# Pause/resume: libmain bumps the generation on every ANativeWindow
# change. Adreno does not reliably return SURFACE_LOST for the old
# surface, so a changed generation forces surface+swapchain
# recreation through upstream's own dirty-surface path.
patch(P,
      "  void Presenter::updateSwapChain() {\n",
      "  void Presenter::updateSwapChain() {\n"
      "    if (m_surface) {\n"
      "      const RottrDxvkHost* hp = rottr_dxvk_host();\n"
      "      if (hp && hp->surface_gen && hp->surface_gen() != m_rottrSurfaceGen) {\n"
      "        Logger::warn(\"Presenter: ANativeWindow changed (resume), recreating surface\");\n"
      "        m_dirtySurface = true;\n"
      "      }\n"
      "    }\n\n")
patch(P,
      "  VkResult Presenter::checkSwapChainStatus() {\n"
      "    std::lock_guard lock(m_surfaceMutex);\n",
      "  VkResult Presenter::checkSwapChainStatus() {\n"
      "    std::lock_guard lock(m_surfaceMutex);\n\n"
      "    updateSwapChain();\n")
patch(P,
      "  VkResult Presenter::createSurface() {\n"
      "    VkResult vr = m_surfaceProc(&m_surface);\n",
      "  VkResult Presenter::createSurface() {\n"
      "    VkResult vr = m_surfaceProc(&m_surface);\n\n"
      "    if (vr == VK_SUCCESS) {\n"
      "      const RottrDxvkHost* hp = rottr_dxvk_host();\n"
      "      if (hp && hp->surface_gen)\n"
      "        m_rottrSurfaceGen = hp->surface_gen();\n"
      "    }\n")

# ---- One Vulkan device per adapter (dxvk-modern-v3) ----------------
# CI #37 device evidence: two explicit-adapter D3D11 devices were
# created successfully, then the game's no-output feature-level
# probe (null adapter, HARDWARE, no levels; S_FALSE on DXVK 1.9)
# failed in vkCreateDevice with VK_ERROR_FEATURE_NOT_PRESENT, and
# safe mode failed identically. The enabled extension/feature dump
# was byte-identical for success, failure and safe mode, and the
# null-adapter path in 3.2.1 already resolves through the same
# DXGI singleton instance and the same DxvkAdapter, so this is not
# adapter routing or a feature-level request: feature levels are
# only examined after createDevice(). The System Adreno driver
# rejects another logical device with this feature set while the
# earlier ones exist. Reuse one DxvkDevice per adapter for every
# D3D11 device/probe in the process instead of creating a new
# VkDevice each time. D3D11 devices, contexts and swap chains stay
# separate objects; DXVK contexts/submission are already the
# multi-context path. The adapter<->device Rc cycle deliberately
# keeps it for process life (one game process, no in-process
# restart); importDevice is untouched.
patch("src/dxvk/dxvk_adapter.h",
      '#include "../util/util_gdi.h"',
      '#include "../util/thread.h"\n#include "../util/util_gdi.h"')
patch("src/dxvk/dxvk_adapter.h",
      "    Rc<DxvkDevice> createDevice(bool safeMode);",
      "    dxvk::mutex             m_rottrDeviceMutex;\n"
      "    Rc<DxvkDevice>          m_rottrSharedDevice;\n"
      "    uint32_t                m_rottrDeviceCalls = 0;\n\n"
      "    Rc<DxvkDevice> createDevice(bool safeMode);")
patch("src/dxvk/dxvk_adapter.cpp",
      "  Rc<DxvkDevice> DxvkAdapter::createDevice() {\n"
      "    Rc<DxvkDevice> device = createDevice(false);\n\n"
      "    if (!device)\n"
      "      device = createDevice(true);\n\n"
      "    if (!device)\n"
      '      throw DxvkError("Failed to initialize DXVK device.");\n\n'
      "    return device;\n"
      "  }",
      "  Rc<DxvkDevice> DxvkAdapter::createDevice() {\n"
      "    std::lock_guard lock(m_rottrDeviceMutex);\n"
      "    uint32_t call = ++m_rottrDeviceCalls;\n\n"
      "    if (m_rottrSharedDevice) {\n"
      '      Logger::warn(str::format("dxvk-modern-v3 shared Vulkan device reused call=", call, " cutscene=missing"));\n'
      "      return m_rottrSharedDevice;\n"
      "    }\n\n"
      "    Rc<DxvkDevice> device = createDevice(false);\n\n"
      "    if (!device)\n"
      "      device = createDevice(true);\n\n"
      "    if (!device)\n"
      '      throw DxvkError("Failed to initialize DXVK device.");\n\n'
      "    m_rottrSharedDevice = device;\n"
      '    Logger::warn(str::format("dxvk-modern-v3 shared Vulkan device created call=", call, " cutscene=missing"));\n'
      "    return device;\n"
      "  }")

# ---- Qualcomm float controls (dxvk-modern-v4) -----------------------
# CI #38 device evidence: menu text visible, menu background and
# gameplay black, thousands of presents and full scene COM traffic,
# with the first pipeline failure only after Syria load. The proven
# 1.9 port already documented this driver family: Qualcomm
# proprietary fragment shaders with SignedZeroInfNanPreserve read
# gl_FragCoord as (0,0), collapsing fullscreen SV_Position post
# passes to one texel (gfx/dxvk/prepare.py). 3.2.1 removed
# d3d11.floatControls and copies the vk12 signed-zero properties
# with no Qualcomm exception; dxvk_shader_ir.cpp also gates
# floatControls2 on SupportsSzInfNanPreserve32. Clearing only the
# three signed-zero flags on Qualcomm proprietary therefore removes
# both the legacy execution mode and the floatControls2 path, while
# leaving Turnip, rounding and denorm modes untouched. DXVK's shader
# cache key includes the full shader options, so old entries are not
# reused. One diagnostic line records the raw properties and final
# flags; the four depth-only -13 pipelines are a separate item.
patch("src/dxvk/dxvk_device.cpp",
      "    if (m_features.khrShaderFloatControls2.shaderFloatControls2)\n"
      "      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsFloatControls2);\n",
      "    if (m_features.khrShaderFloatControls2.shaderFloatControls2)\n"
      "      m_shaderOptions.spirv.set(DxvkShaderSpirvFlag::SupportsFloatControls2);\n\n"
      "    {\n"
      "      bool rottrQualcomm = m_adapter->matchesDriver(VK_DRIVER_ID_QUALCOMM_PROPRIETARY);\n"
      "      if (rottrQualcomm)\n"
      "        m_shaderOptions.spirv.clr(DxvkShaderSpirvFlag::SupportsSzInfNanPreserve16,\n"
      "                                  DxvkShaderSpirvFlag::SupportsSzInfNanPreserve32,\n"
      "                                  DxvkShaderSpirvFlag::SupportsSzInfNanPreserve64);\n"
      '      Logger::warn(str::format("dxvk-modern-v4 float-controls=sz-off-qualcomm driverID=", uint32_t(m_properties.vk12.driverID),\n'
      '        " qualcomm=", rottrQualcomm ? 1 : 0,\n'
      '        " sz16=", m_properties.vk12.shaderSignedZeroInfNanPreserveFloat16,\n'
      '        " sz32=", m_properties.vk12.shaderSignedZeroInfNanPreserveFloat32,\n'
      '        " sz64=", m_properties.vk12.shaderSignedZeroInfNanPreserveFloat64,\n'
      '        " rte32=", m_properties.vk12.shaderRoundingModeRTEFloat32,\n'
      '        " denormFlush32=", m_properties.vk12.shaderDenormFlushToZeroFloat32,\n'
      '        " denormIndependence=", uint32_t(m_properties.vk12.denormBehaviorIndependence),\n'
      '        " fc2=", m_features.khrShaderFloatControls2.shaderFloatControls2,\n'
      '        " spirv=", m_shaderOptions.spirv.raw(), " cutscene=missing"));\n'
      "    }\n")

# ---- Opaque alpha on present (dxvk-modern-v5) ------------------------
# Ported from the 1.9 patch set (gfx/dxvk/prepare.py), missed in the
# 3.2.1 keep/drop review. The game's back buffer can carry alpha=0 on
# 3D pixels and 1 on 2D UI; if Android composites the SurfaceView with
# that alpha, the scene disappears while menu text stays visible (the
# CI #38 symptom, not fixed by v4). The swapchain already asks for
# OPAQUE composite, so also write 1.0 from every present shader.
for name in ("frag", "frag_blit", "frag_ms", "frag_ms_blit"):
    patch("src/dxvk/shaders/dxvk_present_%s.frag" % name,
          "  o_color = sc_rgb_to_output(o_color);\n}",
          "  o_color = sc_rgb_to_output(o_color);\n  o_color.a = 1.0f;\n}")
# One line per swapchain, so the next log proves which format is shown.
patch(P,
      "    swapInfo.compositeAlpha         = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;\n",
      "    swapInfo.compositeAlpha         = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;\n"
      '    Logger::warn(str::format("dxvk-modern-v5 present-alpha=forced-1 swapchain-format=",\n'
      '      uint32_t(surfaceFormat.format), " colorspace=", uint32_t(surfaceFormat.colorSpace),\n'
      '      " extent=", imageExtent.width, "x", imageExtent.height));\n')


# ---- upscale-v1: 1:1 top-left present rect ---------------------------
# The surface is truthfully panel-sized when FSR1/SGSR1 is on (Java
# setFixedSize + ROTTR_SURFACE_SIZE), and the presenter picks the
# surface currentExtent, so the swapchain is panel-sized while the game
# stays internal. Stock DXGI_SCALING_STRETCH would bilinear-stretch in
# DXVK's blitter; instead the back buffer lands 1:1 in the top-left
# internal rect (the blitter's same-size copy path) and the actual desc
# size is published as ROTTR_UPSCALE_SRC for the presenter hook in
# libmain (gfx/winfg/winfg_presenter.cpp), which upscales that rect
# over the full panel. Off is byte-identical stock.
patch("src/d3d11/d3d11_swapchain.cpp",
      '#include "d3d11_swapchain.h"\n',
      '#include "d3d11_swapchain.h"\n\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n')
patch("src/d3d11/d3d11_swapchain.cpp",
      "  VkRect2D D3D11SwapChain::ComputeDstPresentRect(VkExtent2D DstSize, VkExtent2D SrcSize) const {\n"
      "    VkRect2D result = {};\n",
      "  VkRect2D D3D11SwapChain::ComputeDstPresentRect(VkExtent2D DstSize, VkExtent2D SrcSize) const {\n"
      "    VkRect2D result = {};\n\n"
      "    { // upscale-v1\n"
      "      const char* up = std::getenv(\"ROTTR_UPSCALE\");\n"
      "      if (up && (!std::strcmp(up, \"sgsr1\") || !std::strcmp(up, \"fsr1\"))) {\n"
      "        static uint32_t lastW = 0, lastH = 0;\n"
      "        if (SrcSize.width != lastW || SrcSize.height != lastH) {\n"
      "          lastW = SrcSize.width; lastH = SrcSize.height;\n"
      "          char buf[32];\n"
      "          std::snprintf(buf, sizeof(buf), \"%ux%u\", SrcSize.width, SrcSize.height);\n"
      "          setenv(\"ROTTR_UPSCALE_SRC\", buf, 1);\n"
      '          Logger::warn(str::format("upscale-v1 dxvk321 1:1 top-left src=", SrcSize.width, "x", SrcSize.height, " dst=", DstSize.width, "x", DstSize.height, " mode=", up));\n'
      "        }\n"
      "        result.extent = SrcSize;\n"
      "        return result;\n"
      "      }\n"
      "    }\n")

# ---- Phase 1A: clamp max chunk size via HP_DXVK_CHUNK_MB -------------
# On 6/8 GB unified-RAM phones, desktop DxvkMemoryPool::MaxChunkSize can
# strand 128-256 MiB chunks. Clamping via HP_DXVK_CHUNK_MB (16..256 MiB)
# mirrors our DXVK 1.9 patch without touching dxvk_context.cpp or
# dxvk_image.cpp (3.2.1 already handles load/store folding and
# VK_KHR_image_format_list natively).
patch("src/dxvk/dxvk_memory.cpp",
      "    // Always use at least the minimum chunk size\n"
      "    return std::max(size, DxvkMemoryPool::MinChunkSize);\n"
      "  }\n\n\n"
      "  uint32_t DxvkMemoryAllocator::determineSparseMemoryTypes(",
      "    // ROTTR Phase 1A: clamp max chunk size via HP_DXVK_CHUNK_MB (16..256 MiB)\n"
      "    if (std::string rottrChunk = env::getEnvVar(\"HP_DXVK_CHUNK_MB\"); !rottrChunk.empty()) {\n"
      "      int chunkMb = 0;\n"
      "      for (char ch : rottrChunk) {\n"
      "        if (ch < '0' || ch > '9') { chunkMb = 0; break; }\n"
      "        chunkMb = chunkMb * 10 + (ch - '0');\n"
      "        if (chunkMb > 1024) { chunkMb = 256; break; }\n"
      "      }\n"
      "      if (chunkMb > 0) {\n"
      "        chunkMb = std::clamp(chunkMb, 16, 256);\n"
      "        size = std::min<VkDeviceSize>(size, VkDeviceSize(chunkMb) << 20);\n"
      "      }\n"
      "    }\n\n"
      "    // Always use at least the minimum chunk size\n"
      "    return std::max(size, DxvkMemoryPool::MinChunkSize);\n"
      "  }\n\n\n"
      "  uint32_t DxvkMemoryAllocator::determineSparseMemoryTypes(")

# ---- Ph42oN dxvk-gplasync v3.2.1-1 (ported verbatim to 83247ae anchors,
#      with std::atomic<bool> m_async to avoid a CS/worker data race) -----
patch("src/dxvk/dxvk_options.h",
      "    /// Enables pipeline lifetime tracking\n"
      "    Tristate trackPipelineLifetime = Tristate::Auto;",
      "    /// Enables pipeline lifetime tracking\n"
      "    Tristate trackPipelineLifetime = Tristate::Auto;\n\n"
      "    /// Enable async pipelines (dxvk-gplasync-v3.2.1-1)\n"
      "    bool enableAsync = true;")

patch("src/dxvk/dxvk_options.cpp",
      "  DxvkOptions::DxvkOptions(const Config& config) {\n"
      "    enableDebugUtils      = config.getOption<bool>    (\"dxvk.enableDebugUtils\",       false);",
      "  DxvkOptions::DxvkOptions(const Config& config) {\n"
      "    enableAsync           = config.getOption<bool>    (\"dxvk.enableAsync\",            true);\n"
      "    enableDebugUtils      = config.getOption<bool>    (\"dxvk.enableDebugUtils\",       false);")

patch("src/dxvk/dxvk_image.h",
      "          && this->info().format   == view->info().format;\n"
      "    }\n\n"
      "    /**",
      "          && this->info().format   == view->info().format;\n"
      "    }\n\n"
      "    void setRtBindingFrameId(const uint32_t frameId) {\n"
      "      if (frameId != m_rtBindingFrameId) {\n"
      "        if (frameId == m_rtBindingFrameId + 1)\n"
      "          m_rtBindingFrameCount += 1;\n"
      "        else\n"
      "          m_rtBindingFrameCount = 0;\n"
      "        m_rtBindingFrameId = frameId;\n"
      "      }\n"
      "    }\n\n"
      "    [[nodiscard]] bool getRtBindingAsyncCompilationCompat() const {\n"
      "      return m_rtBindingFrameCount >= 5;\n"
      "    }\n\n"
      "    /**")

patch("src/dxvk/dxvk_image.h",
      "    std::array<const DxvkDescriptor*, ViewCount> m_views = { };\n\n"
      "    const DxvkDescriptor* createView(VkImageViewType type) const;",
      "    std::array<const DxvkDescriptor*, ViewCount> m_views = { };\n\n"
      "    uint32_t m_rtBindingFrameId    = 0;\n"
      "    uint32_t m_rtBindingFrameCount = 0;\n\n"
      "    const DxvkDescriptor* createView(VkImageViewType type) const;")

patch("src/dxvk/dxvk_context.h",
      "    void updateRenderTargets();",
      "    void updateRenderTargets(bool isDraw = false);")

patch("src/dxvk/dxvk_context.h",
      "    DxvkGraphicsPipeline* lookupGraphicsPipeline(",
      "    [[nodiscard]] bool checkAsyncCompilationCompat() const;\n\n"
      "    DxvkGraphicsPipeline* lookupGraphicsPipeline(")

patch("src/dxvk/dxvk_context.cpp",
      "    // Retrieve and bind actual Vulkan pipeline handle\n"
      "    auto pipelineInfo = m_state.gp.pipeline->getPipelineHandle(m_state.gp.state);",
      "    // Retrieve and bind actual Vulkan pipeline handle\n"
      "    auto pipelineInfo = m_state.gp.pipeline->getPipelineHandle(m_state.gp.state,\n"
      "      this->checkAsyncCompilationCompat());")

patch("src/dxvk/dxvk_context.cpp",
      "  void DxvkContext::updateRenderTargets() {",
      "  void DxvkContext::updateRenderTargets(bool isDraw) {")

patch("src/dxvk/dxvk_context.cpp",
      "      m_state.om.framebufferInfo = std::move(fbInfo);\n\n"
      "      m_flags.set(DxvkContextFlag::GpDirtyPipelineState);\n"
      "    } else if (m_flags.test(DxvkContextFlag::GpRenderPassNeedsFlush)) {\n"
      "      // End render pass to flush pending resolves\n"
      "      this->endCurrentPass(true);\n"
      "    }\n"
      "  }",
      "      m_state.om.framebufferInfo = std::move(fbInfo);\n\n"
      "      if (isDraw) {\n"
      "        for (uint32_t i = 0; i < fbInfo.numAttachments(); i++)\n"
      "          fbInfo.getAttachment(i).view->setRtBindingFrameId(m_device->getCurrentFrameId());\n"
      "      }\n\n"
      "      m_flags.set(DxvkContextFlag::GpDirtyPipelineState);\n"
      "    } else if (m_flags.test(DxvkContextFlag::GpRenderPassNeedsFlush)) {\n"
      "      // End render pass to flush pending resolves\n"
      "      this->endCurrentPass(true);\n"
      "    }\n"
      "  }\n\n"
      "  bool DxvkContext::checkAsyncCompilationCompat() const {\n"
      "    for (uint32_t i = 0; i < m_state.om.framebufferInfo.numAttachments(); i++) {\n"
      "      const auto& view = m_state.om.framebufferInfo.getAttachment(i).view;\n"
      "      if (!view->getRtBindingAsyncCompilationCompat())\n"
      "        return false;\n"
      "    }\n"
      "    return true;\n"
      "  }")

patch("src/dxvk/dxvk_context.cpp",
      "    if (m_flags.any(DxvkContextFlag::GpDirtyRenderTargets,\n"
      "                    DxvkContextFlag::GpRenderPassNeedsFlush))\n"
      "      this->updateRenderTargets();",
      "    if (m_flags.any(DxvkContextFlag::GpDirtyRenderTargets,\n"
      "                    DxvkContextFlag::GpRenderPassNeedsFlush))\n"
      "      this->updateRenderTargets(true);")

patch("src/dxvk/dxvk_graphics.h",
      "    DxvkGraphicsPipelineHandle getPipelineHandle(\n"
      "      const DxvkGraphicsPipelineStateInfo&    state);",
      "    DxvkGraphicsPipelineHandle getPipelineHandle(\n"
      "      const DxvkGraphicsPipelineStateInfo&    state,\n"
      "            bool                              async);")

patch("src/dxvk/dxvk_graphics.h",
      "    alignas(CACHE_LINE_SIZE)\n"
      "    dxvk::mutex                                   m_mutex;\n"
      "    DxvkPipelineVariantTable<",
      "    alignas(CACHE_LINE_SIZE)\n"
      "    dxvk::mutex                                   m_mutex;\n"
      "    alignas(CACHE_LINE_SIZE)\n"
      "    dxvk::mutex                                   m_asyncMutex;\n\n"
      "    std::atomic<bool>                             m_async = { false };\n"
      "    DxvkPipelineVariantTable<")

patch("src/dxvk/dxvk_graphics.cpp",
      "#include \"../util/util_time.h\"",
      "#include \"../util/log/log.h\"\n#include \"../util/util_env.h\"\n#include \"../util/util_time.h\"")

patch("src/dxvk/dxvk_graphics.cpp",
      "  DxvkGraphicsPipelineHandle DxvkGraphicsPipeline::getPipelineHandle(\n"
      "    const DxvkGraphicsPipelineStateInfo& state) {\n"
      "    DxvkGraphicsPipelineInstance* instance = this->findInstance(state);\n\n"
      "    if (unlikely(!instance)) {\n"
      "      // Exit early if the state vector is invalid\n"
      "      if (!this->validatePipelineState(state, true))\n"
      "        return DxvkGraphicsPipelineHandle();\n\n"
      "      // Prevent other threads from adding new instances and check again\n"
      "      std::unique_lock<dxvk::mutex> lock(m_mutex);\n"
      "      instance = this->findInstance(state);\n\n"
      "      if (!instance) {",
      "  DxvkGraphicsPipelineHandle DxvkGraphicsPipeline::getPipelineHandle(\n"
      "    const DxvkGraphicsPipelineStateInfo& state,\n"
      "    const bool                           async) {\n"
      "    DxvkGraphicsPipelineInstance* instance = this->findInstance(state);\n\n"
      "    if (unlikely(!instance)) {\n"
      "      // Exit early if the state vector is invalid\n"
      "      if (!this->validatePipelineState(state, true))\n"
      "        return DxvkGraphicsPipelineHandle();\n\n"
      "      static const bool s_envAsync = env::getEnvVar(\"DXVK_ASYNC\") != \"0\";\n"
      "      const bool useAsync = async && m_device->config().enableAsync && s_envAsync;\n"
      "      static std::atomic<bool> s_loggedAsync{false};\n"
      "      if (useAsync && !s_loggedAsync.exchange(true, std::memory_order_relaxed))\n"
      "        Logger::info(\"dxvk-gplasync-v3.2.1-1 async-enabled\");\n\n"
      "      // Prevent other threads from adding new instances and check again\n"
      "      std::unique_lock<dxvk::mutex> lock(useAsync ? m_asyncMutex : m_mutex);\n"
      "      instance = this->findInstance(state);\n\n"
      "      if (!instance) {\n"
      "        if (useAsync) {\n"
      "          m_async.store(true, std::memory_order_release);\n"
      "          lock.unlock();\n\n"
      "          m_workers->compileGraphicsPipeline(this, state, DxvkPipelinePriority::High);\n\n"
      "          return DxvkGraphicsPipelineHandle();\n"
      "        }\n")

patch("src/dxvk/dxvk_graphics.cpp",
      "      // Do not compile if this pipeline can be fast linked. This essentially\n"
      "      // disables the state cache for pipelines that do not benefit from it.\n"
      "      if (this->canCreateBasePipeline(state))\n"
      "        return;",
      "      // Do not compile if this pipeline can be fast linked. This essentially\n"
      "      // disables the state cache for pipelines that do not benefit from it.\n"
      "      if (!m_async.load(std::memory_order_acquire) && this->canCreateBasePipeline(state))\n"
      "        return;")

patch("src/dxvk/dxvk_graphics.cpp",
      "      entry.first->second.pipeline = handle;\n"
      "      entry.first->second.status.store(status);\n\n"
      "      return handle;",
      "      entry.first->second.pipeline = handle;\n"
      "      entry.first->second.status.store(status, std::memory_order_release);\n"
      "      m_async.store(false, std::memory_order_release);\n\n"
      "      return handle;")

# ---- [spirv-cache] hit/miss/load_ms telemetry on DXVK 3.2.1's real
#      DxvkShaderCache (deduplicated persistent IR/SPIR-V disk cache) ------
patch("src/dxvk/dxvk_shader_cache.cpp",
      "#include \"../util/util_time.h\"",
      "#include <atomic>\n#include <chrono>\n#include <cstdio>\n"
      "#include \"../util/rottr_dxvk_host.h\"\n#include \"../util/util_time.h\"\n\n"
      "namespace {\n"
      "  std::atomic<uint64_t> g_sc_hits{0}, g_sc_misses{0}, g_sc_load_us{0};\n"
      "  void rottr_sc_log(bool force) {\n"
      "    uint64_t h = g_sc_hits.load(std::memory_order_relaxed);\n"
      "    uint64_t m = g_sc_misses.load(std::memory_order_relaxed);\n"
      "    uint64_t t = h + m;\n"
      "    if (!force && (t == 0 || (t & 63u) != 0)) return;\n"
      "    uint64_t us = g_sc_load_us.load(std::memory_order_relaxed);\n"
      "    char buf[160];\n"
      "    std::snprintf(buf, sizeof(buf),\n"
      "      \"[spirv-cache] spirv-cache-telemetry-v1 hits=%llu misses=%llu load_ms=%.2f\",\n"
      "      (unsigned long long)h, (unsigned long long)m, double(us) / 1000.0);\n"
      "    if (const RottrDxvkHost* hp = rottr_dxvk_host(); hp && hp->runtime_log)\n"
      "      hp->runtime_log(buf);\n"
      "  }\n"
      "}")

patch("src/dxvk/dxvk_shader_cache.cpp",
      "    if (entry == m_lut.end()) {\n"
      "      if (Logger::logLevel() <= LogLevel::Debug)\n"
      "        Logger::debug(str::format(\"Shader cache miss: \", name));\n\n"
      "      return nullptr;\n"
      "    }",
      "    if (entry == m_lut.end()) {\n"
      "      g_sc_misses.fetch_add(1, std::memory_order_relaxed);\n"
      "      rottr_sc_log(false);\n"
      "      if (Logger::logLevel() <= LogLevel::Debug)\n"
      "        Logger::debug(str::format(\"Shader cache miss: \", name));\n\n"
      "      return nullptr;\n"
      "    }")

patch("src/dxvk/dxvk_shader_cache.cpp",
      "    std::unique_lock lock(m_fileMutex);\n"
      "    auto shader = loadCachedShaderLocked(entry->first, entry->second);",
      "    auto sc_t0 = std::chrono::steady_clock::now();\n"
      "    std::unique_lock lock(m_fileMutex);\n"
      "    auto shader = loadCachedShaderLocked(entry->first, entry->second);\n"
      "    auto sc_us = std::chrono::duration_cast<std::chrono::microseconds>(\n"
      "      std::chrono::steady_clock::now() - sc_t0).count();\n"
      "    g_sc_load_us.fetch_add(uint64_t(sc_us > 0 ? sc_us : 0), std::memory_order_relaxed);\n"
      "    if (shader) g_sc_hits.fetch_add(1, std::memory_order_relaxed);\n"
      "    else        g_sc_misses.fetch_add(1, std::memory_order_relaxed);\n"
      "    rottr_sc_log(false);")

print("DXVK 3.2.1 Android patches applied (+ dxvk-gplasync v3.2.1-1 + spirv-cache telemetry)")
PY

# --- Meson cross file for NDK clang ---------------------------------
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CROSS="$(mktemp /tmp/dxvk-android-cross.XXXXXX.txt)"
cat > "$CROSS" <<EOF
[binaries]
c = '$TOOLCHAIN/bin/aarch64-linux-android$API-clang'
cpp = '$TOOLCHAIN/bin/aarch64-linux-android$API-clang++'
ar = '$TOOLCHAIN/bin/llvm-ar'
strip = '$TOOLCHAIN/bin/llvm-strip'
pkgconfig = 'pkg-config'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[built-in options]
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_args = ['-stdlib=libc++', '-Wno-unused-command-line-argument']
cpp_link_args = ['-stdlib=libc++', '-static-libstdc++', '-Wl,--no-undefined', '-Wl,-z,max-page-size=16384']
EOF

BUILD="$SRC/build-android-arm64"
# Release = -O3 in Meson. D3D10: the interfaces live in the d3d11
# library upstream; enable_d3d10 also builds d3d10core, shipped
# alongside. No D3D8/9, no SDL/GLFW/XCB/Wayland WSI.
meson setup "$BUILD" "$SRC" \
    --cross-file "$CROSS" \
    --buildtype release \
    -Db_lto=true \
    -Db_lto_mode=thin \
    -Denable_dxgi=true \
    -Denable_d3d11=true \
    -Denable_d3d10=true \
    -Denable_d3d8=false \
    -Denable_d3d9=false \
    -Dnative_sdl3=disabled \
    -Dnative_sdl2=disabled \
    -Dnative_glfw=disabled \
    -Dnative_xcb=disabled \
    -Dnative_wayland=disabled
ninja -C "$BUILD" -j"${JOBS:-$(nproc)}"

# --- Stage + verify --------------------------------------------------
DEST="$ROOT/build/dxvk-modern/lib"
mkdir -p "$DEST"
for lib in libdxvk_dxgi.so libdxvk_d3d11.so libdxvk_d3d10core.so; do
    path="$(find "$BUILD" -name "$lib" -type f | head -n 1)"
    if [ -z "$path" ]; then
        echo "DXVK build did not produce $lib" >&2
        find "$BUILD" -name '*.so*' >&2
        exit 1
    fi
    cp "$path" "$DEST/$lib"
    "$TOOLCHAIN/bin/llvm-readelf" -h "$DEST/$lib" | grep -q "AArch64"
    # Plain soname only: a versioned DT_NEEDED cannot load from an APK.
    if "$TOOLCHAIN/bin/llvm-readelf" -d "$DEST/$lib" | grep -E "NEEDED|SONAME" | grep -q "libdxvk_[a-z0-9]*\.so\."; then
        echo "versioned DXVK soname in $lib" >&2
        "$TOOLCHAIN/bin/llvm-readelf" -d "$DEST/$lib" >&2
        exit 1
    fi
    echo "staged $lib"
done
"$TOOLCHAIN/bin/llvm-nm" -D "$DEST/libdxvk_d3d11.so" | grep -q " D3D11CreateDevice$"
"$TOOLCHAIN/bin/llvm-nm" -D "$DEST/libdxvk_dxgi.so" | grep -q " CreateDXGIFactory1$"
for lib in libdxvk_dxgi.so libdxvk_d3d11.so; do
    "$TOOLCHAIN/bin/llvm-nm" -D "$DEST/$lib" | grep -q " rottr_dxvk_register_host$"
    "$TOOLCHAIN/bin/llvm-nm" -D "$DEST/$lib" | grep -q " rottr_dxvk_set_instance_proc_addr$"
    strings "$DEST/$lib" | grep -q "dxvk-modern-v1 DXVK 3.2.1"
done
ls -lh "$DEST"
echo "DXVK 3.2.1 Android ARM64 build OK (dxvk-modern-v1)"
