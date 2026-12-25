package io.github.kisame76.minato.test.mediarecordercamera;

import android.app.Application;
import android.graphics.BitmapFactory;
import android.graphics.SurfaceTexture;
import android.hardware.Camera;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.media.CamcorderProfile;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaRecorder;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Collections;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * MediaRecorder with a camera as its video source as an app meets it: the legacy Camera, unlocked and handed to
 * setCamera, with a CamcorderProfile and the microphone; the recorder's own camera, without setCamera; and a camera2
 * session whose target is getSurface's surface. What the Camera answers while it is unlocked and while it records, and
 * the recorder's calls that fail, once each. The files are read back with MediaExtractor and compared by structure (the
 * tracks, the profile's size, the rotation, more than half of the time asked, a picture that is not one colour), as the
 * cameras' sizes and rates differ; those have the tag's -device. The Camera is opened on a HandlerThread, whose Looper
 * takes its callbacks. It logs as media-recorder-camera-test and ends with "done".
 */
public class CameraRecorderApplication extends Application {
    private static final String TAG = "media-recorder-camera-test";

    private interface Step {
        Object run() throws Exception;
    }

    /** What an app does with a camera whose preview runs, and a recorder; `log` releases both. */
    private interface Use {
        Object run(Camera camera, MediaRecorder recorder) throws Exception;
    }

    private final HandlerThread mLooper = new HandlerThread("callbacks");

    private static void log(String name, Step step) {
        Log.i(TAG, name + ": " + result(step));
    }

    private static String result(Step step) {
        try {
            return String.valueOf(step.run());
        } catch (Throwable t) {
            return "throws " + t.getClass().getName() + (t.getMessage() == null ? "" : ": " + t.getMessage());
        }
    }

    /** What `action` throws, or "fine". */
    private static String tried(Runnable action) {
        return result(() -> {
            action.run();
            return "fine";
        });
    }

    private static void device(String line) {
        Log.i(TAG + "-device", line);
    }

    /** `use` with camera 0, its preview running into a SurfaceTexture, and a new recorder. */
    private void with(String name, Use use) {
        log(name, () -> {
            CompletableFuture<Camera> opened = new CompletableFuture<>();
            new Handler(mLooper.getLooper()).post(() -> {
                try {
                    opened.complete(Camera.open(0));
                } catch (Throwable t) {
                    opened.completeExceptionally(t);
                }
            });
            Camera camera = opened.get(10, TimeUnit.SECONDS);
            SurfaceTexture texture = new SurfaceTexture(false);
            MediaRecorder recorder = new MediaRecorder(this);
            try {
                camera.setPreviewTexture(texture);
                camera.startPreview();
                return use.run(camera, recorder);
            } finally {
                recorder.release();
                camera.release();
                texture.release();
            }
        });
    }

    private File file(String name) {
        return new File(getCacheDir(), name);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        mLooper.start();
        new Thread(() -> {
            locks();
            arguments();
            record();
            own();
            camera2();
            Log.i(TAG, "done");
        }, "media-recorder-camera").start();
    }

    // MARK: - Set up

    private static CamcorderProfile profile() {
        return CamcorderProfile.get(0, CamcorderProfile.QUALITY_LOW);
    }

    /** The recorder with the camera's lowest profile and the microphone, up to its output file. */
    private static void configure(MediaRecorder r, File output) {
        r.setAudioSource(MediaRecorder.AudioSource.CAMCORDER);
        r.setVideoSource(MediaRecorder.VideoSource.CAMERA);
        r.setProfile(profile());
        r.setOutputFile(output);
    }

    // MARK: - Read back

