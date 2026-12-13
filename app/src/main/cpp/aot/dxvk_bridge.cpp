#include "dxvk_bridge.h"

#include <algorithm>
#include <cstdlib>
#include <unordered_map>

#include "translator.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#endif

namespace rottr::aot {

DxvkConfig dxvk_config_for(const PerfConfig& perf,
                           const std::string& cache_dir) {
    DxvkConfig cfg;
    cfg.cache_dir = cache_dir;
    cfg.async_compile = true;
    cfg.state_cache = true;
    // At 80-120 FPS the GPU is the wall; keep compiler threads off
    // the prime cores the translated game threads pin to.
    cfg.compiler_threads = perf.fps_cap >= 90 ? 2 : 4;
    cfg.max_frame_latency = 1;
    cfg.hud = false;
    cfg.log_level = "none";
    return cfg;
}

std::vector<std::pair<std::string, std::string>> dxvk_environment(
    const DxvkConfig& cfg) {
    std::vector<std::pair<std::string, std::string>> env = {
        {"DXVK_ASYNC", cfg.async_compile ? "1" : "0"},
        {"DXVK_STATE_CACHE", cfg.state_cache ? "1" : "0"},
        {"DXVK_LOG_LEVEL", cfg.log_level},
        {"DXVK_HUD", cfg.hud ? "fps" : "0"},
        {"DXVK_WSI_DRIVER", "Android"},
    };
    if (!cfg.cache_dir.empty())
        env.push_back({"DXVK_STATE_CACHE_PATH", cfg.cache_dir});
    return env;
}

std::string dxvk_conf_text(const DxvkConfig& cfg) {
    std::string out = "# ROTTR AOT DXVK config (com.rottr.android)\n";
    out += "dxvk.enableStateCache = ";
    out += cfg.state_cache ? "True\n" : "False\n";
    out += "dxvk.numCompilerThreads = " +
           std::to_string(cfg.compiler_threads) + "\n";
    out += "dxgi.maxFrameLatency = " +
           std::to_string(cfg.max_frame_latency) + "\n";
    out += "d3d11.maxFrameLatency = " +
           std::to_string(cfg.max_frame_latency) + "\n";
    // ROTTR is DX11-forced; never let DXVK advertise DX12 paths.
    out += "dxgi.hideNvidiaGpu = False\n";
    return out;
}

namespace {
std::unordered_map<std::string, uint64_t>& dxvk_entries() {
    static std::unordered_map<std::string, uint64_t> entries;
    return entries;
}
void*& dxvk_handle() {
    static void* handle = nullptr;
    return handle;
}
}  // namespace

bool dxvk_available() {
    return dxvk_entries().count("D3D11CreateDevice") != 0;
}

std::vector<std::string> dxvk_library_candidates(
    const std::string& path) {
    std::vector<std::string> out;
    auto add = [&](const std::string& candidate) {
        if (!candidate.empty() &&
            std::find(out.begin(), out.end(), candidate) == out.end())
            out.push_back(candidate);
    };
    std::string base = path;
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) base = path.substr(slash + 1);
    if (base.empty()) base = "libdxvk_d3d11.so";
    // Soname first: resolves via the app linker namespace from
    // the APK (lib/arm64-v8a/) or the extracted nativeLibraryDir
    // (.../lib/arm64/) alike.
    add(base);
    add(path);
    // Directory-name variants: APK stores arm64-v8a, the
    // extracted dir is arm64; accept either spelling.
    for (const char* pair :
         {"/lib/arm64/", "/lib/arm64-v8a/", "/arm64/", "/arm64-v8a/"}) {
        std::string variant = path;
        size_t pos = variant.find(pair);
        if (pos == std::string::npos) continue;
        std::string pair_str(pair);
        std::string replacement =
            pair_str.find("arm64-v8a") != std::string::npos
                ? pair_str.replace(pair_str.find("arm64-v8a"), 9,
                                   "arm64")
                : pair_str.replace(pair_str.find("arm64"), 5,
                                   "arm64-v8a");
        variant.replace(pos, std::string(pair).size(), replacement);
        add(variant);
    }
    if (slash != std::string::npos)
        add(path.substr(0, slash + 1) + base);
    return out;
}

