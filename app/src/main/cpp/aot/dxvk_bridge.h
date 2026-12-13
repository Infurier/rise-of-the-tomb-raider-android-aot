// DX11 -> Vulkan bridge (DXVK-Native) integration surface.
//
// The game dynamically loads d3d11.dll / dxgi.dll; the HLE module
// table binds those names to this bridge. DXVK-Native is an ARM64
// D3D11 implementation over Vulkan: its COM objects use AAPCS64
// vtables, while translated guest code calls through vtables with
// Win64 register conventions (rcx=this, rdx/r8/r9, stack args,
// return rax). Every COM method therefore goes through a generated
// thunk that:
//   1. preserves pinned guest regs (x12-x15, q0-q15) the host ABI
//      would clobber,
//   2. marshals Win64 args to AAPCS64 (x0-x7, stack),
//   3. calls the DXVK method,
//   4. marshals the result back to rax/xmm0.
// Thunks are generated ahead of time per interface/method signature
// class (integer/pointer args only in the D3D11 surface the game
// uses; float args travel in xmm and are handled by the FP class).
// No JIT: thunk code is part of the AOT bundle.
//
// This file is the config + binding layer that exists today. The
// DXVK-Native library itself is fetched at build time (pinned,
// never committed) once the thunk generator lands; until then
// dxvk_available() is honestly false and D3D11CreateDevice resolves
// to an unimplemented HLE miss, never fake success.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "perf.h"

namespace rottr::aot {

struct DxvkConfig {
    bool async_compile = true;    // DXVK_ASYNC: no compile stutter
    bool state_cache = true;      // pipeline state cache on disk
    int compiler_threads = 4;     // background shader compile
    int max_frame_latency = 1;    // low latency at high FPS
    bool hud = false;             // DXVK_HUD off; launcher HUD instead
    std::string log_level = "none";  // errors only via bridge log
    std::string cache_dir;        // app-private shader cache path
};

// Derive DXVK config from the perf model (120 FPS target: async on,
// latency 1, ZeroFG handled by the presenter, not DXVK).
DxvkConfig dxvk_config_for(const PerfConfig& perf,
                           const std::string& cache_dir);

// Environment assignments to set before loading DXVK-Native.
std::vector<std::pair<std::string, std::string>> dxvk_environment(
    const DxvkConfig& cfg);

// dxvk.conf file contents (per-game overrides).
std::string dxvk_conf_text(const DxvkConfig& cfg);

// True only when the DXVK-Native library is present and its
// D3D11CreateDevice entry resolved. The bridge never fakes a
// device: until dxvk_load_library() succeeds this is false.
bool dxvk_available();

// dlopen a fetched/built DXVK-Native library (tools/fetch_dxvk.sh
// pins the source; the Android build cross-compiles it) and
// resolve D3D11CreateDevice / CreateDXGIFactory1. Returns false
// with `error` set when the library or symbols are missing.
bool dxvk_load_library(const std::string& path, std::string& error);
// Candidate dlopen names for a DXVK library path, in try order:
// the bare soname first (Android's linker resolves it from the
// APK/nativeLibraryDir namespace even when native libs are NOT
// extracted -- the device failure this fixes: nativeLibraryDir
// reported .../lib/arm64, the full path did not exist because
// extractNativeLibs was off, and dlopen(full path) failed with
// "not found" while the library sat in lib/arm64-v8a/ in the
// APK), then the given path, then arm64 <-> arm64-v8a directory
// variants of it.
std::vector<std::string> dxvk_library_candidates(
    const std::string& path);
// Resolved host entry points (0 until loaded), for the thunk layer.
uint64_t dxvk_entry_address(const std::string& symbol);
// Hand the launcher ANativeWindow to the DXVK Android WSI backend
// (rottr_dxvk_set_native_window in the built library). Call after
// dxvk_load_library, before the game creates a swapchain. Returns
// false when the library/WSI setter is absent.
bool dxvk_set_native_window(void* native_window);

// COM thunk signature classes for the AOT thunk generator.
enum class ComArgClass {
    kIntPtr,   // integer/pointer args only
    kFloat,    // float/double args in xmm registers
    kStruct,   // by-value struct (rare; explicit thunk)
};
struct ComMethod {
    const char* interface_name;
    const char* method_name;
    int vtable_index;
    int int_args;        // including this
    ComArgClass arg_class;
};
// The D3D11/DXGI methods ROTTR's renderer is expected to call first
// (device creation -> swapchain -> present). The full table is
// harvested from the game's import/vtable usage during bring-up.
const std::vector<ComMethod>& dxvk_com_methods();

// Present-path stats for the HUD/perf model (real frames only;
// ZeroFG generated frames are counted by the presenter separately).
struct PresentStats {
    uint64_t real_presents = 0;
    uint64_t generated_presents = 0;
    int64_t last_present_ns = 0;
};
// Generate the AOT COM thunk for one method: preserve pinned guest
// regs (x12-x15, q0-q15, x30), marshal Win64 args (rcx=x20,
// rdx=x21, r8=x27, r9=x28, stack args at guest rsp+0x28...) to
// AAPCS64 (x0-x7), load vtable[method] into x16, blr, move result
// x0 -> rax (x19), restore, ret. Float class additionally moves
// the Win64 xmm3 float argument to AAPCS64 s0. Thunk words are
// part of the AOT bundle / loader stub area — generated ahead of
// time, never at runtime during play.
std::vector<uint32_t> generate_com_thunk(const ComMethod& method);

// Device execution gate probe: dlopen DXVK, hand it the
// ANativeWindow, D3D11CreateDeviceAndSwapChain, clear + Present
// `frames` real frames through the COM vtables (AAPCS64 host
// side), release everything. Every stage is reported honestly;
// a failure names the stage + HRESULT instead of faking a device.
struct DxvkProbeResult {
    bool library_loaded = false;
    bool window_set = false;
    bool device_created = false;
    bool swapchain_created = false;
    bool render_target_created = false;
    uint64_t presents = 0;
    int32_t hresult = 0;
    uint32_t feature_level = 0;
    std::string stage = "not run";
    std::string error;
};
DxvkProbeResult dxvk_probe_device_swapchain(
    void* native_window, uint32_t width, uint32_t height,
    uint32_t frames, const std::string& library_path,
    const std::string& cache_dir);

PresentStats& present_stats();
void note_real_present(int64_t now_ns);

}  // namespace rottr::aot
