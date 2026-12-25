package io.github.kisame76.minato.test.camera2ndk;

import android.Manifest;
import android.app.Application;
import android.content.Context;
import android.content.pm.PackageManager;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.util.Log;

/**
 * ADR-0073 step f's test: the app's JNI library (jni/camera2_ndk_test.cpp) uses the first back camera through the
 * NDK's libcamera2ndk, as a native camera app does. Android 15's emulator's camera is not Minato's, so each line is a
 * rule that holds for any camera, or an answer that does not depend on one; the camera's own values go to the device
 * tag. It runs on a thread that Application.attachBaseContext starts and ends with "done".
 *
 * - without the grant (camera2-ndk-test): the camera list, unknown cameras, a thread that Java does not know, Java's
 *   IDs and characteristics through the NDK, and the refused open;
 * - with CAMERA (camera2-ndk-test-granted): also the metadata, a request's entries, a session with a repeating
 *   preview and a still, the stop, a second open, callbacks without functions, a session that its own callback
 *   closes, and a device closed while captures are on their way.
 */
public class Camera2NdkApplication extends Application {
    private static final String NAME = "camera2-ndk-test";

    /**
     * The native side's lines; one that starts with "device " is the device's own. {@code ids} and
     * {@code characteristics} are the CameraManager's, for the comparison.
     */
    static native String[] check(String[] ids, CameraCharacteristics[] characteristics, boolean granted);

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        final boolean granted = base.checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED;
        final String tag = granted ? NAME + "-granted" : NAME;
        new Thread(() -> {
            Log.i(tag, "CAMERA granted: " + granted);
            try {
                CameraManager manager = base.getSystemService(CameraManager.class);
                String[] ids = manager.getCameraIdList();
                CameraCharacteristics[] characteristics = new CameraCharacteristics[ids.length];
                for (int at = 0; at < ids.length; at++) {
                    characteristics[at] = manager.getCameraCharacteristics(ids[at]);
                }
                System.loadLibrary(NAME);
                int count = 0;
                for (String line : check(ids, characteristics, granted)) {
                    boolean device = line.startsWith("device ");
                    Log.i(device ? tag + "-device" : tag, device ? line.substring(7) : line);
                    // A pause after every 10 lines: liblog drops lines that come too fast.
                    if (++count % 10 == 0) Thread.sleep(5);
                }
            } catch (Throwable t) {
                Log.i(tag, "failed: " + t);
                Log.i(tag + "-device", Log.getStackTraceString(t));
            }
            Log.i(tag, "done");
        }, tag).start();
    }
}
