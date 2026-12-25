package io.github.kisame76.minato.test.camerax;

import android.app.Activity;
import android.graphics.BitmapFactory;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.os.Bundle;
import android.util.Log;
import android.util.Size;
import android.view.Surface;
import android.view.TextureView;

import androidx.camera.core.Camera;
import androidx.camera.core.CameraInfo;
import androidx.camera.core.CameraSelector;
import androidx.camera.core.CameraState;
import androidx.camera.core.FocusMeteringAction;
import androidx.camera.core.FocusMeteringResult;
import androidx.camera.core.ImageAnalysis;
import androidx.camera.core.ImageCapture;
import androidx.camera.core.ImageCaptureException;
import androidx.camera.core.ImageProxy;
import androidx.camera.core.MeteringPoint;
import androidx.camera.core.Preview;
import androidx.camera.core.SurfaceOrientedMeteringPointFactory;
import androidx.camera.core.SurfaceRequest;
import androidx.camera.core.UseCase;
import androidx.camera.core.ZoomState;
import androidx.camera.lifecycle.ProcessCameraProvider;
import androidx.exifinterface.media.ExifInterface;
import androidx.lifecycle.Lifecycle;
import androidx.lifecycle.LifecycleOwner;
import androidx.lifecycle.LifecycleRegistry;

import com.google.common.util.concurrent.ListenableFuture;

import java.io.File;
import java.nio.ByteBuffer;
import java.util.concurrent.Callable;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * CameraX 1.7.0 as a camera app uses it, over Camera2 (ADR-0073), on the back camera, with a TextureView's surface for
 * the preview: ProcessCameraProvider; a preview, photos and analysis images bound together; a photo in memory and one
 * in a file; zoom, tap to focus and the torch's answer; the lifecycle's stop and start; unbindAll and a new binding of
 * the same use cases. The main tag has what holds for every back camera; sizes, counts and exceptions' texts go to the
 * device tag, as the emulator's camera is not Minato's.
 */
public class CameraXActivity extends Activity implements TextureView.SurfaceTextureListener {
    private static final String TAG = "camerax-test";

    /** The use cases' lifecycle, moved by the test. */
    private static final class Owner implements LifecycleOwner {
        final LifecycleRegistry registry = new LifecycleRegistry(this);

        @Override
        public Lifecycle getLifecycle() {
            return registry;
        }
    }