    /** A file's tracks in their order against the profile and the time asked, each with what every device gives. */
    private static String tracks(File file, long millis) throws IOException {
        CamcorderProfile profile = profile();
        StringBuilder text = new StringBuilder();
        MediaExtractor extractor = new MediaExtractor();
        try {
            extractor.setDataSource(file.getPath());
            for (int track = 0; track < extractor.getTrackCount(); track++) {
                MediaFormat format = extractor.getTrackFormat(track);
                String mime = format.getString(MediaFormat.KEY_MIME);
                long duration = format.getLong(MediaFormat.KEY_DURATION) / 1000;
                device(file.getName() + ": " + format);
                text.append(track > 0 ? "; " : "");
                if (mime.startsWith("audio/")) {
                    boolean aac = profile.audioCodec == MediaRecorder.AudioEncoder.AAC;
                    text.append("audio, the profile's encoder ").append(
                            mime.equals(aac ? MediaFormat.MIMETYPE_AUDIO_AAC : MediaFormat.MIMETYPE_AUDIO_AMR_NB));
                } else {
                    text.append(mime);
                    text.append(", the profile's size ").append(
                            format.getInteger(MediaFormat.KEY_WIDTH) == profile.videoFrameWidth
                            && format.getInteger(MediaFormat.KEY_HEIGHT) == profile.videoFrameHeight);
                    text.append(", rotation ").append(format.containsKey(MediaFormat.KEY_ROTATION)
                            ? format.getInteger(MediaFormat.KEY_ROTATION) : "none");
                }
                text.append(", about the time asked ").append(duration > millis / 2 && duration < millis + 500);
            }
        } finally {
            extractor.release();
        }
        return text.append("; a picture ").append(picture(file)).toString();
    }

