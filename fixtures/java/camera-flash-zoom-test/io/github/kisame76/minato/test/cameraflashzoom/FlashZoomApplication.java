package io.github.kisame76.minato.test.cameraflashzoom;

import android.app.Application;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.hardware.Camera;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.media.ExifInterface;
import android.media.Image;
import android.media.ImageReader;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;

import java.io.ByteArrayInputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Predicate;

/**
 * ADR-0073's test of what a photo's flash and the zoom do to the pictures themselves, not only to the values that come
 * back: on the back camera, first through camera2, then through the legacy android.hardware.Camera, 640 x 480 each:
 * - a preview frame and a photo at zoom 1, and both at zoom 2: each at 2 must show the middle half of the one at 1
 *   rather than all of it. Two pictures are compared as 32 x 24 cells of Y, Cb and Cr, by their correlation, which a
 *   change of the exposure does not move;
 * - a photo with the flash off and one with it on (CONTROL_AE_MODE_ON_ALWAYS_FLASH after its precapture sequence,
 *   FLASH_MODE_ON): the EXIF data must not say that it fired for the first, nor that it did not for the second. The
 *   Android emulator's camera has a flash and fires it by its results, but marks every photo as one of a camera
 *   without a flash (32), which says neither; a real camera's second photo has an odd value, such as 9.
 * The camera must stand still and see something with detail in its middle. The main tag holds the yes or no, the
 * device tag the numbers (correlations, contrast, brightness, the EXIF flash value); no picture is logged or stored.
 * It runs from a thread that Application.attachBaseContext starts, with callbacks on a HandlerThread; each wait is
 * bounded; it logs with the tag camera-flash-zoom-test and ends with "done".
 */