    private final ExecutorService mWorker = Executors.newSingleThreadExecutor();
    private final Owner mOwner = new Owner();
    private final CountDownLatch mAvailable = new CountDownLatch(1);
    private final AtomicInteger mShown = new AtomicInteger(), mAnalysed = new AtomicInteger();
    private final AtomicInteger mRequests = new AtomicInteger(), mGivenBack = new AtomicInteger();
    private final AtomicLong mLastTime = new AtomicLong();
    private final AtomicReference<String> mTurn = new AtomicReference<>("none"), mImage = new AtomicReference<>("none");
    private volatile boolean mRising = true;
    private volatile CameraState.Type mState;
    private volatile CameraState.StateError mError;
    private TextureView mView;
    private int mOrientation;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        // What a thread of CameraX's throws would end the process without a line of the app's.
        Thread.setDefaultUncaughtExceptionHandler((thread, t) -> {
            Log.i(TAG, "thrown on a thread: " + t.getClass().getName());
            Log.i(TAG + "-device", thread.getName() + ": " + Log.getStackTraceString(t));
            Log.i(TAG, "done");
        });
        mView = new TextureView(this);
        mView.setSurfaceTextureListener(this);
        setContentView(mView);
        new Thread(this::run, "camerax-test").start();
    }

    @Override
    public void onSurfaceTextureAvailable(SurfaceTexture surface, int width, int height) {
        mAvailable.countDown();
    }

    @Override
    public void onSurfaceTextureSizeChanged(SurfaceTexture surface, int width, int height) {
    }

    @Override
    public boolean onSurfaceTextureDestroyed(SurfaceTexture surface) {
        return true;
    }

    @Override
    public void onSurfaceTextureUpdated(SurfaceTexture surface) {
        mShown.incrementAndGet();
    }

    private void run() {
        try {
            test();
        } catch (Throwable t) {
            Log.i(TAG, "failed: " + t);
            Log.i(TAG + "-device", Log.getStackTraceString(t));
        }
        Log.i(TAG, "done");
    }

    private static void line(String text) {
        Log.i(TAG, text);
    }

    private static void device(String text) {
        Log.i(TAG + "-device", text);
    }

    private <T> T onMain(Callable<T> call) throws Exception {
        FutureTask<T> task = new FutureTask<>(call);
        runOnUiThread(task);
        return task.get(20, TimeUnit.SECONDS);
    }

    private interface Condition {
        boolean holds();
    }

    private static boolean within(int seconds, Condition condition) throws InterruptedException {
        for (int round = 0; round < seconds * 20; round++) {
            if (condition.holds()) {
                return true;
            }
            Thread.sleep(50);
        }
        return condition.holds();
    }

    private void test() throws Exception {
        line("the view's surface " + mAvailable.await(10, TimeUnit.SECONDS));
        ProcessCameraProvider provider = ProcessCameraProvider.getInstance(this).get(20, TimeUnit.SECONDS);
        CameraSelector back = CameraSelector.DEFAULT_BACK_CAMERA;
        line("a back camera " + provider.hasCamera(back));
        device("cameras " + provider.getAvailableCameraInfos().size() + ", a front camera "
                + provider.hasCamera(CameraSelector.DEFAULT_FRONT_CAMERA));
        CameraManager manager = getSystemService(CameraManager.class);
        for (String id : manager.getCameraIdList()) {
            CameraCharacteristics each = manager.getCameraCharacteristics(id);
            if (each.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK) {
                mOrientation = each.get(CameraCharacteristics.SENSOR_ORIENTATION);
                break;
            }
        }

        Preview preview = new Preview.Builder().build();
        ImageCapture capture = new ImageCapture.Builder().build();
        ImageAnalysis analysis = new ImageAnalysis.Builder()
                .setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST).build();
        analysis.setAnalyzer(mWorker, this::analyse);
        Camera camera = onMain(() -> {
            mOwner.registry.markState(Lifecycle.State.RESUMED);
            preview.setSurfaceProvider(this::provide);
            return provider.bindToLifecycle(mOwner, back, preview, capture, analysis);
        });
        line("bound: preview " + provider.isBound(preview) + ", photos " + provider.isBound(capture) + ", analysis "
                + provider.isBound(analysis));
        onMain(() -> {
            camera.getCameraInfo().getCameraState().observe(mOwner, state -> {
                mState = state.getType();
                if (state.getError() != null) {
                    mError = state.getError();
                    device("camera state " + state);
                }
            });
            return null;
        });
        frames("first binding");
        line("the preview's turn " + mTurn.get());
        line("analysis images " + mImage.get());
        device("sizes: preview " + size(preview) + ", photos " + size(capture) + ", analysis " + size(analysis));
        photo(capture, "a photo");
        photoFile(capture);
        controls(camera);

        onMain(() -> {
            mOwner.registry.markState(Lifecycle.State.CREATED);
            return null;
        });
        line("the lifecycle's stop: closed " + within(10, () -> state(camera) == CameraState.Type.CLOSED)
                + ", no frames after it " + still());
        onMain(() -> {
            mOwner.registry.markState(Lifecycle.State.RESUMED);
            return null;
        });
        frames("the lifecycle's start");

        onMain(() -> {
            provider.unbindAll();
            return null;
        });
        line("unbindAll: bound " + provider.isBound(preview) + ", closed "
                + within(10, () -> state(camera) == CameraState.Type.CLOSED) + ", no frames after it " + still());
        onMain(() -> provider.bindToLifecycle(mOwner, back, preview, capture, analysis));
        frames("bound again");
        photo(capture, "a photo after it");
        onMain(() -> {
            provider.unbindAll();
            mOwner.registry.markState(Lifecycle.State.DESTROYED);
            return null;
        });
        line("the preview's surfaces came back "
                + within(10, () -> mRequests.get() > 0 && mGivenBack.get() == mRequests.get()));
        line("camera errors " + (mError == null ? "none" : mError.getCode()));
        device("surface requests " + mRequests.get());
    }

    private CameraState.Type state(Camera camera) {
        try {
            return onMain(() -> camera.getCameraInfo().getCameraState().getValue().getType());
        } catch (Exception e) {
            return null;
        }
    }

    /** At least ten frames in the view and ten analysis images within ten seconds. */
    private void frames(String when) throws InterruptedException {
        int shown = mShown.get(), analysed = mAnalysed.get();
        line(when + ": frames in the view " + within(10, () -> mShown.get() - shown >= 10) + ", analysis images "
                + within(10, () -> mAnalysed.get() - analysed >= 10) + ", their times rising " + mRising);
    }

    /** No frame and no image in half a second, once those under way have come. */
    private boolean still() throws InterruptedException {
        Thread.sleep(1000);
        int shown = mShown.get(), analysed = mAnalysed.get();
        Thread.sleep(500);
        return mShown.get() == shown && mAnalysed.get() == analysed;
    }

    /** The preview's surface, on the main thread. */
    private void provide(SurfaceRequest request) {
        mRequests.incrementAndGet();
        SurfaceTexture texture = mView.getSurfaceTexture();
        Size size = request.getResolution();
        texture.setDefaultBufferSize(size.getWidth(), size.getHeight());
        Surface surface = new Surface(texture);
        request.setTransformationInfoListener(getMainExecutor(), info ->
                mTurn.set("by the sensor's orientation " + (info.getRotationDegrees() == mOrientation)
                        + ", with the camera's transform " + info.hasCameraTransform() + ", mirrored "
                        + info.isMirroring()));
        request.provideSurface(surface, getMainExecutor(), result -> {
            device("a surface came back: " + result.getResultCode());
            surface.release();
            mGivenBack.incrementAndGet();
        });
    }

    private void analyse(ImageProxy image) {
        long time = image.getImageInfo().getTimestamp();
        if (time <= mLastTime.getAndSet(time)) {
            mRising = false;
        }
        mImage.set("YUV_420_888 " + (image.getFormat() == ImageFormat.YUV_420_888) + ", three planes "
                + (image.getPlanes().length == 3) + ", turned by the sensor's orientation "
                + (image.getImageInfo().getRotationDegrees() == mOrientation));
        mAnalysed.incrementAndGet();
        image.close();
    }

    private static String size(UseCase useCase) {
        return String.valueOf(useCase.getAttachedSurfaceResolution());
    }

    private void photo(ImageCapture capture, String name) throws InterruptedException {
        CountDownLatch ended = new CountDownLatch(1);
        capture.takePicture(mWorker, new ImageCapture.OnImageCapturedCallback() {
            @Override
            public void onCaptureSuccess(ImageProxy image) {
                ByteBuffer buffer = image.getPlanes()[0].getBuffer();
                byte[] bytes = new byte[buffer.remaining()];
                buffer.get(bytes);
                BitmapFactory.Options options = new BitmapFactory.Options();
                options.inJustDecodeBounds = true;
                BitmapFactory.decodeByteArray(bytes, 0, bytes.length, options);
                line(name + ": JPEG " + (image.getFormat() == ImageFormat.JPEG) + ", of its size "
                        + (options.outWidth == image.getWidth() && options.outHeight == image.getHeight())
                        + ", its turn a quarter's " + (image.getImageInfo().getRotationDegrees() % 90 == 0));
                device(name + ": " + image.getWidth() + "x" + image.getHeight() + ", turn "
                        + image.getImageInfo().getRotationDegrees() + ", " + bytes.length + " bytes");
                image.close();
                ended.countDown();
            }

            @Override
            public void onError(ImageCaptureException e) {
                line(name + ": error " + e.getImageCaptureError());
                device(Log.getStackTraceString(e));
                ended.countDown();
            }
        });
        if (!ended.await(20, TimeUnit.SECONDS)) {
            line(name + ": no answer in 20 s");
        }
    }

    private void photoFile(ImageCapture capture) throws Exception {
        File file = new File(getCacheDir(), "photo.jpg");
        CountDownLatch ended = new CountDownLatch(1);
        capture.takePicture(new ImageCapture.OutputFileOptions.Builder(file).build(), mWorker,
                new ImageCapture.OnImageSavedCallback() {
                    @Override
                    public void onImageSaved(ImageCapture.OutputFileResults results) {
                        ended.countDown();
                    }

                    @Override
                    public void onError(ImageCaptureException e) {
                        line("a photo in a file: error " + e.getImageCaptureError());
                        device(Log.getStackTraceString(e));
                        ended.countDown();
                    }
                });
        if (!ended.await(20, TimeUnit.SECONDS)) {
            line("a photo in a file: no answer in 20 s");
            return;
        }
        BitmapFactory.Options options = new BitmapFactory.Options();
        options.inJustDecodeBounds = true;
        BitmapFactory.decodeFile(file.getPath(), options);
        ExifInterface exif = new ExifInterface(file);
        boolean turned = exif.getRotationDegrees() == mOrientation;
        boolean upright = exif.getRotationDegrees() == 0 && options.outHeight > options.outWidth;
        line("a photo in a file: decodes " + (options.outWidth > 0) + ", upright by its tag or its rows "
                + (turned || upright));
        device("a photo in a file: " + options.outWidth + "x" + options.outHeight + ", tag "
                + exif.getRotationDegrees() + ", " + file.length() + " bytes");
    }

    private void controls(Camera camera) throws Exception {
        CameraInfo info = camera.getCameraInfo();
        ZoomState zoom = onMain(() -> info.getZoomState().getValue());
        device("zoom from " + zoom.getMinZoomRatio() + " to " + zoom.getMaxZoomRatio() + ", a flash "
                + info.hasFlashUnit());
        float asked = Math.min(2f, zoom.getMaxZoomRatio());
        line("zoom: " + answer(camera.getCameraControl().setZoomRatio(asked)) + ", the state has it "
                + within(5, () -> Math.abs(ratio(info) - asked) < 0.01f));
        line("zoom beyond the range: " + answer(camera.getCameraControl().setZoomRatio(zoom.getMaxZoomRatio() + 1)));
        answer(camera.getCameraControl().setZoomRatio(1f));
        MeteringPoint middle = new SurfaceOrientedMeteringPointFactory(1f, 1f).createPoint(0.5f, 0.5f);
        FocusMeteringAction action = new FocusMeteringAction.Builder(middle).build();
        device("tap to focus is supported " + info.isFocusMeteringSupported(action));
        ListenableFuture<FocusMeteringResult> focus = camera.getCameraControl().startFocusAndMetering(action);
        line("tap to focus ends " + within(10, focus::isDone));
        device("tap to focus: " + answer(focus));
        String torch = answer(camera.getCameraControl().enableTorch(true));
        line("torch as the flash unit says " + (info.hasFlashUnit() == torch.equals("kept")));
        if (info.hasFlashUnit()) {
            answer(camera.getCameraControl().enableTorch(false));
        }
    }

    private float ratio(CameraInfo info) {
        try {
            return onMain(() -> info.getZoomState().getValue().getZoomRatio());
        } catch (Exception e) {
            return -1;
        }
    }

    /** "kept", or the class of what the future threw. */
    private static String answer(ListenableFuture<?> future) {
        try {
            future.get(10, TimeUnit.SECONDS);
            return "kept";
        } catch (java.util.concurrent.ExecutionException e) {
            return String.valueOf(e.getCause().getClass().getSimpleName());
        } catch (Exception e) {
            return e.getClass().getSimpleName();
        }
    }
}
