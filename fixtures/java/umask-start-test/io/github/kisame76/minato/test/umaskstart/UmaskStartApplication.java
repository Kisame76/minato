package io.github.kisame76.minato.test.umaskstart;

import android.app.Application;
import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;

/**
 * The umask an app process starts with. Android's init starts zygote with umask 077 (Service::Start) and every app
 * process zygote forks keeps it, so a file an app makes without a mode of its own (FileOutputStream asks for 0666) is
 * its owner's only. Logged in attachBaseContext under the tag "umask-start-test": the umask (Os.umask, set back at
 * once) and the mode of a new file in the files folder.
 */
public class UmaskStartApplication extends Application {
    static final String TAG = "umask-start-test";

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        int started = Os.umask(0);
        Os.umask(started);
        Log.i(TAG, "umask at the start: " + octal(started));
        Log.i(TAG, "a new file in the files folder: " + newFileMode(base));
        Log.i(TAG, "done");
    }

    /** `value` in octal with four digits, as /proc/self/status writes a umask. */
    static String octal(int value) {
        String digits = Integer.toOctalString(value);
        return "0000".substring(Math.min(4, digits.length())) + digits;
    }

    /** The permission bits of a file made in the files folder with FileOutputStream, or what failed. */
    static String newFileMode(Context context) {
        File file = new File(context.getFilesDir(), "umask-start-test.txt");
        file.delete();
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write('x');
        } catch (IOException thrown) {
            return thrown.getClass().getSimpleName();
        }
        try {
            return octal(Os.stat(file.getPath()).st_mode & 07777);
        } catch (ErrnoException thrown) {
            return thrown.getClass().getSimpleName();
        } finally {
            file.delete();
        }
    }
}
