package io.github.kisame76.minato.test.modulewalk;

import android.app.Application;
import android.util.Log;

/**
 * The module walk test: loads its JNI library, which finds the process's modules by the in-memory routes a resolver
 * takes without a syscall (dl_iterate_phdr, the auxiliary vector, DT_DEBUG's r_debug and its link_map list, dlsym and
 * dladdr), asks which module gives it sigaction, and recovers from a SIGSEGV it causes under a handler of its own; it
 * returns what each step found, in forms and agreements only, which this class logs line by line.
 */
public class ModuleWalkApplication extends Application {
    private static final String TAG = "module-walk-test";

    private static native String walk();

    @Override
    public void onCreate() {
        super.onCreate();
        System.loadLibrary("module-walk-test");
        for (String line : walk().split("\n")) {
            Log.i(TAG, line);
        }
        Log.i(TAG, "done");
    }
}
