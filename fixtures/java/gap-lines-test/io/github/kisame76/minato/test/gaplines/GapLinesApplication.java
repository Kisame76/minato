package io.github.kisame76.minato.test.gaplines;

import android.app.Application;
import android.net.sip.SipManager;
import android.util.Log;

/**
 * An app whose code names android.net.sip.SipManager, a public type of Android 15 that Minato's boot class path lacks,
 * on a path it never takes, as an app names a feature it uses only on some devices. Its dex file refers to the type
 * once, through the method SipManager.isApiSupported. Logged in onCreate under the tag "gap-lines-test": "done".
 * On Android the type is there and the app never reaches it; in Minato the runtime's gap scan names it at the start.
 */
public class GapLinesApplication extends Application {
    static final String TAG = "gap-lines-test";

    @Override
    public void onCreate() {
        super.onCreate();
        if (getApplicationInfo().targetSdkVersion < 0) {
            Log.i(TAG, "SIP " + SipManager.isApiSupported(this));
        }
        Log.i(TAG, "done");
    }
}
