package io.github.kisame76.minato.test.processname;

import android.app.Application;
import android.content.Context;
import android.os.Process;
import android.util.Log;

import java.io.BufferedReader;
import java.io.FileInputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/**
 * The process's name when the manifest's application names its process: android:process ":named" makes it the
 * package's private process "<package>:named". Android starts the process under that name and its bind gives it to
 * Process.setArgV0, so Application.getProcessName and Process.myProcessName return it, /proc/self/cmdline shows it and
 * the main thread's name (/proc/self/status's Name) is its last 15 characters. Apps that init only in their main
 * process compare it with the package. Logged in attachBaseContext under the tag "process-name-test".
 * Process.myProcessName (API 33) is called through reflection, so that the app builds against a framework without it.
 */
public class ProcessNameApplication extends Application {
    static final String TAG = "process-name-test";

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        String name = Application.getProcessName();
        Log.i(TAG, "Application.getProcessName: " + name);
        Log.i(TAG, "Process.myProcessName: " + myProcessName());
        Log.i(TAG, "/proc/self/cmdline: " + cmdline());
        Log.i(TAG, "/proc/self/status Name: " + statusName());
        Log.i(TAG, "the package's name: " + base.getPackageName().equals(name));
        Log.i(TAG, "done");
    }

    static String myProcessName() {
        try {
            return String.valueOf(Process.class.getMethod("myProcessName").invoke(null));
        } catch (ReflectiveOperationException thrown) {
            return thrown.getClass().getSimpleName();
        }
    }

    /** /proc/self/cmdline's first string, argv[0], or what failed. */
    static String cmdline() {
        byte[] buffer = new byte[4096];
        int length = 0;
        try (InputStream in = new FileInputStream("/proc/self/cmdline")) {
            for (int read; length < buffer.length && (read = in.read(buffer, length, buffer.length - length)) > 0; ) {
                length += read;
            }
        } catch (IOException thrown) {
            return thrown.getClass().getSimpleName();
        }
        int end = 0;
        while (end < length && buffer[end] != 0) {
            end++;
        }
        return new String(buffer, 0, end, StandardCharsets.UTF_8);
    }

    /** The value of /proc/self/status's Name line, or what failed. */
    static String statusName() {
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/self/status"))) {
            for (String line; (line = reader.readLine()) != null; ) {
                if (line.startsWith("Name:\t")) {
                    return line.substring("Name:\t".length());
                }
            }
            return "no Name line";
        } catch (IOException thrown) {
            return thrown.getClass().getSimpleName();
        }
    }
}
