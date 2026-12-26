package io.github.kisame76.minato.test.tabactivity;

import android.app.Application;
import android.util.Log;

import java.util.concurrent.Callable;

/** The test's log, under one tag, and what a call answers or throws. */
public class TabsApplication extends Application {
    static final String TAG = "tab-activity-test";

    static void log(String line) {
        Log.i(TAG, line);
    }

    static String outcome(Callable<?> call) {
        try {
            return String.valueOf(call.call());
        } catch (Throwable t) {
            return t.toString();
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        log("Application onCreate");
    }
}
