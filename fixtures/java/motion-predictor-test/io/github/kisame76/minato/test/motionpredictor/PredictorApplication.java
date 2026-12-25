package io.github.kisame76.minato.test.motionpredictor;

import android.app.Application;
import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.MotionPredictor;

/**
 * motion-predictor-test: android.view.MotionPredictor as androidx.input's SystemMotionEventPredictor uses it: whether
 * a prediction is available for a device and source, then a stream of touch events and one of stylus events recorded,
 * and the prediction asked for a moment after the last event, and a stylus stream that starts with a move. A
 * prediction is logged by its shape (action, pointers, tool type, history, whether it lies ahead of the last event).
 */
public final class PredictorApplication extends Application {
    private static final String TAG = "motion-predictor-test";
    private static final int DEVICE = 1;

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(this::probe, "probes").start();
    }

    private void probe() {
        try {
            probeAll();
        } catch (Throwable e) {
            Log.i(TAG, "probe ended: " + e);
        }
        Log.i(TAG, "done");
    }

    private void probeAll() {
        MotionPredictor predictor;
        try {
            predictor = new MotionPredictor(this);
        } catch (LinkageError e) {
            Log.i(TAG, "new MotionPredictor throws " + e.getClass().getName());
            return;
        }
        Log.i(TAG, "created");
        int[] sources = {InputDevice.SOURCE_TOUCHSCREEN, InputDevice.SOURCE_STYLUS,
                InputDevice.SOURCE_STYLUS | InputDevice.SOURCE_TOUCHSCREEN, InputDevice.SOURCE_MOUSE, 0};
        for (int source : sources) {
            Log.i(TAG, "isPredictionAvailable(" + DEVICE + ", 0x" + Integer.toHexString(source) + ") = "
                    + predictor.isPredictionAvailable(DEVICE, source));
        }
        Log.i(TAG, "isPredictionAvailable(-1, touchscreen) = "
                + predictor.isPredictionAvailable(-1, InputDevice.SOURCE_TOUCHSCREEN));
        stream("touch", predictor, MotionEvent.TOOL_TYPE_FINGER, InputDevice.SOURCE_TOUCHSCREEN, true);
        stream("stylus", new MotionPredictor(this), MotionEvent.TOOL_TYPE_STYLUS,
                InputDevice.SOURCE_STYLUS | InputDevice.SOURCE_TOUCHSCREEN, true);
        stream("stylus without a down", new MotionPredictor(this), MotionEvent.TOOL_TYPE_STYLUS,
                InputDevice.SOURCE_STYLUS | InputDevice.SOURCE_TOUCHSCREEN, false);
        try {
            new MotionPredictor(null);
            Log.i(TAG, "new MotionPredictor(null) works");
        } catch (RuntimeException e) {
            Log.i(TAG, "new MotionPredictor(null) throws " + e.getClass().getName());
        }
    }

    /** Records a down (when asked) and eight moves 8 ms apart along a line, then asks for 16 ms after the last. */
    private static void stream(String name, MotionPredictor predictor, int toolType, int source, boolean down) {
        long start = SystemClock.uptimeMillis();
        long last = start;
        try {
            for (int i = down ? 0 : 1; i <= 8; i++) {
                last = start + 8L * i;
                MotionEvent event = event(start, last, i == 0 ? MotionEvent.ACTION_DOWN : MotionEvent.ACTION_MOVE,
                        100 + 12 * i, 200 + 6 * i, toolType, source);
                predictor.record(event);
                event.recycle();
            }
        } catch (RuntimeException e) {
            Log.i(TAG, name + ": record throws " + e.getClass().getName() + ": " + e.getMessage());
            return;
        }
        MotionEvent predicted = predictor.predict((last + 16) * 1_000_000L);
        if (predicted == null) {
            Log.i(TAG, name + ": predict = null");
            return;
        }
        Log.i(TAG, name + ": predict = action " + predicted.getActionMasked() + ", pointers "
                + predicted.getPointerCount() + ", tool type " + predicted.getToolType(0) + ", source 0x"
                + Integer.toHexString(predicted.getSource()) + ", history " + (predicted.getHistorySize() > 0)
                + ", ahead " + (predicted.getEventTime() > last) + ", further along " + (predicted.getX() > 196));
        predicted.recycle();
    }

    private static MotionEvent event(long downTime, long eventTime, int action, float x, float y, int toolType,
            int source) {
        MotionEvent.PointerProperties properties = new MotionEvent.PointerProperties();
        properties.id = 0;
        properties.toolType = toolType;
        MotionEvent.PointerCoords coords = new MotionEvent.PointerCoords();
        coords.x = x;
        coords.y = y;
        coords.pressure = 0.5f;
        coords.size = 0.1f;
        return MotionEvent.obtain(downTime, eventTime, action, 1, new MotionEvent.PointerProperties[] {properties},
                new MotionEvent.PointerCoords[] {coords}, 0, 0, 1f, 1f, DEVICE, 0, source, 0);
    }
}
