package io.github.kisame76.minato.test.camera2sessions;

import android.Manifest;
import android.app.Application;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraExtensionCharacteristics;
import android.hardware.camera2.CameraExtensionSession;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CameraOfflineSession;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.DngCreator;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.DynamicRangeProfiles;
import android.hardware.camera2.params.ExtensionSessionConfiguration;
import android.hardware.camera2.params.MandatoryStreamCombination;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.CamcorderProfile;
import android.media.EncoderProfiles;
import android.media.ExifInterface;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaRecorder;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Size;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * ADR-0073's camera2 sessions test: what an app or its camera library asks of a camera around its sessions, and the
 * answers of a camera that does not offer it. Android 15's emulator's camera is not Minato's, so each check is a rule
 * that holds for any camera, logged true or false; the camera's own values go to the device tag. With CAMERA (the
 * harness grants it), on the first back camera, from a thread that Application.attachBaseContext starts, callbacks on
 * a HandlerThread:
 * - before the open: the list of the camera's extensions comes within 5 s, and one that it does not name is refused;
 *   a CameraDeviceSetup only where the camera supports one; the camera's recording profiles (CamcorderProfile) and
 *   the mandatory stream combinations, whose recording size comes from them; what a new MediaRecorder refuses;
 * - SessionConfiguration's values; a regular session that is asked about first (isSessionConfigurationSupported) and
 *   carries session parameters, as camera libraries open theirs, configured, with a result and a frame;
 * - a repeating burst in place of its repeating request: burst after burst whole, in the requests' order, a capture
 *   asked meanwhile between two of them, and the stop after a whole one;
 * - of that session: offline processing, a high speed session, an extension session and an HLG10 output refused where
 *   the camera does not list them, and a regular session again after those refusals;
 * - the audio restriction read back;
 * - DngCreator: its arguments' checks, a YUV image refused, and an app's own bytes refused by a camera without RAW;
 * - the close.
 * Each wait is bounded; it logs with the app's tag and ends with "done".
 */
