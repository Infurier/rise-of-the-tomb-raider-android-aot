// rottr_dxvk_host.cpp - per-library host state for modern DXVK.
// Copied into the fetched DXVK 3.2.1 tree as
// src/util/rottr_dxvk_host.cpp by tools/build_dxvk_android.sh, so
// each DXVK shared library (dxgi, d3d11) gets its own copy, matching
// upstream's static-core-per-library layout. libmain registers the
// same callback table into both before any DXVK entry point runs.
#include "rottr_dxvk_host.h"

#include <atomic>
#include <cstdio>

namespace {
RottrDxvkHost g_host = {};
std::atomic<int> g_host_ready{0};
std::atomic<void*> g_gipa{nullptr};

// Build identity, referenced from rottr_dxvk_register_host so it
// survives --gc-sections and is checkable in the shipped .so.
const char kMarker[] =
    "dxvk-modern-v1 DXVK 3.2.1 (83247ae) android-wsi=1 gipa-hook=1 "
    "waitable=guest suboptimal=ok surface-gen=1 cutscene=missing "
    "gpu-profiler=dropped";
}  // namespace

extern "C" {

__attribute__((visibility("default")))
void rottr_dxvk_register_host(const RottrDxvkHost* host) {
  if (!host || host->abi != 1) return;
  g_host = *host;
  g_host_ready.store(1, std::memory_order_release);
  if (g_host.runtime_log) {
    char line[256];
    // One line per DXVK library, so the Download log proves both
    // copies were wired before device creation.
    std::snprintf(line, sizeof line, "[dxvk] %s host-registered=1",
                  kMarker);
    g_host.runtime_log(line);
  }
}

__attribute__((visibility("default")))
void rottr_dxvk_set_instance_proc_addr(void* entry) {
  g_gipa.store(entry, std::memory_order_release);
}

const RottrDxvkHost* rottr_dxvk_host(void) {
  return g_host_ready.load(std::memory_order_acquire) ? &g_host
                                                       : nullptr;
}

void* rottr_dxvk_instance_proc_addr(void) {
  return g_gipa.load(std::memory_order_acquire);
}

}  // extern "C"
