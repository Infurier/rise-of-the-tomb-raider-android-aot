/*
 * rumble_v1.h - rumble motor -> phone-vibrator amplitude mapping (v3 heavy-only).
 *
 * A phone has one actuator, an Xbox pad has two (left = low-frequency
 * heavy motor, right = high-frequency light motor, each 0..65535).
 * Combining with a plain average (or SDL's 0.6*low + 0.4*high for a
 * single-vibrator input device) dilutes the common single-motor effect:
 * a right-motor-only buzz at full speed would reach the phone at 40%.
 * So: the stronger motor sets the level, the weaker one adds a quarter
 * of itself on top (both motors together feel stronger than either
 * alone), capped at full speed, then linear to Android's 1..255
 * amplitude. Linear, not a boosted curve: that is what emulators do,
 * and the game's own effect levels stay proportional. Any nonzero
 * motor maps to at least 1, never silently to off.
 *
 * Header-only and dependency-free so tests/test_rumble_map.c can pin it
 * on the host; xinput.c is the only runtime caller.
 */
#pragma once
#include <stdint.h>

static inline int w64_rumble_amplitude(uint16_t left, uint16_t right)
{
    uint32_t hi = left > right ? left : right;
    uint32_t lo = left > right ? right : left;
    if (!hi) return 0;
    uint32_t combined = hi + lo / 4;
    if (combined > 65535u) combined = 65535u;
    int amp = (int)((combined * 255u + 32767u) / 65535u);
    return amp < 1 ? 1 : amp > 255 ? 255 : amp;
}

/* rumble-v3 heavy-only (user 2026-12-15: vibration works but is too
 * much/irritating, even small things vibrate; only heavy actions --
 * dangerous, falling, close to death). NO amplitude floor/boost.
 * Raw native amplitude below 128 (~50% combined motor; the logged
 * small effect was 26) is ignored completely. Above it, rescale
 * 128..255 -> 80..255 so a just-heavy effect is clear but not full
 * and full motor stays full. Threshold is tunable from the
 * suppressed/passed/max counters logged in xinput.c. */
#define W64_RUMBLE_HEAVY_THRESHOLD 128
static inline int w64_rumble_heavy_amplitude(int raw)
{
    if (raw < W64_RUMBLE_HEAVY_THRESHOLD) return 0;
    if (raw > 255) raw = 255;
    return 80 + (raw - W64_RUMBLE_HEAVY_THRESHOLD) * 175 /
           (255 - W64_RUMBLE_HEAVY_THRESHOLD);
}
