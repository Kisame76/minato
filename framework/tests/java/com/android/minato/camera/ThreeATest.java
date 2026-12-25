package com.android.minato.camera;

import java.lang.reflect.Method;

/**
 * camera2's 3A state machines over the host's per-frame bits (ThreeA, ADR-0073 decision 3), as CaptureResult's
 * CONTROL_AF_STATE, CONTROL_AE_STATE and CONTROL_AWB_STATE documentation lays out their transitions, on the host's JVM
 * (tools/framework-host-check.sh): the passive AF states in the continuous modes, a trigger's lock and its cancel,
 * AUTO's active scan, AE's search, precapture and lock, AWB's search and lock, and the OFF modes.
 */
public final class ThreeATest {
    private static final int FOCUSING = ThreeA.HOST_FOCUSING, FOCUSED = ThreeA.HOST_FOCUSED;
    private static final int EXPOSING = ThreeA.HOST_EXPOSING, BALANCING = ThreeA.HOST_BALANCING;

    private static ThreeA.Controls continuous() {
        ThreeA.Controls controls = new ThreeA.Controls();
        controls.afMode = ThreeA.AF_MODE_CONTINUOUS_PICTURE;
        controls.aeMode = ThreeA.AE_MODE_ON;
        controls.awbMode = ThreeA.AWB_MODE_AUTO;
        return controls;
    }

