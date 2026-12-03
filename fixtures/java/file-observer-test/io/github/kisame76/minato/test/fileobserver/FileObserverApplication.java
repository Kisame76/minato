package io.github.kisame76.minato.test.fileobserver;

import android.app.Application;
import android.os.FileObserver;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * android.os.FileObserver on a fresh folder of the app's own, as apps and their libraries watch files: FileObserver's
 * thread reads the kernel's inotify events and calls onEvent with the raw mask and the name. The main thread then
 * creates, appends to, reads, chmods and renames a file, makes and removes a folder and deletes the file, one write
 * per open, and waits up to 5 s for the file's IN_DELETE, then stops watching and waits up to 5 s for the folder's
 * IN_IGNORED. Logged in onCreate under the tag "file-observer-test", in the order the observer got them: one line per
 * event, "<name>: <events>" ("(folder)" for the folder's own), then "done".
 */
public class FileObserverApplication extends Application {
    static final String TAG = "file-observer-test";

    @Override
    public void onCreate() {
        super.onCreate();
        try {
            for (String line : watch(new File(getFilesDir(), "watched"))) {
                Log.i(TAG, line);
            }
        } catch (Throwable thrown) {
            Log.i(TAG, "error: " + thrown);
        }
        Log.i(TAG, "done");
    }

    static List<String> watch(File folder) throws Exception {
        remove(folder);
        if (!folder.mkdirs()) {
            throw new IOException("no folder " + folder);
        }
        final List<String> lines = new ArrayList<>();
        final CountDownLatch deleted = new CountDownLatch(1);
        final CountDownLatch ignored = new CountDownLatch(1);
        FileObserver observer = new FileObserver(folder, FileObserver.ALL_EVENTS) {
            @Override
            public void onEvent(int event, String path) {
                String line = (path == null ? "(folder)" : path) + ": " + names(event);
                synchronized (lines) {
                    lines.add(line);
                }
                if ((event & FileObserver.DELETE) != 0 && "b.txt".equals(path)) {
                    deleted.countDown();
                }
                if ((event & 0x8000) != 0 && path == null) {
                    ignored.countDown();
                }
            }
        };
        observer.startWatching();
        File a = new File(folder, "a.txt");
        File b = new File(folder, "b.txt");
        File d = new File(folder, "d");
        try (FileOutputStream out = new FileOutputStream(a)) {
            out.write("one".getBytes(StandardCharsets.UTF_8));
        }
        try (FileOutputStream out = new FileOutputStream(a, true)) {
            out.write("two".getBytes(StandardCharsets.UTF_8));
        }
        try (FileInputStream in = new FileInputStream(a)) {
            byte[] bytes = new byte[64];
            while (in.read(bytes) > 0) {
                // reads to the end
            }
        }
        Os.chmod(a.getPath(), 0600);
        if (!a.renameTo(b) || !d.mkdir() || !d.delete() || !b.delete()) {
            throw new IOException("a file operation failed");
        }
        boolean seen = deleted.await(5, TimeUnit.SECONDS);
        // inotify_rm_watch queues IN_IGNORED, and FileObserver's thread still hands it to this observer.
        observer.stopWatching();
        boolean ended = ignored.await(5, TimeUnit.SECONDS);
        synchronized (lines) {
            List<String> result = new ArrayList<>(lines);
            if (!seen) {
                result.add("no DELETE of b.txt within 5 s");
            }
            if (!ended) {
                result.add("no IGNORED within 5 s of stopWatching");
            }
            return result;
        }
    }

    /** The bits of an event mask by name, as include/uapi/linux/inotify.h names them. */
    static String names(int mask) {
        String[] names = {"ACCESS", "MODIFY", "ATTRIB", "CLOSE_WRITE", "CLOSE_NOWRITE", "OPEN", "MOVED_FROM",
            "MOVED_TO", "CREATE", "DELETE", "DELETE_SELF", "MOVE_SELF"};
        StringBuilder text = new StringBuilder();
        for (int bit = 0; bit < names.length; bit++) {
            if ((mask & (1 << bit)) != 0) {
                text.append(text.length() == 0 ? "" : "|").append(names[bit]);
            }
        }
        if ((mask & 0x8000) != 0) {
            text.append(text.length() == 0 ? "" : "|").append("IGNORED");
        }
        if ((mask & 0x40000000) != 0) {
            text.append(text.length() == 0 ? "" : "|").append("ISDIR");
        }
        int rest = mask & ~(0xfff | 0x8000 | 0x40000000);
        if (rest != 0) {
            text.append(text.length() == 0 ? "" : "|").append(Integer.toHexString(rest));
        }
        return text.toString();
    }

    /** Removes `file` and, for a folder, all in it: what an earlier run left. */
    static void remove(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                remove(child);
            }
        }
        file.delete();
    }
}