public class Camera2SessionsApplication extends Application {
    private static final String TAG = "camera2-sessions-test";
    private static final int[] EXTENSIONS = {CameraExtensionCharacteristics.EXTENSION_AUTOMATIC,
        CameraExtensionCharacteristics.EXTENSION_FACE_RETOUCH, CameraExtensionCharacteristics.EXTENSION_BOKEH,
        CameraExtensionCharacteristics.EXTENSION_HDR, CameraExtensionCharacteristics.EXTENSION_NIGHT};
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
                if (++count % 10 == 0) {
                    try {
                        Thread.sleep(5);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    }
                }
            }
            lines.clear();
        }
    }

    /** What `call` throws, its message to the device tag, or "no exception". */
    private String thrown(String what, Callable<?> call) {
        try {
            add("device " + what + ": " + call.call());
            return "no exception";
        } catch (Exception e) {
            add("device " + what + ": " + e);
            return e.getClass().getSimpleName();
        }
    }

    private static final class State extends CameraCaptureSession.StateCallback {
        final AtomicReference<CameraCaptureSession> session = new AtomicReference<>();
        final CountDownLatch answered = new CountDownLatch(1);

        @Override
        public void onConfigured(CameraCaptureSession configured) {
            session.set(configured);
            answered.countDown();
        }

        @Override
        public void onConfigureFailed(CameraCaptureSession failed) {
            answered.countDown();
        }

        /** The session within 5 s, or null when it was refused. */
        CameraCaptureSession await() throws InterruptedException {
            answered.await(5, TimeUnit.SECONDS);
            return session.get();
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

    private static boolean has(CameraCharacteristics characteristics, int capability) {
        for (int each : characteristics.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES)) {
            if (each == capability) return true;
        }
        return false;
    }

    private void extensions(CameraManager manager, String id) throws CameraAccessException {
        long start = System.nanoTime();
        CameraExtensionCharacteristics extensions = manager.getCameraExtensionCharacteristics(id);
        List<Integer> listed = extensions.getSupportedExtensions();
        long ms = (System.nanoTime() - start) / 1_000_000L;
        add("device extensions " + listed + " after " + ms + " ms");
        add("extensions: their list within 5 s " + (ms < 5000));
        boolean refused = true;
        for (int extension : EXTENSIONS) {
            if (listed.contains(extension)) continue;
            refused &= thrown("sizes of extension " + extension,
                    () -> extensions.getExtensionSupportedSizes(extension, SurfaceTexture.class))
                    .equals("IllegalArgumentException");
        }
        add("extensions: one that is not listed has no sizes, IllegalArgumentException " + refused);
    }

    private void profiles(String id, CameraCharacteristics characteristics) {
        int camera = Integer.parseInt(id);
        boolean both = CamcorderProfile.hasProfile(camera, CamcorderProfile.QUALITY_LOW)
                && CamcorderProfile.hasProfile(camera, CamcorderProfile.QUALITY_HIGH);
        add("recording profiles: the lowest and the highest quality there " + both);
        if (both) {
            CamcorderProfile low = CamcorderProfile.get(camera, CamcorderProfile.QUALITY_LOW);
            CamcorderProfile high = CamcorderProfile.get(camera, CamcorderProfile.QUALITY_HIGH);
            EncoderProfiles all = CamcorderProfile.getAll(id, CamcorderProfile.QUALITY_HIGH);
            add("device recording profiles " + low.videoFrameWidth + "x" + low.videoFrameHeight + " to "
                    + high.videoFrameWidth + "x" + high.videoFrameHeight + ", " + high.videoFrameRate + " fps, "
                    + high.videoBitRate + " bit/s, sound " + high.audioSampleRate + " Hz");
            EncoderProfiles.VideoProfile first = all == null || all.getVideoProfiles().isEmpty() ? null
                    : all.getVideoProfiles().get(0);
            add("recording profiles: the highest at least as large as the lowest, the same from getAll "
                    + (high.videoFrameWidth >= low.videoFrameWidth && first != null
                    && first.getWidth() == high.videoFrameWidth && first.getHeight() == high.videoFrameHeight));
        }
        add("recording profiles, quality 99: there " + CamcorderProfile.hasProfile(camera, 99) + ", get "
                + thrown("profile of quality 99", () -> CamcorderProfile.get(camera, 99))
                + ", a camera that is no number "
                + CamcorderProfile.getAll("no number", CamcorderProfile.QUALITY_HIGH));
        MandatoryStreamCombination[] combinations =
                characteristics.get(CameraCharacteristics.SCALER_MANDATORY_STREAM_COMBINATIONS);
        add("device mandatory stream combinations: " + (combinations == null ? null : combinations.length));
        add("mandatory stream combinations: there " + (combinations != null && combinations.length > 0));
    }

    /** A recorder that was told nothing refuses each call, so that an app sees that it does not record. */
    private void recorder() {
        MediaRecorder recorder = new MediaRecorder();
        String prepared = thrown("a new recorder's prepare", () -> {
            recorder.prepare();
            return null;
        });
        String started = thrown("a new recorder's start", () -> {
            recorder.start();
            return null;
        });
        String stopped = thrown("a new recorder's stop", () -> {
            recorder.stop();
            return null;
        });
        String paused = thrown("a new recorder's pause", () -> {
            recorder.pause();
            return null;
        });
        String resumed = thrown("a new recorder's resume", () -> {
            recorder.resume();
            return null;
        });
        recorder.release();
        add("a new MediaRecorder: prepare " + prepared + ", start " + started + ", stop " + stopped + ", pause "
                + paused + ", resume " + resumed);
    }

    private void test(Context context) throws Exception {
        CameraManager manager = context.getSystemService(CameraManager.class);
        String id = findBackCamera(manager);
        add("a back camera: " + (id != null));
        if (id == null) return;
        CameraCharacteristics characteristics = manager.getCameraCharacteristics(id);
        extensions(manager, id);
        profiles(id, characteristics);
        recorder();
        boolean setup = manager.isCameraDeviceSetupSupported(id);
        add("device camera device setup supported " + setup);
        add("camera device setup: given where supported, UnsupportedOperationException where not "
                + thrown("camera device setup", () -> manager.getCameraDeviceSetup(id))
                        .equals(setup ? "no exception" : "UnsupportedOperationException"));

        HandlerThread callbacks = new HandlerThread("camera");
        callbacks.start();
        Handler handler = new Handler(callbacks.getLooper());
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
        try {
            sessions(device, characteristics, handler);
        } finally {
            device.close();
        }
        add("closed: onClosed " + closed.await(5, TimeUnit.SECONDS));
    }

    private void sessions(CameraDevice device, CameraCharacteristics characteristics, Handler handler)
            throws Exception {
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size size = choose(map.getOutputSizes(ImageFormat.YUV_420_888));
        HandlerThread imageThread = new HandlerThread("images");
        imageThread.start();
        ImageReader yuv = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 4);
        CountDownLatch framed = new CountDownLatch(1);
        AtomicReference<Image> kept = new AtomicReference<>();
        yuv.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            if (!kept.compareAndSet(null, image)) image.close();
            framed.countDown();
        }, new Handler(imageThread.getLooper()));
        Surface surface = yuv.getSurface();
        Executor executor = handler::post;

        // A regular session as camera libraries open theirs: asked about first, with the request's session parameters.
        State state = new State();
        List<OutputConfiguration> outputs = Collections.singletonList(new OutputConfiguration(surface));
        SessionConfiguration regular = new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                state);
        add("SessionConfiguration: its values the given ones "
                + (regular.getSessionType() == SessionConfiguration.SESSION_REGULAR
                        && regular.getOutputConfigurations().equals(outputs) && regular.getExecutor() == executor
                        && regular.getStateCallback() == state && regular.getInputConfiguration() == null
                        && regular.getSessionParameters() == null));
        CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        request.addTarget(surface);
        regular.setSessionParameters(request.build());
        add("regular session: supported " + device.isSessionConfigurationSupported(regular));
        device.createCaptureSession(regular);
        CameraCaptureSession session = state.await();
        add("regular session: configured " + (session != null));
        if (session == null) return;
        CountDownLatch completed = new CountDownLatch(1);
        AtomicReference<TotalCaptureResult> result = new AtomicReference<>();
        session.setRepeatingRequest(request.build(), new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession from, CaptureRequest of, TotalCaptureResult total) {
                result.set(total);
                completed.countDown();
            }
        }, handler);
        add("regular session: a result " + completed.await(5, TimeUnit.SECONDS) + ", a frame "
                + framed.await(5, TimeUnit.SECONDS));

        burst(device, session, surface, handler);

        // Offline processing.
        boolean offline = session.supportsOfflineProcessing(surface);
        add("device offline processing " + offline);
        add("offline processing: switchToOffline refused where not supported, IllegalArgumentException " + (offline
                || thrown("switchToOffline", () -> session.switchToOffline(Collections.singletonList(surface),
                        executor, new Offline())).equals("IllegalArgumentException")));

        // DngCreator, with a result and an image that are not RAW ones.
        dng(characteristics, result.get(), kept.get(), size);
        if (kept.get() != null) kept.get().close();

        // High speed, extensions and HLG10, each where the camera does not list it.
        boolean fast = has(characteristics,
                CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO);
        add("device high speed " + fast);
        add("high speed session: refused where not listed, IllegalArgumentException " + (fast
                || thrown("high speed session", () -> {
                    device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_HIGH_SPEED,
                            outputs, executor, new State()));
                    return "asked";
                }).equals("IllegalArgumentException")));
        List<Integer> extensions = extensionsOf(device).getSupportedExtensions();
        boolean refused = true;
        for (int extension : EXTENSIONS) {
            if (extensions.contains(extension)) continue;
            refused &= thrown("session of extension " + extension, () -> {
                device.createExtensionSession(new ExtensionSessionConfiguration(extension, outputs, executor,
                        new Extended()));
                return "asked";
            }).equals("UnsupportedOperationException");
        }
        add("extension session: refused where not listed, UnsupportedOperationException " + refused);
        DynamicRangeProfiles profiles = characteristics.get(
                CameraCharacteristics.REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES);
        boolean hlg = profiles != null && profiles.getSupportedProfiles().contains(DynamicRangeProfiles.HLG10);
        add("device HLG10 " + hlg);
        OutputConfiguration ranged = new OutputConfiguration(surface);
        ranged.setDynamicRangeProfile(DynamicRangeProfiles.HLG10);
        State rangedState = new State();
        device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                Collections.singletonList(ranged), executor, rangedState));
        boolean rangedConfigured = rangedState.await() != null;
        add("device HLG10 output configured " + rangedConfigured);
        add("HLG10 output: refused where not listed, onConfigureFailed " + (hlg || !rangedConfigured));

        // A regular session after all of that.
        State again = new State();
        device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                again));
        add("regular session after the refusals: configured " + (again.await() != null));

        // The audio restriction.
        device.setCameraAudioRestriction(CameraDevice.AUDIO_RESTRICTION_VIBRATION);
        add("audio restriction: read back "
                + (device.getCameraAudioRestriction() == CameraDevice.AUDIO_RESTRICTION_VIBRATION));
        add("audio restriction 2: " + thrown("audio restriction 2", () -> {
            device.setCameraAudioRestriction(2);
            return "set";
        }));
    }

    /** A repeating burst of three requests, told apart by their tags, and a capture while it runs. */
    private void burst(CameraDevice device, CameraCaptureSession session, Surface surface, Handler handler)
            throws Exception {
        List<CaptureRequest> requests = new ArrayList<>();
        for (String tag : new String[] {"a", "b", "c", "s"}) {
            CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            request.addTarget(surface);
            request.setTag(tag);
            requests.add(request.build());
        }
        CaptureRequest single = requests.remove(3);
        StringBuffer tags = new StringBuffer();
        List<Long> frames = Collections.synchronizedList(new ArrayList<>());
        CountDownLatch twelve = new CountDownLatch(12);
        CountDownLatch captured = new CountDownLatch(1);
        CountDownLatch ended = new CountDownLatch(1);
        AtomicInteger sequence = new AtomicInteger(-1);
        AtomicLong lastFrame = new AtomicLong(-1);
        CameraCaptureSession.CaptureCallback callback = new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession from, CaptureRequest of, TotalCaptureResult total) {
                tags.append(of.getTag());
                frames.add(total.getFrameNumber());
                twelve.countDown();
                if (of.getTag().equals("s")) captured.countDown();
            }

            @Override
            public void onCaptureSequenceCompleted(CameraCaptureSession from, int id, long frame) {
                if (id != sequence.get()) return;
                lastFrame.set(frame);
                ended.countDown();
            }
        };
        String thrown = thrown("repeating burst", () -> {
            sequence.set(session.setRepeatingBurst(requests, callback, handler));
            return "sequence " + sequence.get();
        });
        boolean came = twelve.await(5, TimeUnit.SECONDS);
        add("a repeating burst of three: thrown " + thrown + ", 12 results within 5 s " + came);
        if (!came) return;
        session.capture(single, callback, handler);
        add("a capture during the repeating burst: a result " + captured.await(5, TimeUnit.SECONDS));
        session.stopRepeating();
        add("the repeating burst's stop: its sequence completed " + ended.await(5, TimeUnit.SECONDS));
        String all = tags.toString();
        add("device repeating burst: " + all + ", frames " + frames + ", the last " + lastFrame);
        boolean counted = true;
        for (int n = 1; n < frames.size(); n++) {
            counted &= frames.get(n) == frames.get(n - 1) + 1;
        }
        add("the repeating burst: in the requests' order, the last one whole too "
                + all.replace("s", "").matches("(abc)+") + ", the capture between two of them "
                + (all.indexOf('s') % 3 == 0) + ", one frame number after another " + counted
                + ", the sequence's last frame its last result's "
                + (frames.get(all.lastIndexOf('c')) == lastFrame.get()));
    }

    private CameraExtensionCharacteristics extensionsOf(CameraDevice device) throws CameraAccessException {
        return getBaseContext().getSystemService(CameraManager.class)
                .getCameraExtensionCharacteristics(device.getId());
    }

    private void dng(CameraCharacteristics characteristics, TotalCaptureResult result, Image yuv, Size size) {
        add("DngCreator without arguments: " + thrown("DngCreator without arguments",
                () -> new DngCreator(null, null)));
        if (result == null || yuv == null) return;
        try (DngCreator creator = new DngCreator(characteristics, result)) {
            add("DngCreator: made, its setters return it "
                    + (creator.setOrientation(ExifInterface.ORIENTATION_ROTATE_90).setDescription("test") == creator));
            add("DngCreator, orientation 99: " + thrown("orientation 99", () -> creator.setOrientation(99)));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            add("DngCreator, a YUV image: " + thrown("a YUV image", () -> {
                creator.writeImage(out, yuv);
                return out.size() + " bytes";
            }));
            boolean raw = has(characteristics, CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_RAW);
            add("device RAW " + raw);
            add("DngCreator, an app's own bytes: refused by a camera without RAW, IllegalArgumentException, nothing "
                    + "written " + (raw || (thrown("own bytes", () -> {
                        creator.writeByteBuffer(out, size, ByteBuffer.allocateDirect(size.getWidth() * size.getHeight()
                                * 2), 0);
                        return out.size() + " bytes";
                    }).equals("IllegalArgumentException") && out.size() == 0)));
        }
    }

    private static final class Offline extends CameraOfflineSession.CameraOfflineSessionCallback {
        @Override
        public void onReady(CameraOfflineSession session) {
        }

        @Override
        public void onSwitchFailed(CameraOfflineSession session) {
        }

        @Override
        public void onIdle(CameraOfflineSession session) {
        }

        @Override
        public void onError(CameraOfflineSession session, int status) {
        }

        @Override
        public void onClosed(CameraOfflineSession session) {
        }
    }

    private static final class Extended extends CameraExtensionSession.StateCallback {
        @Override
        public void onConfigured(CameraExtensionSession session) {
        }

        @Override
        public void onConfigureFailed(CameraExtensionSession session) {
        }
    }
}
