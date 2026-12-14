package io.github.kisame76.minato.test.logdw;

import android.app.Application;
import android.util.Log;

/**
 * The logd socket test: loads its JNI library, which connects to logd's write socket, /dev/socket/logdw, as bionic's
 * async-safe log and liblog do, sends one packet in logd's format, reads back through a pipe what its stderr gets
 * while it logs, and returns what each step answered, which this class logs line by line. The packet's own line
 * reaches the log only through the socket.
 */
public class LogdwApplication extends Application {
    private static final String TAG = "logdw-test";

    private static native String walk();

    @Override
    public void onCreate() {
        super.onCreate();
        System.loadLibrary("logdw-test");
        for (String line : walk().split("\n")) {
            Log.i(TAG, line);
        }
        Log.i(TAG, "done");
    }
}
