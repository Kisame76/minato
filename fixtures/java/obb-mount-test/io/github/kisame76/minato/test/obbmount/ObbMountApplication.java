package io.github.kisame76.minato.test.obbmount;

import android.app.Application;
import android.os.Looper;
import android.os.storage.OnObbStateChangeListener;
import android.os.storage.StorageManager;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Mounting an OBB, which games that keep their data in a FAT image ask StorageManager for, from Java and from the
 * NDK (jni/obb_mount_test.c). The app writes OBB files into its files folder: one whose footer names the app's own
 * package, one whose footer names another package, one without a footer; none is a FAT image. Each call is logged
 * with what it returned or the class of what it threw, and each listener or callback with the state it heard, for
 * which path and on which thread, or that it heard nothing within its wait. Then "done". The probes run on a thread of
 * their own, so that the main looper, on which a Java listener hears, stays free.
 */
public class ObbMountApplication extends Application {
    private static final String TAG = "obb-mount-test";
    private static final int SIGNATURE = 0x01059983;
    private static final String PACKAGE = "io.github.kisame76.minato.test.obbmount";
    private static final String OTHER = "io.github.kisame76.minato.test.other";

    /** One line per NDK call, from the JNI library. */
    static native String[] check(String own, String other, String plain, String missing);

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

    static String state(int state) {
        switch (state) {
            case OnObbStateChangeListener.MOUNTED: return "MOUNTED";
            case OnObbStateChangeListener.UNMOUNTED: return "UNMOUNTED";
            case OnObbStateChangeListener.ERROR_INTERNAL: return "ERROR_INTERNAL";
            case OnObbStateChangeListener.ERROR_COULD_NOT_MOUNT: return "ERROR_COULD_NOT_MOUNT";
            case OnObbStateChangeListener.ERROR_COULD_NOT_UNMOUNT: return "ERROR_COULD_NOT_UNMOUNT";
            case OnObbStateChangeListener.ERROR_NOT_MOUNTED: return "ERROR_NOT_MOUNTED";
            case OnObbStateChangeListener.ERROR_ALREADY_MOUNTED: return "ERROR_ALREADY_MOUNTED";
            case OnObbStateChangeListener.ERROR_PERMISSION_DENIED: return "ERROR_PERMISSION_DENIED";
            default: return "state " + state;
        }
    }

    /** A listener that counts what it hears and keeps the last path, state and thread. */
    static final class Listener extends OnObbStateChangeListener {
        final CountDownLatch heard = new CountDownLatch(1);
        final AtomicInteger calls = new AtomicInteger();
        volatile String path;
        volatile int state;
        volatile boolean onMain;

        @Override
        public void onObbStateChange(String path, int state) {
            this.path = path;
            this.state = state;
            onMain = Looper.myLooper() == Looper.getMainLooper();
            calls.incrementAndGet();
            heard.countDown();
        }

        /** What it heard within `millis`, for a call on `rawPath`. */
        String await(long millis, String rawPath) throws InterruptedException {
            if (!heard.await(millis, TimeUnit.MILLISECONDS)) {
                return "nothing within " + millis + " ms";
            }
            return state(state) + " (" + state + ") for " + (rawPath.equals(path) ? "its raw path" : "another path")
                    + ", on " + (onMain ? "the main thread" : "another thread");
        }
    }

    /** A footer as the jobb tool writes it, signature version 1, naming `name`. */
    static byte[] obb(String name) {
        byte[] bytes = name.getBytes(StandardCharsets.UTF_8);
        ByteBuffer footer = ByteBuffer.allocate(32 + bytes.length).order(ByteOrder.LITTLE_ENDIAN);
        footer.putInt(1).putInt(3).putInt(0).put(new byte[] {1, 2, 3, 4, 5, 6, 7, 8}).putInt(bytes.length);
        footer.put(bytes).putInt(24 + bytes.length).putInt(SIGNATURE);
        byte[] file = new byte[4096 + footer.capacity()];
        Arrays.fill(file, 0, 4096, (byte) 0x5a);
        System.arraycopy(footer.array(), 0, file, 4096, footer.capacity());
        return file;
    }

    File write(String name, byte[] bytes) throws IOException {
        File file = new File(getFilesDir(), name);
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(bytes);
        }
        return file;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(this::probe, "obb-mount-probe").start();
    }

    void probe() {
        try {
            final String own = write("own.obb", obb(PACKAGE)).getPath();
            final String other = write("other.obb", obb(OTHER)).getPath();
            final String plain = write("plain.obb", new byte[4096]).getPath();
            final String missing = new File(getFilesDir(), "none.obb").getPath();
            final StorageManager storage = getSystemService(StorageManager.class);

            final Listener mine = new Listener();
            log("mountObb, own package", () -> storage.mountObb(own, null, mine));
            Log.i(TAG, "its listener: " + mine.await(5000, own));
            final Listener theirs = new Listener();
            log("mountObb, another package", () -> storage.mountObb(other, null, theirs));
            Log.i(TAG, "its listener: " + theirs.await(5000, other));

            // Calls that throw, and an unmount of an OBB that is not mounted: their listeners must hear nothing.
            final Listener quiet = new Listener();
            log("mountObb with a key", () -> storage.mountObb(own, "secret", quiet));
            log("mountObb without a listener", () -> storage.mountObb(own, null, null));
            log("mountObb without a path", () -> storage.mountObb(null, null, quiet));
            log("mountObb, no footer", () -> storage.mountObb(plain, null, quiet));
            log("mountObb, missing file", () -> storage.mountObb(missing, null, quiet));
            log("unmountObb", () -> storage.unmountObb(own, false, quiet));
            log("unmountObb without a listener", () -> storage.unmountObb(own, false, null));
            log("isObbMounted", () -> storage.isObbMounted(own));
            log("isObbMounted without a path", () -> storage.isObbMounted(null));
            log("getMountedObbPath", () -> storage.getMountedObbPath(own));
            Thread.sleep(2000);
            Log.i(TAG, "their listener heard " + quiet.calls.get() + " times within 2000 ms");

            System.loadLibrary("obb-mount-test");
            for (String line : check(own, other, plain, missing)) {
                Log.i(TAG, line);
            }
        } catch (Throwable t) {
            Log.i(TAG, "failed: " + t);
            // Its stack, which differs by device, is only shown.
            Log.i(TAG + "-device", Log.getStackTraceString(t));
        }
        Log.i(TAG, "done");
    }
}
