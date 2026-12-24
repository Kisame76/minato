package io.github.kisame76.minato.test.obbscanner;

import android.app.Application;
import android.content.res.ObbInfo;
import android.content.res.ObbScanner;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * ObbScanner.getObbInfo on OBB files the app writes into its files folder, each logged with its answer or the class
 * of what it throws, then "done". An OBB ends with a footer that the jobb tool writes and libandroidfw's ObbFile reads:
 * the signature version, the package's version, the flags, an 8-byte salt, the package name's length and the name,
 * then the footer's size and the signature 0x01059983, all little-endian. Besides a well-formed file, the files are
 * the ones an app may meet in a broken download: cut short, with a wrong signature, an unknown signature version, a
 * name longer than the footer, a footer larger than the file, a file shorter than any footer; then a missing file and
 * no path.
 */
public class ObbApplication extends Application {
    private static final String TAG = "obb-scanner-test";
    private static final int SIGNATURE = 0x01059983;
    private static final String PACKAGE = "io.github.kisame76.minato.test.obbscanner";
    private static final byte[] SALT = {1, 2, 3, 4, 5, 6, 7, 8};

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

    /** A footer as jobb writes it: name length and footer size may be given wrong on purpose. */
    static byte[] footer(int sigVersion, int nameLength, int footerSize, int signature) {
        byte[] name = PACKAGE.getBytes(StandardCharsets.UTF_8);
        ByteBuffer buffer = ByteBuffer.allocate(24 + name.length + 8).order(ByteOrder.LITTLE_ENDIAN);
        buffer.putInt(sigVersion).putInt(7).putInt(ObbInfo.OBB_OVERLAY).put(SALT).putInt(nameLength).put(name);
        buffer.putInt(footerSize).putInt(signature);
        return buffer.array();
    }

    static byte[] obb(byte[] footer) {
        byte[] file = new byte[1024 + footer.length];
        Arrays.fill(file, 0, 1024, (byte) 0x5a);
        System.arraycopy(footer, 0, file, 1024, footer.length);
        return file;
    }

    File write(String name, byte[] bytes) throws IOException {
        File file = new File(getFilesDir(), name);
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(bytes);
        }
        return file;
    }

    static String describe(ObbInfo info) {
        // ObbInfo.salt is hidden: Android 15 refuses an app's read of it (NoSuchFieldError).
        return "package " + info.packageName + ", version " + info.version + ", flags " + info.flags + ", file "
                + new File(info.filename).getName();
    }

    @Override
    public void onCreate() {
        super.onCreate();
        int length = PACKAGE.getBytes(StandardCharsets.UTF_8).length;
        int size = 24 + length;
        try {
            byte[] good = obb(footer(1, length, size, SIGNATURE));
            File main = write("main.obb", good);
            log("well-formed", () -> describe(ObbScanner.getObbInfo(main.getPath())));
            File cut = write("cut.obb", Arrays.copyOf(good, good.length - 4));
            log("cut short", () -> describe(ObbScanner.getObbInfo(cut.getPath())));
            File wrong = write("wrong-signature.obb", obb(footer(1, length, size, SIGNATURE + 1)));
            log("wrong signature", () -> describe(ObbScanner.getObbInfo(wrong.getPath())));
            File version = write("version-2.obb", obb(footer(2, length, size, SIGNATURE)));
            log("signature version 2", () -> describe(ObbScanner.getObbInfo(version.getPath())));
            File name = write("long-name.obb", obb(footer(1, 0x7fffffff, size, SIGNATURE)));
            log("name longer than the footer", () -> describe(ObbScanner.getObbInfo(name.getPath())));
            File large = write("large-footer.obb", obb(footer(1, length, 0x7000, SIGNATURE)));
            log("footer larger than the file", () -> describe(ObbScanner.getObbInfo(large.getPath())));
            File tiny = write("tiny.obb", new byte[10]);
            log("shorter than a footer", () -> describe(ObbScanner.getObbInfo(tiny.getPath())));
        } catch (IOException e) {
            Log.i(TAG, "writing the files: throws " + e.getClass().getName());
        }
        log("missing file", () -> describe(ObbScanner.getObbInfo(new File(getFilesDir(), "none.obb").getPath())));
        log("no path", () -> describe(ObbScanner.getObbInfo(null)));
        Log.i(TAG, "done");
    }
}
