/*
 * An open camera of the local camera service (ADR-0073 decisions 3 and 5): cameraservice's ICameraDeviceUser for
 * AOSP's CameraDeviceImpl, in the app's process, over the host's camera (its natives,
 * android_hardware_LocalCameraDevice.cpp). As cameraservice's Camera3Device answers it [read: CameraDeviceImpl.java,
 * FrameNumberTracker.java and ICameraDeviceUser.aidl at android-15.0.0_r1]:
 * - Streams: createStream takes an OutputConfiguration's surface; endConfigure configures the host with each stream's
 *   format (an ImageReader's YUV_420_888 or JPEG, PRIVATE for every other consumer) and size (a PRIVATE consumer's
 *   nearest listed size, as cameraservice rounds a flexible consumer's; YUV and JPEG must be listed), at most three
 *   processed streams and one JPEG, as a LIMITED device guarantees; another session is refused with
 *   ILLEGAL_ARGUMENT, which CameraDeviceImpl answers with onConfigureFailed. Each stream's frames carry cameraserver's
 *   transform (StreamTransform: the sensor's turn and the output's mirror), a window's follow the display's rotation.
 * - Requests: each request goes to the host with its controls (within the characteristics) and its targets. Frame
 *   numbers come in the order results are delivered: a single capture reserves the next one when it is submitted
 *   (its SubmitInfo's last frame number), a repeating request's frame takes the next one when it arrives, and results
 *   go out in frame number order, so that CameraDeviceImpl's FrameNumberTracker sees every number once and in order.
 *   A repeating request that stops or is replaced ends at its last numbered frame; the host's frames of it after
 *   that are dropped.
 * - A repeating burst goes to the host as single captures, a whole burst at a time and the next one while the last is
 *   still being captured, so that every frame of the sensor has its request; as cameraservice's request queue takes it,
 *   a burst that has begun is completed also when it is stopped or replaced, and a capture asked meanwhile comes after
 *   the burst it falls into, before the next.
 * - Each frame gives onCaptureStarted, onResultReceived (the request's settings with the 3A states of ThreeA, the
 *   sensor's values and the frame's timestamp) and, for a target without a free buffer, ERROR_CAMERA_BUFFER.
 * - The device is idle (onDeviceIdle, waitUntilIdle) when no repeating request runs and every single capture's
 *   result is out. flush drops the host's waiting requests: each single capture not captured yet fails with
 *   ERROR_CAMERA_REQUEST.
 * - Every callback goes out on the device's own callback thread, in order, never from inside a call of
 *   CameraDeviceImpl's, as cameraservice's oneway binder calls arrive.
 * - disconnect closes the host's camera without waiting for its frame thread; the service's second open of a camera
 *   takes it from the first device, which gets ERROR_CAMERA_DISCONNECTED (onDisconnected).
 */
package android.hardware;

import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.impl.CaptureResultExtras;
import android.hardware.camera2.impl.PhysicalCaptureResultInfo;
import android.hardware.camera2.params.DynamicRangeProfiles;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.camera2.utils.SubmitInfo;
import android.hardware.camera2.utils.SurfaceUtils;
import android.hardware.display.DisplayManagerGlobal;
import android.os.RemoteException;
import android.os.ServiceSpecificException;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Display;
import android.view.DisplayInfo;
import android.view.Surface;

