package io.github.kisame76.minato.test.camera2;

import android.Manifest;
import android.app.Application;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.BitmapFactory;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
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
import android.util.Size;
import android.view.Surface;

import java.io.ByteArrayInputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * ADR-0073's camera2 test: CameraManager, CameraDevice and CameraCaptureSession as an app with a preview and stills
 * uses them (Camera2Basic's order). Android 15's emulator's camera is not Minato's, so the main tag holds only the
 * answers every Android 15 camera gives (each check as true or false, exceptions by class and message) and the counts
 * and sizes go to the device tag. From a thread that Application.attachBaseContext starts, callbacks on a
 * HandlerThread's Looper:
 * - without CAMERA (camera2-test): the cameras are listed, a back camera's characteristics are read, and openCamera
 *   is refused;
 * - with CAMERA (camera2-test-granted), on the first back camera: openCamera; a session (SessionConfiguration,
 *   SESSION_REGULAR) with a SurfaceTexture whose GL thread takes each frame, a YUV_420_888 ImageReader and a JPEG
 *   ImageReader; a repeating TEMPLATE_PREVIEW request into the texture and the YUV reader, counted for 2 s from its
 *   first result: frames, results (frame numbers and timestamps rising, each its onCaptureStarted's timestamp,
 *   the 3A states within their values), YUV images with the results' timestamps and Android's plane layout; an AF
 *   trigger until a locked AF state and an AE precapture trigger until a settled AE state, as Camera2Basic does
 *   before a still; a JPEG still with JPEG_ORIENTATION 90 (whole JPEG, turned or marked by EXIF, its result);
 *   stopRepeating and onReady, no frames after it; a YUV still and the session's idle after it (onReady again); a
 *   capture submitted from inside another capture's result callback; a new session on the same surfaces, with frames
 *   again, and both sessions' onClosed; the sizes every camera lists (SCALER_STREAM_CONFIGURATION_MAP's table), and a
 *   session with a preview, YUV images and JPEGs at a recording's size together, as a camera library binds a preview, a
 *   recording and stills (it refuses a camera without a JPEG that small); a second open of the camera while it is
 *   open (the first device's onDisconnected), its session on the first one's surfaces, and the device closes; then,
 *   for the device tag, another camera's open while the first is open, where the device has two that do not run
 *   together.
 * Each wait is bounded; it logs with the app's tag and ends with "done".
 */
public class Camera2Application extends Application {
    private String tag = "camera2-test";
    /** The sizes of SCALER_STREAM_CONFIGURATION_MAP's table below the largest. */
    private static final Size[] REQUIRED = {new Size(1920, 1080), new Size(1280, 720), new Size(640, 480),
            new Size(320, 240)};

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        final boolean granted = base.checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED;
        if (granted) tag = "camera2-test-granted";
        new Thread(() -> {
            try {
                test(base, granted);
            } catch (Throwable t) {
                add("failed: " + t);
                add("device " + Log.getStackTraceString(t));
            }
            add("done");
            flush();
        }, tag).start();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** The lines, those that start with "device " to the device tag, a pause after every 10 (liblog drops lines). */
    private void flush() {
        int count = 0;
        for (String line : lines) {
            boolean device = line.startsWith("device ");
            Log.i(device ? tag + "-device" : tag, device ? line.substring(7) : line);
            if (++count % 10 == 0) pause(5);
        }
        lines.clear();
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static String thrown(Throwable t) {
        String text = t.getClass().getName() + " " + t.getMessage();
        if (t instanceof CameraAccessException) text += " (reason " + ((CameraAccessException) t).getReason() + ")";
        return text;
    }

    /** A GL thread with a pbuffer context and an external texture, whose SurfaceTexture takes each frame. */
    private static final class GlTarget {
        final HandlerThread thread = new HandlerThread("gl");
        Handler handler;
        SurfaceTexture texture;
        final AtomicInteger frames = new AtomicInteger();
        final AtomicLong lastTimestamp = new AtomicLong(-1);
        volatile boolean rising = true;
        final float[] matrix = new float[16];
        EGLDisplay display;
        EGLContext context;
        EGLSurface surface;

        void start(Size size) throws InterruptedException {
            thread.start();
            handler = new Handler(thread.getLooper());
            CountDownLatch made = new CountDownLatch(1);
            handler.post(() -> {
                display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
                int[] version = new int[2];
                EGL14.eglInitialize(display, version, 0, version, 1);
                int[] attributes = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE,
                    EGL14.EGL_PBUFFER_BIT, EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_NONE};
                EGLConfig[] configs = new EGLConfig[1];
                int[] count = new int[1];
                EGL14.eglChooseConfig(display, attributes, 0, configs, 0, 1, count, 0);
                context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                        new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
                surface = EGL14.eglCreatePbufferSurface(display, configs[0],
                        new int[] {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
                EGL14.eglMakeCurrent(display, surface, surface, context);
                int[] name = new int[1];
                GLES20.glGenTextures(1, name, 0);
                GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, name[0]);
                texture = new SurfaceTexture(name[0]);
                texture.setDefaultBufferSize(size.getWidth(), size.getHeight());
                texture.setOnFrameAvailableListener(st -> {
                    st.updateTexImage();
                    long time = st.getTimestamp();
                    if (time <= lastTimestamp.get()) rising = false;
                    lastTimestamp.set(time);
                    st.getTransformMatrix(matrix);
                    frames.incrementAndGet();
                }, handler);
                made.countDown();
            });
            made.await(5, TimeUnit.SECONDS);
        }

        void end() throws InterruptedException {
            CountDownLatch done = new CountDownLatch(1);
            handler.post(() -> {
                texture.release();
                EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                EGL14.eglDestroySurface(display, surface);
                EGL14.eglDestroyContext(display, context);
                done.countDown();
            });
            done.await(5, TimeUnit.SECONDS);
            thread.quitSafely();
        }
    }

    /** A device's StateCallback that records each call. */
    private static final class DeviceState extends CameraDevice.StateCallback {
        final CountDownLatch opened = new CountDownLatch(1);
        final CountDownLatch closed = new CountDownLatch(1);
        final CountDownLatch disconnected = new CountDownLatch(1);
        final AtomicReference<CameraDevice> device = new AtomicReference<>();
        final AtomicInteger error = new AtomicInteger(-1);

        @Override
        public void onOpened(CameraDevice camera) {
            device.set(camera);
            opened.countDown();
        }

        @Override
        public void onDisconnected(CameraDevice camera) {
            disconnected.countDown();
        }

        @Override
        public void onError(CameraDevice camera, int code) {
            error.set(code);
        }

        @Override
        public void onClosed(CameraDevice camera) {
            closed.countDown();
        }
    }

    /** A session's StateCallback that records each call. */
    private static final class SessionState extends CameraCaptureSession.StateCallback {
        final CountDownLatch configured = new CountDownLatch(1);
        final AtomicBoolean failed = new AtomicBoolean();
        final AtomicReference<CameraCaptureSession> session = new AtomicReference<>();
        final AtomicInteger ready = new AtomicInteger();
        final CountDownLatch closed = new CountDownLatch(1);
        volatile CountDownLatch readyAgain = new CountDownLatch(1);
        volatile Captures captures;  // whose results onReady counts
        volatile int resultsAtReady;

        @Override
        public void onConfigured(CameraCaptureSession s) {
            session.set(s);
            configured.countDown();
        }

        @Override
        public void onConfigureFailed(CameraCaptureSession s) {
            failed.set(true);
            configured.countDown();
        }

        @Override
        public void onReady(CameraCaptureSession s) {
            ready.incrementAndGet();
            Captures counted = captures;
            if (counted != null) resultsAtReady = counted.results.get();
            readyAgain.countDown();
        }

        @Override
        public void onClosed(CameraCaptureSession s) {
            closed.countDown();
        }
    }

    /** The repeating and single requests' callbacks: started timestamps, results, failures, lost buffers. */
    private static final class Captures extends CameraCaptureSession.CaptureCallback {
        final Map<Long, Long> started = new ConcurrentHashMap<>();
        final Set<Long> resultTimestamps = ConcurrentHashMap.newKeySet();
        final AtomicInteger results = new AtomicInteger();
        final CountDownLatch first = new CountDownLatch(1);
        final AtomicInteger failures = new AtomicInteger();
        final AtomicInteger lost = new AtomicInteger();
        final AtomicLong lastFrame = new AtomicLong(-1);
        final AtomicLong lastTimestamp = new AtomicLong(-1);
        volatile boolean framesRising = true;
        volatile boolean timestampsRising = true;
        volatile boolean timestampsMatch = true;
        volatile boolean statesLegal = true;
        volatile boolean statesPresent = true;
        final AtomicReference<TotalCaptureResult> last = new AtomicReference<>();
        volatile Object watchTag;
        volatile TotalCaptureResult watched;

        @Override
        public void onCaptureStarted(CameraCaptureSession session, CaptureRequest request, long timestamp,
                long frameNumber) {
            started.put(frameNumber, timestamp);
        }

        @Override
        public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest request,
                TotalCaptureResult result) {
            long frame = result.getFrameNumber();
            if (frame <= lastFrame.get()) framesRising = false;
            lastFrame.set(frame);
            Long time = result.get(CaptureResult.SENSOR_TIMESTAMP);
            if (time == null) {
                timestampsMatch = false;
            } else {
                if (time <= lastTimestamp.get()) timestampsRising = false;
                lastTimestamp.set(time);
                resultTimestamps.add(time);
                Long start = started.get(frame);
                if (start == null || start.longValue() != time.longValue()) timestampsMatch = false;
            }
            Integer af = result.get(CaptureResult.CONTROL_AF_STATE);
            Integer ae = result.get(CaptureResult.CONTROL_AE_STATE);
            Integer awb = result.get(CaptureResult.CONTROL_AWB_STATE);
            if (af == null || ae == null || awb == null) {
                statesPresent = false;
            } else if (af < 0 || af > 6 || ae < 0 || ae > 5 || awb < 0 || awb > 3) {
                statesLegal = false;
            }
            results.incrementAndGet();
            first.countDown();
            last.set(result);
            Object watch = watchTag;
            if (watch != null && watch.equals(request.getTag())) watched = result;
        }

        @Override
        public void onCaptureFailed(CameraCaptureSession session, CaptureRequest request, CaptureFailure failure) {
            failures.incrementAndGet();
        }

        @Override
        public void onCaptureBufferLost(CameraCaptureSession session, CaptureRequest request, Surface target,
                long frameNumber) {
            lost.incrementAndGet();
        }
    }

    private static String findBackCamera(CameraManager manager) throws CameraAccessException {
        for (String id : manager.getCameraIdList()) {
            Integer facing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) return id;
        }
        return null;
    }

    /** 640 x 480 when listed, else the smallest size of at least 320 x 240, else the smallest. */
    private static Size choose(Size[] sizes) {
        Size best = null;
        for (Size size : sizes) {
            if (size.getWidth() == 640 && size.getHeight() == 480) return size;
        }
        for (Size size : sizes) {
            boolean large = size.getWidth() >= 320 && size.getHeight() >= 240;
            if (large && (best == null || size.getWidth() * size.getHeight() < best.getWidth() * best.getHeight())) {
                best = size;
            }
        }
        if (best != null) return best;
        for (Size size : sizes) {
            if (best == null || size.getWidth() * size.getHeight() < best.getWidth() * best.getHeight()) best = size;
        }
        return best;
    }

    private void test(Context context, boolean granted) throws Exception {
        CameraManager manager = context.getSystemService(CameraManager.class);
        String[] ids = manager.getCameraIdList();
        add("cameras listed: at least one " + (ids.length > 0));
        add("device cameras " + Arrays.toString(ids));
        String id = findBackCamera(manager);
        add("a back camera: " + (id != null));
        if (id == null) return;
        CameraCharacteristics characteristics = manager.getCameraCharacteristics(id);
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        add("stream configuration map: " + (map != null));
        HandlerThread callbacks = new HandlerThread("camera");
        callbacks.start();
        Handler handler = new Handler(callbacks.getLooper());
        if (!granted) {
            DeviceState state = new DeviceState();
            try {
                manager.openCamera(id, state, handler);
                add("openCamera without CAMERA: no exception");
            } catch (SecurityException | CameraAccessException e) {
                // cameraserver's message names the process, the app's UID and the camera: only its end is the same.
                String message = String.valueOf(e.getMessage());
                add("openCamera without CAMERA: " + e.getClass().getName() + ", the message's end \"without camera "
                        + "permission\" " + message.endsWith("without camera permission"));
                add("device openCamera's message: " + message);
            }
            add("opened without CAMERA: " + state.opened.await(1, TimeUnit.SECONDS));
            callbacks.quitSafely();
            return;
        }
        session(manager, id, map, characteristics, handler);
        callbacks.quitSafely();
    }

    private void session(CameraManager manager, String id, StreamConfigurationMap map,
            CameraCharacteristics characteristics, Handler handler) throws Exception {
        Size previewSize = choose(map.getOutputSizes(SurfaceTexture.class));
        Size yuvSize = choose(map.getOutputSizes(ImageFormat.YUV_420_888));
        Size jpegSize = choose(map.getOutputSizes(ImageFormat.JPEG));
        add("device sizes: preview " + previewSize + ", YUV " + yuvSize + ", JPEG " + jpegSize);
        int[] afModes = characteristics.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
        boolean continuous = false;
        for (int mode : afModes) continuous |= mode == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        add("device AF modes " + Arrays.toString(afModes));

        DeviceState state = new DeviceState();
        manager.openCamera(id, state, handler);
        boolean opened = state.opened.await(5, TimeUnit.SECONDS);
        add("opened: " + opened + ", error " + state.error.get());
        if (!opened) return;
        CameraDevice device = state.device.get();
        add("camera's id: the opened one " + id.equals(device.getId()));

        GlTarget target = new GlTarget();
        target.start(previewSize);
        Surface preview = new Surface(target.texture);
        HandlerThread imageThread = new HandlerThread("images");
        imageThread.start();
        Handler imageHandler = new Handler(imageThread.getLooper());
        ImageReader yuv = ImageReader.newInstance(yuvSize.getWidth(), yuvSize.getHeight(), ImageFormat.YUV_420_888,
                4);
        ImageReader jpeg = ImageReader.newInstance(jpegSize.getWidth(), jpegSize.getHeight(), ImageFormat.JPEG, 2);

        List<Long> yuvTimestamps = new ArrayList<>();
        AtomicBoolean planesRight = new AtomicBoolean(true);
        AtomicReference<String> planesSeen = new AtomicReference<>("");
        AtomicReference<CountDownLatch> yuvStill = new AtomicReference<>();
        yuv.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            synchronized (yuvTimestamps) {
                yuvTimestamps.add(image.getTimestamp());
            }
            Image.Plane[] planes = image.getPlanes();
            boolean right = image.getFormat() == ImageFormat.YUV_420_888 && planes.length == 3
                    && image.getWidth() == yuvSize.getWidth() && image.getHeight() == yuvSize.getHeight()
                    && planes[0].getPixelStride() == 1 && planes[0].getRowStride() >= image.getWidth()
                    && planes[1].getPixelStride() == planes[2].getPixelStride()
                    && (planes[1].getPixelStride() == 1 || planes[1].getPixelStride() == 2)
                    && planes[1].getRowStride() == planes[2].getRowStride()
                    && planes[0].getBuffer().remaining()
                        >= planes[0].getRowStride() * (image.getHeight() - 1) + image.getWidth();
            if (!right) planesRight.set(false);
            planesSeen.set("Y " + planes[0].getPixelStride() + "/" + planes[0].getRowStride() + ", U "
                    + planes[1].getPixelStride() + "/" + planes[1].getRowStride() + ", V "
                    + planes[2].getPixelStride() + "/" + planes[2].getRowStride());
            image.close();
            CountDownLatch still = yuvStill.get();
            if (still != null) still.countDown();
        }, imageHandler);
        AtomicReference<byte[]> jpegBytes = new AtomicReference<>();
        AtomicReference<String> jpegShape = new AtomicReference<>("");
        CountDownLatch jpegCame = new CountDownLatch(1);
        jpeg.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            Image.Plane[] planes = image.getPlanes();
            jpegShape.set("format " + image.getFormat() + ", planes " + planes.length);
            ByteBuffer buffer = planes[0].getBuffer();
            byte[] bytes = new byte[buffer.remaining()];
            buffer.get(bytes);
            jpegBytes.set(bytes);
            image.close();
            jpegCame.countDown();
        }, imageHandler);

        Executor executor = handler::post;
        SessionState sessionState = new SessionState();
        List<OutputConfiguration> outputs = Arrays.asList(new OutputConfiguration(preview),
                new OutputConfiguration(yuv.getSurface()), new OutputConfiguration(jpeg.getSurface()));
        device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                sessionState));
        boolean configured = sessionState.configured.await(5, TimeUnit.SECONDS);
        add("session configured: " + (configured && !sessionState.failed.get()));
        CameraCaptureSession session = sessionState.session.get();
        if (session == null) {
            device.close();
            return;
        }
        add("session's device: the opened one " + (session.getDevice() == device));

        Captures captures = new Captures();
        CaptureRequest.Builder previewRequest = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        previewRequest.addTarget(preview);
        previewRequest.addTarget(yuv.getSurface());
        if (continuous) {
            previewRequest.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        }
        Integer intent = previewRequest.get(CaptureRequest.CONTROL_CAPTURE_INTENT);
        add("preview template's capture intent " + intent);
        int sequence = session.setRepeatingRequest(previewRequest.build(), captures, handler);
        add("repeating request's sequence: at least 0 " + (sequence >= 0));
        // The 2 s count from the first result on: a camera's first frames may take a while (the emulator's do).
        add("first result within 5 s " + captures.first.await(5, TimeUnit.SECONDS));
        int framesBefore = target.frames.get();
        int resultsBefore = captures.results.get();
        int imagesBefore;
        synchronized (yuvTimestamps) {
            imagesBefore = yuvTimestamps.size();
        }
        Thread.sleep(2000);
        int frames = target.frames.get() - framesBefore;
        int results = captures.results.get() - resultsBefore;
        int images;
        synchronized (yuvTimestamps) {
            images = yuvTimestamps.size() - imagesBefore;
        }
        add("frames into the SurfaceTexture: at least 10 in 2 s " + (frames >= 10) + ", their timestamps rising "
                + target.rising);
        StringBuilder turn = new StringBuilder();
        for (int index : new int[] {0, 4, 12, 1, 5, 13}) {
            turn.append(' ').append(Math.round(target.matrix[index]));
        }
        add("device the picture's turn: orientation " + characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION)
                + ", facing " + characteristics.get(CameraCharacteristics.LENS_FACING) + ":" + turn);
        add("results: at least 10 in 2 s " + (results >= 10) + ", frame numbers rising " + captures.framesRising
                + ", timestamps rising " + captures.timestampsRising + ", each its start's "
                + captures.timestampsMatch);
        add("3A states: in each result " + captures.statesPresent + ", within their values " + captures.statesLegal);
        add("YUV images: at least 10 in 2 s " + (images >= 10) + ", planes as Android's " + planesRight.get());
        add("device in 2 s: " + frames + " frames, " + results + " results, " + images + " YUV images, "
                + captures.failures.get() + " failures, " + captures.lost.get() + " lost buffers; planes "
                + planesSeen.get());
        TotalCaptureResult last = captures.last.get();
        if (last != null) {
            add("device last result: AF " + last.get(CaptureResult.CONTROL_AF_STATE) + ", AE "
                    + last.get(CaptureResult.CONTROL_AE_STATE) + ", AWB " + last.get(CaptureResult.CONTROL_AWB_STATE)
                    + ", exposure " + last.get(CaptureResult.SENSOR_EXPOSURE_TIME) + ", ISO "
                    + last.get(CaptureResult.SENSOR_SENSITIVITY));
        }

        // Camera2Basic's still: an AF trigger until a locked AF state, an AE precapture until AE settles.
        CaptureRequest.Builder trigger = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        trigger.addTarget(preview);
        if (continuous) {
            trigger.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        }
        trigger.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
        trigger.setTag("af");
        captures.watchTag = "af";
        session.capture(trigger.build(), captures, handler);
        boolean locked = false;
        for (int wait = 0; wait < 60 && !locked; wait++) {
            Thread.sleep(50);
            TotalCaptureResult latest = captures.last.get();
            Integer af = latest == null ? null : latest.get(CaptureResult.CONTROL_AF_STATE);
            locked = af != null && (af == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED
                    || af == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED);
        }
        TotalCaptureResult afResult = captures.watched;
        add("AF trigger: its result's trigger START " + (afResult != null
                && Integer.valueOf(CaptureResult.CONTROL_AF_TRIGGER_START).equals(
                        afResult.get(CaptureResult.CONTROL_AF_TRIGGER))) + ", a locked AF state within 3 s "
                + locked);

        CaptureRequest.Builder precapture = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        precapture.addTarget(preview);
        if (continuous) {
            precapture.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
        }
        precapture.set(CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER_START);
        precapture.setTag("ae");
        captures.watched = null;
        captures.watchTag = "ae";
        session.capture(precapture.build(), captures, handler);
        boolean settled = false;
        TotalCaptureResult aeResult = null;
        for (int wait = 0; wait < 60 && !settled; wait++) {
            Thread.sleep(50);
            aeResult = captures.watched;
            TotalCaptureResult latest = captures.last.get();
            Integer ae = latest == null ? null : latest.get(CaptureResult.CONTROL_AE_STATE);
            settled = aeResult != null && ae != null && ae != CaptureResult.CONTROL_AE_STATE_PRECAPTURE
                    && ae != CaptureResult.CONTROL_AE_STATE_SEARCHING;
        }
        add("AE precapture: its result's trigger START " + (aeResult != null
                && Integer.valueOf(CaptureResult.CONTROL_AE_PRECAPTURE_TRIGGER_START).equals(
                        aeResult.get(CaptureResult.CONTROL_AE_PRECAPTURE_TRIGGER))) + ", a settled AE state within 3 s "
                + settled);

        CaptureRequest.Builder still = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
        still.addTarget(jpeg.getSurface());
        still.set(CaptureRequest.JPEG_ORIENTATION, 90);
        still.set(CaptureRequest.JPEG_QUALITY, (byte) 90);
        still.setTag("jpeg");
        captures.watched = null;
        captures.watchTag = "jpeg";
        session.capture(still.build(), captures, handler);
        boolean came = jpegCame.await(5, TimeUnit.SECONDS);
        byte[] bytes = jpegBytes.get();
        boolean whole = bytes != null && bytes.length > 4 && (bytes[0] & 0xff) == 0xff && (bytes[1] & 0xff) == 0xd8
                && (bytes[bytes.length - 2] & 0xff) == 0xff && (bytes[bytes.length - 1] & 0xff) == 0xd9;
        add("JPEG still: within 5 s " + came + ", " + jpegShape.get() + ", from FFD8 to FFD9 " + whole);
        if (bytes != null) {
            add("device JPEG bytes " + bytes.length);
            // JPEG_ORIENTATION 90: a camera either turns the picture or writes EXIF's ROTATE_90 (6), as
            // CaptureRequest.JPEG_ORIENTATION allows both.
            int exifOrientation = -1;
            try {
                exifOrientation = new ExifInterface(new ByteArrayInputStream(bytes))
                        .getAttributeInt(ExifInterface.TAG_ORIENTATION, 0);
            } catch (Exception e) {
                add("device JPEG still's EXIF: " + thrown(e));
            }
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(bytes, 0, bytes.length, bounds);
            boolean turned = bounds.outWidth == jpegSize.getHeight() && bounds.outHeight == jpegSize.getWidth();
            boolean asIs = bounds.outWidth == jpegSize.getWidth() && bounds.outHeight == jpegSize.getHeight();
            add("JPEG still's orientation 90 applied: " + ((exifOrientation == ExifInterface.ORIENTATION_ROTATE_90
                    && asIs) || (exifOrientation <= ExifInterface.ORIENTATION_NORMAL && turned)));
            add("device JPEG still: EXIF orientation " + exifOrientation + ", " + bounds.outWidth + "x"
                    + bounds.outHeight);
        }
        Thread.sleep(300);
        TotalCaptureResult stillResult = captures.watched;
        add("JPEG still's result: capture intent " + (stillResult == null ? null
                : stillResult.get(CaptureResult.CONTROL_CAPTURE_INTENT)) + ", orientation " + (stillResult == null
                ? null : stillResult.get(CaptureResult.JPEG_ORIENTATION)) + ", quality " + (stillResult == null
                ? null : stillResult.get(CaptureResult.JPEG_QUALITY)));

        CountDownLatch yuvCame = new CountDownLatch(1);
        int before;
        sessionState.captures = captures;
        sessionState.readyAgain = new CountDownLatch(1);
        session.stopRepeating();
        boolean ready = sessionState.readyAgain.await(3, TimeUnit.SECONDS);
        int resultsAtReady = sessionState.resultsAtReady;
        add("stopRepeating: onReady within 3 s " + ready);
        Thread.sleep(300);
        int stopped = target.frames.get();
        Thread.sleep(700);
        add("frames after the stop: none " + (target.frames.get() == stopped));
        // For the device tag: cameraserver sends its idle word and the last result from two threads, so Android itself
        // now and then gives a result after onReady; Minato never does (tools/camera2-check.sh asks for this line).
        add("device results after the stop's onReady: none " + (captures.results.get() == resultsAtReady));

        synchronized (yuvTimestamps) {
            before = yuvTimestamps.size();
        }
        yuvStill.set(yuvCame);
        // The session goes idle again after a single capture with no repeating request (onReady, from the device's
        // idle): a session whose close or next configuration waits for that idle hangs without it.
        sessionState.readyAgain = new CountDownLatch(1);
        CaptureRequest.Builder yuvRequest = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
        yuvRequest.addTarget(yuv.getSurface());
        yuvRequest.setTag("yuv");
        captures.watched = null;
        captures.watchTag = "yuv";
        session.capture(yuvRequest.build(), captures, handler);
        boolean yuvArrived = yuvCame.await(5, TimeUnit.SECONDS);
        Thread.sleep(300);
        long yuvTime;
        synchronized (yuvTimestamps) {
            yuvTime = yuvTimestamps.size() > before ? yuvTimestamps.get(yuvTimestamps.size() - 1) : -1;
        }
        TotalCaptureResult yuvResult = captures.watched;
        add("YUV still: within 5 s " + yuvArrived + ", its timestamp its result's " + (yuvResult != null
                && Long.valueOf(yuvTime).equals(yuvResult.get(CaptureResult.SENSOR_TIMESTAMP))));
        boolean amongResults = true;
        synchronized (yuvTimestamps) {
            for (long time : yuvTimestamps) amongResults &= captures.resultTimestamps.contains(time);
        }
        add("every YUV image's timestamp a result's " + amongResults);
        add("idle after the single capture: onReady within 3 s "
                + sessionState.readyAgain.await(3, TimeUnit.SECONDS));

        // A result's callback that calls back into the session and the device (a request made and a capture
        // submitted from inside it), as apps chain their requests: it must neither throw nor hang.
        AtomicBoolean nestedSubmitted = new AtomicBoolean();
        AtomicReference<String> nestedThrown = new AtomicReference<>("none");
        CountDownLatch innerResult = new CountDownLatch(1);
        CameraCaptureSession.CaptureCallback inner = new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest request,
                    TotalCaptureResult result) {
                innerResult.countDown();
            }
        };
        CameraCaptureSession.CaptureCallback outer = new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest request,
                    TotalCaptureResult result) {
                try {
                    CaptureRequest.Builder next = s.getDevice().createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                    next.addTarget(preview);
                    s.capture(next.build(), inner, handler);
                    nestedSubmitted.set(true);
                } catch (CameraAccessException | RuntimeException e) {
                    nestedThrown.set(thrown(e));
                }
            }
        };
        CaptureRequest.Builder first = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        first.addTarget(preview);
        session.capture(first.build(), outer, handler);
        boolean innerCame = innerResult.await(5, TimeUnit.SECONDS);
        add("a capture submitted from inside a result's callback: submitted " + nestedSubmitted.get() + ", thrown "
                + nestedThrown.get() + ", its result within 5 s " + innerCame);

        // A burst longer than a camera's own queue: Android takes it whole and answers each of its requests.
        Thread.sleep(300);
        Captures burst = new Captures();
        List<CaptureRequest> burstRequests = new ArrayList<>();
        for (int n = 0; n < 12; n++) {
            CaptureRequest.Builder each = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            each.addTarget(preview);
            burstRequests.add(each.build());
        }
        String burstThrown = "none";
        sessionState.readyAgain = new CountDownLatch(1);
        try {
            session.captureBurst(burstRequests, burst, handler);
        } catch (CameraAccessException | RuntimeException e) {
            burstThrown = thrown(e);
        }
        boolean burstReady = sessionState.readyAgain.await(5, TimeUnit.SECONDS);
        add("a burst of 12 captures: thrown " + burstThrown + ", results " + burst.results.get() + ", failures "
                + burst.failures.get() + ", frame numbers rising " + burst.framesRising + ", onReady within 5 s "
                + burstReady);

        // A new session often keeps the preview's surface of the one before, as every app that adds or drops an output.
        SessionState next = new SessionState();
        preview("a new session on the same surfaces", device, next, target, preview, yuv.getSurface(), handler);
        add("the session before it: onClosed within 3 s " + sessionState.closed.await(3, TimeUnit.SECONDS));
        if (next.session.get() != null) next.session.get().close();
        add("session closed: onClosed within 3 s " + next.closed.await(3, TimeUnit.SECONDS));

        requiredSizes(map, characteristics);
        smallStill(device, map, target, preview, handler, imageHandler);

        DeviceState second = new DeviceState();
        manager.openCamera(id, second, handler);
        boolean secondOpened = second.opened.await(5, TimeUnit.SECONDS);
        add("a second open of the camera: opened " + secondOpened + ", the first one's onDisconnected "
                + state.disconnected.await(3, TimeUnit.SECONDS));
        if (secondOpened) {
            preview("its session on the first one's surfaces", second.device.get(), new SessionState(), target, preview,
                    yuv.getSurface(), handler);
            second.device.get().close();
            add("second device closed: onClosed within 3 s " + second.closed.await(3, TimeUnit.SECONDS));
        }
        device.close();
        add("first device closed: onClosed within 3 s " + state.closed.await(3, TimeUnit.SECONDS));
        takenByAnother(manager, id, target, preview, yuv.getSurface(), handler);
        yuv.close();
        jpeg.close();
        target.end();
        imageThread.quitSafely();
    }

    /** Whether the camera lists the sizes that every camera whose array holds them does. */
    private void requiredSizes(StreamConfigurationMap map, CameraCharacteristics characteristics) {
        Rect array = characteristics.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        List<Size> jpeg = Arrays.asList(map.getOutputSizes(ImageFormat.JPEG));
        List<Size> yuv = Arrays.asList(map.getOutputSizes(ImageFormat.YUV_420_888));
        List<Size> texture = Arrays.asList(map.getOutputSizes(SurfaceTexture.class));
        boolean inJpeg = true;
        boolean inYuv = true;
        boolean inTexture = true;
        for (Size size : REQUIRED) {
            if (size.getWidth() > array.width() || size.getHeight() > array.height()) continue;
            inJpeg &= jpeg.contains(size);
            inYuv &= yuv.contains(size);
            inTexture &= texture.contains(size);
        }
        add("device output sizes: JPEG " + jpeg + ", YUV_420_888 " + yuv);
        add("the sizes every camera lists: JPEG " + inJpeg + ", YUV_420_888 " + inYuv + ", SurfaceTexture "
                + inTexture);
    }

    /**
     * A preview, and YUV images and JPEGs at the largest required size the camera lists, in one session, and a still
     * while the others run. A camera that lists no such JPEG gets 1920 x 1080, as an app that relies on it asks.
     */
    private void smallStill(CameraDevice device, StreamConfigurationMap map, GlTarget target, Surface preview,
            Handler handler, Handler imageHandler) throws Exception {
        List<Size> listed = Arrays.asList(map.getOutputSizes(ImageFormat.JPEG));
        Size asked = REQUIRED[0];
        for (int n = REQUIRED.length - 1; n >= 0; n--) {
            if (listed.contains(REQUIRED[n])) asked = REQUIRED[n];
        }
        ImageReader yuv = ImageReader.newInstance(asked.getWidth(), asked.getHeight(), ImageFormat.YUV_420_888, 3);
        AtomicInteger yuvImages = new AtomicInteger();
        yuv.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireLatestImage();
            if (image == null) return;
            image.close();
            yuvImages.incrementAndGet();
        }, imageHandler);
        ImageReader jpeg = ImageReader.newInstance(asked.getWidth(), asked.getHeight(), ImageFormat.JPEG, 2);
        AtomicReference<Size> got = new AtomicReference<>();
        CountDownLatch came = new CountDownLatch(1);
        jpeg.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            ByteBuffer buffer = image.getPlanes()[0].getBuffer();
            byte[] bytes = new byte[buffer.remaining()];
            buffer.get(bytes);
            image.close();
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(bytes, 0, bytes.length, bounds);
            got.set(new Size(bounds.outWidth, bounds.outHeight));
            came.countDown();
        }, imageHandler);
        SessionState state = new SessionState();
        String thrown = "none";
        boolean configured = false;
        int before = target.frames.get();
        try {
            List<OutputConfiguration> outputs = Arrays.asList(new OutputConfiguration(preview),
                    new OutputConfiguration(yuv.getSurface()), new OutputConfiguration(jpeg.getSurface()));
            Executor executor = handler::post;
            device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs,
                    executor, state));
            configured = state.configured.await(5, TimeUnit.SECONDS) && !state.failed.get();
            if (configured) {
                CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                request.addTarget(preview);
                request.addTarget(yuv.getSurface());
                state.session.get().setRepeatingRequest(request.build(), null, handler);
                for (int wait = 0; wait < 100 && (yuvImages.get() < 3 || target.frames.get() < before + 3); wait++) {
                    Thread.sleep(50);
                }
                CaptureRequest.Builder still = device.createCaptureRequest(CameraDevice.TEMPLATE_VIDEO_SNAPSHOT);
                still.addTarget(jpeg.getSurface());
                still.addTarget(preview);
                still.addTarget(yuv.getSurface());
                state.session.get().capture(still.build(), null, handler);
                came.await(5, TimeUnit.SECONDS);
            }
        } catch (CameraAccessException | RuntimeException e) {
            thrown = thrown(e);
        }
        add("device a recording's size " + asked + ", its still " + got.get());
        add("a preview, YUV images and JPEGs at a recording's size together: thrown " + thrown + ", configured "
                + configured + ", 3 frames of each within 5 s "
                + (yuvImages.get() >= 3 && target.frames.get() >= before + 3) + ", a still of that size "
                + asked.equals(got.get()));
        if (state.session.get() != null) {
            state.session.get().close();
            state.closed.await(3, TimeUnit.SECONDS);
        }
        yuv.close();
        jpeg.close();
    }

    /** A session of the device on surfaces that a session before it had, whose repeating request fills the preview. */
    private void preview(String what, CameraDevice device, SessionState state, GlTarget target, Surface preview,
            Surface yuv, Handler handler) throws Exception {
        List<OutputConfiguration> outputs = Arrays.asList(new OutputConfiguration(preview),
                new OutputConfiguration(yuv));
        Executor executor = handler::post;
        device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                state));
        boolean configured = state.configured.await(5, TimeUnit.SECONDS) && !state.failed.get();
        boolean filled = false;
        if (configured) {
            CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            request.addTarget(preview);
            int before = target.frames.get();
            state.session.get().setRepeatingRequest(request.build(), null, handler);
            for (int wait = 0; wait < 100 && !filled; wait++) {
                Thread.sleep(50);
                filled = target.frames.get() >= before + 3;
            }
        }
        add(what + ": configured " + configured + ", 3 frames within 5 s " + filled);
    }

    /**
     * Only on a device whose cameras do not run together, so for the device tag: another camera's open takes the
     * camera from its open device, which hears onDisconnected, closes, and can be opened again.
     */
    private void takenByAnother(CameraManager manager, String id, GlTarget target, Surface preview, Surface yuv,
            Handler handler) throws Exception {
        String other = null;
        for (String each : manager.getCameraIdList()) {
            if (!each.equals(id)) other = each;
        }
        if (other == null || !manager.getConcurrentCameraIds().isEmpty()) {
            add("device another camera's open: no second camera that takes the first one's place");
            return;
        }
        for (int round = 1; round <= 2; round++) {
            DeviceState taken = new DeviceState();
            manager.openCamera(id, taken, handler);
            if (!taken.opened.await(5, TimeUnit.SECONDS)) {
                add("device round " + round + ": the camera does not open");
                return;
            }
            preview("device round " + round + ", the first camera", taken.device.get(), new SessionState(), target,
                    preview, yuv, handler);
            DeviceState taker = new DeviceState();
            manager.openCamera(other, taker, handler);
            boolean opened = taker.opened.await(5, TimeUnit.SECONDS);
            boolean told = taken.disconnected.await(3, TimeUnit.SECONDS);
            taken.device.get().close();
            if (opened) taker.device.get().close();
            add("device round " + round + ", another camera's open: opened " + opened
                    + ", the first one's onDisconnected " + told + ", error " + taken.error.get() + ", both closed "
                    + (taken.closed.await(3, TimeUnit.SECONDS) && taker.closed.await(3, TimeUnit.SECONDS)));
        }
    }
}
