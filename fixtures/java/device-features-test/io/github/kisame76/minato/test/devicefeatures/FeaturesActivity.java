package io.github.kisame76.minato.test.devicefeatures;

import android.app.Activity;
import android.content.pm.PackageManager;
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
import android.hardware.camera2.params.StreamConfigurationMap;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaRecorder;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.util.Size;

import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicIntegerArray;
import java.util.concurrent.atomic.AtomicLongArray;

/**
 * The microphone, the camera and the location on a real device, for one sitting: what a game or an app that uses them
 * needs, with nothing private in its log. It asks for the location, RECORD_AUDIO and CAMERA together, then again,
 * which a grant answers at once. With all granted it records, previews the front camera (else the first) and follows
 * the location for 3 s, says "ready for background", and goes on recording and following the location while it is
 * away; the camera is released in onPause and opened again after the return, as Camera1 apps do. Then the same 3 s
 * again, and "done".
 * The main tag holds what every Android 15 device answers (each check true or false); the tag
 * device-features-test-device holds the measures, only as counts and ranges: frames, size, orientation and whether
 * the content changed between frames, never a pixel; the rate, frames, whether any sample was not zero and a level
 * range, never a sample; the provider, an accuracy range and an age range, never a position.
 * Each of the three is measured only when it was granted, so a device whose user said No to one earlier still measures
 * the other two (that line then says "not granted"); without a camera (the Simulator) no frame comes.
 * The twin -denied gets No each time: its first two asks are answered by the dialog and the third at once (Android's
 * "don't ask again" after two denials), and then the camera, the microphone and the location refuse it.
 * The twin -camera2 takes android.hardware.camera2 in place of Camera1: the preview into a YUV ImageReader, and one
 * JPEG still before the trip away (its size, whether it starts as a JPEG, the orientation the result reports).
 */
public class FeaturesActivity extends Activity {
    private static final String FINE = "android.permission.ACCESS_FINE_LOCATION";
    private static final String COARSE = "android.permission.ACCESS_COARSE_LOCATION";
    private static final String RECORD_AUDIO = "android.permission.RECORD_AUDIO";
    private static final String CAMERA = "android.permission.CAMERA";
    private static final String[] ASKED = {FINE, COARSE, RECORD_AUDIO, CAMERA};
    private static final int RATE = 48000;
    /** How long the app waits for its trip away, and for a location fix. */
    private static final long AWAY_WAIT_S = 120;
    private static final long FIX_WAIT_S = 20;

    private final Handler mMain = new Handler(Looper.getMainLooper());
    private String mTag;
    private boolean mDenied;
    private boolean mStarted;
    private final CountDownLatch mPaused = new CountDownLatch(1);
    private final CountDownLatch mResumed = new CountDownLatch(1);
    private volatile boolean mReady;

    // The camera, opened on its own Looper and released in onPause.
    private HandlerThread mCameraThread;
    private Camera mCamera;
    private GlTarget mTarget;
    private final AtomicInteger mFrames = new AtomicInteger();
    private final AtomicInteger mChanged = new AtomicInteger();
    private volatile byte[] mLastLuma;
    private int mCameraId;
    /** "size WxH, sensor orientation N, facing front|back", or "none" without a camera. */
    private String mCameraInfo = "none";
    private boolean mCamera2;
    private boolean mCam;
    private boolean mMic;
    private boolean mLoc;

    // Camera2's device, session and readers (the twin -camera2), on the same Looper.
    private Handler mCameraHandler;
    private CameraDevice mDevice;
    private CameraCaptureSession mSession;
    private ImageReader mPreview;
    private ImageReader mStill;
    private int mSensorOrientation;
    private final CountDownLatch mStillTaken = new CountDownLatch(1);
    private volatile String mStillText = "none";
    private volatile Integer mStillOrientation;

    // The microphone's reader, which counts what it reads per phase.
    private AudioRecord mRecord;
    private Thread mReader;
    private volatile boolean mReading;
    private final AtomicLongArray mSamples = new AtomicLongArray(3);
    private final AtomicLongArray mNonZero = new AtomicLongArray(3);
    private final AtomicIntegerArray mPeak = new AtomicIntegerArray(3);
    private volatile int mPhase;

