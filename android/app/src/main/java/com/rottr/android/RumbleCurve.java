package com.rottr.android;

/**
 * rumble-v2: native linear amplitude -> phone-vibrator amplitude.
 *
 * Native (runtime/src/rumble_v1.h) combines the two Xbox motors and maps
 * them linearly to 0..255. That is the right game-side level, but a phone
 * LRA is not a pad motor: the first device-proven effect (2026-12-15 log,
 * xinput left=6682 right=0) arrived as 26/255, about 10% drive, which is
 * at or below what a phone actuator can be felt at through a case and a
 * grip. Linear therefore loses exactly the small effects and keeps only
 * the big ones.
 *
 * So the phone side applies a perceptual curve, and only here, so the
 * native motor state and its logs stay the game's real levels:
 *
 *     out = 0                                        if in == 0
 *     out = 48 + 207 * (in / 255)^0.6                otherwise, capped 255
 *
 * A nonzero floor plus a gamma below 1 lifts the low end while keeping
 * the ordering and the headroom: 1 -> 55, 10 -> 78, 26 -> 101 (the logged
 * effect, ~40%: clearly felt, not a jolt), 64 -> 138, 128 -> 185,
 * 192 -> 223, 255 -> 255. Half motor is still well short of full, so a
 * big impact still reads as bigger than an ambient buzz; nothing is
 * boosted past 255 and zero stays exactly zero, so stop/cancel behaviour
 * in RottrActivity is unchanged.
 *
 * Pure and dependency-free so tests/TestRumbleCurve.java can pin it on a
 * host JVM; RottrActivity is the only caller.
 */
final class RumbleCurve {
    private RumbleCurve() { }

    static final int FLOOR = 48;
    static final double GAMMA = 0.6;

    static int phoneAmplitude(int nativeAmplitude) {
        int in = Math.max(0, Math.min(255, nativeAmplitude));
        if (in == 0) return 0;
        int out = (int) Math.round(FLOOR + (255 - FLOOR) * Math.pow(in / 255.0, GAMMA));
        return Math.max(FLOOR, Math.min(255, out));
    }
}