bool dxvk_load_library(const std::string& path, std::string& error) {
#if defined(__linux__) || defined(__ANDROID__)
    // DXVK's d3d11 library depends on its dxgi sibling; load it
    // by soname first so the dependency resolves from the same
    // APK/nativeLibraryDir namespace.
    if (path.find("libdxvk_d3d11") != std::string::npos) {
        for (const std::string& candidate : dxvk_library_candidates(
                 path.substr(0, path.find("libdxvk_d3d11")) +
                 "libdxvk_dxgi.so")) {
            if (dlopen(candidate.c_str(), RTLD_NOW | RTLD_GLOBAL))
                break;
        }
    }
    void* handle = nullptr;
    std::string errors;
    for (const std::string& candidate :
         dxvk_library_candidates(path)) {
        dlerror();
        handle = dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle) break;
        const char* dl_error = dlerror();
        if (!errors.empty()) errors += "; ";
        errors += candidate + ": " +
                  (dl_error ? dl_error : "dlopen failed");
    }
    dxvk_handle() = handle;
    if (!handle) {
        error = errors.empty() ? "dlopen failed" : errors;
        return false;
    }
    for (const char* symbol :
         {"D3D11CreateDevice", "D3D11CreateDeviceAndSwapChain",
          "CreateDXGIFactory", "CreateDXGIFactory1",
          "CreateDXGIFactory2"}) {
        void* addr = dlsym(handle, symbol);
        if (addr)
            dxvk_entries()[symbol] = uint64_t(uintptr_t(addr));
    }
    if (!dxvk_available()) {
        error = "D3D11CreateDevice not exported by " + path;
        return false;
    }
    return true;
#else
    (void)path;
    error = "DXVK loading requires Linux/Android";
    return false;
#endif
}

bool dxvk_set_native_window(void* native_window) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!dxvk_handle()) return false;
    using Setter = void (*)(void*);
    auto setter = reinterpret_cast<Setter>(
        dlsym(dxvk_handle(), "rottr_dxvk_set_native_window"));
    if (!setter) return false;
    setter(native_window);
    return true;
#else
    (void)native_window;
    return false;
#endif
}

uint64_t dxvk_entry_address(const std::string& symbol) {
    auto it = dxvk_entries().find(symbol);
    return it == dxvk_entries().end() ? 0 : it->second;
}

std::vector<uint32_t> generate_com_thunk(const ComMethod& method) {
    std::vector<uint32_t> w;
    auto emit = [&](uint32_t word) { w.push_back(word); };
    // Preserve host-caller-saved pinned guest regs + return address:
    // stp x12,x13,[sp,#-16]! ; stp x14,x15 ; stp x30,xzr
    // stp q0,q1,[sp,#-32]! ... q14,q15
    emit(0xA9BF37ECu);  // stp x12, x13, [sp, #-16]!
    emit(0xA9BF3FEEu);  // stp x14, x15, [sp, #-16]!
    emit(0xA9BF7FFEu);  // stp x30, xzr, [sp, #-16]!
    for (int q = 0; q < 16; q += 2)
        emit(0xADBF0000u | (uint32_t(q + 1) << 10) | (31u << 5) |
             uint32_t(q));  // stp qN, qN+1, [sp, #-32]!
    // Marshal Win64 -> AAPCS64 integer args.
    // rcx=x20 rdx=x21 r8=x27 r9=x28; stack args at [guest rsp+0x28]
    // (return address slot + 32-byte shadow space).
    static const uint8_t kGuestArgReg[4] = {20, 21, 27, 28};
    int int_args = method.int_args < 1 ? 1 : method.int_args;
    if (int_args > 8) int_args = 8;
    for (int i = 0; i < int_args && i < 4; ++i)
        emit(arm64_mov_reg(uint8_t(i), kGuestArgReg[i]));
    for (int i = 4; i < int_args; ++i)
        emit(arm64_ldr_imm(uint8_t(i), 23 /*guest rsp*/,
                           uint16_t(0x28 + (i - 4) * 8)));
    if (method.arg_class == ComArgClass::kFloat) {
        // Win64 float arg in xmm3 (guest v3) -> AAPCS64 s0.
        // fmov s0, s3
        emit(0x1E204060u);
    }
    // x16 = this->vtable[method]; blr x16. this is guest rcx (x20),
    // preserved across arg marshalling above.
    emit(arm64_ldr_imm(16, 20, 0));  // ldr x16, [x20]
    emit(arm64_ldr_imm(16, 16,
                       uint16_t(method.vtable_index * 8)));
    emit(0xD63F0200u);  // blr x16
    // Result x0 -> guest rax (x19). Present accounting for the
    // swapchain present method happens in the host stub wrapper,
    // not in generated code.
    emit(arm64_mov_reg(19, 0));
    // Restore in reverse order.
    for (int q = 14; q >= 0; q -= 2)
        emit(0xACC10000u | (uint32_t(q + 1) << 10) | (31u << 5) |
             uint32_t(q));  // ldp qN, qN+1, [sp], #32
    emit(0xA8C17FFEu);  // ldp x30, xzr, [sp], #16
    emit(0xA8C13FEEu);  // ldp x14, x15, [sp], #16
    emit(0xA8C137ECu);  // ldp x12, x13, [sp], #16
    emit(arm64_ret());
    return w;
}