public class FlashZoomApplication extends Application {
    private static final String TAG = "camera-flash-zoom-test";
    private static final int WIDTH = 640, HEIGHT = 480;
    /** After a change of the zoom: the exposure and the focus settle, and frames from before it are gone. */
    private static final long SETTLE_MS = 1500;
    private static final int COLUMNS = 32, ROWS = 24, SAMPLES = 4;

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            HandlerThread callbacks = new HandlerThread("camera");
            callbacks.start();
            Handler handler = new Handler(callbacks.getLooper());
            try {
                camera2(base, handler);
                legacy(handler);
            } catch (Throwable t) {
                add("failed: " + t);
                add("device " + Log.getStackTraceString(t));
            }
            add("done");
            for (String line : lines) {
                boolean device = line.startsWith("device ");
                Log.i(device ? TAG + "-device" : TAG, device ? line.substring(7) : line);
            }
        }, TAG).start();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** A picture's pixels as Y, Cb and Cr. */
    private interface Pixels {
        void at(int x, int y, float[] color);
    }

    /** What is kept of a picture: the cells of all of it and those of its middle, 1 / zoom of its width and height. */
    private static final class Seen {
        final float[] all, middle;

        Seen(Pixels pixels, int width, int height, float zoom) {
            all = cells(pixels, width, height, 1);
            middle = cells(pixels, width, height, zoom);
        }

        private static float[] cells(Pixels pixels, int width, int height, float zoom) {
            float[] sums = new float[3 * COLUMNS * ROWS], color = new float[3];
            float left = width * (1 - 1 / zoom) / 2, top = height * (1 - 1 / zoom) / 2;
            float across = width / zoom / (COLUMNS * SAMPLES), down = height / zoom / (ROWS * SAMPLES);
            for (int row = 0; row < ROWS * SAMPLES; row++) {
                for (int column = 0; column < COLUMNS * SAMPLES; column++) {
                    pixels.at((int) (left + (column + 0.5f) * across), (int) (top + (row + 0.5f) * down), color);
                    int cell = 3 * (row / SAMPLES * COLUMNS + column / SAMPLES);
                    for (int n = 0; n < 3; n++) sums[cell + n] += color[n] / (SAMPLES * SAMPLES);
                }
            }
            return sums;
        }

        static float mean(float[] cells, int channel) {
            float sum = 0;
            for (int n = channel; n < cells.length; n += 3) sum += cells[n];
            return sum / (COLUMNS * ROWS);
        }

        /** The correlation of two pictures' cells, each channel about its own mean: 1 for the same picture. */
        static float alike(float[] a, float[] b) {
            double both = 0, first = 0, second = 0;
            for (int channel = 0; channel < 3; channel++) {
                float meanA = mean(a, channel), meanB = mean(b, channel);
                for (int n = channel; n < a.length; n += 3) {
                    both += (a[n] - meanA) * (b[n] - meanB);
                    first += (a[n] - meanA) * (a[n] - meanA);
                    second += (b[n] - meanB) * (b[n] - meanB);
                }
            }
            return first == 0 || second == 0 ? 0 : (float) (both / Math.sqrt(first * second));
        }

        /** The standard deviation of the middle's brightness, in steps of 255. */
        float contrast() {
            float mean = mean(middle, 0), sum = 0;
            for (int n = 0; n < middle.length; n += 3) sum += (middle[n] - mean) * (middle[n] - mean);
            return (float) Math.sqrt(sum / (COLUMNS * ROWS));
        }
    }

    /** A photo: what its picture shows and what its EXIF data say of the flash. */
    private static final class Photo {
        final Seen seen;
        final int flash;  // EXIF's Flash, -1 without

        Photo(byte[] jpeg, float zoom) throws Exception {
            Bitmap bitmap = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length);
            seen = new Seen((x, y, color) -> {
                int pixel = bitmap.getPixel(x, y);
                float red = (pixel >> 16) & 0xFF, green = (pixel >> 8) & 0xFF, blue = pixel & 0xFF;
                color[0] = 0.299f * red + 0.587f * green + 0.114f * blue;
                color[1] = 0.564f * (blue - color[0]) + 128;
                color[2] = 0.713f * (red - color[0]) + 128;
            }, bitmap.getWidth(), bitmap.getHeight(), zoom);
            flash = new ExifInterface(new ByteArrayInputStream(jpeg)).getAttributeInt(ExifInterface.TAG_FLASH, -1);
        }

        String fired() {
            return flash < 0 ? "not told" : String.valueOf((flash & 1) == 1);
        }

        /** Whether the EXIF data say of a flash that it did not fire: neither bit 0 (fired) nor bit 5 (no flash). */
        String unfired() {
            return flash < 0 ? "not told" : String.valueOf((flash & 0x21) == 0);
        }
    }

    private static String number(float value) {
        return String.format(Locale.ROOT, "%.3f", value);
    }

    /** The lines of a frame or a photo at zoom 1 and at `zoom`. */
    private void compare(String what, Seen one, Seen two) {
        if (one == null || two == null) {
            add(what + " at zoom 1 and 2: came " + (one != null) + " " + (two != null));
            return;
        }
        float middle = Seen.alike(one.middle, two.all), all = Seen.alike(one.all, two.all);
        add("device " + what + " at zoom 2: like the middle at 1 " + number(middle) + ", like all of it " + number(all)
                + ", the middle's contrast " + number(one.contrast()));
        add(what + " at zoom 1: its middle has detail " + (one.contrast() >= 4));
        add(what + " at zoom 2: shows the middle of the one at zoom 1, not all of it "
                + (middle >= 0.5f && middle >= all + 0.05f));
    }

    private void flash(String what, Photo off, Photo on) {
        add(what + " with the flash off: came " + (off != null) + ", EXIF says fired "
                + (off == null ? "-" : off.fired()));
        add(what + " with the flash on: came " + (on != null) + ", EXIF says not fired "
                + (on == null ? "-" : on.unfired()));
        if (off == null || on == null) return;
        add("device " + what + ": EXIF flash off " + off.flash + ", on " + on.flash + ", brightness off "
                + number(Seen.mean(off.seen.all, 0)) + ", on " + number(Seen.mean(on.seen.all, 0)));
    }

    /** A camera2 session with a preview and a JPEG ImageReader. */
    private final class Session {
        final Handler handler;
        final ImageReader frames = ImageReader.newInstance(WIDTH, HEIGHT, ImageFormat.YUV_420_888, 4);
        final ImageReader photos = ImageReader.newInstance(WIDTH, HEIGHT, ImageFormat.JPEG, 2);
        final CountDownLatch closed = new CountDownLatch(1);
        final AtomicReference<CountDownLatch> wanted = new AtomicReference<>();
        final AtomicReference<TotalCaptureResult> latest = new AtomicReference<>();
        volatile Seen frame;
        volatile byte[] jpeg;
        volatile CountDownLatch taken;
        CameraDevice device;
        CameraCaptureSession session;

        Session(CameraManager manager, String id, Handler handler) throws Exception {
            this.handler = handler;
            frames.setOnImageAvailableListener(reader -> {
                Image image = reader.acquireLatestImage();
                if (image == null) return;
                CountDownLatch latch = wanted.getAndSet(null);
                if (latch != null) {
                    frame = new Seen(pixels(image), WIDTH, HEIGHT, 2);
                    latch.countDown();
                }
                image.close();
            }, handler);
            photos.setOnImageAvailableListener(reader -> {
                Image image = reader.acquireNextImage();
                if (image == null) return;
                ByteBuffer buffer = image.getPlanes()[0].getBuffer();
                byte[] bytes = new byte[buffer.remaining()];
                buffer.get(bytes);
                image.close();
                jpeg = bytes;
                taken.countDown();
            }, handler);
            CountDownLatch opened = new CountDownLatch(1), configured = new CountDownLatch(1);
            manager.openCamera(id, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    device = camera;
                    opened.countDown();
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    Log.i(TAG + "-device", "onError " + error);
                }

                @Override
                public void onClosed(CameraDevice camera) {
                    closed.countDown();
                }
            }, handler);
            if (!opened.await(5, TimeUnit.SECONDS)) throw new IllegalStateException("the camera did not open");
            device.createCaptureSession(Arrays.asList(frames.getSurface(), photos.getSurface()),
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession made) {
                            session = made;
                            configured.countDown();
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession made) {
                            configured.countDown();
                        }
                    }, handler);
            configured.await(5, TimeUnit.SECONDS);
            if (session == null) throw new IllegalStateException("no session");
        }

        private Pixels pixels(Image image) {
            Image.Plane[] planes = image.getPlanes();
            ByteBuffer[] buffers = {planes[0].getBuffer(), planes[1].getBuffer(), planes[2].getBuffer()};
            return (x, y, color) -> {
                for (int n = 0; n < 3; n++) {
                    int half = n == 0 ? 1 : 2;
                    color[n] = buffers[n].get(y / half * planes[n].getRowStride()
                            + x / half * planes[n].getPixelStride()) & 0xFF;
                }
            };
        }

        /** The repeating preview at `zoom` with `mode`, once a result says so, and settled. */
        void preview(float zoom, int mode) throws Exception {
            CaptureRequest.Builder request = request(CameraDevice.TEMPLATE_PREVIEW, zoom, mode);
            request.addTarget(frames.getSurface());
            latest.set(null);
            session.setRepeatingRequest(request.build(), results, handler);
            await(result -> Math.abs(result.get(CaptureResult.CONTROL_ZOOM_RATIO) - zoom) < 0.01f);
            Thread.sleep(SETTLE_MS);
        }

        private final CameraCaptureSession.CaptureCallback results = new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest request,
                    TotalCaptureResult result) {
                latest.set(result);
            }
        };

        private boolean await(Predicate<TotalCaptureResult> wanted) throws InterruptedException {
            for (int n = 0; n < 250; n++) {
                TotalCaptureResult result = latest.get();
                if (result != null && wanted.test(result)) return true;
                Thread.sleep(20);
            }
            return false;
        }

        private CaptureRequest.Builder request(int template, float zoom, int mode) throws Exception {
            CaptureRequest.Builder request = device.createCaptureRequest(template);
            request.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
            request.set(CaptureRequest.CONTROL_AE_MODE, mode);
            return request;
        }

        /** The next preview frame, or null after 5 s. */
        Seen frame() throws InterruptedException {
            CountDownLatch latch = new CountDownLatch(1);
            wanted.set(latch);
            return latch.await(5, TimeUnit.SECONDS) ? frame : null;
        }

        /** The precapture sequence an app starts before a photo with the flash: the exposure settles for it. */
        void precapture(int mode) throws Exception {
            CaptureRequest.Builder request = request(CameraDevice.TEMPLATE_PREVIEW, 1, mode);
            request.addTarget(frames.getSurface());
            request.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                    CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_START);
            session.capture(request.build(), results, handler);
            Thread.sleep(300);
            boolean settled = await(result -> {
                Integer state = result.get(CaptureResult.CONTROL_AE_STATE);
                return state == null || state == CaptureResult.CONTROL_AE_STATE_CONVERGED
                        || state == CaptureResult.CONTROL_AE_STATE_FLASH_REQUIRED;
            });
            add("device the precapture sequence ended " + settled);
        }

        /** A photo, or null after 10 s. */
        Photo photo(float zoom, int mode) throws Exception {
            CaptureRequest.Builder request = request(CameraDevice.TEMPLATE_STILL_CAPTURE, zoom, mode);
            request.addTarget(photos.getSurface());
            taken = new CountDownLatch(1);
            AtomicReference<TotalCaptureResult> done = new AtomicReference<>();
            CountDownLatch completed = new CountDownLatch(1);
            session.capture(request.build(), new CameraCaptureSession.CaptureCallback() {
                @Override
                public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest request,
                        TotalCaptureResult result) {
                    done.set(result);
                    completed.countDown();
                }
            }, handler);
            boolean came = taken.await(10, TimeUnit.SECONDS);
            completed.await(2, TimeUnit.SECONDS);
            TotalCaptureResult result = done.get();
            add("device camera2 photo at zoom " + zoom + ", exposure mode " + mode + ": its result's zoom "
                    + (result == null ? null : result.get(CaptureResult.CONTROL_ZOOM_RATIO)) + ", flash state "
                    + (result == null ? null : result.get(CaptureResult.FLASH_STATE)));
            return came ? new Photo(jpeg, 2) : null;
        }

        void close() throws InterruptedException {
            session.close();
            device.close();
            closed.await(5, TimeUnit.SECONDS);
            frames.close();
            photos.close();
        }
    }

    private void camera2(Context context, Handler handler) throws Exception {
        CameraManager manager = context.getSystemService(CameraManager.class);
        String back = null;
        for (String id : manager.getCameraIdList()) {
            Integer facing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (back == null && facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) back = id;
        }
        CameraCharacteristics facts = back == null ? null : manager.getCameraCharacteristics(back);
        Range<Float> zooms = facts == null ? null : facts.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        boolean able = zooms != null && zooms.contains(1f) && zooms.contains(2f)
                && Boolean.TRUE.equals(facts.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
        add("camera2: a back camera with a flash unit and zoom 1 to 2 " + able);
        if (!able) return;
        int normal = CaptureRequest.CONTROL_AE_MODE_ON, always = CaptureRequest.CONTROL_AE_MODE_ON_ALWAYS_FLASH;
        Session session = new Session(manager, back, handler);
        session.preview(1, normal);
        Seen frame = session.frame();
        Photo off = session.photo(1, normal);
        session.preview(2, normal);
        compare("camera2 frame", frame, session.frame());
        Photo zoomed = session.photo(2, normal);
        compare("camera2 photo", off == null ? null : off.seen, zoomed == null ? null : zoomed.seen);
        session.preview(1, always);
        session.precapture(always);
        flash("camera2 photo", off, session.photo(1, always));
        session.close();
    }

    /** An external texture on a GL thread of its own, which takes each preview frame, as an app's preview does. */
    private static final class Target {
        final HandlerThread thread = new HandlerThread("gl");
        SurfaceTexture texture;

        Target() throws InterruptedException {
            thread.start();
            Handler handler = new Handler(thread.getLooper());
            CountDownLatch made = new CountDownLatch(1);
            handler.post(() -> {
                EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
                int[] version = new int[2];
                EGL14.eglInitialize(display, version, 0, version, 1);
                EGLConfig[] configs = new EGLConfig[1];
                EGL14.eglChooseConfig(display, new int[] {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                    EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_NONE}, 0, configs, 0, 1, new int[1], 0);
                EGLContext context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                        new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
                EGLSurface surface = EGL14.eglCreatePbufferSurface(display, configs[0],
                        new int[] {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
                EGL14.eglMakeCurrent(display, surface, surface, context);
                int[] name = new int[1];
                GLES20.glGenTextures(1, name, 0);
                GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, name[0]);
                texture = new SurfaceTexture(name[0]);
                texture.setOnFrameAvailableListener(SurfaceTexture::updateTexImage, handler);
                made.countDown();
            });
            made.await(5, TimeUnit.SECONDS);
        }
    }

    /** The legacy camera's next preview frame (NV21), or null after 5 s. */
    private static Seen frame(Camera camera, float zoom) throws InterruptedException {
        AtomicReference<Seen> seen = new AtomicReference<>();
        CountDownLatch came = new CountDownLatch(1);
        camera.setOneShotPreviewCallback((data, c) -> {
            seen.set(new Seen((x, y, color) -> {
                int chroma = WIDTH * HEIGHT + y / 2 * WIDTH + x / 2 * 2;
                color[0] = data[y * WIDTH + x] & 0xFF;
                color[1] = data[chroma + 1] & 0xFF;
                color[2] = data[chroma] & 0xFF;
            }, WIDTH, HEIGHT, zoom));
            came.countDown();
        });
        came.await(5, TimeUnit.SECONDS);
        return seen.get();
    }

    /** The legacy camera's photo, or null after 10 s; the preview runs again after it. */
    private static Photo photo(Camera camera, float zoom) throws Exception {
        AtomicReference<byte[]> jpeg = new AtomicReference<>();
        CountDownLatch taken = new CountDownLatch(1);
        camera.takePicture(null, null, (data, c) -> {
            jpeg.set(data);
            taken.countDown();
        });
        if (!taken.await(10, TimeUnit.SECONDS) || jpeg.get() == null) return null;
        camera.startPreview();
        return new Photo(jpeg.get(), zoom);
    }

    private void legacy(Handler handler) throws Exception {
        Camera[] opened = new Camera[1];
        CountDownLatch ready = new CountDownLatch(1);
        handler.post(() -> {
            opened[0] = Camera.open();  // the first back camera
            ready.countDown();
        });
        ready.await(10, TimeUnit.SECONDS);
        Camera camera = opened[0];
        Camera.Parameters parameters = camera.getParameters();
        List<Integer> ratios = parameters.isZoomSupported() ? parameters.getZoomRatios() : List.of(100);
        int two = 0;
        for (int n = 0; n < ratios.size(); n++) {
            if (Math.abs(ratios.get(n) - 200) < Math.abs(ratios.get(two) - 200)) two = n;
        }
        float zoom = ratios.get(two) / 100f;
        List<String> modes = parameters.getSupportedFlashModes();
        boolean able = zoom > 1.8f && zoom < 2.2f && modes != null && modes.contains(Camera.Parameters.FLASH_MODE_ON);
        add("Camera: a back camera with a flash unit and zoom 1 to 2 " + able);
        add("device Camera: the zoom ratio nearest 2 is " + zoom + ", flash modes " + modes);
        if (!able) {
            camera.release();
            return;
        }
        parameters.setPreviewSize(WIDTH, HEIGHT);
        parameters.setPictureSize(WIDTH, HEIGHT);
        parameters.setFlashMode(Camera.Parameters.FLASH_MODE_OFF);
        camera.setParameters(parameters);
        Target target = new Target();
        camera.setPreviewTexture(target.texture);
        camera.startPreview();
        Thread.sleep(SETTLE_MS);
        Seen frame = frame(camera, zoom);
        Photo off = photo(camera, zoom);
        parameters.setZoom(two);
        camera.setParameters(parameters);
        Thread.sleep(SETTLE_MS);
        compare("Camera frame", frame, frame(camera, zoom));
        Photo zoomed = photo(camera, zoom);
        compare("Camera photo", off == null ? null : off.seen, zoomed == null ? null : zoomed.seen);
        parameters.setZoom(0);
        parameters.setFlashMode(Camera.Parameters.FLASH_MODE_ON);
        camera.setParameters(parameters);
        Thread.sleep(SETTLE_MS);
        flash("Camera photo", off, photo(camera, zoom));
        camera.release();
        target.texture.release();
        target.thread.quitSafely();
    }
}
