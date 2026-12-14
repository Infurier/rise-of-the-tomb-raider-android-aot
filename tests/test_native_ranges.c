/* Host test: COM bridge host-image ranges (dxvk-modern-v2).
 * cc -std=c11 -Wall -Wextra tests/test_native_ranges.c -o /tmp/t && /tmp/t
 * Layout mirrors the CI #36 device crash: libmain plus two DXVK
 * shared libraries at unrelated ASLR bases, vtable in a RW segment
 * after the executable one, guest PE and HLE sentinels elsewhere. */
#include <assert.h>
#include <stdio.h>
#include "../runtime/src/native_ranges.h"

int main(void)
{
    w64_native_range_t r[W64_NATIVE_RANGES_MAX];
    int n = 0;
    /* libmain */
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0x7000001000, 0x7000800000,
                       0x7000000000, 0x7000900000, "libmain", 0);
    /* libdxvk_dxgi.so: EnumAdapters in code, factory vtable in RW */
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0x71e96e0000, 0x71e9a00000,
                       0x71e9600000, 0x71e9b00000, "libdxvk_dxgi.so", 1);
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0x7200100000, 0x7200c00000,
                       0x7200000000, 0x7200d00000, "libdxvk_d3d11.so", 1);
    assert(n == 3);
    /* duplicate base (anchor + name both matching) and junk spans */
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0x71e96e0000, 0x71e9a00000,
                       0x71e9600000, 0x71e9b00000, "libdxvk_dxgi.so", 1);
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0, 0, 0, 0, "junk", 1);
    n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX, 0x1000, 0x1000, 0x1000, 0x2000, "junk", 1);
    assert(n == 3);

    /* the exact CI #36 shape: DXGI method + vtable recognised */
    assert(w64_ranges_code(r, n, 0x71e978f008));
    assert(w64_ranges_image(r, n, 0x71e9aaa7a8));
    assert(!w64_ranges_code(r, n, 0x71e9aaa7a8));   /* vtable is not code */
    assert(w64_ranges_code(r, n, 0x7200500000));    /* d3d11 context method */
    assert(w64_ranges_code(r, n, 0x7000400000));    /* libmain shim */
    /* boundaries */
    assert(w64_ranges_code(r, n, 0x71e96e0000));
    assert(!w64_ranges_code(r, n, 0x71e9a00000));
    assert(!w64_ranges_image(r, n, 0x71e9b00000));
    /* guest PE, HLE sentinels, heap object, NULL: never host code */
    assert(!w64_ranges_code(r, n, 0x140c6dedb));
    assert(!w64_ranges_code(r, n, 0xe5e30000));
    assert(!w64_ranges_code(r, n, 0x7456a68870));
    assert(!w64_ranges_image(r, n, 0x7456a68870));
    assert(!w64_ranges_code(r, n, 0));
    /* capacity */
    for (int i = 0; i < 16; i++)
        n = w64_ranges_add(r, n, W64_NATIVE_RANGES_MAX,
                           0x8000000000ull + (uint64_t)i * 0x1000000, 0x8000800000ull + (uint64_t)i * 0x1000000,
                           0x8000000000ull + (uint64_t)i * 0x1000000, 0x8000900000ull + (uint64_t)i * 0x1000000,
                           "extra", 1);
    assert(n == W64_NATIVE_RANGES_MAX);
    puts("test_native_ranges: ok");
    return 0;
}
