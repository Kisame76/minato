package io.github.kisame76.minato.test.appgroups;

import android.app.Application;
import android.content.Context;
import android.system.Os;
import android.util.Log;

import java.io.BufferedReader;
import java.io.FileReader;
import java.io.IOException;

/**
 * The supplementary groups an app process starts with. Android's ProcessList gives an app the gid of each granted
 * permission that platform.xml maps to a group (INTERNET: inet), the user's everybody gid and the app's own cache and
 * shared gids, and zygote sets them before the app's code runs. Logged in attachBaseContext under the tag
 * "app-groups-test": the Groups line of /proc/self/status, each gid by its name, the app's own ones relative to its
 * uid, so the line is the same for any app id.
 */
public class AppGroupsApplication extends Application {
    static final String TAG = "app-groups-test";

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        Log.i(TAG, "groups: " + groups());
        Log.i(TAG, "done");
    }

    /** The gids of the Groups line by name, "none" for an empty list, or what is wrong with the line. */
    static String groups() {
        String line = null;
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/self/status"))) {
            for (String text = reader.readLine(); text != null && line == null; text = reader.readLine()) {
                if (text.startsWith("Groups:\t")) {
                    line = text.substring("Groups:\t".length());
                }
            }
        } catch (IOException thrown) {
            return thrown.getClass().getSimpleName();
        }
        if (line == null) {
            return "no Groups line";
        }
        if (!line.endsWith(" ")) {
            return "no trailing space";
        }
        int appId = Os.getuid() % 100000;  // UserHandle.PER_USER_RANGE
        StringBuilder names = new StringBuilder();
        for (String gid : line.trim().split(" ")) {
            if (!gid.isEmpty()) {
                names.append(names.length() == 0 ? "" : " ").append(name(Integer.parseInt(gid), appId));
            }
        }
        return names.length() == 0 ? "none" : names.toString();
    }

    /** `gid`'s name: a permission's group, everybody, the app's cache or shared gid, or else the number. */
    static String name(int gid, int appId) {
        switch (gid) {
            case 3001: return "net_bt_admin";
            case 3002: return "net_bt";
            case 3003: return "inet";
            case 9997: return "everybody";
            default: break;
        }
        if (gid == 20000 + appId - 10000) {
            return "cache";
        }
        if (gid == 50000 + appId - 10000) {
            return "shared";
        }
        return String.valueOf(gid);
    }
}
