package io.github.kisame76.minato.test.ncdfeorigin;

import android.app.ActivityManager;
import android.app.Application;
import android.os.SystemClock;
import android.util.Log;

import dalvik.system.PathClassLoader;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/**
 * The origins of ART's pre-allocated NoClassDefFoundError, the one that names no class and has no stack. ART throws
 * it where it cannot make a named error: a lookup through the boot class loader that finds nothing, and a lookup on
 * one of its own pool threads, which cannot call a class loader's Java code. A class that fails to be defined while
 * it is pending keeps it as the error every later lookup of the class throws again, on any thread.
 *
 * <p>One such pool thread verifies a dex file that no oat file backs in the background, when the file is under the
 * process's data folder (VMRuntime.setProcessDataDirectory): Android leaves the APK itself out, and verifies a copy in
 * the app's files folder. First the three folders that test rests on: the data folder as the application info and the
 * context report it, the APK outside it, the files folder inside it. Orphan, whose superclass Missing is in no dex
 * file, is looked up twice through each of the two loaders, after a wait that lets such a thread finish first, where
 * one runs. Then the framework classes whose
 * superclass or interface the platform must give, and reflection on ActivityManager.AppTask, whose getTaskInfo returns
 * one of them, on this thread and on another. Each line goes to the log under the tag "ncdfe-origin-test".
 */
public class NcdfeOriginApplication extends Application {
    static final String TAG = "ncdfe-origin-test";
    static final String ORPHAN = "io.github.kisame76.minato.test.ncdfeorigin.Orphan";
    static final String[] FRAMEWORK = {
        "android.app.ActivityManager$RecentTaskInfo",
        "android.app.ActivityManager$RunningTaskInfo",
        "android.content.pm.PackageManager$LegacyPackageDeleteObserver",
        "android.hardware.Camera$IAppOpsCallbackWrapper",
        "android.view.contentcapture.ContentCaptureManager$DataShareAdapterDelegate",
    };
    static final long VERIFICATION_WAIT_MS = 3000;
    /** The message ART gives its pre-allocated NoClassDefFoundError (runtime.cc). */
    static final String PRE_ALLOCATED_MESSAGE =
            "Class not found using the boot class loader; no stack trace available";

    /**
     * Which of the two classes a message names, "pre-allocated" for the message of ART's pre-allocated
     * NoClassDefFoundError, which names no class, "named" for any other message that names neither, "bare" for none.
     */
    static String names(String message) {
        if (message == null) {
            return "bare";
        }
        if (message.equals(PRE_ALLOCATED_MESSAGE)) {
            return "pre-allocated";
        }
        String found = (message.contains("Orphan") ? " Orphan" : "") + (message.contains("Missing") ? " Missing" : "");
        return found.isEmpty() ? "named" : found.substring(1);
    }

    /** A throwable, what it suppressed and its causes, each as its simple class name and names(its message). */
    static String describe(Throwable thrown) {
        StringBuilder line = new StringBuilder();
        for (Throwable t = thrown; t != null; t = t.getCause()) {
            if (t != thrown) {
                line.append(" <- ");
            }
            line.append(t.getClass().getSimpleName()).append('[').append(names(t.getMessage())).append(']');
            for (Throwable suppressed : t.getSuppressed()) {
                line.append(" suppressed ").append(suppressed.getClass().getSimpleName()).append('[')
                        .append(names(suppressed.getMessage())).append(']');
            }
        }
        return line.toString();
    }

    static String lookup(String name, ClassLoader loader) {
        try {
            Class.forName(name, false, loader);
            return "loads";
        } catch (Throwable thrown) {
            return describe(thrown);
        }
    }

    static String reflect() {
        try {
            ActivityManager.AppTask.class.getDeclaredMethods();
            return "ok";
        } catch (Throwable thrown) {
            return describe(thrown);
        }
    }

    /** A read-only copy of the APK in the files folder, as Android loads no dex file that the app can write. */
    private File copyApk() throws IOException {
        File copy = new File(getFilesDir(), "copy.apk");
        File oat = new File(getFilesDir(), "oat");
        deleteTree(oat);
        if (copy.exists() && !copy.delete()) {
            throw new IOException("cannot delete the old copy");
        }
        try (InputStream in = new FileInputStream(getApplicationInfo().sourceDir);
                OutputStream out = new FileOutputStream(copy)) {
            byte[] buffer = new byte[65536];
            for (int n; (n = in.read(buffer)) > 0; ) {
                out.write(buffer, 0, n);
            }
        }
        if (!copy.setReadOnly()) {
            throw new IOException("cannot make the copy read-only");
        }
        return copy;
    }

    private static void deleteTree(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                deleteTree(child);
            }
        }
        file.delete();
    }

    @Override
    public void onCreate() {
        super.onCreate();
        // The folder the platform gave ART is the application info's data folder, which ART compares as a string
        // prefix: the APK must be outside it and the files folder inside it.
        String dataDir = getApplicationInfo().dataDir;
        Log.i(TAG, "data folder is the application info's: " + getDataDir().getPath().equals(dataDir));
        Log.i(TAG, "APK outside the data folder: " + !getApplicationInfo().sourceDir.startsWith(dataDir));
        Log.i(TAG, "files folder inside the data folder: " + getFilesDir().getPath().startsWith(dataDir + "/"));
        SystemClock.sleep(VERIFICATION_WAIT_MS);
        for (int i = 1; i <= 2; i++) {
            Log.i(TAG, "app loader, Orphan " + i + ": " + lookup(ORPHAN, getClassLoader()));
        }
        for (String name : FRAMEWORK) {
            Log.i(TAG, "boot loader, " + name + ": " + lookup(name, null));
        }
        Log.i(TAG, "AppTask methods on the main thread: " + reflect());
        final String[] worker = new String[1];
        Thread thread = new Thread(() -> worker[0] = reflect(), "ncdfe-origin-worker");
        thread.start();
        try {
            thread.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        Log.i(TAG, "AppTask methods on another thread: " + worker[0]);
        File copy;
        try {
            copy = copyApk();
        } catch (IOException e) {
            Log.i(TAG, "copy: " + e.getMessage());
            Log.i(TAG, "done");
            return;
        }
        // The loader's parent is the boot class loader, so that the copy's own Orphan is the one looked up.
        ClassLoader loader = new PathClassLoader(copy.getPath(), Object.class.getClassLoader());
        SystemClock.sleep(VERIFICATION_WAIT_MS);
        for (int i = 1; i <= 2; i++) {
            Log.i(TAG, "copy's loader, Orphan " + i + ": " + lookup(ORPHAN, loader));
        }
        Log.i(TAG, "done");
    }
}
