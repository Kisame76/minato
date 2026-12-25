package com.android.minato.camera;

/**
 * camera2's 3A state machines for one open camera (ADR-0073 decision 3), run per frame from the request's controls
 * and the host's state bits (guest_interface.h's APKRT_CAMERA_STATE_*), as CaptureResult's CONTROL_AF_STATE,
 * CONTROL_AE_STATE and CONTROL_AWB_STATE documentation lays out their transitions:
 * - AF: OFF and EDOF are INACTIVE. In CONTINUOUS_PICTURE and CONTINUOUS_VIDEO the state is PASSIVE_SCAN while the lens
 *   moves, else PASSIVE_FOCUSED or PASSIVE_UNFOCUSED; a START trigger locks it at once (FOCUSED_LOCKED from a focused
 *   frame, else NOT_FOCUSED_LOCKED) until a CANCEL. In AUTO and MACRO the state is INACTIVE until a START trigger, then
 *   ACTIVE_SCAN while the lens moves and FOCUSED_LOCKED or NOT_FOCUSED_LOCKED once it stops; a CANCEL makes it INACTIVE.
 * - AE: OFF is INACTIVE; AE_LOCK is LOCKED; a precapture START trigger runs PRECAPTURE until the exposure no longer
 *   moves; otherwise SEARCHING while it moves, else CONVERGED.
 * - A START that an app leaves in its repeating request comes again with each frame [read: the emulator's camera,
 *   hardware/google/camera's EmulatedRequestState.cpp at android-15.0.0_r1]: it ends no scan and no precapture that
 *   runs, begins the next one after its end, and leaves a continuous mode's lock as it is.
 * - AWB: OFF is INACTIVE; AWB_LOCK is LOCKED; SEARCHING while the white balance moves, else CONVERGED.
 * Plain Java, so tools/framework-host-check.sh runs its test on the host.
 */
public final class ThreeA {
    // The host's state bits.
    public static final int HOST_FOCUSING = 1, HOST_FOCUSED = 2, HOST_EXPOSING = 4, HOST_BALANCING = 8;

    // camera2's control values (CameraMetadata).
    public static final int AF_MODE_OFF = 0, AF_MODE_AUTO = 1, AF_MODE_MACRO = 2, AF_MODE_CONTINUOUS_VIDEO = 3,
            AF_MODE_CONTINUOUS_PICTURE = 4, AF_MODE_EDOF = 5;
    public static final int AF_TRIGGER_IDLE = 0, AF_TRIGGER_START = 1, AF_TRIGGER_CANCEL = 2;
    public static final int AE_MODE_OFF = 0, AE_MODE_ON = 1;
    public static final int AE_PRECAPTURE_TRIGGER_IDLE = 0, AE_PRECAPTURE_TRIGGER_START = 1,
            AE_PRECAPTURE_TRIGGER_CANCEL = 2;
    public static final int AWB_MODE_OFF = 0, AWB_MODE_AUTO = 1;

    // camera2's states.
    public static final int AF_INACTIVE = 0, AF_PASSIVE_SCAN = 1, AF_PASSIVE_FOCUSED = 2, AF_ACTIVE_SCAN = 3,
            AF_FOCUSED_LOCKED = 4, AF_NOT_FOCUSED_LOCKED = 5, AF_PASSIVE_UNFOCUSED = 6;
    public static final int AE_INACTIVE = 0, AE_SEARCHING = 1, AE_CONVERGED = 2, AE_LOCKED = 3,
            AE_FLASH_REQUIRED = 4, AE_PRECAPTURE = 5;
    public static final int AWB_INACTIVE = 0, AWB_SEARCHING = 1, AWB_CONVERGED = 2, AWB_LOCKED = 3;

    /** A frame's request controls that 3A reads. */
    public static final class Controls {
        public int afMode = AF_MODE_OFF, afTrigger = AF_TRIGGER_IDLE;
        public int aeMode = AE_MODE_ON, aePrecaptureTrigger = AE_PRECAPTURE_TRIGGER_IDLE;
        public boolean aeLock, awbLock;
        public int awbMode = AWB_MODE_AUTO;
    }

    /** A frame's states. */
    public static final class States {
        public int af, ae, awb;
    }

    private int mAf = AF_INACTIVE;
    private boolean mPrecapture;

    /** The states of the next frame, captured with {@code controls}, whose host bits are {@code host}. */
    public States frame(Controls controls, int host) {
        States states = new States();
        states.af = af(controls, host);
        states.ae = ae(controls, host);
        states.awb = awb(controls, host);
        return states;
    }

    private int af(Controls controls, int host) {
        final boolean focusing = (host & HOST_FOCUSING) != 0, focused = (host & HOST_FOCUSED) != 0;
        switch (controls.afMode) {
            case AF_MODE_CONTINUOUS_PICTURE:
            case AF_MODE_CONTINUOUS_VIDEO: {
                boolean locked = mAf == AF_FOCUSED_LOCKED || mAf == AF_NOT_FOCUSED_LOCKED;
                if (controls.afTrigger == AF_TRIGGER_CANCEL) {
                    locked = false;
                } else if (controls.afTrigger == AF_TRIGGER_START && !locked) {
                    mAf = focused && !focusing ? AF_FOCUSED_LOCKED : AF_NOT_FOCUSED_LOCKED;
                    return mAf;
                }
                if (!locked) {
                    mAf = focusing ? AF_PASSIVE_SCAN : focused ? AF_PASSIVE_FOCUSED : AF_PASSIVE_UNFOCUSED;
                }
                return mAf;
            }
            case AF_MODE_AUTO:
            case AF_MODE_MACRO: {
                if (controls.afTrigger == AF_TRIGGER_CANCEL) {
                    mAf = AF_INACTIVE;
                } else if (mAf == AF_ACTIVE_SCAN) {
                    if (!focusing) {
                        mAf = focused ? AF_FOCUSED_LOCKED : AF_NOT_FOCUSED_LOCKED;
                    }
                } else if (controls.afTrigger == AF_TRIGGER_START) {
                    mAf = AF_ACTIVE_SCAN;
                } else if (mAf != AF_FOCUSED_LOCKED && mAf != AF_NOT_FOCUSED_LOCKED) {
                    mAf = AF_INACTIVE;
                }
                return mAf;
            }
            default:
                mAf = AF_INACTIVE;
                return mAf;
        }
    }

    private int ae(Controls controls, int host) {
        final boolean exposing = (host & HOST_EXPOSING) != 0;
        if (controls.aeMode == AE_MODE_OFF) {
            mPrecapture = false;
            return AE_INACTIVE;
        }
        if (controls.aePrecaptureTrigger == AE_PRECAPTURE_TRIGGER_CANCEL) {
            mPrecapture = false;
        } else if (controls.aePrecaptureTrigger == AE_PRECAPTURE_TRIGGER_START && !mPrecapture) {
            mPrecapture = true;
            return AE_PRECAPTURE;
        }
        if (mPrecapture) {
            if (exposing) {
                return AE_PRECAPTURE;
            }
            mPrecapture = false;
        }
        if (controls.aeLock) {
            return AE_LOCKED;
        }
        return exposing ? AE_SEARCHING : AE_CONVERGED;
    }

    private static int awb(Controls controls, int host) {
        if (controls.awbMode == AWB_MODE_OFF) {
            return AWB_INACTIVE;
        }
        if (controls.awbLock) {
            return AWB_LOCKED;
        }
        return (host & HOST_BALANCING) != 0 ? AWB_SEARCHING : AWB_CONVERGED;
    }
}
