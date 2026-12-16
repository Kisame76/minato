package io.github.kisame76.minato.test.androidwalk;

import android.app.Application;
import android.util.Log;
import java.io.File;

/**
 * The android walk test: loads its JNI library, which reads what an app's native code can learn of the device
 * without a file or a framework call (the module list, the system properties, the environment and the auxiliary
 * vector), by Android's own names where they are AOSP's and as counts per class for the rest. Lines that differ by
 * device (counts, the lists of names, the page size) go to the tag android-walk-test-device, which a comparison only
 * shows.
 */
public class AndroidWalkApplication extends Application {
    private static final String TAG = "android-walk-test";
    private static final String DEVICE = "android-walk-test-device";
    private static final String DEVICE_PREFIX = "device ";

    private static native String walk(String code);

    @Override
    public void onCreate() {
        super.onCreate();
        System.loadLibrary("android-walk-test");
        String code = new File(getApplicationInfo().sourceDir).getParent();
        for (String line : walk(code == null ? "" : code).split("\n")) {
            if (line.startsWith(DEVICE_PREFIX)) {
                Log.i(DEVICE, line.substring(DEVICE_PREFIX.length()));
            } else {
                Log.i(TAG, line);
            }
        }
        Log.i(TAG, "done");
    }
}