import com.android.minato.camera.StreamTransform;
import com.android.minato.camera.ThreeA;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class LocalCameraDevice extends ICameraDeviceUser.Default {
    private static final String TAG = "LocalCameraDevice";
    // The host's stream formats (guest_interface.h's APKRT_CAMERA_FORMAT_*).
    private static final int HOST_PRIVATE = 0x22, HOST_YUV = 0x23, HOST_JPEG = 0x100;
    private static final int HAL_BLOB = 0x21;
    private static final int MAX_STREAMS = 4, MAX_PROCESSED = 3, MAX_STALLING = 1;
    private static final long IDLE_WAIT_MS = 5000;
    private static final int ENODEV = 19, EAGAIN = 11;
    private static final int AF_TRIGGER = 1, AE_PRECAPTURE = 4;  // in a request's host controls
    /** The captures of a repeating burst that wait for their frame before the next burst joins them. */
    private static final int BURST_AHEAD = 2;
    /** The hidden android.jpeg.maxSize, a JPEG buffer's size, which no public key names. */
    private static final CameraCharacteristics.Key<Integer> JPEG_MAX_SIZE =
            new CameraCharacteristics.Key<>("android.jpeg.maxSize", int.class);

    private final LocalCameraService mService;
    private final int mIndex;
    private final String mCameraId;
    private final ICameraDeviceCallbacks mCallbacks;
    private final CameraCharacteristics mCharacteristics;
    private final long mLongestReadout;  // SENSOR_ROLLING_SHUTTER_SKEW of every result, see longestReadout
    private final Rect mArray;  // the active array, whose size the crop and metering regions are in
    private final CameraMetadataNative mCharacteristicsMetadata;
    private final ExecutorService mCallbackThread;
    private final Object mLock = new Object();

    // With mLock held.
    private long mHandle;  // the natives', 0 once closed
    private int mNextStreamId;
    private final TreeMap<Integer, Stream> mStreams = new TreeMap<>();
    private final List<Stream> mConfigured = new ArrayList<>();  // the host's streams, in its order
    private int mNextRequestId;
    private long mNextNumber = 1;  // the host's request numbers
    private long mNextFrame;  // the next frame number to give
    private long mNextDelivery;  // the next frame number to deliver
    private final Map<Long, Pending> mByNumber = new HashMap<>();
    private Pending mRepeating;
    private List<Pending> mBurst;  // the repeating burst's requests, in place of mRepeating
    private int mBurstWaiting;  // its captures without a frame yet
    /** The last frame of mRepeating or mBurst. */
    private long mRepeatingLast = ICameraDeviceUser.NO_IN_FLIGHT_REPEATING_FRAMES;
    private final ArrayDeque<Pending> mWaiting = new ArrayDeque<>();  // single captures the host has no room for yet
    private final TreeMap<Long, Ready> mReady = new TreeMap<>();
    private Ready mCurrent;  // the frame between onFrame and onDelivered
    private int mRotation;  // the display's, which the windows' streams are drawn for
    private boolean mIdle = true;
    private int mAudioRestriction = CameraDevice.AUDIO_RESTRICTION_NONE;
    private boolean mLost;  // the host lost the camera: every call but the close answers as for an evicted client
    private final ThreeA mThreeA = new ThreeA();

    private static final class Stream {
        final int id;
        final Surface surface;
        final int mirrorMode;  // OutputConfiguration's
        int format, width, height;
        int hostIndex = -1;

        Stream(int id, OutputConfiguration output) {
            this.id = id;
            this.surface = output.getSurface();
            this.mirrorMode = output.getMirrorMode();
        }
    }

    /** A submitted request's capture. */
    private static final class Pending {
        int requestId, subsequenceId;
        CaptureRequest request;
        long number;
        boolean repeating;
        List<Pending> burst;  // the repeating burst it is a capture of
        long frame = -1;  // a single capture's reserved frame number
        int targets;  // the host's stream bits
        int[] values;  // its host controls
        boolean admitted;  // its frame is between onFrame and onDelivered
        ThreeA.Controls controls;
        float zoom;
        boolean zoomByCrop;  // its zoom ratio is 1: the crop region zooms
    }

    /** A frame to deliver, or a single capture that failed. */
    private static final class Ready {
        Pending pending;
        long frame, timestamp, exposure, duration;
        int iso, hostStates, lost;
        float zoom, focus;
        ThreeA.States states;
        boolean failed;
    }

    LocalCameraDevice(LocalCameraService service, int index, String cameraId, ICameraDeviceCallbacks callbacks,
            CameraMetadataNative characteristics) {
        mService = service;
        mIndex = index;
        mCameraId = cameraId;
        mCallbacks = callbacks;
        mCharacteristicsMetadata = characteristics;
        mCharacteristics = new CameraCharacteristics(new CameraMetadataNative(characteristics));
        mLongestReadout = longestReadout(mCharacteristics);
        mArray = mCharacteristics.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
        mCallbackThread = Executors.newSingleThreadExecutor(r -> new Thread(r, "CameraCallbacks " + cameraId));
    }

    /**
     * The longest the sensor can take to read a frame out, in nanoseconds: just under the shortest frame duration the
     * camera lists. Android has each result of a LIMITED camera carry SENSOR_ROLLING_SHUTTER_SKEW, below that duration;
     * iOS says only that it runs at this rate, not how long the readout takes (ADR-0073, a named limit).
     */
    private static long longestReadout(CameraCharacteristics characteristics) {
        int fastest = 1;
        Range<Integer>[] ranges = characteristics.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        if (ranges != null) {
            for (Range<Integer> each : ranges) {
                fastest = Math.max(fastest, each.getUpper());
            }
        }
        return 1_000_000_000L / fastest - 1;
    }

    /** Opens the host's camera: 0, or the host's -errno. */
    int open() {
        long handle = nativeOpen(mIndex);
        if (handle <= 0) {
            return (int) handle;
        }
        synchronized (mLock) {
            mHandle = handle;
        }
        return 0;
    }

    private native long nativeOpen(int index);

    private static native int nativeConfigure(long handle, Surface[] surfaces, int[] formats, int[] widths,
            int[] heights, int[] transforms, int[] windowTransforms, int jpegMax);

    /** The configured streams' transforms on a window from now on, after a turn of the display. */
    private static native void nativeTurn(long handle, int[] windowTransforms);

    private static native int nativeRequest(long handle, int[] values, float zoom, long number, int targets,
            boolean repeating);

    private static native int nativeStopRepeating(long handle);

    private static native int nativeFlush(long handle);

    private static native void nativeClose(long handle);

    static native byte[] nativeDefaultRequest(int index, int templateId);

    private void post(Runnable call) {
        try {
            mCallbackThread.execute(call);
        } catch (java.util.concurrent.RejectedExecutionException e) {
            // Closed: CameraDeviceImpl ignores callbacks after its close.
        }
    }

    private interface Call {
        void run() throws RemoteException;
    }

    private void callback(Call call) {
        post(() -> {
            try {
                call.run();
            } catch (RemoteException | RuntimeException e) {
                Log.w(TAG, "camera " + mCameraId + ": a callback threw", e);
            }
        });
    }

    private void ensureOpen() {
        if (mHandle == 0 || mLost) {
            throw new ServiceSpecificException(ICameraService.ERROR_DISCONNECTED,
                    "Camera " + mCameraId + ": Camera device is no longer connected");
        }
    }

    // Streams.

    @Override
    public void beginConfigure() {
        synchronized (mLock) {
            ensureOpen();
        }
    }

    /** The app's wish for quiet around a recording: kept and answered, as Minato has no sound of its own to mute. */
    @Override
    public void setCameraAudioRestriction(int mode) {
        if (mode != CameraDevice.AUDIO_RESTRICTION_NONE && mode != CameraDevice.AUDIO_RESTRICTION_VIBRATION
                && mode != CameraDevice.AUDIO_RESTRICTION_VIBRATION_SOUND) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "Camera " + mCameraId + ": invalid audio restriction mode " + mode);
        }
        synchronized (mLock) {
            ensureOpen();
            mAudioRestriction = mode;
        }
    }

    @Override
    public int getGlobalAudioRestriction() {
        synchronized (mLock) {
            ensureOpen();
            return mAudioRestriction;
        }
    }

    /**
     * Why this camera cannot take an output, or null: what its characteristics do not list (a physical camera, a
     * dynamic range profile, a colour space, a stream use case), which cameraserver's createStream refuses too, and
     * ADR-0073's named limits (deferred and shared surfaces), so that no output is taken and then stays black.
     */
    private static String refusal(OutputConfiguration output) {
        List<Surface> surfaces = output.getSurfaces();
        if (surfaces.isEmpty() || surfaces.get(0) == null) {
            return "deferred surfaces are not supported (ADR-0073, a named limit)";
        }
        if (surfaces.size() > 1) {
            return "shared surfaces are not supported (ADR-0073, a named limit)";
        }
        String physical = output.getPhysicalCameraId();
        if (physical != null && !physical.isEmpty()) {
            return "Camera doesn't support physicalCameraId " + physical;
        }
        if (output.getDynamicRangeProfile() != DynamicRangeProfiles.STANDARD) {
            return "Dynamic range profile 0x" + Long.toHexString(output.getDynamicRangeProfile())
                    + " not supported";
        }
        if (output.getColorSpace() != null) {
            return "Color space " + output.getColorSpace() + " not supported";
        }
        if (output.getStreamUseCase() != CameraMetadata.SCALER_AVAILABLE_STREAM_USE_CASES_DEFAULT) {
            return "Stream use case " + output.getStreamUseCase() + " not supported";
        }
        return null;
    }

    /** Surface sharing: a surface added to a configured output. A named limit, as in {@link #refusal}. */
    @Override
    public void updateOutputConfiguration(int streamId, OutputConfiguration configuration) {
        throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT, "updateOutputConfiguration: Camera "
                + mCameraId + ": shared surfaces are not supported (ADR-0073, a named limit)");
    }

    @Override
    public int createStream(OutputConfiguration configuration) {
        String refused = refusal(configuration);
        if (refused != null) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "createStream: Camera " + mCameraId + ": " + refused);
        }
        synchronized (mLock) {
            ensureOpen();
            Stream stream = new Stream(mNextStreamId++, configuration);
            mStreams.put(stream.id, stream);
            return stream.id;
        }
    }

    @Override
    public void deleteStream(int streamId) {
        synchronized (mLock) {
            if (mStreams.remove(streamId) == null) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "deleteStream: Camera " + mCameraId + ": Invalid stream ID (" + streamId + ")");
            }
        }
    }

    /** The streams' transforms, on a window when {@code rotation} is the display's, else (-1) as buffers carry them. */
    private int[] transforms(List<Stream> streams, int rotation) {
        Integer orientation = mCharacteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
        Integer facing = mCharacteristics.get(CameraCharacteristics.LENS_FACING);
        boolean front = facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT;
        int[] transforms = new int[streams.size()];
        for (int index = 0; index < transforms.length; index++) {
            int transform = StreamTransform.of(orientation != null ? orientation : 0, front,
                    streams.get(index).mirrorMode);
            transforms[index] = rotation < 0 ? transform : StreamTransform.onDisplay(transform, rotation);
        }
        return transforms;
    }

    private static int displayRotation() {
        DisplayInfo info = DisplayManagerGlobal.getInstance().getDisplayInfo(Display.DEFAULT_DISPLAY);
        return info != null ? info.rotation : Surface.ROTATION_0;
    }

    /** The streams' host formats and sizes, or a refusal's message. */
    private String resolve(List<Stream> streams) {
        StreamConfigurationMap map = mCharacteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        int processed = 0, stalling = 0;
        for (Stream stream : streams) {
            int consumer;
            Size size;
            try {
                consumer = SurfaceUtils.getSurfaceFormat(stream.surface);
                size = SurfaceUtils.getSurfaceSize(stream.surface);
            } catch (IllegalArgumentException e) {
                return "a surface that is abandoned";
            }
            if (consumer == ImageFormat.YUV_420_888) {
                stream.format = HOST_YUV;
            } else if (consumer == HAL_BLOB || consumer == ImageFormat.JPEG) {
                stream.format = HOST_JPEG;
            } else {
                stream.format = HOST_PRIVATE;
            }
            Size[] listed = stream.format == HOST_YUV ? map.getOutputSizes(ImageFormat.YUV_420_888)
                    : stream.format == HOST_JPEG ? map.getOutputSizes(ImageFormat.JPEG)
                    : map.getOutputSizes(ImageFormat.PRIVATE);
            Size chosen = null;
            for (Size each : listed) {
                if (each.equals(size)) {
                    chosen = each;
                }
            }
            if (chosen == null && stream.format == HOST_PRIVATE) {
                long best = Long.MAX_VALUE;
                for (Size each : listed) {
                    long dw = each.getWidth() - size.getWidth(), dh = each.getHeight() - size.getHeight();
                    if (dw * dw + dh * dh < best) {
                        best = dw * dw + dh * dh;
                        chosen = each;
                    }
                }
            }
            if (chosen == null) {
                return "a stream of format 0x" + Integer.toHexString(consumer) + " at " + size
                        + " that the camera does not list";
            }
            stream.width = chosen.getWidth();
            stream.height = chosen.getHeight();
            if (stream.format == HOST_JPEG) {
                stalling++;
            } else {
                processed++;
            }
        }
        if (streams.size() > MAX_STREAMS || processed > MAX_PROCESSED || stalling > MAX_STALLING) {
            return streams.size() + " streams, " + processed + " processed and " + stalling
                    + " stalling, more than a LIMITED camera takes";
        }
        return null;
    }

    @Override
    public int[] endConfigure(int operatingMode, CameraMetadataNative sessionParams, long startTimeMs) {
        synchronized (mLock) {
            ensureOpen();
            if (operatingMode != NORMAL_MODE) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "endConfigure: Camera " + mCameraId + ": Unsupported operating mode " + operatingMode);
            }
            List<Stream> streams = new ArrayList<>(mStreams.values());
            String refused = resolve(streams);
            if (refused != null) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "endConfigure: Camera " + mCameraId + ": Unsupported set of inputs/outputs provided: "
                        + refused);
            }
            Surface[] surfaces = new Surface[streams.size()];
            int[] formats = new int[streams.size()], widths = new int[streams.size()],
                    heights = new int[streams.size()];
            for (int index = 0; index < streams.size(); index++) {
                Stream stream = streams.get(index);
                stream.hostIndex = index;
                surfaces[index] = stream.surface;
                formats[index] = stream.format;
                widths[index] = stream.width;
                heights[index] = stream.height;
            }
            // The natives let the session before's surfaces go first, whatever comes of the new ones.
            mConfigured.clear();
            Integer jpegMax = mCharacteristicsMetadata.get(JPEG_MAX_SIZE);
            mRotation = displayRotation();
            int result = nativeConfigure(mHandle, surfaces, formats, widths, heights, transforms(streams, -1),
                    transforms(streams, mRotation), jpegMax != null ? jpegMax : 1 << 20);
            if (result != 0) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "endConfigure: Camera " + mCameraId + ": the host refused the streams (" + result + ")");
            }
            mConfigured.addAll(streams);
            return new int[0];
        }
    }

    @Override
    public boolean isSessionConfigurationSupported(SessionConfiguration configuration) {
        if (configuration.getSessionType() != SessionConfiguration.SESSION_REGULAR) {
            return false;
        }
        List<Stream> streams = new ArrayList<>();
        for (OutputConfiguration output : configuration.getOutputConfigurations()) {
            if (refusal(output) != null) {
                return false;
            }
            streams.add(new Stream(-1, output));
        }
        return resolve(streams) == null;
    }

    @Override
    public CameraMetadataNative createDefaultRequest(int templateId) {
        byte[] bytes = nativeDefaultRequest(mIndex, templateId);
        if (bytes == null) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "createDefaultRequest:" + templateId + ": Camera " + mCameraId + ": Template ID " + templateId
                    + " is invalid or not supported");
        }
        return LocalCameraService.metadata(bytes);
    }

    @Override
    public CameraMetadataNative getCameraInfo() {
        return new CameraMetadataNative(mCharacteristicsMetadata);
    }

    @Override
    public void prepare(int streamId) {
        callback(() -> mCallbacks.onPrepared(streamId));
    }

    @Override
    public void prepare2(int maxCount, int streamId) {
        prepare(streamId);
    }

    @Override
    public void tearDown(int streamId) {
    }

    // Requests.

    private static int value(CaptureRequest request, CaptureRequest.Key<Integer> key, int fallback) {
        Integer value = request.get(key);
        return value != null ? value : fallback;
    }

    private static boolean contains(int[] values, int value) {
        if (values == null) {
            return false;
        }
        for (int each : values) {
            if (each == value) {
                return true;
            }
        }
        return false;
    }

    /** The first region in the zoomed picture's coordinates: {@code zoom} is the crop region's, else 1. */
    private void region(MeteringRectangle[] regions, float zoom, int[] into, int at) {
        if (regions == null || regions.length == 0 || regions[0].getMeteringWeight() == 0) {
            return;
        }
        MeteringRectangle region = regions[0];
        into[at] = zoomed(region.getX(), mArray.width(), zoom);
        into[at + 1] = zoomed(region.getY(), mArray.height(), zoom);
        into[at + 2] = zoomed(region.getX() + region.getWidth(), mArray.width(), zoom);
        into[at + 3] = zoomed(region.getY() + region.getHeight(), mArray.height(), zoom);
        into[at + 4] = region.getMeteringWeight();
    }

    private static int zoomed(int at, int size, float zoom) {
        if (zoom == 1f) {
            return at;
        }
        return Math.max(0, Math.min(size, Math.round((at - size / 2f) * zoom + size / 2f)));
    }

    /**
     * The zoom ratio a crop region stands for when the request's ratio is 1, the only zoom of apps from before Android
     * 11, on a camera that zooms about the center: the most that keeps the whole region in the picture, as Android's
     * ZoomRatioMapper derives it, so 1 for a region in a corner or wholly on one side of the center.
     */
    private float zoomOf(Rect crop) {
        float x = mArray.width() / 2f;
        float y = mArray.height() / 2f;
        return Math.min(Math.min(zoomTo(x - crop.left, x), zoomTo(crop.right - x, x)),
                Math.min(zoomTo(y - crop.top, y), zoomTo(crop.bottom - y, y)));
    }

    /** The zoom at which an edge {@code away} from the center is the picture's, {@code half} its size without. */
    private static float zoomTo(float away, float half) {
        return Math.max(half / away, 1f);
    }

    /** A request's host controls, each within what the camera lists, as natives' nativeRequest packs them. */
    private int[] controls(CaptureRequest request, Pending pending) {
        CameraCharacteristics c = mCharacteristics;
        int[] v = new int[24];
        int af = value(request, CaptureRequest.CONTROL_AF_MODE, ThreeA.AF_MODE_OFF);
        int[] afModes = c.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
        if (!contains(afModes, af)) {
            af = afModes != null && afModes.length > 0 ? afModes[0] : ThreeA.AF_MODE_OFF;
        }
        v[0] = af;
        v[AF_TRIGGER] = value(request, CaptureRequest.CONTROL_AF_TRIGGER, ThreeA.AF_TRIGGER_IDLE);
        int ae = value(request, CaptureRequest.CONTROL_AE_MODE, ThreeA.AE_MODE_ON);
        v[2] = contains(c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES), ae) ? ae : ThreeA.AE_MODE_ON;
        Boolean aeLock = request.get(CaptureRequest.CONTROL_AE_LOCK);
        v[3] = Boolean.TRUE.equals(aeLock) ? 1 : 0;
        v[AE_PRECAPTURE] = value(request, CaptureRequest.CONTROL_AE_PRECAPTURE_TRIGGER,
                ThreeA.AE_PRECAPTURE_TRIGGER_IDLE);
        int awb = value(request, CaptureRequest.CONTROL_AWB_MODE, ThreeA.AWB_MODE_AUTO);
        v[5] = contains(c.get(CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES), awb) ? awb : ThreeA.AWB_MODE_AUTO;
        Boolean awbLock = request.get(CaptureRequest.CONTROL_AWB_LOCK);
        v[6] = Boolean.TRUE.equals(awbLock) ? 1 : 0;
        int flash = value(request, CaptureRequest.FLASH_MODE, 0);
        v[7] = Boolean.TRUE.equals(c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE)) ? flash : 0;
        int faces = value(request, CaptureRequest.STATISTICS_FACE_DETECT_MODE, 0);
        v[8] = contains(c.get(CameraCharacteristics.STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES), faces) ? faces : 0;
        Byte quality = request.get(CaptureRequest.JPEG_QUALITY);
        v[9] = quality == null ? 95 : Math.max(1, Math.min(100, quality & 0xff));
        Range<Integer> compensation = c.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE);
        int bias = value(request, CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, 0);
        v[10] = compensation == null ? 0 : compensation.clamp(bias);
        int orientation = value(request, CaptureRequest.JPEG_ORIENTATION, 0);
        v[11] = ((Math.round(orientation / 90f) % 4) + 4) % 4 * 90;
        Range<Integer>[] ranges = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        Range<Integer> fps = request.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE);
        boolean listed = false;
        if (fps != null && ranges != null) {
            for (Range<Integer> each : ranges) {
                listed |= each.equals(fps);
            }
        }
        if (!listed && ranges != null && ranges.length > 0) {
            fps = ranges[ranges.length - 1];
        }
        v[12] = fps != null ? fps.getLower() : 0;
        v[13] = fps != null ? fps.getUpper() : 0;
        Range<Float> zooms = c.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
        Float zoom = request.get(CaptureRequest.CONTROL_ZOOM_RATIO);
        Rect crop = request.get(CaptureRequest.SCALER_CROP_REGION);
        pending.zoomByCrop = zoom == null || zoom == 1f;
        float asked = !pending.zoomByCrop ? zoom : crop != null && !crop.isEmpty() ? zoomOf(crop) : 1f;
        pending.zoom = zooms == null ? 1f : zooms.clamp(asked);
        region(request.get(CaptureRequest.CONTROL_AF_REGIONS), pending.zoomByCrop ? pending.zoom : 1f, v, 14);
        region(request.get(CaptureRequest.CONTROL_AE_REGIONS), pending.zoomByCrop ? pending.zoom : 1f, v, 19);
        ThreeA.Controls controls = new ThreeA.Controls();
        controls.afMode = v[0];
        controls.afTrigger = v[AF_TRIGGER];
        controls.aeMode = v[2];
        controls.aeLock = v[3] != 0;
        controls.aePrecaptureTrigger = v[AE_PRECAPTURE];
        controls.awbMode = v[5];
        controls.awbLock = v[6] != 0;
        pending.controls = controls;
        return v;
    }

    /** The host's stream bits of the request's targets; a target outside the session is refused. */
    private int targets(CaptureRequest request) {
        int bits = 0;
        for (Surface target : request.getTargets()) {
            Stream found = null;
            for (Stream stream : mConfigured) {
                if (stream.surface == target || stream.surface.equals(target)) {
                    found = stream;
                }
            }
            if (found == null) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "submitRequestList: Camera " + mCameraId
                        + ": Request targets Surface that is not part of current capture session");
            }
            bits |= 1 << found.hostIndex;
        }
        if (bits == 0) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "submitRequestList: Camera " + mCameraId + ": Requests must have at least one surface target");
        }
        return bits;
    }

    @Override
    public SubmitInfo submitRequest(CaptureRequest request, boolean streaming) {
        return submitRequestList(new CaptureRequest[] {request}, streaming);
    }

    @Override
    public SubmitInfo submitRequestList(CaptureRequest[] requests, boolean streaming) {
        if (requests == null || requests.length == 0) {
            throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                    "submitRequestList: Camera " + mCameraId + ": Empty request list");
        }
        synchronized (mLock) {
            ensureOpen();
            List<Pending> pendings = new ArrayList<>();
            int requestId = mNextRequestId;
            for (int index = 0; index < requests.length; index++) {
                Pending pending = new Pending();
                pending.requestId = requestId;
                pending.subsequenceId = index;
                pending.request = requests[index];
                pending.repeating = streaming && requests.length == 1;
                pending.targets = targets(requests[index]);
                pending.values = controls(requests[index], pending);
                pendings.add(pending);
            }
            mNextRequestId++;
            long last;
            if (streaming && pendings.size() > 1) {
                last = stopRepeatingLocked();
                mBurst = pendings;
                mBurstWaiting = 0;
                int result = submitBurstLocked();
                if (result != 0) {
                    stopRepeatingLocked();
                    deliverLocked();  // what repeated before has stopped
                    throw refused(result);
                }
            } else if (streaming) {
                last = stopRepeatingLocked();
                Pending pending = pendings.get(0);
                pending.number = mNextNumber++;
                int result = requestLocked(pending);
                if (result != 0) {
                    deliverLocked();  // the repeating request before it has stopped
                    throw refused(result);
                }
                mByNumber.put(pending.number, pending);
                mRepeating = pending;
                mRepeatingLast = ICameraDeviceUser.NO_IN_FLIGHT_REPEATING_FRAMES;
                mIdle = false;
            } else {
                last = -1;
                for (Pending pending : pendings) {
                    int result = submitSingleLocked(pending);
                    if (result != 0) {
                        throw refused(result);
                    }
                    last = pending.frame;
                }
            }
            return new SubmitInfo(requestId, last);
        }
    }

    /**
     * A single capture to the host, or behind those that wait for room there: a burst of any length is taken, as
     * cameraservice's request queue has no limit. It has its frame number then; not when the host refuses it.
     */
    private int submitSingleLocked(Pending pending) {
        pending.number = mNextNumber++;
        int result = mWaiting.isEmpty() ? requestLocked(pending) : -EAGAIN;
        if (result == -EAGAIN) {
            mWaiting.addLast(pending);
        } else if (result != 0) {
            return result;
        }
        pending.frame = mNextFrame++;
        mByNumber.put(pending.number, pending);
        mIdle = false;
        return 0;
    }

    /** The repeating burst once more, each of its requests as a single capture; what the host answered. */
    private int submitBurstLocked() {
        for (Pending request : mBurst) {
            Pending pending = new Pending();
            pending.requestId = request.requestId;
            pending.subsequenceId = request.subsequenceId;
            pending.request = request.request;
            pending.burst = mBurst;
            pending.targets = request.targets;
            pending.values = request.values;
            pending.controls = request.controls;
            pending.zoom = request.zoom;
            pending.zoomByCrop = request.zoomByCrop;
            int result = submitSingleLocked(pending);
            if (result != 0) {
                return result;
            }
            mBurstWaiting++;
            mRepeatingLast = pending.frame;
        }
        // The host takes a trigger once, as a repeating request's.
        for (Pending request : mBurst) {
            request.values = request.values.clone();
            request.values[AF_TRIGGER] = ThreeA.AF_TRIGGER_IDLE;
            request.values[AE_PRECAPTURE] = ThreeA.AE_PRECAPTURE_TRIGGER_IDLE;
        }
        return 0;
    }

    private int requestLocked(Pending pending) {
        return nativeRequest(mHandle, pending.values, pending.zoom, pending.number, pending.targets,
                pending.repeating);
    }

    /** The waiting single captures the host has room for now, in their order; one it refuses fails. */
    private void submitWaitingLocked() {
        boolean failed = false;
        while (!mWaiting.isEmpty()) {
            Pending pending = mWaiting.peekFirst();
            int result = requestLocked(pending);
            if (result == -EAGAIN) {
                break;
            }
            mWaiting.pollFirst();
            if (result != 0) {
                mByNumber.remove(pending.number);
                failLocked(pending);
                failed = true;
            }
        }
        if (failed) {
            deliverLocked();
        }
    }

    private void failLocked(Pending pending) {
        Ready failed = new Ready();
        failed.pending = pending;
        failed.frame = pending.frame;
        failed.failed = true;
        mReady.put(failed.frame, failed);
    }

    private ServiceSpecificException refused(int result) {
        if (result == -ENODEV) {
            return new ServiceSpecificException(ICameraService.ERROR_DISCONNECTED,
                    "submitRequestList: Camera " + mCameraId + ": Camera device is no longer connected");
        }
        return new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                "submitRequestList: Camera " + mCameraId + ": the host refused the request (" + result + ")");
    }

    /**
     * The repeating request stopped at its last numbered frame, or the repeating burst at the end of the one that is
     * being captured: that frame's number (or NO_IN_FLIGHT...).
     */
    private long stopRepeatingLocked() {
        if (mRepeating != null) {
            nativeStopRepeating(mHandle);
            mByNumber.remove(mRepeating.number);
            mRepeating = null;
        }
        mBurst = null;
        long last = mRepeatingLast;
        mRepeatingLast = ICameraDeviceUser.NO_IN_FLIGHT_REPEATING_FRAMES;
        return last;
    }

    @Override
    public long cancelRequest(int requestId) {
        synchronized (mLock) {
            ensureOpen();
            Pending active = mBurst != null ? mBurst.get(0) : mRepeating;
            if (active == null || active.requestId != requestId) {
                throw new ServiceSpecificException(ICameraService.ERROR_ILLEGAL_ARGUMENT,
                        "cancelRequest: Camera " + mCameraId + ": Repeating request ID " + requestId
                        + " does not match the active one");
            }
            long last = stopRepeatingLocked();
            deliverLocked();
            return last;
        }
    }

    @Override
    public long flush() {
        synchronized (mLock) {
            ensureOpen();
            long last = stopRepeatingLocked();
            mWaiting.clear();
            nativeFlush(mHandle);
            for (Iterator<Pending> each = mByNumber.values().iterator(); each.hasNext();) {
                Pending pending = each.next();
                if (!pending.repeating && !pending.admitted) {
                    failLocked(pending);
                    each.remove();
                }
            }
            deliverLocked();
            return last;
        }
    }

    @Override
    public void waitUntilIdle() {
        synchronized (mLock) {
            ensureOpen();
            if (mRepeating != null || mBurst != null) {
                throw new ServiceSpecificException(ICameraService.ERROR_INVALID_OPERATION,
                        "waitUntilIdle: Camera " + mCameraId + ": Camera cannot be idle while a repeating request is "
                        + "active");
            }
            long end = System.currentTimeMillis() + IDLE_WAIT_MS;
            while (!mIdle && mHandle != 0 && !mLost) {
                long left = end - System.currentTimeMillis();
                if (left <= 0) {
                    throw new ServiceSpecificException(ICameraService.ERROR_INVALID_OPERATION,
                            "waitUntilIdle: Camera " + mCameraId + ": Camera did not become idle in time");
                }
                try {
                    mLock.wait(left);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return;
                }
            }
        }
    }

    // Frames, from the natives' frame thread.

    /** A captured frame of request {@code number}: the host's stream bits to fill, 0 to drop it. */
    @SuppressWarnings("unused")
    private int onFrame(long number, long hostFrame, long timestamp, long exposure, long duration, int iso,
            int hostStates, float zoom, float focus) {
        int rotation = displayRotation();
        synchronized (mLock) {
            if (mHandle == 0) {
                return 0;
            }
            if (rotation != mRotation) {
                mRotation = rotation;
                nativeTurn(mHandle, transforms(mConfigured, rotation));
            }
            Pending pending = mByNumber.get(number);
            submitWaitingLocked();  // a frame that came has left the host's queue
            if (pending == null) {
                return 0;
            }
            Ready ready = new Ready();
            ready.pending = pending;
            if (pending.repeating) {
                ready.frame = mNextFrame++;
                mRepeatingLast = ready.frame;
            } else {
                ready.frame = pending.frame;
                pending.admitted = true;
                if (pending.burst != null && pending.burst == mBurst && --mBurstWaiting < BURST_AHEAD
                        && submitBurstLocked() != 0) {
                    mBurst = null;  // the host lost the camera, which onLost tells the app
                }
            }
            ready.timestamp = timestamp;
            ready.exposure = exposure;
            ready.duration = duration;
            ready.iso = iso;
            ready.hostStates = hostStates;
            ready.zoom = zoom;
            ready.focus = focus;
            ready.states = mThreeA.frame(pending.controls, hostStates);
            mCurrent = ready;
            return pending.targets;
        }
    }

    /** The frame of onFrame delivered; {@code lost} the host's stream bits that got no buffer. */
    @SuppressWarnings("unused")
    private void onDelivered(long number, int lost) {
        synchronized (mLock) {
            Ready ready = mCurrent;
            mCurrent = null;
            if (ready == null || mHandle == 0) {
                return;
            }
            ready.lost = lost;
            if (!ready.pending.repeating) {
                mByNumber.remove(number);
            }
            mReady.put(ready.frame, ready);
            deliverLocked();
        }
    }

    /**
     * The host lost the camera (iOS interrupted it, or another open took it): ERROR_CAMERA_DISCONNECTED, as an app
     * whose camera a client with priority takes hears it (onDisconnected), which closes the device.
     */
    @SuppressWarnings("unused")
    private void onLost() {
        synchronized (mLock) {
            if (mHandle == 0) {
                return;
            }
            mLost = true;
            mByNumber.clear();
            mWaiting.clear();
            mReady.clear();
            mRepeating = null;
            mBurst = null;
            mLock.notifyAll();
        }
        callback(() -> mCallbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_DISCONNECTED,
                extras(-1, 0, -1, -1)));
    }

    private CaptureResultExtras extras(int requestId, int subsequenceId, long frame, int errorStreamId) {
        // Results go out in frame number order, so every frame before this one is complete; this one is not yet.
        return new CaptureResultExtras(requestId, subsequenceId, 0, 0, frame, 1, errorStreamId, null,
                frame - 1, -1, -1, false, 0);
    }

    /**
     * The results in frame number order as far as they are there, and the idle once nothing more comes: also no frame
     * that is being drawn, whose surfaces a new session would take. Posted under the lock, so that no thread's idle
     * overtakes another's result.
     */
    private void deliverLocked() {
        while (!mReady.isEmpty() && mReady.firstKey() == mNextDelivery) {
            Ready ready = mReady.pollFirstEntry().getValue();
            mNextDelivery = ready.frame + 1;
            post(delivery(ready));
        }
        // Frame numbers that will never be delivered: those of a repeating request's frames the host dropped are
        // never given, so only the reserved ones can be outstanding.
        boolean singles = false;
        for (Pending pending : mByNumber.values()) {
            singles |= !pending.repeating;
        }
        if (!mIdle && mRepeating == null && mBurst == null && !singles && mCurrent == null && mReady.isEmpty()) {
            mIdle = true;
            mLock.notifyAll();
            post(() -> {
                try {
                    mCallbacks.onDeviceIdle();
                } catch (RemoteException | RuntimeException e) {
                    Log.w(TAG, "camera " + mCameraId + ": onDeviceIdle threw", e);
                }
            });
        }
    }

    private Runnable delivery(Ready ready) {
        Pending pending = ready.pending;
        if (ready.failed) {
            CaptureResultExtras extras = extras(pending.requestId, pending.subsequenceId, ready.frame, -1);
            return () -> {
                try {
                    mCallbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_REQUEST, extras);
                } catch (RemoteException | RuntimeException e) {
                    Log.w(TAG, "camera " + mCameraId + ": onDeviceError threw", e);
                }
            };
        }
        CaptureResultExtras extras = extras(pending.requestId, pending.subsequenceId, ready.frame, -1);
        CameraMetadataNative result = result(ready);
        List<CaptureResultExtras> lostBuffers = new ArrayList<>();
        for (Stream stream : mConfigured) {
            if (stream.hostIndex >= 0 && (ready.lost & (1 << stream.hostIndex)) != 0) {
                lostBuffers.add(extras(pending.requestId, pending.subsequenceId, ready.frame, stream.id));
            }
        }
        long timestamp = ready.timestamp;
        return () -> {
            try {
                mCallbacks.onCaptureStarted(extras, timestamp);
                for (CaptureResultExtras lost : lostBuffers) {
                    mCallbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_BUFFER, lost);
                }
                mCallbacks.onResultReceived(result, extras, new PhysicalCaptureResultInfo[0]);
            } catch (RemoteException | RuntimeException e) {
                Log.w(TAG, "camera " + mCameraId + ": a capture callback threw", e);
            }
        };
    }

    /** The frame's result: its request's settings, as applied, and what the frame reports. */
    private CameraMetadataNative result(Ready ready) {
        CameraMetadataNative result = ready.pending.request.getNativeCopy();
        ThreeA.Controls controls = ready.pending.controls;
        result.set(CaptureResult.CONTROL_AF_MODE, controls.afMode);
        result.set(CaptureResult.CONTROL_AE_MODE, controls.aeMode);
        result.set(CaptureResult.CONTROL_AWB_MODE, controls.awbMode);
        result.set(CaptureResult.SENSOR_TIMESTAMP, ready.timestamp);
        result.set(CaptureResult.SENSOR_EXPOSURE_TIME, ready.exposure);
        result.set(CaptureResult.SENSOR_FRAME_DURATION, ready.duration);
        result.set(CaptureResult.SENSOR_SENSITIVITY, ready.iso);
        result.set(CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW, mLongestReadout);
        result.set(CaptureResult.CONTROL_AF_STATE, ready.states.af);
        result.set(CaptureResult.CONTROL_AE_STATE, ready.states.ae);
        result.set(CaptureResult.CONTROL_AWB_STATE, ready.states.awb);
        result.set(CaptureResult.LENS_STATE, (ready.hostStates & ThreeA.HOST_FOCUSING) != 0 ? 1 : 0);
        result.set(CaptureResult.LENS_FOCUS_DISTANCE, ready.focus);
        boolean flash = Boolean.TRUE.equals(mCharacteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
        int flashState = !flash ? CaptureResult.FLASH_STATE_UNAVAILABLE
                : (ready.hostStates & 16) != 0 ? CaptureResult.FLASH_STATE_FIRED
                : (ready.hostStates & 32) != 0 ? CaptureResult.FLASH_STATE_READY : CaptureResult.FLASH_STATE_CHARGING;
        result.set(CaptureResult.FLASH_STATE, flashState);
        // What was cropped, in the coordinates of the request: a crop region's zoom as the region, beside a ratio of 1.
        boolean byCrop = ready.pending.zoomByCrop;
        int width = byCrop ? Math.round(mArray.width() / ready.zoom) : mArray.width();
        int height = byCrop ? Math.round(mArray.height() / ready.zoom) : mArray.height();
        int left = (mArray.width() - width) / 2;
        int top = (mArray.height() - height) / 2;
        result.set(CaptureResult.SCALER_CROP_REGION, new Rect(left, top, left + width, top + height));
        result.set(CaptureResult.CONTROL_ZOOM_RATIO, byCrop ? 1f : ready.zoom);
        result.set(CaptureResult.REQUEST_PIPELINE_DEPTH, (byte) 2);
        result.set(CaptureResult.STATISTICS_SCENE_FLICKER, CaptureResult.STATISTICS_SCENE_FLICKER_NONE);
        return result;
    }

    // The end.

    @Override
    public void disconnect() {
        close(false);
    }

    /** Closes the device; {@code evicted}: another open took the camera (ERROR_CAMERA_DISCONNECTED). */
    void close(boolean evicted) {
        long handle;
        boolean lost;
        synchronized (mLock) {
            handle = mHandle;
            lost = mLost;
            mHandle = 0;
            mByNumber.clear();
            mWaiting.clear();
            mReady.clear();
            mRepeating = null;
            mBurst = null;
            mLock.notifyAll();
        }
        if (handle == 0) {
            return;
        }
        nativeClose(handle);
        mService.closed(mIndex, this);
        if (evicted && !lost) {
            callback(() -> mCallbacks.onDeviceError(ICameraDeviceCallbacks.ERROR_CAMERA_DISCONNECTED,
                    extras(-1, 0, -1, -1)));
        }
        mCallbackThread.shutdown();
    }
}
