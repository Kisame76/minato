package io.github.kisame76.minato.test.cameraview;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.SurfaceTexture;
import android.hardware.Camera;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.TotalCaptureResult;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.Window;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * ADR-0073's test of a camera's picture in the app's views (camera-view-test), in portrait: for the back and the front
 * camera, Camera2 and the legacy Camera into a SurfaceView and into a TextureView, one after another, each named on the
 * screen, so that a person sees on a phone whether each picture is upright and fills its view. A preview of 1280 x 720
 * is shown at 720 x 1280, as apps lay it out:
 * - Camera2's SurfaceView is laid out at the camera's size and scaled into its place, as CameraX's PreviewView does it;
 *   its frames are turned by the camera service, without a call of the app's;
 * - the legacy Camera's preview is turned with setDisplayOrientation, by the documentation's rule;
 * - a TextureView's frames bring their turn in the SurfaceTexture's transform.
 * The main tag has what every Android 15 back camera gives: the surface's size and its count of changes, frames. The
 * device tag has the SurfaceTexture's transform, and whether the corners of the picture are light or dark, which tells
 * the turn of Minato's model camera (bars from white at its left to black at its right); the front camera's lines are
 * the device's too, as the emulator's phone may have none.
 */
public class ViewActivity extends Activity {
    private static final String TAG = "camera-view-test";
    private static final int WIDTH = 1280, HEIGHT = 720;

    private FrameLayout mContent;
    private TextView mLabel;
    private Handler mCamera;

    /** A view that shows a preview: its surface once it is there, its size's changes and its frames. */
    private final class Target implements SurfaceHolder.Callback, TextureView.SurfaceTextureListener {
        final CountDownLatch ready = new CountDownLatch(1), gone = new CountDownLatch(1);
        final AtomicInteger changes = new AtomicInteger(), frames = new AtomicInteger();
        final boolean texture;
        volatile View view;
        volatile String size = "none";

        Target(boolean texture) {
            this.texture = texture;
        }

        /** On the main thread; {@code scaled}: laid out at the camera's size, scaled into the place. */
        void show(boolean scaled) {
            if (texture) {
                TextureView made = new TextureView(ViewActivity.this);
                made.setSurfaceTextureListener(this);
                view = made;
            } else {
                SurfaceView made = new SurfaceView(ViewActivity.this);
                made.getHolder().addCallback(this);
                view = made;
            }
            mContent.addView(view, 0, scaled ? new FrameLayout.LayoutParams(WIDTH, HEIGHT)
                    : new FrameLayout.LayoutParams(HEIGHT, WIDTH));
            if (scaled) {
                view.setPivotX(0);
                view.setPivotY(0);
                view.setScaleX(HEIGHT / (float) WIDTH);
                view.setScaleY(WIDTH / (float) HEIGHT);
            }
        }

        @Override
        public void surfaceCreated(SurfaceHolder holder) {
        }

        @Override
        public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            size = width + " x " + height;
            changes.incrementAndGet();
            ready.countDown();
        }

        @Override
        public void surfaceDestroyed(SurfaceHolder holder) {
            gone.countDown();
        }

        @Override
        public void onSurfaceTextureAvailable(SurfaceTexture surface, int width, int height) {
            size = width + " x " + height;
            changes.incrementAndGet();
            ready.countDown();
        }

        @Override
        public void onSurfaceTextureSizeChanged(SurfaceTexture surface, int width, int height) {
            size = width + " x " + height;
            changes.incrementAndGet();
        }

        @Override
        public boolean onSurfaceTextureDestroyed(SurfaceTexture surface) {
            gone.countDown();
            return true;
        }

