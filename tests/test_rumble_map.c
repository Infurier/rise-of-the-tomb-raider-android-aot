/* Host test: gcc -O1 -Wall -Wextra tests/test_rumble_map.c -o /tmp/t && /tmp/t
 * rumble-v1 motor -> Android amplitude mapping (runtime/src/rumble_v1.h). */
#include <assert.h>
#include <stdio.h>
#include "../runtime/src/rumble_v1.h"

int main(void)
{
    /* off is off, any nonzero motor is on */
    assert(w64_rumble_amplitude(0, 0) == 0);
    assert(w64_rumble_amplitude(1, 0) == 1);
    assert(w64_rumble_amplitude(0, 1) == 1);
    assert(w64_rumble_amplitude(100, 0) == 1);

    /* single motor is not diluted: full right-only = full amplitude,
     * half = half (linear), either side the same */
    assert(w64_rumble_amplitude(65535, 0) == 255);
    assert(w64_rumble_amplitude(0, 65535) == 255);
    assert(w64_rumble_amplitude(32768, 0) == 128);
    assert(w64_rumble_amplitude(0, 32768) == 128);
    assert(w64_rumble_amplitude(16384, 0) == 64);

    /* both motors: stronger sets the level, weaker adds a quarter */
    assert(w64_rumble_amplitude(32768, 32768) == 159);   /* 32768 + 8192 = 40960 */
    assert(w64_rumble_amplitude(40000, 10000) == w64_rumble_amplitude(10000, 40000));
    assert(w64_rumble_amplitude(40000, 10000) > w64_rumble_amplitude(40000, 0));
    assert(w64_rumble_amplitude(65535, 65535) == 255);   /* capped, no overflow */
    assert(w64_rumble_amplitude(60000, 60000) == 255);

    /* monotonic in each motor, always in Android's 0..255 */
    int prev = 0;
    for (int m = 0; m <= 65535; m += 257) {
        int a = w64_rumble_amplitude((uint16_t)m, 20000);
        assert(a >= prev && a >= 0 && a <= 255);
        prev = a;
        int b = w64_rumble_amplitude(20000, (uint16_t)m);
        assert(b == a);
    }
    /* rumble-v3 heavy-only: small effects ignored completely (logged
     * small effect raw=26), no floor; 128..255 rescaled 80..255 */
    assert(w64_rumble_heavy_amplitude(0) == 0);
    assert(w64_rumble_heavy_amplitude(26) == 0);
    assert(w64_rumble_heavy_amplitude(127) == 0);
    assert(w64_rumble_heavy_amplitude(128) == 80);
    assert(w64_rumble_heavy_amplitude(192) == 168);
    assert(w64_rumble_heavy_amplitude(255) == 255);
    assert(w64_rumble_heavy_amplitude(999) == 255);
    prev = 0;
    for (int a = 0; a <= 255; a++) { int o = w64_rumble_heavy_amplitude(a); assert(o >= prev && o <= 255); prev = o; }
    printf("rumble-v3 heavy-only mapping ok\n");
    return 0;
}
