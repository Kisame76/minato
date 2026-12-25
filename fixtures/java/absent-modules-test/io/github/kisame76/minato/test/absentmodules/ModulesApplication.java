package io.github.kisame76.minato.test.absentmodules;

import android.app.Application;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.ext.SdkExtensions;
import android.util.Log;

/**
 * What an app reads before it uses Ad Services, AppSearch and Health Connect, each logged with its answer or the
 * class of what it throws, then "done": the SDK extension's version, the services, their classes, the modules'
 * packages, Health Connect's permission intent and permission, and the self-check of a health permission.
 */
public class ModulesApplication extends Application {
    private static final String TAG = "absent-modules-test";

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

    private static String present(Object value) {
        return value == null ? "absent" : "present";
    }

    private static String type(String name) {
        try {
            Class.forName(name);
            return "present";
        } catch (ClassNotFoundException e) {
            return "absent";
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        final Context app = this;
        final PackageManager pm = getPackageManager();
        log("sdk", () -> Build.VERSION.SDK_INT >= 35);
        log("ad services version", () -> SdkExtensions.getExtensionVersion(SdkExtensions.AD_SERVICES));
        log("ad services among all versions", () -> SdkExtensions.getAllExtensionVersions()
                .containsKey(SdkExtensions.AD_SERVICES));
        log("ad services topics class", () -> type("android.adservices.topics.TopicsManager"));
        log("ad services common class", () -> type("android.adservices.common.AdServicesCommonManager"));
        for (String name : new String[] {"com.android.adservices.api", "com.google.android.adservices.api"}) {
            log("package " + name, () -> present(pm.getPackageInfo(name, PackageManager.MATCH_SYSTEM_ONLY)));
        }
        log("app search class", () -> type("android.app.appsearch.AppSearchManager"));
        log("app search service", () -> present(app.getSystemService(Context.APP_SEARCH_SERVICE)));
        log("health connect class", () -> type("android.health.connect.HealthConnectManager"));
        log("health connect service", () -> present(app.getSystemService(Context.HEALTHCONNECT_SERVICE)));
        for (String name : new String[] {"com.android.healthconnect.controller",
                "com.google.android.healthconnect.controller", "com.google.android.apps.healthdata"}) {
            log("package " + name, () -> present(pm.getPackageInfo(name, PackageManager.MATCH_SYSTEM_ONLY)));
        }
        log("health permissions intent", () -> pm.queryIntentActivities(
                new Intent("android.health.connect.action.MANAGE_HEALTH_PERMISSIONS"), 0).size());
        log("health permission READ_STEPS", () -> pm.getPermissionInfo("android.permission.health.READ_STEPS", 0)
                .getProtection());
        log("health permission READ_STEPS held", () -> app.checkSelfPermission("android.permission.health.READ_STEPS")
                == PackageManager.PERMISSION_GRANTED);
        log("health permission group", () -> pm.getPermissionInfo("android.permission.health.READ_STEPS", 0).group);
        Log.i(TAG, "done");
    }
}
