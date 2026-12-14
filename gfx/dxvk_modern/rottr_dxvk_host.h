// rottr_dxvk_host.h - host callback table between libmain.so and the
// modern DXVK 3.2.1 shared libraries (libdxvk_dxgi.so /
// libdxvk_d3d11.so).
//
// Upstream DXVK statically links its core (util/wsi/dxvk) into EACH
// shared library, so there are two copies of the WSI driver, the
// Vulkan loader and the logger in the process. libmain therefore
// registers this table (and the custom-driver
// vkGetInstanceProcAddr) into both libraries separately, by dlsym
// on each already-loaded DT_NEEDED library
// (gfx/dxvk_modern/hp_platform.cpp). All mutable platform state
// (ANativeWindow, screen size, surface generation, present gate)
// stays in libmain, exactly as in the DXVK-Native 1.9 build; the
// DXVK libraries only ever read it through these callbacks.
//
// This header is copied into the fetched DXVK tree as
// src/util/rottr_dxvk_host.h by tools/build_dxvk_android.sh and is
// also included by libmain, so it must stay plain C.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RottrDxvkHost {
  uint32_t abi; /* = 1 */
  /* DXVK logger line (level: 2 info, 3 warn, 4 error) -> runtime log */
  void (*log_line)(int level, const char* line);
  /* Always-emitted runtime-log line (already formatted) */
  void (*runtime_log)(const char* line);
  /* Current acquired ANativeWindow, or NULL while paused */
  void* (*native_window)(void);
  int (*has_window)(void);
  /* Bumped on every ANativeWindow change (pause/resume) */
  uint64_t (*surface_gen)(void);
  /* Render/screen size set by the launcher */
  void (*screen)(uint32_t* w, uint32_t* h);
  /* Window size DXGI should see: applied buffer geometry, else screen;
   * 0x0 when there is no window (1.9 hp_wsi semantics) */
  void (*window_size)(uint32_t* w, uint32_t* h);
  /* ANativeWindow_setBuffersGeometry; returns 1 when applied */
  int (*resize)(uint32_t w, uint32_t h);
  /* runtime/src/user32.c w64_user32_mode: the EnumDisplaySettings list */
  int (*mode)(int i, int* w, int* h);
  /* Win32 waitable objects as guest handles (runtime k32_sync.c) */
  void* (*sem_create)(uint32_t initial, uint32_t max);
  void (*sem_release)(void* h);
  void (*event_set)(void* h);
  void (*handle_close)(void* h);
  /* Guest QueryPerformanceCounter clock (10 MHz, k32_sync.c) */
  uint64_t (*qpc)(void);
} RottrDxvkHost;

#ifdef __cplusplus
}
#endif

/* Implemented inside each DXVK library (src/util/rottr_dxvk_host.cpp,
 * copied in at build time). libmain never links these directly: the
 * same symbol exists in both DXVK libraries, so it dlsyms each one. */
#ifdef __cplusplus
extern "C" {
#endif
void rottr_dxvk_register_host(const RottrDxvkHost* host);
void rottr_dxvk_set_instance_proc_addr(void* entry);
const RottrDxvkHost* rottr_dxvk_host(void);
void* rottr_dxvk_instance_proc_addr(void);
#ifdef __cplusplus
}
#endif
