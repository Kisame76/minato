package io.github.kisame76.minato.test.obbscannerndk;

import android.app.Application;
import android.util.Log;

/**
 * libandroid's AObbScanner from the app's JNI library (jni/obb_scanner_ndk_test.c), on OBB files it writes into the
 * app's files folder: one line per file with what AObbScanner_getObbInfo answered, then "done".
 */
public class ObbScannerNdkApplication extends Application {
    private static final String TAG = "obb-scanner-ndk-test";

    /** One line per OBB file the native side writes into `folder` and scans. */
    static native String[] check(String folder);

    @Override
    public void onCreate() {
        super.onCreate();
        try {
            System.loadLibrary("obb-scanner-ndk-test");
            for (String line : check(getFilesDir().getPath())) {
                Log.i(TAG, line);
            }
        } catch (Throwable t) {
            Log.i(TAG, "failed: " + t);
            // Its stack, which differs by device, is only shown.
            Log.i(TAG + "-device", Log.getStackTraceString(t));
        }
        Log.i(TAG, "done");
    }
}
