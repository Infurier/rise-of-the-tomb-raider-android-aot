/* native_ranges.h - host ELF images whose code the guest may call
 * through the COM bridge (runtime/src/native_call.c).
 *
 * Pure range bookkeeping, split out so tests/test_native_ranges.c
 * can exercise it on the host. One entry per loaded image: the
 * executable PT_LOAD span (call targets: COM vtable methods) and
 * the whole PT_LOAD span (vtables themselves, used to decide that
 * an object's vtable is host-owned before classifying a method).
 *
 * dxvk-modern-v2: DXVK 1.9 was statically linked into libmain, so
 * a single own-image range recognised every COM method and vtable.
 * DXVK 3.2.1 is libdxvk_dxgi.so + libdxvk_d3d11.so, and the single
 * range sent the first guest COM call (IDXGIFactory::EnumAdapters,
 * vtable+0x38) to "dispatch to unknown guest address" on device
 * (CI #36, twice, same place). Every loaded DXVK library is now
 * registered next to libmain, so factory/adapter/output/device/
 * context/swapchain/resource/view/shader/state/query objects and
 * anything QueryInterface hands back from either library forward
 * through the same bridge, with no per-method special cases.
 */
#pragma once
#include <stdint.h>
#include <string.h>

#define W64_NATIVE_RANGES_MAX 8

typedef struct {
    uint64_t code_lo, code_hi;   /* executable segments */
    uint64_t img_lo, img_hi;     /* whole image (vtables) */
    char name[48];
    int is_dxvk;
} w64_native_range_t;

/* Add unless this image (same base) is already registered or the
 * span is empty. Returns the new count. */
static inline int w64_ranges_add(w64_native_range_t *r, int n, int max,
                                 uint64_t code_lo, uint64_t code_hi,
                                 uint64_t img_lo, uint64_t img_hi,
                                 const char *name, int is_dxvk)
{
    if (!code_hi || code_hi <= code_lo || img_hi <= img_lo || n >= max) return n;
    for (int i = 0; i < n; i++)
        if (r[i].img_lo == img_lo && r[i].img_hi == img_hi) return n;
    r[n].code_lo = code_lo; r[n].code_hi = code_hi;
    r[n].img_lo = img_lo;   r[n].img_hi = img_hi;
    r[n].is_dxvk = is_dxvk;
    if (name) { strncpy(r[n].name, name, sizeof r[n].name - 1); r[n].name[sizeof r[n].name - 1] = 0; }
    else r[n].name[0] = 0;
    return n + 1;
}

static inline int w64_ranges_code(const w64_native_range_t *r, int n, uint64_t va)
{
    for (int i = 0; i < n; i++)
        if (va >= r[i].code_lo && va < r[i].code_hi) return 1;
    return 0;
}

static inline int w64_ranges_image(const w64_native_range_t *r, int n, uint64_t va)
{
    for (int i = 0; i < n; i++)
        if (va >= r[i].img_lo && va < r[i].img_hi) return 1;
    return 0;
}
