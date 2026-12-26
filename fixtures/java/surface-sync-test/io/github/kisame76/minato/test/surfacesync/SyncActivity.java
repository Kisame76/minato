package io.github.kisame76.minato.test.surfacesync;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.os.Bundle;
import android.util.Log;
import android.view.AttachedSurfaceControl;
import android.view.View;
import android.window.SurfaceSyncGroup;

/**
 * SurfaceSyncGroup (API 34) with the activity's own window: after the window's first frame, a group adds the window
 * (getRootSurfaceControl) with a runnable that changes the view's color, adds no window, and is marked ready. The
 * test logs whether add gave true and ran the runnable on this thread before it returned, whether the add of no window
 * gave false without running its runnable, and whether the window's next frame drew the new color; then "done".
 */
public class SyncActivity extends Activity {
    static final String TAG = "surface-sync-test";
    static final int FIRST = 0xff2060a0;
    static final int CHANGED = 0xffa02060;

    private ColorView view;

    private static void log(String line) {
        Log.i(TAG, line);
    }

    /** A view that fills itself with its color and counts its draws. */
    static final class ColorView extends View {
        int color = FIRST;
        int drawnColor;
        int draws;
        Runnable afterDraw;

        ColorView(Context context) {
            super(context);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            canvas.drawColor(color);
            drawnColor = color;
            draws++;
            if (draws == 1) {
                post(((SyncActivity) getContext())::sync);
            }
            if (afterDraw != null) {
                Runnable then = afterDraw;
                afterDraw = null;
                post(then);
            }
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        view = new ColorView(this);
        setContentView(view);
    }

    void sync() {
        AttachedSurfaceControl root = getWindow().getRootSurfaceControl();
        log("root surface control: " + (root != null));
        SurfaceSyncGroup group = new SurfaceSyncGroup(TAG);
        Thread caller = Thread.currentThread();
        boolean[] ran = new boolean[1];
        boolean[] onCaller = new boolean[1];
        int drawsBefore = view.draws;
        boolean added = group.add(root, () -> {
            ran[0] = true;
            onCaller[0] = Thread.currentThread() == caller;
            view.color = CHANGED;
            view.invalidate();
        });
        log("add the window: " + added + ", ran before the return: " + ran[0] + ", on this thread: " + onCaller[0]
                + ", drawn meanwhile: " + (view.draws != drawsBefore));
        boolean[] ranForNone = new boolean[1];
        boolean addedNone = group.add((AttachedSurfaceControl) null, () -> ranForNone[0] = true);
        log("add no window: " + addedNone + ", its runnable ran: " + ranForNone[0]);
        view.afterDraw = () -> {
            log("the next frame drew the change: " + (view.drawnColor == CHANGED));
            log("done");
            finish();
        };
        group.markSyncReady();
        log("marked ready");
    }
}
