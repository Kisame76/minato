/*
 * Our WindowManagerImpl, under AOSP's name (ADR-0041 decision 2, ADR-0039 step c2c3): what a Context's "window"
 * service gives, and what Window.setWindowManager wraps per window with createLocalWindowManager. As AOSP's, it hands
 * windows to WindowManagerGlobal with the context's display and the parent window, which gives a sub-window its
 * token. The window metrics (API 30) are the display's size without insets (ADR-0041 a)'s insets step brings them);
 * cross-window blur is off, as on an Android device without it, and the screen recording callbacks hear of no
 * recording (NOT_VISIBLE): the state of a capture of the iPhone's screen does not reach them yet. The window manager's
 * other calls are WindowManager's defaults.
 */
package android.view;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.Point;
import android.graphics.Rect;
import android.graphics.Region;
import android.os.IBinder;
import android.util.DisplayMetrics;

import java.util.Objects;
import java.util.Set;
import java.util.concurrent.Executor;
import java.util.function.Consumer;

public final class WindowManagerImpl implements WindowManager {
    private final WindowManagerGlobal mGlobal = WindowManagerGlobal.getInstance();
    public final Context mContext;
    private final Window mParentWindow;
    private IBinder mDefaultToken;

    public WindowManagerImpl(Context context) {
        this(context, null);
    }

    private WindowManagerImpl(Context context, Window parentWindow) {
        mContext = context;
        mParentWindow = parentWindow;
    }

    public WindowManagerImpl createLocalWindowManager(Window parentWindow) {
        return new WindowManagerImpl(mContext, parentWindow);
    }

    public WindowManagerImpl createPresentationWindowManager(Context displayContext) {
        return new WindowManagerImpl(displayContext, mParentWindow);
    }

    /** The token of a window without a parent window and a token of its own (InputMethodService's). */
    public void setDefaultToken(IBinder token) {
        mDefaultToken = token;
    }

    @Override
    public void addView(View view, ViewGroup.LayoutParams params) {
        applyTokens(params);
        mGlobal.addView(view, params, mContext.getDisplayNoVerify(), mParentWindow, mContext.getUserId());
    }

    @Override
    public void updateViewLayout(View view, ViewGroup.LayoutParams params) {
        applyTokens(params);
        mGlobal.updateViewLayout(view, params);
    }

    private void applyTokens(ViewGroup.LayoutParams params) {
        if (!(params instanceof WindowManager.LayoutParams)) {
            throw new IllegalArgumentException("Params must be WindowManager.LayoutParams");
        }
        final WindowManager.LayoutParams wparams = (WindowManager.LayoutParams) params;
        if (mDefaultToken != null && mParentWindow == null && wparams.token == null) {
            wparams.token = mDefaultToken;
        }
    }

    @Override
    public void removeView(View view) {
        mGlobal.removeView(view, false);
    }

    @Override
    public void removeViewImmediate(View view) {
        mGlobal.removeView(view, true);
    }

    @Override
    @Deprecated
    public Display getDefaultDisplay() {
        return mContext.getDisplayNoVerify();
    }

    /**
     * The window metrics (API 30): the display's size, as AOSP's WindowMetricsController gives for a window that fills
     * the display, with the insets that ViewRootImpl dispatches to a window (ViewRootImpl.systemInsets: none yet, as
     * Minato shows no system bars; ADR-0041 a)'s insets step changes both together). The maximum is the same, as the
     * display does not resize.
     */
    @Override
    public WindowMetrics getCurrentWindowMetrics() {
        return displayMetrics();
    }

    @Override
    public WindowMetrics getMaximumWindowMetrics() {
        return displayMetrics();
    }

    @Override
    public Set<WindowMetrics> getPossibleMaximumWindowMetrics(int displayId) {
        // AOSP asks the display manager for the display's possible modes: an unknown display gives none.
        return displayId == Display.DEFAULT_DISPLAY ? Set.of(displayMetrics()) : Set.of();
    }