    /** Whether the first picture is more than one colour. */
    private static boolean picture(File file) throws IOException {
        MediaExtractor extractor = new MediaExtractor();
        extractor.setDataSource(file.getPath());
        MediaCodec codec = null;
        try {
            int track = 0;
            while (!extractor.getTrackFormat(track).getString(MediaFormat.KEY_MIME).startsWith("video/")) track++;
            extractor.selectTrack(track);
            MediaFormat format = extractor.getTrackFormat(track);
            codec = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME));
            codec.configure(format, null, null, 0);
            codec.start();
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            for (long end = System.nanoTime() + 10_000_000_000L; System.nanoTime() < end; ) {
                int input = codec.dequeueInputBuffer(10_000);
                if (input >= 0) {
                    int size = extractor.readSampleData(codec.getInputBuffer(input), 0);
                    codec.queueInputBuffer(input, 0, Math.max(size, 0), Math.max(extractor.getSampleTime(), 0),
                            size < 0 ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                    extractor.advance();
                }
                int output = codec.dequeueOutputBuffer(info, 10_000);
                if (output < 0) continue;
                int range = range(codec.getOutputImage(output));
                codec.releaseOutputBuffer(output, false);
                device(file.getName() + ": luma range " + range);
                return range > 20;
            }
            return false;
        } finally {
            if (codec != null) codec.release();
            extractor.release();
        }
    }

    private static int range(Image image) {
        Image.Plane luma = image.getPlanes()[0];
        ByteBuffer buffer = luma.getBuffer();
        int least = 255, most = 0;
        for (int y = 0; y < image.getCropRect().height(); y += 4) {
            for (int x = 0; x < image.getCropRect().width(); x += 4) {
                int value = buffer.get(y * luma.getRowStride() + x * luma.getPixelStride()) & 0xff;
                least = Math.min(least, value);
                most = Math.max(most, value);
            }
        }
        return most - least;
    }

    // MARK: - The steps

    private void locks() {
        with("camera: the same preview texture again", (camera, r) -> {
            SurfaceTexture texture = new SurfaceTexture(false);
            try {
                camera.setPreviewTexture(texture);
                camera.setPreviewTexture(texture);
                camera.stopPreview();
                camera.setPreviewTexture(texture);
                camera.startPreview();
                return "fine";
            } finally {
                camera.stopPreview();
                texture.release();
            }
        });
        with("camera: unlocked", (camera, r) -> {
            Camera.Parameters parameters = camera.getParameters();
            camera.unlock();
            String text = "unlock " + tried(camera::unlock) + "; getParameters " + tried(camera::getParameters)
                    + "; setParameters " + tried(() -> camera.setParameters(parameters))
                    + "; startPreview " + tried(camera::startPreview)
                    + "; autoFocus " + tried(() -> camera.autoFocus(null))
                    + "; takePicture " + tried(() -> camera.takePicture(null, null, null));
            camera.lock();
            text += "; locked, getParameters " + tried(camera::getParameters);
            camera.unlock();
            camera.reconnect();
            return text + "; reconnected, getParameters " + tried(camera::getParameters);
        });
    }

    private void arguments() {
        with("setCamera: null", (camera, r) -> {
            r.setCamera(null);
            return "set";
        });
        with("setCamera: a released camera", (camera, r) -> {
            camera.release();
            r.setCamera(camera);
            return "set";
        });
        with("setCamera: after the source", (camera, r) -> {
            camera.unlock();
            r.setVideoSource(MediaRecorder.VideoSource.CAMERA);
            r.setCamera(camera);
            return "set";
        });
        with("setProfile: before the sources", (camera, r) -> {
            r.setProfile(profile());
            return "set";
        });
        with("start: a camera that is not unlocked", (camera, r) -> {
            r.setCamera(camera);
            configure(r, file("never.mp4"));
            r.prepare();
            r.start();
            return "started";
        });
        with("start: a size the camera lacks", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("never.mp4"));
            r.setVideoSize(202, 150);
            r.prepare();
            r.start();
            return "started";
        });
        // The recorder raises a rate below its encoder's least one, 15 here, but leaves a time lapse's as it is.
        with("start: 7 frames a second", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("never.mp4"));
            r.setVideoFrameRate(7);
            r.prepare();
            r.start();
            return "started";
        });
        with("start: a time lapse at a frame rate the camera lacks", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("never.mp4"));
            r.setVideoFrameRate(45);
            r.setCaptureRate(10);
            r.prepare();
            r.start();
            return "started";
        });
        with("getSurface: with the camera", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("never.mp4"));
            r.prepare();
            return r.getSurface() != null;
        });
    }

    private void record() {
        with("record: the camera and sound, turned by 90", (camera, r) -> {
            AtomicInteger frames = new AtomicInteger();
            Camera.PreviewCallback callback = (data, from) -> frames.incrementAndGet();
            camera.setPreviewCallback(callback);
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("camera.mp4"));
            r.setOrientationHint(90);
            r.prepare();
            r.start();
            long started = System.nanoTime();
            Thread.sleep(500);
            int before = frames.get();
            String during = "unlock " + tried(camera::unlock) + "; the size "
                    + result(() -> camera.getParameters().get("video-size").equals(profile().videoFrameWidth + "x"
                    + profile().videoFrameHeight)) + "; another texture " + result(() -> {
                        SurfaceTexture other = new SurfaceTexture(false);
                        camera.setPreviewTexture(other);
                        return "fine";
                    }) + "; startPreview " + tried(camera::startPreview) + "; a photo, if the camera says it can, "
                    + result(() -> photo(camera));
            Thread.sleep(1500);
            r.stop();
            long millis = (System.nanoTime() - started) / 1000000;
            int recorded = frames.get() - before;
            Thread.sleep(500);
            String after = "callbacks while it records " + (recorded > 0) + ", after it " + (frames.get() > before);
            camera.setPreviewCallback(callback);
            before = frames.get();
            Thread.sleep(1500);
            after += ", set again " + (frames.get() > before);
            // Off before the release: Camera's handler throws at a frame it takes after it, on Android too.
            camera.setPreviewCallback(null);
            after += "; lock " + tried(camera::lock) + "; unlock " + tried(camera::unlock);
            return tracks(file("camera.mp4"), millis) + "; " + during + "; " + after;
        });
        with("record: a time lapse", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            r.setVideoSource(MediaRecorder.VideoSource.CAMERA);
            r.setProfile(CamcorderProfile.get(0, CamcorderProfile.QUALITY_TIME_LAPSE_LOW));
            r.setCaptureRate(10);
            r.setOutputFile(file("lapse.mp4"));
            r.prepare();
            r.start();
            Thread.sleep(3000);
            r.stop();
            return tracks(file("lapse.mp4"), 1000);
        });
        with("record: the preview stopped meanwhile", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("stopped.mp4"));
            r.prepare();
            r.start();
            Thread.sleep(1500);
            camera.stopPreview();
            Thread.sleep(500);
            r.stop();
            return tracks(file("stopped.mp4"), 2000);
        });
        with("record: the camera released meanwhile", (camera, r) -> {
            camera.unlock();
            r.setCamera(camera);
            configure(r, file("released.mp4"));
            r.prepare();
            r.start();
            Thread.sleep(1500);
            camera.release();
            r.stop();
            return tracks(file("released.mp4"), 1500);
        });
    }

    /** takePicture while the camera records: whether a JPEG of the picture size comes, true for a camera without it. */
    private boolean photo(Camera camera) throws Exception {
        Camera.Parameters parameters = camera.getParameters();
        device("a photo while it records: " + parameters.isVideoSnapshotSupported());
        if (!parameters.isVideoSnapshotSupported()) return true;
        CompletableFuture<byte[]> taken = new CompletableFuture<>();
        camera.takePicture(null, null, (data, from) -> taken.complete(data));
        byte[] jpeg = taken.get(8, TimeUnit.SECONDS);
        BitmapFactory.Options size = new BitmapFactory.Options();
        size.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, size);
        return size.outWidth == parameters.getPictureSize().width
                && size.outHeight == parameters.getPictureSize().height;
    }

    /** The recorder's own camera: camera 0, as no setCamera names one. */
    private void own() {
        for (boolean display : new boolean[] {true, false}) {
            log("record: the recorder's own camera, " + (display ? "with" : "without") + " a preview display", () -> {
                SurfaceTexture texture = new SurfaceTexture(false);
                Surface surface = new Surface(texture);
                MediaRecorder r = new MediaRecorder(this);
                try {
                    configure(r, file("own.mp4"));
                    if (display) r.setPreviewDisplay(surface);
                    r.prepare();
                    r.start();
                    Thread.sleep(2000);
                    r.stop();
                    return tracks(file("own.mp4"), 2000);
                } finally {
                    r.release();
                    surface.release();
                    texture.release();
                }
            });
        }
    }

    private void camera2() {
        log("camera2: into the recorder's surface", () -> {
            Handler handler = new Handler(mLooper.getLooper());
            CompletableFuture<CameraDevice> opened = new CompletableFuture<>();
            CameraManager manager = getSystemService(CameraManager.class);
            manager.openCamera(manager.getCameraIdList()[0], new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice device) {
                    opened.complete(device);
                }

                @Override
                public void onDisconnected(CameraDevice device) {
                    opened.completeExceptionally(new IOException("disconnected"));
                }

                @Override
                public void onError(CameraDevice device, int error) {
                    opened.completeExceptionally(new IOException("error " + error));
                }
            }, handler);
            CameraDevice device = opened.get(10, TimeUnit.SECONDS);
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
                r.setProfile(profile());
                r.setOutputFile(file("camera2.mp4"));
                r.prepare();
                Surface surface = r.getSurface();
                CompletableFuture<CameraCaptureSession> configured = new CompletableFuture<>();
                device.createCaptureSession(Collections.singletonList(surface),
                        new CameraCaptureSession.StateCallback() {
                            @Override
                            public void onConfigured(CameraCaptureSession session) {
                                configured.complete(session);
                            }

                            @Override
                            public void onConfigureFailed(CameraCaptureSession session) {
                                configured.completeExceptionally(new IOException("not configured"));
                            }
                        }, handler);
                CameraCaptureSession session = configured.get(10, TimeUnit.SECONDS);
                CaptureRequest.Builder request = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                request.addTarget(surface);
                CountDownLatch captured = new CountDownLatch(1);
                session.setRepeatingRequest(request.build(), new CameraCaptureSession.CaptureCallback() {
                    @Override
                    public void onCaptureStarted(CameraCaptureSession from, CaptureRequest of, long time, long frame) {
                        captured.countDown();
                    }
                }, handler);
                boolean capturing = captured.await(5, TimeUnit.SECONDS);
                r.start();
                Thread.sleep(2000);
                r.stop();
                return "capturing " + capturing + "; " + tracks(file("camera2.mp4"), 2000);
            } finally {
                device.close();
                r.release();
            }
        });
    }
}