    public void testContinuousAfScansPassivelyAndLocksOnTheTrigger() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls controls = continuous();
        check(threeA.frame(controls, FOCUSING).af == ThreeA.AF_PASSIVE_SCAN, "a passive scan while focusing");
        check(threeA.frame(controls, FOCUSED).af == ThreeA.AF_PASSIVE_FOCUSED, "passive focused after it");
        check(threeA.frame(controls, 0).af == ThreeA.AF_PASSIVE_UNFOCUSED, "passive unfocused without the bit");
        ThreeA.Controls trigger = continuous();
        trigger.afTrigger = ThreeA.AF_TRIGGER_START;
        check(threeA.frame(trigger, FOCUSED).af == ThreeA.AF_FOCUSED_LOCKED, "the trigger locks a focused scan");
        check(threeA.frame(controls, FOCUSING).af == ThreeA.AF_FOCUSED_LOCKED, "locked until the cancel");
        ThreeA.Controls cancel = continuous();
        cancel.afTrigger = ThreeA.AF_TRIGGER_CANCEL;
        check(threeA.frame(cancel, FOCUSING).af == ThreeA.AF_PASSIVE_SCAN, "the cancel unlocks");
        check(threeA.frame(trigger, FOCUSING).af == ThreeA.AF_NOT_FOCUSED_LOCKED,
                "a trigger during a scan locks it unfocused");
    }

    public void testAutoAfScansActivelyOnTheTriggerOnly() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls auto = continuous();
        auto.afMode = ThreeA.AF_MODE_AUTO;
        check(threeA.frame(auto, FOCUSING).af == ThreeA.AF_INACTIVE, "inactive before a trigger");
        ThreeA.Controls trigger = continuous();
        trigger.afMode = ThreeA.AF_MODE_AUTO;
        trigger.afTrigger = ThreeA.AF_TRIGGER_START;
        check(threeA.frame(trigger, 0).af == ThreeA.AF_ACTIVE_SCAN, "the trigger's frame scans");
        check(threeA.frame(auto, FOCUSING).af == ThreeA.AF_ACTIVE_SCAN, "scanning while the lens moves");
        check(threeA.frame(auto, FOCUSED).af == ThreeA.AF_FOCUSED_LOCKED, "locked focused when it stops");
        ThreeA.Controls cancel = continuous();
        cancel.afMode = ThreeA.AF_MODE_AUTO;
        cancel.afTrigger = ThreeA.AF_TRIGGER_CANCEL;
        check(threeA.frame(cancel, 0).af == ThreeA.AF_INACTIVE, "inactive after the cancel");
        check(threeA.frame(trigger, 0).af == ThreeA.AF_ACTIVE_SCAN, "a second trigger");
        check(threeA.frame(auto, 0).af == ThreeA.AF_NOT_FOCUSED_LOCKED, "locked unfocused without the bit");
    }

    public void testATriggerLeftInARepeatingRequestEndsAsOnAndroid() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls held = continuous();
        held.afMode = ThreeA.AF_MODE_AUTO;
        held.afTrigger = ThreeA.AF_TRIGGER_START;
        held.aePrecaptureTrigger = ThreeA.AE_PRECAPTURE_TRIGGER_START;
        ThreeA.States states = threeA.frame(held, 0);
        check(states.af == ThreeA.AF_ACTIVE_SCAN && states.ae == ThreeA.AE_PRECAPTURE, "the first frame begins both");
        states = threeA.frame(held, FOCUSING | EXPOSING);
        check(states.af == ThreeA.AF_ACTIVE_SCAN && states.ae == ThreeA.AE_PRECAPTURE, "both run on");
        states = threeA.frame(held, FOCUSED);
        check(states.af == ThreeA.AF_FOCUSED_LOCKED && states.ae == ThreeA.AE_CONVERGED, "both end under the trigger");
        states = threeA.frame(held, FOCUSED);
        check(states.af == ThreeA.AF_ACTIVE_SCAN && states.ae == ThreeA.AE_PRECAPTURE, "and begin again after it");
        threeA = new ThreeA();
        held.afMode = ThreeA.AF_MODE_CONTINUOUS_PICTURE;
        check(threeA.frame(held, FOCUSING).af == ThreeA.AF_NOT_FOCUSED_LOCKED, "a continuous mode locks");
        check(threeA.frame(held, FOCUSED).af == ThreeA.AF_NOT_FOCUSED_LOCKED, "and a second trigger changes nothing");
    }

    public void testOffModesAreInactive() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls off = new ThreeA.Controls();
        off.afMode = ThreeA.AF_MODE_OFF;
        off.aeMode = ThreeA.AE_MODE_OFF;
        off.awbMode = ThreeA.AWB_MODE_OFF;
        ThreeA.States states = threeA.frame(off, FOCUSING | EXPOSING | BALANCING);
        check(states.af == ThreeA.AF_INACTIVE && states.ae == ThreeA.AE_INACTIVE && states.awb == ThreeA.AWB_INACTIVE,
                "every OFF mode inactive");
    }

    public void testAeSearchesConvergesRunsThePrecaptureAndLocks() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls controls = continuous();
        check(threeA.frame(controls, EXPOSING).ae == ThreeA.AE_SEARCHING, "searching while exposing");
        check(threeA.frame(controls, 0).ae == ThreeA.AE_CONVERGED, "converged after it");
        ThreeA.Controls precapture = continuous();
        precapture.aePrecaptureTrigger = ThreeA.AE_PRECAPTURE_TRIGGER_START;
        check(threeA.frame(precapture, 0).ae == ThreeA.AE_PRECAPTURE, "the trigger's frame runs the precapture");
        check(threeA.frame(controls, EXPOSING).ae == ThreeA.AE_PRECAPTURE, "the precapture while exposing");
        check(threeA.frame(controls, 0).ae == ThreeA.AE_CONVERGED, "converged when it ends");
        ThreeA.Controls lock = continuous();
        lock.aeLock = true;
        check(threeA.frame(lock, EXPOSING).ae == ThreeA.AE_LOCKED, "locked with AE_LOCK");
        check(threeA.frame(controls, EXPOSING).ae == ThreeA.AE_SEARCHING, "searching again without it");
    }

    public void testAwbSearchesConvergesAndLocks() {
        ThreeA threeA = new ThreeA();
        ThreeA.Controls controls = continuous();
        check(threeA.frame(controls, BALANCING).awb == ThreeA.AWB_SEARCHING, "searching while balancing");
        check(threeA.frame(controls, 0).awb == ThreeA.AWB_CONVERGED, "converged after it");
        ThreeA.Controls lock = continuous();
        lock.awbLock = true;
        check(threeA.frame(lock, BALANCING).awb == ThreeA.AWB_LOCKED, "locked with AWB_LOCK");
    }

    private static void check(boolean condition, String what) {
        if (!condition) {
            throw new AssertionError(what);
        }
    }

    public static void main(String[] args) throws Exception {
        int failed = 0, run = 0;
        for (Method test : ThreeATest.class.getDeclaredMethods()) {
            if (!test.getName().startsWith("test")) {
                continue;
            }
            run++;
            try {
                test.invoke(new ThreeATest());
            } catch (java.lang.reflect.InvocationTargetException thrown) {
                failed++;
                System.out.println("FAIL " + test.getName() + ": " + thrown.getCause());
            }
        }
        if (failed > 0) {
            System.out.println("ThreeATest: " + failed + " of " + run + " failed");
            System.exit(1);
        }
        System.out.println("ThreeATest: " + run + " of " + run + " fine");
    }
}