const std::vector<ComMethod>& dxvk_com_methods() {
    static const std::vector<ComMethod> methods = {
        // IUnknown
        {"IUnknown", "QueryInterface", 0, 3, ComArgClass::kIntPtr},
        {"IUnknown", "AddRef", 1, 1, ComArgClass::kIntPtr},
        {"IUnknown", "Release", 2, 1, ComArgClass::kIntPtr},
        // IDXGIFactory / IDXGISwapChain (present path)
        {"IDXGIFactory", "CreateSwapChain", 10, 4, ComArgClass::kIntPtr},
        {"IDXGISwapChain", "Present", 8, 3, ComArgClass::kIntPtr},
        {"IDXGISwapChain", "GetBuffer", 9, 4, ComArgClass::kIntPtr},
        {"IDXGISwapChain", "ResizeBuffers", 13, 5, ComArgClass::kIntPtr},
        // ID3D11Device
        {"ID3D11Device", "CreateBuffer", 3, 4, ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateTexture2D", 5, 4, ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateShaderResourceView", 7, 4,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateRenderTargetView", 9, 4,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateDepthStencilView", 10, 4,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateVertexShader", 12, 5,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreatePixelShader", 15, 5,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateInputLayout", 17, 6,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "CreateSamplerState", 23, 3,
         ComArgClass::kIntPtr},
        {"ID3D11Device", "GetImmediateContext", 40, 2,
         ComArgClass::kIntPtr},
        // ID3D11DeviceContext (hot draw path)
        {"ID3D11DeviceContext", "VSSetShader", 11, 4,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "PSSetShader", 9, 4,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "DrawIndexed", 12, 4,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "Draw", 13, 3, ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "Map", 14, 6, ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "Unmap", 15, 3, ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "IASetInputLayout", 17, 2,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "IASetVertexBuffers", 18, 6,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "IASetIndexBuffer", 19, 4,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "OMSetRenderTargets", 33, 4,
         ComArgClass::kIntPtr},
        {"ID3D11DeviceContext", "ClearRenderTargetView", 50, 3,
         ComArgClass::kFloat},
        {"ID3D11DeviceContext", "ClearDepthStencilView", 53, 5,
         ComArgClass::kFloat},
    };
    return methods;
}

PresentStats& present_stats() {
    static PresentStats stats;
    return stats;
}
void note_real_present(int64_t now_ns) {
    PresentStats& s = present_stats();
    ++s.real_presents;
    s.last_present_ns = now_ns;
}


namespace {
// Minimal DXGI/D3D11 ABI structs (layout identical Win64/AAPCS64
// for these integer/pointer-only descriptors).
struct DxgiRational { uint32_t numerator, denominator; };
struct DxgiModeDesc {
    uint32_t width, height;
    DxgiRational refresh;
    uint32_t format, scanline_ordering, scaling;
};
struct DxgiSampleDesc { uint32_t count, quality; };
struct DxgiSwapChainDesc {
    DxgiModeDesc buffer_desc;
    DxgiSampleDesc sample_desc;
    uint32_t buffer_usage;
    uint32_t buffer_count;
    void* output_window;
    int32_t windowed;
    uint32_t swap_effect;
    uint32_t flags;
};
struct Guid {
    uint32_t data1; uint16_t data2, data3; uint8_t data4[8];
};
using ComReleaseFn = uint32_t (*)(void*);
uint32_t com_release(void* obj) {
    if (!obj) return 0;
    auto* vtable = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<ComReleaseFn>(vtable[2])(obj);
}
template <typename Fn>
Fn com_method(void* obj, int index) {
    auto* vtable = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vtable[index]);
}
}  // namespace