        @Override
        public void onSurfaceTextureUpdated(SurfaceTexture surface) {
            frames.incrementAndGet();
        }
    }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        mContent = new FrameLayout(this);
        mContent.setBackgroundColor(Color.DKGRAY);
        mLabel = new TextView(this);
        mLabel.setTextColor(Color.WHITE);
        mLabel.setTextSize(18);
        mContent.addView(mLabel, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM));
        mLabel.setPadding(40, 40, 40, 200);
        setContentView(mContent);
        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            start();
        } else {
            requestPermissions(new String[] {Manifest.permission.CAMERA}, 1);
        }
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {
        if (results.length == 1 && results[0] == PackageManager.PERMISSION_GRANTED) {
            start();
        } else {
            Log.i(TAG, "no CAMERA");
        }
    }

    private void start() {
        HandlerThread thread = new HandlerThread("camera");
        thread.start();
        mCamera = new Handler(thread.getLooper());
        new Thread(this::run, "tests").start();
    }

    private void run() {
        try {
            for (boolean front : new boolean[] {false, true}) {
                for (boolean texture : new boolean[] {false, true}) {
                    camera2(front, texture);
                    legacy(front, texture);
                }
            }
        } catch (Throwable e) {
            Log.i(TAG, "threw " + e);
            Log.i(TAG + "-device", Log.getStackTraceString(e));
        }
        runOnUiThread(() -> mLabel.setText("done"));
        Log.i(TAG, "done");
    }

    private static String name(String api, boolean front, boolean texture) {
        return api + ", " + (texture ? "TextureView" : "SurfaceView") + ", " + (front ? "front" : "back") + " camera";
    }

    private Target target(String name, boolean texture, boolean scaled) throws InterruptedException {
        Target target = new Target(texture);
        runOnUiThread(() -> {
            mLabel.setText(name + ": upright, filling the frame?");
            target.show(scaled);
        });
        if (!target.ready.await(5, TimeUnit.SECONDS)) {
            throw new IllegalStateException(name + ": no surface");
        }
        return target;
    }

    /** Two seconds of the preview and its lines, then the view goes; {@code frames}: the camera's count, or null. */
    private void watch(String name, boolean front, Target target, AtomicInteger frames) throws InterruptedException {
        AtomicInteger counted = target.texture ? target.frames : frames;
        for (int wait = 0; wait < 100 && counted.get() == 0; wait++) {
            Thread.sleep(50);  // a camera's first frames may take a while
        }
        int before = counted.get();
        Thread.sleep(2000);
        int came = counted.get() - before;
        Log.i(front ? TAG + "-device" : TAG, name + ": surface " + target.size + ", changed " + target.changes.get()
                + " times, at least 10 frames in 2 s " + (came >= 10));
        if (target.texture) {
            CountDownLatch read = new CountDownLatch(1);
            runOnUiThread(() -> {
                TextureView view = (TextureView) target.view;
                float[] matrix = new float[16];
                view.getSurfaceTexture().getTransformMatrix(matrix);
                StringBuilder turn = new StringBuilder();
                for (int index : new int[] {0, 4, 12, 1, 5, 13}) {
                    turn.append(' ').append(Math.round(matrix[index]));
                }
                Bitmap picture = view.getBitmap(72, 128);
                Log.i(TAG + "-device", name + ": transform" + turn + ", corners " + light(picture, 2, 2) + " "
                        + light(picture, 69, 2) + " " + light(picture, 2, 125) + " " + light(picture, 69, 125));
                read.countDown();
            });
            read.await();
        }
    }

    private static String light(Bitmap picture, int x, int y) {
        return Color.luminance(picture.getPixel(x, y)) > 0.5f ? "light" : "dark";
    }

    private void remove(Target target) throws InterruptedException {
        runOnUiThread(() -> mContent.removeView(target.view));
        target.gone.await(5, TimeUnit.SECONDS);
    }

    private void camera2(boolean front, boolean texture) throws Exception {
        String name = name("Camera2", front, texture);
        CameraManager manager = getSystemService(CameraManager.class);
        String id = null;
        for (String each : manager.getCameraIdList()) {
            Integer facing = manager.getCameraCharacteristics(each).get(CameraCharacteristics.LENS_FACING);
            if (id == null && facing != null && facing == (front ? CameraCharacteristics.LENS_FACING_FRONT
                    : CameraCharacteristics.LENS_FACING_BACK)) {
                id = each;
            }
        }
        if (id == null) {
            Log.i(front ? TAG + "-device" : TAG, name + ": none");
            return;
        }
        Target target = target(name, texture, !texture);
        Surface surface;
        if (texture) {
            SurfaceTexture frames = ((TextureView) target.view).getSurfaceTexture();
            frames.setDefaultBufferSize(WIDTH, HEIGHT);
            surface = new Surface(frames);
        } else {
            surface = ((SurfaceView) target.view).getHolder().getSurface();
        }
        CountDownLatch opened = new CountDownLatch(1), configured = new CountDownLatch(1), closed = new CountDownLatch(1);
        CameraDevice[] device = new CameraDevice[1];
        CameraCaptureSession[] session = new CameraCaptureSession[1];
        manager.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice camera) {
                device[0] = camera;
                opened.countDown();
            }

            @Override
            public void onDisconnected(CameraDevice camera) {
                camera.close();
            }

            @Override
            public void onError(CameraDevice camera, int error) {
                Log.i(TAG, name + ": error " + error);
                camera.close();
            }

            @Override
            public void onClosed(CameraDevice camera) {
                closed.countDown();
            }
        }, mCamera);
        if (!opened.await(5, TimeUnit.SECONDS)) {
            throw new IllegalStateException(name + ": not opened");
        }
        device[0].createCaptureSession(Arrays.asList(surface), new CameraCaptureSession.StateCallback() {
            @Override
            public void onConfigured(CameraCaptureSession made) {
                session[0] = made;
                configured.countDown();
            }

            @Override
            public void onConfigureFailed(CameraCaptureSession made) {
                Log.i(TAG, name + ": configure failed");
            }
        }, mCamera);
        if (!configured.await(5, TimeUnit.SECONDS)) {
            throw new IllegalStateException(name + ": not configured");
        }
        CaptureRequest.Builder request = device[0].createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        request.addTarget(surface);
        AtomicInteger results = new AtomicInteger();
        session[0].setRepeatingRequest(request.build(), new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession made, CaptureRequest asked, TotalCaptureResult result) {
                results.incrementAndGet();
            }
        }, mCamera);
        watch(name, front, target, results);
        device[0].close();
        closed.await(5, TimeUnit.SECONDS);
        remove(target);
    }

    /** setDisplayOrientation's documentation: the turn that shows the preview upright on this screen. */
    private int upright(Camera.CameraInfo info) {
        int degrees = getDisplay().getRotation() * 90;
        return info.facing == Camera.CameraInfo.CAMERA_FACING_FRONT ? (360 - (info.orientation + degrees) % 360) % 360
                : (info.orientation - degrees + 360) % 360;
    }

    private void legacy(boolean front, boolean texture) throws Exception {
        String name = name("Camera", front, texture);
        Camera.CameraInfo info = new Camera.CameraInfo();
        int index = -1;
        for (int each = 0; each < Camera.getNumberOfCameras() && index < 0; each++) {
            Camera.getCameraInfo(each, info);
            if (info.facing == (front ? Camera.CameraInfo.CAMERA_FACING_FRONT
                    : Camera.CameraInfo.CAMERA_FACING_BACK)) {
                index = each;
            }
        }
        if (index < 0) {
            Log.i(front ? TAG + "-device" : TAG, name + ": none");
            return;
        }
        Target target = target(name, texture, false);
        Camera camera = Camera.open(index);
        Camera.Parameters parameters = camera.getParameters();
        parameters.setPreviewSize(WIDTH, HEIGHT);
        camera.setParameters(parameters);
        camera.setDisplayOrientation(upright(info));
        AtomicInteger frames = new AtomicInteger();
        if (texture) {
            camera.setPreviewTexture(((TextureView) target.view).getSurfaceTexture());
        } else {
            camera.setPreviewDisplay(((SurfaceView) target.view).getHolder());
            camera.setPreviewDisplay(((SurfaceView) target.view).getHolder());  // surfaceCreated's, surfaceChanged's
            camera.setPreviewCallback((data, from) -> frames.incrementAndGet());
        }
        camera.startPreview();
        watch(name, front, target, frames);
        camera.setPreviewCallback(null);
        camera.stopPreview();
        camera.release();
        remove(target);
    }
}