    @SuppressWarnings("deprecation") // Display.getRealSize, which AOSP's own metrics replace
    private WindowMetrics displayMetrics() {
        final Point size = new Point();
        getDefaultDisplay().getRealSize(size);
        final DisplayMetrics metrics = mContext.getResources().getDisplayMetrics();
        return new WindowMetrics(new Rect(0, 0, size.x, size.y), ViewRootImpl.systemInsets(), metrics.density);
    }

    /** No keyboard shortcuts yet (ADR-0041 a)'s input): the receiver hears of none. */
    @Override
    public void requestAppKeyboardShortcuts(KeyboardShortcutsReceiver receiver, int deviceId) {
        receiver.onKeyboardShortcutsReceived(new java.util.ArrayList<>());
    }

    /** The IME's touch region: none, as Minato shows no IME window. */
    @Override
    public Region getCurrentImeTouchRegion() {
        return null;
    }

    // The process' blur listeners and screen recording callbacks, as CrossWindowBlurListeners' and
    // ScreenRecordingCallbacks' instances keep them.
    private static final Object sLock = new Object();
    private static final android.util.ArrayMap<Consumer<Boolean>, Executor> sBlurListeners =
            new android.util.ArrayMap<>();
    private static final android.util.ArrayMap<Consumer<Integer>, Executor> sRecordingCallbacks =
            new android.util.ArrayMap<>();

    /** As CrossWindowBlurListeners' for a device without cross-window blur: off. */
    @Override
    public boolean isCrossWindowBlurEnabled() {
        return false;
    }

    @Override
    public void addCrossWindowBlurEnabledListener(Consumer<Boolean> listener) {
        addCrossWindowBlurEnabledListener(mContext.getMainExecutor(), listener);
    }

    /** As CrossWindowBlurListeners.addListener: the listener hears the state at once on its executor, off here. */
    @Override
    public void addCrossWindowBlurEnabledListener(Executor executor, Consumer<Boolean> listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        Objects.requireNonNull(executor, "executor cannot be null");
        synchronized (sLock) {
            sBlurListeners.put(listener, executor);
            executor.execute(() -> listener.accept(false));
        }
    }

    @Override
    public void removeCrossWindowBlurEnabledListener(Consumer<Boolean> listener) {
        Objects.requireNonNull(listener, "listener cannot be null");
        synchronized (sLock) {
            sBlurListeners.remove(listener);
        }
    }

    /**
     * As ScreenRecordingCallbacks.addCallback with WindowManagerService's DETECT_SCREEN_RECORDING check on the first
     * callback: the state, NOT_VISIBLE, as no recording of the app reaches Minato yet.
     */
    @Override
    public int addScreenRecordingCallback(Executor executor, Consumer<Integer> callback) {
        Objects.requireNonNull(executor, "executor must not be null");
        Objects.requireNonNull(callback, "callback must not be null");
        synchronized (sLock) {
            if (sRecordingCallbacks.isEmpty()) {
                enforceDetectScreenRecording();
            }
            sRecordingCallbacks.put(callback, executor);
            return SCREEN_RECORDING_STATE_NOT_VISIBLE;
        }
    }

    /** As ScreenRecordingCallbacks.removeCallback: the check again when the last callback goes. */
    @Override
    public void removeScreenRecordingCallback(Consumer<Integer> callback) {
        Objects.requireNonNull(callback, "callback must not be null");
        synchronized (sLock) {
            sRecordingCallbacks.remove(callback);
            if (sRecordingCallbacks.isEmpty()) {
                enforceDetectScreenRecording();
            }
        }
    }

    /** As the generated enforcement of @EnforcePermission(DETECT_SCREEN_RECORDING). */
    private void enforceDetectScreenRecording() {
        if (mContext.checkSelfPermission(Manifest.permission.DETECT_SCREEN_RECORDING)
                != PackageManager.PERMISSION_GRANTED) {
            throw new SecurityException("Access denied, requires: android.permission.DETECT_SCREEN_RECORDING");
        }
    }
}
