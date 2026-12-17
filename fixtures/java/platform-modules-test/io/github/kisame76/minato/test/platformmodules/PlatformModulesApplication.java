package io.github.kisame76.minato.test.platformmodules;

import android.app.Application;
import android.util.Log;
import java.io.File;

/**
 * The platform modules test: loads its JNI library, which asks, for each library of a fixed list of platform
 * libraries, what an app's own lookups answer (the module list, dlopen with RTLD_NOLOAD by name and by path, a plain
 * dlopen from the app's namespace, and whether the file is there), as classes and never as addresses. Lines that differ
 * by device (the module count, the full names of the modules found, the loader's error texts) go to the tag
 * platform-modules-test-device, which a comparison only shows.
 */
public class PlatformModulesApplication extends Application {
    private static final String TAG = "platform-modules-test";
    private static final String DEVICE = "platform-modules-test-device";
    private static final String DEVICE_PREFIX = "device ";

    private static native String walk(String code);

    @Override
    public void onCreate() {
        super.onCreate();
        System.loadLibrary("platform-modules-test");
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
