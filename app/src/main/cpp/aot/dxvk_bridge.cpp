#include "dxvk_bridge.h"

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

bool dxvk_available() {
    // DXVK-Native is fetched pinned at build time once the COM thunk
    // generator lands (docs/DXVK.md). Until then: honest false.
    return false;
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
