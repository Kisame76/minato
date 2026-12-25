package com.android.minato.camera;

/**
 * The buffer transform a camera2 stream's frames carry, as cameraserver sets it [read: frameworks/av's
 * CameraUtils::getRotationTransform and CameraDeviceClient::setStreamTransformLocked at android-15.0.0_r1]: the turn by
 * the sensor's orientation, with the mirror of the output's mirror mode (a front camera's by itself), which a
 * SurfaceTexture gives the app in its transform matrix. A window's frames are turned back by the display's rotation too
 * (NATIVE_WINDOW_TRANSFORM_INVERSE_DISPLAY), so that a SurfaceView's preview stays upright however the screen lies.
 * A transform is ANativeWindow's: 1 mirrors horizontally, 2 vertically, 4 then turns by 90 degrees clockwise. Plain
 * Java, so tools/framework-host-check.sh runs its test on the host.
 */
public final class StreamTransform {
    // OutputConfiguration's mirror modes.
    public static final int MIRROR_MODE_AUTO = 0, MIRROR_MODE_NONE = 1, MIRROR_MODE_H = 2, MIRROR_MODE_V = 3;

    private static final int FLIP_H = 1, FLIP_V = 2, ROT_90 = 4;

    private StreamTransform() {
    }

    /** The transform of a camera of {@code orientation} degrees, 0 for an orientation that is no quarter turn. */
    public static int of(int orientation, boolean front, int mirrorMode) {
        if (orientation % 90 != 0) {
            return 0;
        }
        final int turns = orientation / 90 & 3;
        if (mirrorMode == MIRROR_MODE_H || (mirrorMode == MIRROR_MODE_AUTO && front)) {
            // Mirrored first, then turned the other way, as the mirrored picture's sensor turns the other way.
            return transform(true, -turns);
        }
        if (mirrorMode == MIRROR_MODE_V) {
            return transform(true, 2 - turns);
        }
        return transform(false, turns);
    }

    /** {@code transform} on a window while the display's rotation is {@code rotation} (Surface.ROTATION_*). */
    public static int onDisplay(int transform, int rotation) {
        final boolean mirrored = ((transform ^ transform >> 1) & 1) != 0;
        final int turns = (transform & FLIP_V) | (transform & ROT_90) >> 2;
        return transform(mirrored, turns - rotation);
    }

    /** Mirrored horizontally or not, then turned clockwise by quarter turns: two flips are a half turn. */
    private static int transform(boolean mirrored, int turns) {
        final boolean half = (turns & 2) != 0;
        return (mirrored != half ? FLIP_H : 0) | (half ? FLIP_V : 0) | ((turns & 1) != 0 ? ROT_90 : 0);
    }
}
