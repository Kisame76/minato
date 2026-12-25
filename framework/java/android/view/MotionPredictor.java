package android.view;

import android.annotation.NonNull;
import android.annotation.Nullable;
import android.content.Context;

/**
 * Android's motion predictor, as Android 15 answers for input it has no prediction model for. Android predicts only
 * stylus input, with a model its system image carries and libinput runs; Minato has neither, so no device and source
 * has a prediction, record keeps nothing and predict answers null. androidx.input's SystemMotionEventPredictor asks
 * isPredictionAvailable for each new device and source and, on false, predicts with its own Kalman filter.
 */
public final class MotionPredictor {
    /**
     * A predictor for the gestures of one input device at a time.
     *
     * @param context the context for the predictions; Android reads the device's prediction settings from its
     *     resources, so a null context throws as it does there
     */
    public MotionPredictor(@NonNull Context context) {
        context.getResources();
    }

    /** Takes a movement of the current gesture; without a model nothing is kept. */
    public void record(@NonNull MotionEvent event) {
    }

    /** Answers null: no prediction is possible without a model. */
    @Nullable
    public MotionEvent predict(long predictionTimeNanos) {
        return null;
    }

    /** Answers false: no device and source has a prediction model here. */
    public boolean isPredictionAvailable(int deviceId, int source) {
        return false;
    }
}
