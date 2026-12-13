#include "dxvk_bridge.h"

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

bool dxvk_load_library(const std::string& path, std::string& error) {
#if defined(__linux__) || defined(__ANDROID__)
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    dxvk_handle() = handle;
    if (!handle) {
        const char* dl_error = dlerror();
        error = dl_error ? dl_error : "dlopen failed";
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

}  // namespace rottr::aot