DxvkProbeResult dxvk_probe_device_swapchain(
    void* native_window, uint32_t width, uint32_t height,
    uint32_t frames, const std::string& library_path,
    const std::string& cache_dir) {
    DxvkProbeResult result;
    if (!native_window) {
        result.stage = "no ANativeWindow (surface not created)";
        return result;
    }
    if (width == 0) width = 1280;
    if (height == 0) height = 720;
    if (frames == 0) frames = 30;
    // Environment must be set before DXVK initializes its WSI.
    PerfConfig perf;
    DxvkConfig cfg = dxvk_config_for(perf, cache_dir);
    for (auto& [key, value] : dxvk_environment(cfg))
        setenv(key.c_str(), value.c_str(), 1);
    setenv("ROTTR_DISPLAY_WIDTH", std::to_string(width).c_str(), 1);
    setenv("ROTTR_DISPLAY_HEIGHT", std::to_string(height).c_str(), 1);
    setenv("ROTTR_DISPLAY_REFRESH", "120", 1);
    if (!cache_dir.empty()) {
        setenv("DXVK_LOG_PATH", cache_dir.c_str(), 1);
        setenv("DXVK_STATE_CACHE_PATH", cache_dir.c_str(), 1);
    }
    result.stage = "dlopen DXVK";
    if (!dxvk_available()) {
        std::string error;
        if (!dxvk_load_library(library_path, error)) {
            result.error = error;
            return result;
        }
    }
    result.library_loaded = true;
    result.stage = "set ANativeWindow";
    result.window_set = dxvk_set_native_window(native_window);
    if (!result.window_set) {
        result.error = "rottr_dxvk_set_native_window not exported";
        return result;
    }
    using CreateFn = int32_t (*)(void*, int32_t, void*, uint32_t,
                                 const uint32_t*, uint32_t, uint32_t,
                                 const DxgiSwapChainDesc*, void**,
                                 void**, uint32_t*, void**);
    auto create = reinterpret_cast<CreateFn>(uintptr_t(
        dxvk_entry_address("D3D11CreateDeviceAndSwapChain")));
    if (!create) {
        result.stage = "resolve D3D11CreateDeviceAndSwapChain";
        result.error = "symbol missing from DXVK library";
        return result;
    }
    DxgiSwapChainDesc desc = {};
    desc.buffer_desc.width = width;
    desc.buffer_desc.height = height;
    desc.buffer_desc.refresh = {120, 1};
    desc.buffer_desc.format = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    desc.sample_desc = {1, 0};
    desc.buffer_usage = 0x20;  // DXGI_USAGE_RENDER_TARGET_OUTPUT
    desc.buffer_count = 3;
    desc.output_window = reinterpret_cast<void*>(uintptr_t(1));
    desc.windowed = 1;
    desc.swap_effect = 0;  // DXGI_SWAP_EFFECT_DISCARD
    const uint32_t levels[] = {0xB100, 0xB000, 0xA100, 0xA000};
    void* swapchain = nullptr;
    void* device = nullptr;
    void* context = nullptr;
    uint32_t feature_level = 0;
    result.stage = "D3D11CreateDeviceAndSwapChain";
    int32_t hr = create(nullptr, 1 /*D3D_DRIVER_TYPE_HARDWARE*/,
                        nullptr, 0, levels, 4, 7 /*D3D11_SDK_VERSION*/,
                        &desc, &swapchain, &device, &feature_level,
                        &context);
    result.hresult = hr;
    result.feature_level = feature_level;
    if (hr < 0 || !device || !swapchain || !context) {
        result.error = "device/swapchain creation failed";
        com_release(context);
        com_release(swapchain);
        com_release(device);
        return result;
    }
    result.device_created = true;
    result.swapchain_created = true;
    // Back buffer -> render target view -> clear -> Present.
    static const Guid kTexture2dIid = {
        0x6f15aaf2, 0xd208, 0x4e89,
        {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
    void* back_buffer = nullptr;
    result.stage = "IDXGISwapChain::GetBuffer";
    using GetBufferFn = int32_t (*)(void*, uint32_t, const Guid*,
                                    void**);
    hr = com_method<GetBufferFn>(swapchain, 9)(
        swapchain, 0, &kTexture2dIid, &back_buffer);
    result.hresult = hr;
    void* rtv = nullptr;
    if (hr >= 0 && back_buffer) {
        result.stage = "ID3D11Device::CreateRenderTargetView";
        using CreateRtvFn = int32_t (*)(void*, void*, const void*,
                                        void**);
        hr = com_method<CreateRtvFn>(device, 9)(device, back_buffer,
                                                nullptr, &rtv);
        result.hresult = hr;
        result.render_target_created = hr >= 0 && rtv != nullptr;
    }
    if (result.render_target_created) {
        using ClearFn = void (*)(void*, void*, const float*);
        using PresentFn = int32_t (*)(void*, uint32_t, uint32_t);
        auto clear = com_method<ClearFn>(context, 50);
        auto present = com_method<PresentFn>(swapchain, 8);
        result.stage = "Present";
        for (uint32_t i = 0; i < frames; ++i) {
            // Jungle green -> gold pulse: visible proof on panel.
            float t = frames > 1 ? float(i) / float(frames - 1) : 0;
            float color[4] = {0.05f + 0.75f * t, 0.25f + 0.45f * t,
                              0.12f, 1.0f};
            clear(context, rtv, color);
            hr = present(swapchain, 1, 0);
            result.hresult = hr;
            if (hr < 0) break;
            ++result.presents;
            note_real_present(0);
        }
        if (result.presents == frames) result.stage = "complete";
    }
    com_release(rtv);
    com_release(back_buffer);
    com_release(context);
    com_release(swapchain);
    com_release(device);
    return result;
}

}  // namespace rottr::aot
