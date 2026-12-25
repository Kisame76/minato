package io.github.kisame76.minato.test.securitystate;

import android.app.Application;
import android.content.Context;
import android.os.Build;
import android.os.Bundle;
import android.os.SecurityStateManager;
import android.util.Log;

import java.util.TreeSet;

/**
 * What SecurityStateManager.getGlobalSecurityState gives an app, then "done": the service by name and by class, the
 * bundle's keys in order, each key's value, and how the values relate to what the app reads elsewhere: the system's
 * patch level to Build.VERSION.SECURITY_PATCH, the kernel version to the os.version property (uname's release).
 */
public class StateApplication extends Application {
    private static final String TAG = "security-state-test";

    interface Probe {
        Object call() throws Throwable;
    }

    static void log(String name, Probe probe) {
        String result;
        try {
            result = String.valueOf(probe.call());
        } catch (Throwable e) {
            result = "throws " + e.getClass().getName();
        }
        Log.i(TAG, name + ": " + result);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        log("service by name", () -> getSystemService(Context.SECURITY_STATE_SERVICE) != null);
        SecurityStateManager manager = getSystemService(SecurityStateManager.class);
        log("service by class", () -> manager != null);
        if (manager != null) {
            Bundle state = manager.getGlobalSecurityState();
            log("keys", () -> new TreeSet<>(state.keySet()));
            for (String key : new TreeSet<>(state.keySet())) {
                log("value " + key, () -> "\"" + state.getString(key) + "\"");
            }
            log("system patch level is Build.VERSION.SECURITY_PATCH", () -> Build.VERSION.SECURITY_PATCH.equals(
                    state.getString(SecurityStateManager.KEY_SYSTEM_SPL)));
            log("os.version starts with the kernel version", () -> System.getProperty("os.version").startsWith(
                    state.getString(SecurityStateManager.KEY_KERNEL_VERSION) + "-"));
        }
        Log.i(TAG, "done");
    }
}
