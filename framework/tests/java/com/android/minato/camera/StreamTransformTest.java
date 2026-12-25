package com.android.minato.camera;

import java.lang.reflect.Method;

/**
 * camera2's stream transforms (StreamTransform) against the values of CameraUtils::getRotationTransform's cases, written
 * out from NATIVE_WINDOW_TRANSFORM_*: ROT_90 is 4, ROT_180 3, ROT_270 7, FLIP_H 1 and FLIP_V 2, and its mirrored cases
 * are the flip XOR a turn; and a window's turn back by the display's rotation. On the host's JVM
 * (tools/framework-host-check.sh).
 */
public final class StreamTransformTest {
    private static final int[] ORIENTATIONS = {0, 90, 180, 270};

    public void testTheSensorsTurnAndItsMirror() {
        final int[] back = {0, 4, 3, 7}, mirroredH = {1, 1 ^ 7, 1 ^ 3, 1 ^ 4}, mirroredV = {2, 2 ^ 7, 2 ^ 3, 2 ^ 4};
        for (int index = 0; index < 4; index++) {
            final int orientation = ORIENTATIONS[index];
            check(StreamTransform.of(orientation, false, StreamTransform.MIRROR_MODE_AUTO), back[index],
                    "back " + orientation);
            check(StreamTransform.of(orientation, true, StreamTransform.MIRROR_MODE_AUTO), mirroredH[index],
                    "front " + orientation);
            check(StreamTransform.of(orientation, true, StreamTransform.MIRROR_MODE_NONE), back[index],
                    "front, no mirror, " + orientation);
            check(StreamTransform.of(orientation, false, StreamTransform.MIRROR_MODE_H), mirroredH[index],
                    "mirrored horizontally " + orientation);
            check(StreamTransform.of(orientation, true, StreamTransform.MIRROR_MODE_V), mirroredV[index],
                    "mirrored vertically " + orientation);
        }
        check(StreamTransform.of(45, false, StreamTransform.MIRROR_MODE_AUTO), 0, "no quarter turn");
    }

    public void testAWindowsFramesAreTurnedBackByTheDisplaysRotation() {
        // A back camera at 90: upright in portrait by a turn, as the sensor reads it in one landscape, a half turn in
        // the other. What the legacy API's setDisplayOrientation takes for the same screens (Camera's documentation).
        final int back = StreamTransform.of(90, false, StreamTransform.MIRROR_MODE_AUTO);
        check(StreamTransform.onDisplay(back, 0), 4, "back, portrait");
        check(StreamTransform.onDisplay(back, 1), 0, "back, landscape");
        check(StreamTransform.onDisplay(back, 2), 7, "back, upside down");
        check(StreamTransform.onDisplay(back, 3), 3, "back, the other landscape");
        // A front camera at 270 is mirrored in each.
        final int front = StreamTransform.of(270, true, StreamTransform.MIRROR_MODE_AUTO);
        check(StreamTransform.onDisplay(front, 0), 5, "front, portrait");
        check(StreamTransform.onDisplay(front, 1), 1, "front, landscape");
        check(StreamTransform.onDisplay(front, 2), 6, "front, upside down");
        check(StreamTransform.onDisplay(front, 3), 2, "front, the other landscape");
        for (int transform = 0; transform < 8; transform++) {
            check(StreamTransform.onDisplay(transform, 0), transform, "no rotation");
        }
    }

    private static void check(int answer, int expected, String what) {
        if (answer != expected) {
            throw new AssertionError(what + ": " + answer + ", not " + expected);
        }
    }

    public static void main(String[] args) throws Exception {
        int failed = 0, run = 0;
        for (Method test : StreamTransformTest.class.getDeclaredMethods()) {
            if (!test.getName().startsWith("test")) {
                continue;
            }
            run++;
            try {
                test.invoke(new StreamTransformTest());
            } catch (java.lang.reflect.InvocationTargetException thrown) {
                failed++;
                System.out.println("FAIL " + test.getName() + ": " + thrown.getCause());
            }
        }
        if (failed > 0) {
            System.out.println("StreamTransformTest: " + failed + " of " + run + " failed");
            System.exit(1);
        }
        System.out.println("StreamTransformTest: " + run + " of " + run + " fine");
    }
}