    // The location's updates, counted per phase, with the last fix's accuracy and age.
    private LocationManager mLocation;
    private LocationListener mListener;
    private final AtomicInteger[] mFixes = {new AtomicInteger(), new AtomicInteger(), new AtomicInteger()};
    private volatile Location mLastFix;

    private void log(String line) {
        Log.i(mTag, line);
    }

    private void device(String line) {
        Log.i(mTag + "-device", line);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus || mStarted) return;
        mStarted = true;
        mTag = getApplicationInfo().loadLabel(getPackageManager()).toString();
        mDenied = getPackageName().endsWith("denied");
        mCamera2 = getPackageName().endsWith("camera2");
        for (String name : ASKED) log("before: " + name + " " + granted(name));
        log("ask 1");
        requestPermissions(ASKED, 1);
    }

    private boolean granted(String name) {
        return checkSelfPermission(name) == PackageManager.PERMISSION_GRANTED;
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        StringBuilder text = new StringBuilder();
        boolean all = permissions.length == ASKED.length;
        for (int i = 0; i < permissions.length; i++) {
            boolean yes = results[i] == PackageManager.PERMISSION_GRANTED;
            all &= yes;
            text.append(i == 0 ? "" : ", ").append(permissions[i]).append(yes ? " granted" : " denied");
        }
        log("result " + requestCode + ": " + text);
        for (String name : ASKED) log("after " + requestCode + ": " + name + " " + granted(name));
        int last = mDenied ? 3 : 2;
        if (requestCode < last) {
            log("ask " + (requestCode + 1));
            requestPermissions(ASKED, requestCode + 1);
            return;
        }
        final boolean denied = mDenied;
        mCam = granted(CAMERA);
        mMic = granted(RECORD_AUDIO);
        mLoc = granted(FINE) || granted(COARSE);
        new Thread(() -> {
            try {
                if (denied) {
                    refusals();
                } else {
                    measures();
                }
            } catch (Throwable t) {
                log("failed: " + t.getClass().getName());
                device("failed: " + Log.getStackTraceString(t));
            }
            stopAll();
            log("done");
        }, "features").start();
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (!mReady) return;
        mPhase = 1;
        closeCamera();
        mPaused.countDown();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (mReady && mPaused.getCount() == 0) mResumed.countDown();
    }

    /** The twin -denied: what the three refuse once the app was told No three times. */
    private void refusals() {
        boolean refused;
        try {
            Camera camera = Camera.open(0);
            camera.release();
            refused = false;
        } catch (RuntimeException e) {
            refused = true;
        }
        log("camera refused " + refused);
        AudioRecord record = new AudioRecord(MediaRecorder.AudioSource.MIC, RATE, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT, 4 * AudioRecord.getMinBufferSize(RATE, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT));
        log("microphone refused " + (record.getState() != AudioRecord.STATE_INITIALIZED));
        record.release();
        LocationManager manager = getSystemService(LocationManager.class);
        try {
            manager.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000, 0, location -> { },
                    Looper.getMainLooper());
            log("location refused false");
        } catch (SecurityException e) {
            log("location refused true");
        }
    }

    /** What was granted: 3 s before the trip away (and Camera2's still), the trip, 3 s after it. */
    private void measures() throws Exception {
        if (mCam) openCamera();
        if (mMic) startMicrophone();
        if (mLoc) startLocation();
        boolean fix = mLoc && waitForFix(0);
        int frames = mFrames.get();
        Thread.sleep(3000);
        report("before", 0, fix, mFrames.get() - frames);
        if (mCamera2 && mCam) {
            boolean still = mDevice != null && still2();
            log("before: camera still arrived " + still);
            device("before: still " + mStillText + ", orientation " + mStillOrientation + " of "
                    + mSensorOrientation + " asked");
        }
        mReady = true;
        log("ready for background");
        if (!mPaused.await(AWAY_WAIT_S, TimeUnit.SECONDS)) {
            log("no trip away");
            return;
        }
        long away = SystemClock.elapsedRealtime();
        if (!mResumed.await(AWAY_WAIT_S, TimeUnit.SECONDS)) {
            log("no return");
            return;
        }
        mPhase = 2;
        device("away: " + range((SystemClock.elapsedRealtime() - away) / 1000, 5, 15, 60) + " s, microphone "
                + "samples while away " + mSamples.get(1) + ", not all zero " + (mNonZero.get(1) > 0)
                + ", location fixes while away " + mFixes[1].get());
        log("back");
        if (mCam) openCamera();
        boolean fixAfter = mLoc && waitForFix(2);
        frames = mFrames.get();
        Thread.sleep(3000);
        report("after", 2, fixAfter, mFrames.get() - frames);
    }

    private void report(String phase, int index, boolean fix, int frames) {
        log(phase + ": " + (mCam ? "camera frames arrived " + (frames > 0) : "camera not granted") + ", "
                + (mMic ? "microphone read data " + (mSamples.get(index) > 0) : "microphone not granted") + ", "
                + (mLoc ? "location fix arrived " + fix : "location not granted"));
        device(phase + ": camera frames in 3 s " + frames + ", " + mCameraInfo + ", content changed "
                + (mChanged.get() > 0));
        int peak = mPeak.get(index);
        device(phase + ": microphone rate " + (mRecord == null ? 0 : mRecord.getSampleRate()) + ", samples "
                + mSamples.get(index) + ", not all zero " + (mNonZero.get(index) > 0) + ", level "
                + (peak < 100 ? "silent" : peak < 1000 ? "quiet" : peak < 10000 ? "middle" : "loud"));
        Location last = mLastFix;
        if (last == null) {
            device(phase + ": location none");
        } else {
            long age = (SystemClock.elapsedRealtimeNanos() - last.getElapsedRealtimeNanos()) / 1_000_000_000L;
            device(phase + ": location provider " + last.getProvider() + ", accuracy "
                    + (last.hasAccuracy() ? range(Math.round(last.getAccuracy()), 10, 50, 500) + " m" : "none")
                    + ", age " + range(age, 2, 10, 60) + " s, fixes " + mFixes[index].get());
        }
        mChanged.set(0);
    }

    /** "<= a", "<= b", "<= c" or "> c": a measure without its value. */
    private static String range(long value, long a, long b, long c) {
        return value <= a ? "<=" + a : value <= b ? "<=" + b : value <= c ? "<=" + c : ">" + c;
    }

    private boolean waitForFix(int phase) throws InterruptedException {
        long end = SystemClock.elapsedRealtime() + FIX_WAIT_S * 1000;
        while (SystemClock.elapsedRealtime() < end) {
            if (mFixes[phase].get() > 0) return true;
            Thread.sleep(100);
        }
        return false;
    }

    /**
     * Every 64th luma byte of a frame, compared with the frame before (never kept beyond the next frame): a real
     * sensor's frames always differ somewhere, a frozen picture repeats them byte for byte.
     */
    private void frame(byte[] samples) {
        mFrames.incrementAndGet();
        byte[] before = mLastLuma;
        if (before != null && before.length == samples.length && !Arrays.equals(before, samples)) {
            mChanged.incrementAndGet();
        }
        mLastLuma = samples;
    }

    /** The front camera, which a phone that lies on its back still sees with; else the first; none: no frame. */
    private void openCamera() throws Exception {
        if (mCamera2) {
            openCamera2();
        } else if (Camera.getNumberOfCameras() > 0) {
            openCamera1();
        }
    }

    private void closeCamera() {
        if (mCamera2) {
            closeCamera2();
        } else {
            closeCamera1();
        }
        if (mCameraThread != null) mCameraThread.quitSafely();
        mCameraThread = null;
        mLastLuma = null;
    }

    private void openCamera1() throws Exception {
        mCameraId = 0;
        Camera.CameraInfo info = new Camera.CameraInfo();
        for (int id = 0; id < Camera.getNumberOfCameras(); id++) {
            Camera.getCameraInfo(id, info);
            if (info.facing == Camera.CameraInfo.CAMERA_FACING_FRONT) {
                mCameraId = id;
                break;
            }
        }
        Camera.getCameraInfo(mCameraId, info);
        mCameraThread = new HandlerThread("camera");
        mCameraThread.start();
        CountDownLatch ready = new CountDownLatch(1);
        new Handler(mCameraThread.getLooper()).post(() -> {
            mCamera = Camera.open(mCameraId); // its callbacks then come on this Looper
            ready.countDown();
        });
        ready.await(10, TimeUnit.SECONDS);
        Camera.Parameters parameters = mCamera.getParameters();
        Camera.Size chosen = null;
        for (Camera.Size size : parameters.getSupportedPreviewSizes()) {
            if (size.width == 640 && size.height == 480) chosen = size;
        }
        if (chosen == null) chosen = parameters.getSupportedPreviewSizes().get(0);
        parameters.setPreviewSize(chosen.width, chosen.height);
        mCamera.setParameters(parameters);
        mCameraInfo = "size " + chosen.width + "x" + chosen.height + ", sensor orientation " + info.orientation
                + ", facing " + (info.facing == Camera.CameraInfo.CAMERA_FACING_FRONT ? "front" : "back");
        final int lumaBytes = chosen.width * chosen.height;
        mTarget = new GlTarget();
        mTarget.start();
        mCamera.setPreviewTexture(mTarget.texture);
        mLastLuma = null;
        mCamera.setPreviewCallback((data, camera) -> {
            if (data == null || data.length < lumaBytes) return;
            byte[] luma = new byte[lumaBytes / 64];
            for (int i = 0; i < luma.length; i++) luma[i] = data[i * 64];
            frame(luma);
        });
        mCamera.startPreview();
    }

    private void closeCamera1() {
        Camera camera = mCamera;
        mCamera = null;
        if (camera != null) {
            camera.setPreviewCallback(null);
            camera.stopPreview();
            camera.release();
        }
        if (mTarget != null) mTarget.end();
        mTarget = null;
    }

    /** 640x480 when the camera has it, else its smallest size. */
    private static Size pick(Size[] sizes) {
        Size smallest = sizes[0];
        for (Size size : sizes) {
            if (size.getWidth() == 640 && size.getHeight() == 480) return size;
            if (size.getWidth() * size.getHeight() < smallest.getWidth() * smallest.getHeight()) smallest = size;
        }
        return smallest;
    }

    private void openCamera2() throws Exception {
        CameraManager manager = getSystemService(CameraManager.class);
        String[] ids = manager.getCameraIdList();
        if (ids.length == 0) return;
        String chosen = ids[0];
        for (String id : ids) {
            Integer facing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT) {
                chosen = id;
                break;
            }
        }
        CameraCharacteristics characteristics = manager.getCameraCharacteristics(chosen);
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size preview = pick(map.getOutputSizes(ImageFormat.YUV_420_888));
        Size still = pick(map.getOutputSizes(ImageFormat.JPEG));
        Integer orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
        mSensorOrientation = orientation == null ? 0 : orientation;
        Integer facing = characteristics.get(CameraCharacteristics.LENS_FACING);
        mCameraInfo = "size " + preview.getWidth() + "x" + preview.getHeight() + ", sensor orientation "
                + mSensorOrientation + ", facing "
                + (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT ? "front" : "back");
        mCameraThread = new HandlerThread("camera");
        mCameraThread.start();
        mCameraHandler = new Handler(mCameraThread.getLooper());
        mPreview = ImageReader.newInstance(preview.getWidth(), preview.getHeight(), ImageFormat.YUV_420_888, 4);
        mPreview.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireLatestImage();
            if (image == null) return;
            ByteBuffer luma = image.getPlanes()[0].getBuffer();
            byte[] samples = new byte[luma.remaining() / 64];
            for (int i = 0; i < samples.length; i++) samples[i] = luma.get(luma.position() + i * 64);
            image.close();
            frame(samples);
        }, mCameraHandler);
        mStill = ImageReader.newInstance(still.getWidth(), still.getHeight(), ImageFormat.JPEG, 1);
        mStill.setOnImageAvailableListener(reader -> {
            Image image = reader.acquireNextImage();
            if (image == null) return;
            // Only its size and its first two bytes are read; the picture goes with the Image.
            ByteBuffer bytes = image.getPlanes()[0].getBuffer();
            int at = bytes.position();
            boolean jpeg = bytes.remaining() > 2 && (bytes.get(at) & 0xFF) == 0xFF
                    && (bytes.get(at + 1) & 0xFF) == 0xD8;
            mStillText = "jpeg " + image.getWidth() + "x" + image.getHeight() + ", starts as a JPEG " + jpeg;
            image.close();
            mStillTaken.countDown();
        }, mCameraHandler);
        CountDownLatch opened = new CountDownLatch(1);
        manager.openCamera(chosen, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice device) {
                mDevice = device;
                opened.countDown();
            }

            @Override
            public void onDisconnected(CameraDevice device) {
                device.close();
                opened.countDown();
            }

            @Override
            public void onError(CameraDevice device, int error) {
                device.close();
                opened.countDown();
            }
        }, mCameraHandler);
        opened.await(10, TimeUnit.SECONDS);
        if (mDevice == null) throw new IllegalStateException("camera2: not opened");
        CountDownLatch configured = new CountDownLatch(1);
        mDevice.createCaptureSession(Arrays.asList(mPreview.getSurface(), mStill.getSurface()),
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession session) {
                        mSession = session;
                        configured.countDown();
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession session) {
                        configured.countDown();
                    }
                }, mCameraHandler);
        configured.await(10, TimeUnit.SECONDS);
        if (mSession == null) throw new IllegalStateException("camera2: no session");
        CaptureRequest.Builder request = mDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
        request.addTarget(mPreview.getSurface());
        mSession.setRepeatingRequest(request.build(), null, mCameraHandler);
    }

    /** One JPEG still while the preview runs, asked in the sensor's orientation; true when it came within 5 s. */
    private boolean still2() throws Exception {
        CaptureRequest.Builder request = mDevice.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
        request.addTarget(mStill.getSurface());
        request.set(CaptureRequest.JPEG_ORIENTATION, mSensorOrientation);
        mSession.capture(request.build(), new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest done,
                    TotalCaptureResult result) {
                mStillOrientation = result.get(CaptureResult.JPEG_ORIENTATION);
            }
        }, mCameraHandler);
        return mStillTaken.await(5, TimeUnit.SECONDS);
    }

    private void closeCamera2() {
        if (mSession != null) mSession.close();
        mSession = null;
        if (mDevice != null) mDevice.close();
        mDevice = null;
        if (mPreview != null) mPreview.close();
        mPreview = null;
        if (mStill != null) mStill.close();
        mStill = null;
    }

    private void startMicrophone() {
        int size = AudioRecord.getMinBufferSize(RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
        mRecord = new AudioRecord(MediaRecorder.AudioSource.MIC, RATE, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT, size * 4);
        mRecord.startRecording();
        mReading = true;
        mReader = new Thread(() -> {
            short[] chunk = new short[RATE / 100];
            while (mReading) {
                int read = mRecord.read(chunk, 0, chunk.length);
                if (read <= 0) {
                    SystemClock.sleep(10);
                    continue;
                }
                int phase = mPhase;
                int nonZero = 0;
                int peak = 0;
                for (int i = 0; i < read; i++) {
                    int value = Math.abs(chunk[i]);
                    if (value != 0) nonZero++;
                    if (value > peak) peak = value;
                }
                mSamples.addAndGet(phase, read);
                mNonZero.addAndGet(phase, nonZero);
                if (peak > mPeak.get(phase)) mPeak.set(phase, peak);
            }
        }, "microphone");
        mReader.start();
    }

    private void startLocation() {
        mLocation = getSystemService(LocationManager.class);
        mListener = location -> {
            mLastFix = location;
            mFixes[mPhase].incrementAndGet();
        };
        mLocation.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000, 0, mListener, Looper.getMainLooper());
    }

    private void stopAll() {
        mMain.post(this::closeCamera);
        mReading = false;
        if (mReader != null) {
            try {
                mReader.join(2000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        if (mRecord != null) {
            mRecord.stop();
            mRecord.release();
        }
        if (mLocation != null && mListener != null) mLocation.removeUpdates(mListener);
    }

    /** A GL thread with a pbuffer context and an external texture, whose SurfaceTexture takes each frame. */
    private static final class GlTarget {
        final HandlerThread thread = new HandlerThread("gl");
        Handler handler;
        SurfaceTexture texture;
        EGLDisplay display;
        EGLContext context;
        EGLSurface surface;

        void start() throws InterruptedException {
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
                texture.setOnFrameAvailableListener(SurfaceTexture::updateTexImage, handler);
                made.countDown();
            });
            made.await(5, TimeUnit.SECONDS);
        }

        void end() {
            handler.post(() -> {
                texture.release();
                EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                EGL14.eglDestroySurface(display, surface);
                EGL14.eglDestroyContext(display, context);
            });
            thread.quitSafely();
        }
    }
}
