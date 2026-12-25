package io.github.kisame76.minato.test.camera2controls;

import android.Manifest;
import android.app.Application;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * ADR-0073 step d's camera2 controls test: the zoom ratio, the torch through a request (FLASH_MODE_TORCH) and through
 * CameraManager (setTorchMode and its TorchCallback), as an app with a flashlight or a zoom slider uses them. Android
 * 15's emulator's camera is not Minato's, so each check is a rule that holds for any camera, as the flash unit and the
 * zoom range of the camera say (the emulator's back camera and Minato's both have a flash unit; a front camera
 * usually has none), logged true or false; the camera's own values go to the device tag. With CAMERA (the harness
 * grants it), on the first back camera, from a thread that Application.attachBaseContext starts, callbacks on a
 * HandlerThread:
 * - before the open: the zoom range holds 1; a TorchCallback hears the camera's torch off at once with a flash unit
 *   and nothing without; setTorchMode on and off: each change heard with a flash unit, IllegalArgumentException
 *   without;
 * - the open: the torch unavailable while the camera is open, with a flash unit;
 * - a session with one YUV_420_888 ImageReader and a repeating TEMPLATE_PREVIEW request: the zoom ratio at the
 *   range's most, beyond it and at its least, each request's result read by its tag (the most and the least as asked,
 *   beyond within the range); a crop region of half the array at a ratio of 1, in its center (the result's the same)
 *   and off it (the result's holds it, or is centered), and beside a ratio of 2 (the result's the whole array);
 *   FLASH_MODE_TORCH: the result's flash mode TORCH and its flash state FIRED with a flash unit, UNAVAILABLE without;
 *   FLASH_MODE_OFF: no longer FIRED;
 * - the close: onClosed, and the torch available again (off) with a flash unit;
 * - twice, as an app that comes back to the front does it, on the first front camera (else the first camera): the open,
 *   createCaptureSession with a YUV_420_888 and a JPEG ImageReader, a repeating preview request, one JPEG still in the
 *   sensor's orientation while the preview runs, and the close.
 * Each wait is bounded; it logs with the app's tag and ends with "done".
 */
public class Camera2ControlsApplication extends Application {
    private static final String TAG = "camera2-controls-test";
    private final List<String> lines = Collections.synchronizedList(new ArrayList<>());

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        final boolean granted = base.checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED;
        new Thread(() -> {
            try {
                add("CAMERA granted: " + granted);
                if (granted) test(base);
            } catch (Throwable t) {
                add("failed: " + t);
                add("device " + Log.getStackTraceString(t));
            }
            add("done");
            flush();
        }, TAG).start();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** The lines, those that start with "device " to the device tag, a pause after every 10 (liblog drops lines). */
    private void flush() {
        synchronized (lines) {
            int count = 0;
            for (String line : lines) {
                boolean device = line.startsWith("device ");
                Log.i(device ? TAG + "-device" : TAG, device ? line.substring(7) : line);
                if (++count % 10 == 0) pause(5);
            }
            lines.clear();
        }
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /** What the TorchCallback heard for one camera, in order: "off", "on" or "unavailable". */
    private static final class Torch extends CameraManager.TorchCallback {
        final String id;
        final List<String> heard = Collections.synchronizedList(new ArrayList<>());

        Torch(String id) {
            this.id = id;
        }

        @Override
        public void onTorchModeChanged(String cameraId, boolean enabled) {
            if (id.equals(cameraId)) heard.add(enabled ? "on" : "off");
        }

        @Override
        public void onTorchModeUnavailable(String cameraId) {
            if (id.equals(cameraId)) heard.add("unavailable");
        }

        /** Whether `what` came as the newest within `ms`. */
        boolean last(String what, long ms) {
            long end = System.nanoTime() + ms * 1_000_000L;
            while (System.nanoTime() < end) {
                synchronized (heard) {
                    if (!heard.isEmpty() && heard.get(heard.size() - 1).equals(what)) return true;
                }
                pause(20);
            }
            return false;
        }

        /** Whether nothing came within `ms`. */
        boolean silent(long ms) {
            pause(ms);
            return heard.isEmpty();
        }
    }

    /** The newest result of each request's tag. */
    private static final class Results extends CameraCaptureSession.CaptureCallback {
        final Map<Object, TotalCaptureResult> latest = new ConcurrentHashMap<>();
        final CountDownLatch first = new CountDownLatch(1);

        @Override
        public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest request,
                TotalCaptureResult result) {
            Object tag = request.getTag();
            if (tag != null) latest.put(tag, result);
            first.countDown();
        }

        /** The first result of `tag` within `ms` that `wanted` accepts, else the newest of `tag` (or null). */
        TotalCaptureResult await(Object tag, long ms, java.util.function.Predicate<TotalCaptureResult> wanted) {
            long end = System.nanoTime() + ms * 1_000_000L;
            while (System.nanoTime() < end) {
                TotalCaptureResult result = latest.get(tag);
                if (result != null && wanted.test(result)) return result;
                pause(20);
            }
            return latest.get(tag);
        }
    }

    private static String findBackCamera(CameraManager manager) throws CameraAccessException {
        for (String id : manager.getCameraIdList()) {
            Integer facing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) return id;
        }
        return null;
    }

    /** 640 x 480 when listed, else the smallest size. */
    private static Size choose(Size[] sizes) {
        Size best = null;
        for (Size size : sizes) {
            if (size.getWidth() == 640 && size.getHeight() == 480) return size;
            if (best == null || size.getWidth() * size.getHeight() < best.getWidth() * best.getHeight()) best = size;
        }
        return best;
    }

    /** Whether `frames` reaches `wanted` within `ms`. */
    private static boolean reaches(AtomicInteger frames, int wanted, long ms) {
        long end = System.nanoTime() + ms * 1_000_000L;
        while (frames.get() < wanted && System.nanoTime() < end) pause(20);
        return frames.get() >= wanted;
    }

    /** One JPEG still while the preview runs, the session made with the call that takes a list of surfaces. */
    @SuppressWarnings("deprecation")
    private void stillBesidePreview(CameraManager manager, int round, Handler handler) throws Exception {
        String id = manager.getCameraIdList()[0];
        for (String each : manager.getCameraIdList()) {
            Integer facing = manager.getCameraCharacteristics(each).get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT) {
                id = each;
                break;
            }
        }
        CameraCharacteristics characteristics = manager.getCameraCharacteristics(id);
        int orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size previewSize = choose(map.getOutputSizes(ImageFormat.YUV_420_888));
        Size stillSize = choose(map.getOutputSizes(ImageFormat.JPEG));
        add("device still " + round + ": camera " + id + ", preview " + previewSize + ", JPEG " + stillSize
                + ", sensor orientation " + orientation);
        AtomicInteger frames = new AtomicInteger();
        AtomicReference<String> shape = new AtomicReference<>("none");
        CountDownLatch taken = new CountDownLatch(1);
        ImageReader preview = ImageReader.newInstance(previewSize.getWidth(), previewSize.getHeight(),
                ImageFormat.YUV_420_888, 4);
        preview.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireLatestImage();
            if (image == null) return;
            image.close();
            frames.incrementAndGet();
        }, handler);
        ImageReader jpeg = ImageReader.newInstance(stillSize.getWidth(), stillSize.getHeight(), ImageFormat.JPEG, 1);
        jpeg.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            ByteBuffer bytes = image.getPlanes()[0].getBuffer();
            boolean starts = bytes.remaining() > 2 && (bytes.get(bytes.position()) & 0xFF) == 0xFF
                    && (bytes.get(bytes.position() + 1) & 0xFF) == 0xD8;
            shape.set("size as asked " + (image.getWidth() == stillSize.getWidth()
                    && image.getHeight() == stillSize.getHeight()) + ", starts as a JPEG " + starts);
            image.close();
            taken.countDown();
        }, handler);
        AtomicReference<CameraDevice> opened = new AtomicReference<>();
        AtomicReference<CameraCaptureSession> configured = new AtomicReference<>();
        CountDownLatch openedLatch = new CountDownLatch(1), configuredLatch = new CountDownLatch(1);
        CountDownLatch closed = new CountDownLatch(1);
        manager.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice camera) {
                opened.set(camera);
                openedLatch.countDown();
            }

            @Override
            public void onDisconnected(CameraDevice camera) {
            }

            @Override
            public void onError(CameraDevice camera, int error) {
                add("device onError " + error);
            }

            @Override
            public void onClosed(CameraDevice camera) {
                closed.countDown();
            }
        }, handler);
        openedLatch.await(5, TimeUnit.SECONDS);
        CameraDevice device = opened.get();
        if (device == null) {
            add("still " + round + " beside a preview: the camera did not open");
            return;
        }
        device.createCaptureSession(Arrays.asList(preview.getSurface(), jpeg.getSurface()),
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession session) {
                        configured.set(session);
                        configuredLatch.countDown();
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession session) {
                        configuredLatch.countDown();
                    }
                }, handler);
        configuredLatch.await(5, TimeUnit.SECONDS);
        CameraCaptureSession session = configured.get();
        if (session == null) {
            add("still " + round + " beside a preview: no session");
            device.close();
            return;
        }
        CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        request.addTarget(preview.getSurface());
        session.setRepeatingRequest(request.build(), null, handler);
        boolean before = reaches(frames, 5, 5000);
        Results results = new Results();
        CaptureRequest.Builder still = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
        still.addTarget(jpeg.getSurface());
        still.set(CaptureRequest.JPEG_ORIENTATION, orientation);
        still.setTag("still");
        session.capture(still.build(), results, handler);
        boolean came = taken.await(5, TimeUnit.SECONDS);
        TotalCaptureResult result = results.await("still", 3000, r -> true);
        Integer said = result == null ? null : result.get(CaptureResult.JPEG_ORIENTATION);
        boolean after = reaches(frames, frames.get() + 5, 5000);
        session.close();
        device.close();
        boolean ended = closed.await(3, TimeUnit.SECONDS);
        preview.close();
        jpeg.close();
        add("still " + round + " beside a preview: frames before " + before + ", within 5 s " + came + ", "
                + shape.get() + ", its result in the sensor's orientation " + (said != null && said == orientation)
                + ", frames after " + after + ", closed " + ended);
    }

    private static boolean near(Float value, float wanted) {
        return value != null && Math.abs(value - wanted) < 1e-3f;
    }

    /** The repeating request with this crop region: its result, or null. */
    private TotalCaptureResult crop(CameraCaptureSession session, CaptureRequest.Builder request, Results results,
            Handler handler, String tag, Rect region) throws CameraAccessException {
        request.set(CaptureRequest.SCALER_CROP_REGION, region);
        request.setTag(tag);
        session.setRepeatingRequest(request.build(), results, handler);
        TotalCaptureResult result = results.await(tag, 3000, r -> r.get(CaptureResult.SCALER_CROP_REGION) != null);
        add("device " + tag + " " + region + ": " + (result == null ? null
                : result.get(CaptureResult.SCALER_CROP_REGION) + ", zoom ratio "
                        + result.get(CaptureResult.CONTROL_ZOOM_RATIO)));
        return result;
    }

    /** Whether the result's crop region holds all of `wanted` (but for 2 pixels of rounding). */
    private static boolean holds(TotalCaptureResult result, Rect wanted) {
        Rect region = result == null ? null : result.get(CaptureResult.SCALER_CROP_REGION);
        return region != null && region.left <= wanted.left + 2 && region.top <= wanted.top + 2
                && region.right >= wanted.right - 2 && region.bottom >= wanted.bottom - 2;
    }

    /** Whether the result's crop region is `wanted`, but for a camera's rounding (2 % of the array). */
    private static boolean close(TotalCaptureResult result, Rect wanted, Rect array) {
        Rect region = result == null ? null : result.get(CaptureResult.SCALER_CROP_REGION);
        int x = array.width() / 50, y = array.height() / 50;
        return region != null && Math.abs(region.left - wanted.left) <= x && Math.abs(region.right - wanted.right) <= x
                && Math.abs(region.top - wanted.top) <= y && Math.abs(region.bottom - wanted.bottom) <= y;
    }

    private void test(Context context) throws Exception {
        CameraManager manager = context.getSystemService(CameraManager.class);
        String id = findBackCamera(manager);
        add("a back camera: " + (id != null));
        if (id == null) return;
        CameraCharacteristics characteristics = manager.getCameraCharacteristics(id);
        boolean flash = Boolean.TRUE.equals(characteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
        Range<Float> zooms = characteristics.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        add("device flash unit " + flash + ", zoom ratio range " + zooms);
        add("zoom ratio range: listed " + (zooms != null) + ", from at most 1 to at least 1 "
                + (zooms != null && zooms.getLower() <= 1f && zooms.getUpper() >= 1f));
        HandlerThread callbacks = new HandlerThread("camera");
        callbacks.start();
        Handler handler = new Handler(callbacks.getLooper());
        Executor executor = handler::post;

        // The torch through CameraManager, the camera closed.
        Torch torch = new Torch(id);
        manager.registerTorchCallback(executor, torch);
        add("torch callback at its registration: off with a flash unit, nothing without: "
                + (flash ? torch.last("off", 2000) : torch.silent(1000)));
        String on;
        try {
            manager.setTorchMode(id, true);
            on = "no exception";
        } catch (IllegalArgumentException | CameraAccessException e) {
            on = e.getClass().getName();
            add("device setTorchMode on: " + e.getMessage());
        }
        add("setTorchMode on: heard on with a flash unit, IllegalArgumentException without: "
                + (flash ? on.equals("no exception") && torch.last("on", 2000)
                        : on.equals(IllegalArgumentException.class.getName())));
        String off;
        try {
            manager.setTorchMode(id, false);
            off = "no exception";
        } catch (IllegalArgumentException | CameraAccessException e) {
            off = e.getClass().getName();
            add("device setTorchMode off: " + e.getMessage());
        }
        add("setTorchMode off: heard off with a flash unit, IllegalArgumentException without: "
                + (flash ? off.equals("no exception") && torch.last("off", 2000)
                        : off.equals(IllegalArgumentException.class.getName())));

        // The open: the torch is the camera's while it is open.
        AtomicReference<CameraDevice> opened = new AtomicReference<>();
        CountDownLatch openedLatch = new CountDownLatch(1);
        CountDownLatch closed = new CountDownLatch(1);
        manager.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice camera) {
                opened.set(camera);
                openedLatch.countDown();
            }

            @Override
            public void onDisconnected(CameraDevice camera) {
            }

            @Override
            public void onError(CameraDevice camera, int error) {
                add("device onError " + error);
            }

            @Override
            public void onClosed(CameraDevice camera) {
                closed.countDown();
            }
        }, handler);
        add("opened: " + openedLatch.await(5, TimeUnit.SECONDS));
        CameraDevice device = opened.get();
        if (device == null) return;
        add("torch while the camera is open: unavailable with a flash unit, nothing new without: "
                + (flash ? torch.last("unavailable", 2000) : torch.silent(500)));

        // A session with one YUV reader and a repeating preview request.
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size size = choose(map.getOutputSizes(ImageFormat.YUV_420_888));
        HandlerThread imageThread = new HandlerThread("images");
        imageThread.start();
        ImageReader yuv = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 4);
        yuv.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image != null) image.close();
        }, new Handler(imageThread.getLooper()));
        AtomicReference<CameraCaptureSession> configured = new AtomicReference<>();
        CountDownLatch configuredLatch = new CountDownLatch(1);
        device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                Collections.singletonList(new OutputConfiguration(yuv.getSurface())), executor,
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession session) {
                        configured.set(session);
                        configuredLatch.countDown();
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession session) {
                        configuredLatch.countDown();
                    }
                }));
        configuredLatch.await(5, TimeUnit.SECONDS);
        CameraCaptureSession session = configured.get();
        add("session configured: " + (session != null));
        if (session == null) {
            device.close();
            return;
        }
        Results results = new Results();
        CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        request.addTarget(yuv.getSurface());
        request.setTag("preview");
        session.setRepeatingRequest(request.build(), results, handler);
        add("first result within 5 s " + results.first.await(5, TimeUnit.SECONDS));

        // The zoom ratio: at the range's most, beyond it, at its least, and back to 1.
        if (zooms != null) {
            float most = zooms.getUpper(), least = zooms.getLower();
            request.set(CaptureRequest.CONTROL_ZOOM_RATIO, most);
            request.setTag("zoom-most");
            session.setRepeatingRequest(request.build(), results, handler);
            TotalCaptureResult result = results.await("zoom-most", 3000,
                    r -> r.get(CaptureResult.CONTROL_ZOOM_RATIO) != null);
            add("zoom ratio at the range's most: its result the same "
                    + (result != null && near(result.get(CaptureResult.CONTROL_ZOOM_RATIO), most)));
            request.set(CaptureRequest.CONTROL_ZOOM_RATIO, most * 2);
            request.setTag("zoom-beyond");
            boolean refused = false;
            Float beyond = null;
            try {
                session.setRepeatingRequest(request.build(), results, handler);
                result = results.await("zoom-beyond", 3000, r -> r.get(CaptureResult.CONTROL_ZOOM_RATIO) != null);
                beyond = result == null ? null : result.get(CaptureResult.CONTROL_ZOOM_RATIO);
            } catch (IllegalArgumentException e) {
                refused = true;
                add("device zoom ratio beyond the range refused: " + e.getMessage());
            }
            add("device zoom ratio asked beyond the range: " + beyond);
            add("zoom ratio beyond the range: the request refused, or its result within the range "
                    + (refused || (beyond != null && beyond >= least - 1e-3f && beyond <= most + 1e-3f)));
            request.set(CaptureRequest.CONTROL_ZOOM_RATIO, least);
            request.setTag("zoom-least");
            session.setRepeatingRequest(request.build(), results, handler);
            result = results.await("zoom-least", 3000, r -> r.get(CaptureResult.CONTROL_ZOOM_RATIO) != null);
            add("zoom ratio at the range's least: its result the same "
                    + (result != null && near(result.get(CaptureResult.CONTROL_ZOOM_RATIO), least)));
            request.set(CaptureRequest.CONTROL_ZOOM_RATIO, 1f);
            // A crop region at a ratio of 1, the only zoom there was before Android 11: half the array's sides, in its
            // center, beside it and in a corner, then beside a ratio, where it no longer zooms.
            Rect array = characteristics.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
            int width = array.width(), height = array.height();
            Rect center = new Rect(width / 4, height / 4, width / 4 + width / 2, height / 4 + height / 2);
            Rect corner = new Rect(0, 0, width / 2, height / 2);
            Rect beside = new Rect(width / 8, height / 8, width / 8 + width / 2, height / 8 + height / 2);
            Float digital = characteristics.get(CameraCharacteristics.SCALER_AVAILABLE_MAX_DIGITAL_ZOOM);
            add("the digital zoom's most: listed " + (digital != null) + ", at least 1 "
                    + (digital != null && digital >= 1f));
            add("device digital zoom at most " + digital + ", cropping type "
                    + characteristics.get(CameraCharacteristics.SCALER_CROPPING_TYPE) + ", array " + array);
            if (digital != null && digital >= 2f) {
                TotalCaptureResult cropped = crop(session, request, results, handler, "crop-center", center);
                add("a crop region of half the array: its result's the same " + close(cropped, center, array)
                        + ", the zoom ratio 1 " + (cropped != null
                                && near(cropped.get(CaptureResult.CONTROL_ZOOM_RATIO), 1f)));
                cropped = crop(session, request, results, handler, "crop-corner", corner);
                TotalCaptureResult moved = crop(session, request, results, handler, "crop-beside", beside);
                add("a crop region in a corner, and one beside the center: the result's holds it, or is centered "
                        + (holds(cropped, corner) || close(cropped, center, array)) + " "
                        + (holds(moved, beside) || close(moved, center, array)));
                request.set(CaptureRequest.CONTROL_ZOOM_RATIO, 2f);
                cropped = crop(session, request, results, handler, "crop-ratio", center);
                add("a crop region of half the array beside a zoom ratio of 2: its result's the whole array "
                        + close(cropped, new Rect(0, 0, width, height), array) + ", the zoom ratio 2 "
                        + (cropped != null && near(cropped.get(CaptureResult.CONTROL_ZOOM_RATIO), 2f)));
                request.set(CaptureRequest.CONTROL_ZOOM_RATIO, 1f);
            }
            request.set(CaptureRequest.SCALER_CROP_REGION, new Rect(0, 0, width, height));
        }

        // The torch through a request: FLASH_MODE_TORCH with AE_MODE_ON, then FLASH_MODE_OFF.
        request.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);
        request.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
        request.setTag("torch-on");
        session.setRepeatingRequest(request.build(), results, handler);
        int wantedState = flash ? CaptureResult.FLASH_STATE_FIRED : CaptureResult.FLASH_STATE_UNAVAILABLE;
        TotalCaptureResult lit = results.await("torch-on", 3000, r -> {
            Integer state = r.get(CaptureResult.FLASH_STATE);
            return state != null && state == wantedState;
        });
        Integer litMode = lit == null ? null : lit.get(CaptureResult.FLASH_MODE);
        Integer litState = lit == null ? null : lit.get(CaptureResult.FLASH_STATE);
        add("device torch request's result: flash mode " + litMode + ", flash state " + litState);
        add("torch request: its result's flash mode TORCH "
                + (litMode != null && litMode == CaptureRequest.FLASH_MODE_TORCH)
                + ", its flash state fired with a flash unit, unavailable without "
                + (litState != null && litState == wantedState));
        request.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_OFF);
        request.setTag("torch-off");
        session.setRepeatingRequest(request.build(), results, handler);
        TotalCaptureResult dark = results.await("torch-off", 3000, r -> {
            Integer state = r.get(CaptureResult.FLASH_STATE);
            return state != null && state != CaptureResult.FLASH_STATE_FIRED;
        });
        Integer darkState = dark == null ? null : dark.get(CaptureResult.FLASH_STATE);
        add("device torch off's flash state " + darkState);
        add("torch off by request: its result's flash state no longer fired "
                + (darkState != null && darkState != CaptureResult.FLASH_STATE_FIRED));

        // The close: the torch is CameraManager's again.
        session.stopRepeating();
        session.close();
        device.close();
        add("closed: onClosed within 3 s " + closed.await(3, TimeUnit.SECONDS));
        add("torch after the close: off again with a flash unit, nothing new without: "
                + (flash ? torch.last("off", 2000) : torch.silent(500)));
        manager.unregisterTorchCallback(torch);
        yuv.close();
        for (int round = 1; round <= 2; round++) stillBesidePreview(manager, round, handler);
        imageThread.quitSafely();
        callbacks.quitSafely();
    }
}
