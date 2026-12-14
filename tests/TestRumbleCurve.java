package com.rottr.android;

/* Host test:
 *   javac -d /tmp/rumble-test \
 *     android/app/src/main/java/com/rottr/android/RumbleCurve.java \
 *     tests/TestRumbleCurve.java \
 *     && java -cp /tmp/rumble-test com.rottr.android.TestRumbleCurve
 * rumble-v2 phone curve; the native linear motor mapping is pinned
 * separately by tests/test_rumble_map.c. */
public final class TestRumbleCurve {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        // Off stays off; out-of-range input is clamped, never wrapped.
        check(RumbleCurve.phoneAmplitude(0) == 0, "zero");
        check(RumbleCurve.phoneAmplitude(-5) == 0, "negative");
        check(RumbleCurve.phoneAmplitude(999) == 255, "over-range");

        // Pinned curve, including the device-logged first effect (26).
        check(RumbleCurve.phoneAmplitude(1) == 55, "1");
        check(RumbleCurve.phoneAmplitude(10) == 78, "10");
        check(RumbleCurve.phoneAmplitude(26) == 101, "26 logged effect");
        check(RumbleCurve.phoneAmplitude(64) == 138, "64");
        check(RumbleCurve.phoneAmplitude(128) == 185, "128");
        check(RumbleCurve.phoneAmplitude(192) == 223, "192");
        check(RumbleCurve.phoneAmplitude(255) == 255, "255");

        // Every nonzero level is perceptible, capped, and monotonic, and
        // half motor keeps real headroom below full (not violent).
        int prev = 0;
        for (int in = 1; in <= 255; in++) {
            int out = RumbleCurve.phoneAmplitude(in);
            check(out >= RumbleCurve.FLOOR && out <= 255, "range " + in);
            check(out >= prev, "monotonic " + in);
            prev = out;
        }
        check(RumbleCurve.phoneAmplitude(128) < 200, "half-motor headroom");
        System.out.println("rumble-v2 curve ok");
    }
}
