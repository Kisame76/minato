/*
 * The Java side of the NDK's camera (ADR-0073 decision 7, step f): AOSP's libcamera2ndk is a client of cameraserver's
 * ICameraService over binder; Minato's (camera_ndk.h in libandroid_runtime) is one of the local service's
 * (LocalCameraService), the one that camera2's Java asks, so that both see the same cameras, one holder at a time.
 * The static functions are the manager's; an object is one open camera. The natives do the NDK's bookkeeping
 * (sessions, sequences, callbacks); here are only the service's calls, whose ServiceSpecificException the natives turn
 * into the NDK's status, and the service's callbacks on their way in. A long named device or manager is the natives'
 * key for the object that listens; one named buffer is a camera_metadata buffer that holds during the call, and one
 * named slot is where a copy of a buffer goes.
 */
package android.hardware;

import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.impl.CaptureResultExtras;
import android.hardware.camera2.impl.PhysicalCaptureResultInfo;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.utils.SubmitInfo;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.ServiceSpecificException;
import android.view.Surface;

import dalvik.system.VMRuntime;

import java.lang.ref.Reference;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

final class NdkCamera {
    private static final Map<Long, ICameraServiceListener> sListeners = new HashMap<>();

    private final long mDevice;
    private final String mCameraId;
    private final Map<Integer, Surface> mSurfaces = new HashMap<>();
    private ICameraDeviceUser mUser;

    private NdkCamera(String cameraId, long device) {
        mCameraId = cameraId;
        mDevice = device;
    }

    private static native void nativeStatus(long manager, String cameraId, int status);

    /** A copy of a CameraMetadataNative's buffer (its getMetadataPtr) into the slot. */
    private static native void nativeTake(long metadata, long slot);

    /** A copy of the buffer into a CameraMetadataNative (its getMetadataPtr). */
    private static native void nativeGive(long buffer, long metadata);

    private static native void nativeError(long device, int error, int requestId, int subsequenceId, long frame,
            int streamId);

    private static native void nativeIdle(long device);

    private static native void nativeStarted(long device, int requestId, int subsequenceId, long frame,
            long lastCompleted, long timestamp);

    private static native void nativeResult(long device, int requestId, int subsequenceId, long frame, long metadata);

    private static native void nativePrepared(long device, int streamId);

    private static native void nativeRepeatingError(long device, long lastFrame, int requestId);

    private static ICameraService service() {
        ICameraService service = ICameraService.Stub.asInterface(ServiceManager.getService("media.camera"));
        if (service == null) {
            throw new ServiceSpecificException(ICameraService.ERROR_DISCONNECTED, "no camera service");
        }
        return service;
    }

    private static int targetSdk() {
        return VMRuntime.getRuntime().getTargetSdkVersion();
    }

    // The manager.

    /** The cameras' statuses now; each change after them goes to the manager's nativeStatus. */
    @SuppressWarnings("unused")
    private static CameraStatus[] listen(long manager) throws RemoteException {
        ICameraServiceListener listener = new ICameraServiceListener.Default() {
            @Override
            public void onStatusChanged(int status, String cameraId, int deviceId) {
                nativeStatus(manager, cameraId, status);
            }
        };
        synchronized (sListeners) {
            sListeners.put(manager, listener);
        }
        return service().addListener(listener);
    }

    @SuppressWarnings("unused")
    private static void stopListening(long manager) throws RemoteException {
        ICameraServiceListener listener;
        synchronized (sListeners) {
            listener = sListeners.remove(manager);
        }
        if (listener != null) {
            service().removeListener(listener);
        }
    }

    @SuppressWarnings("unused")
    private static void characteristics(String cameraId, long slot) throws RemoteException {
        take(service().getCameraCharacteristics(cameraId, targetSdk(), ICameraService.ROTATION_OVERRIDE_NONE, 0, 0),
                slot);
    }

    private static void take(CameraMetadataNative metadata, long slot) {
        nativeTake(metadata.getMetadataPtr(), slot);
        Reference.reachabilityFence(metadata);
    }

    private static CameraMetadataNative give(long buffer) {
        CameraMetadataNative metadata = new CameraMetadataNative();
        nativeGive(buffer, metadata.getMetadataPtr());
        return metadata;
    }

    // An open camera.

    @SuppressWarnings("unused")
    private static NdkCamera open(String cameraId, long device) throws RemoteException {
        NdkCamera camera = new NdkCamera(cameraId, device);
        camera.mUser = service().connectDevice(camera.new Callbacks(), cameraId, "", null,
                ICameraService.USE_CALLING_UID, 0, targetSdk(), ICameraService.ROTATION_OVERRIDE_NONE, 0, 0);
        return camera;
    }

    @SuppressWarnings("unused")
    private void defaultRequest(int template, long slot) throws RemoteException {
        take(mUser.createDefaultRequest(template), slot);
    }

    @SuppressWarnings("unused")
    private void beginConfigure() throws RemoteException {
        mUser.beginConfigure();
    }

    /** A stream into the surface, which is this object's from here on. */
    @SuppressWarnings("unused")
    private int createStream(Surface surface) throws RemoteException {
        int stream;
        try {
            stream = mUser.createStream(new OutputConfiguration(surface));
        } catch (RemoteException | RuntimeException e) {
            surface.release();
            throw e;
        }
        mSurfaces.put(stream, surface);
        return stream;
    }

    @SuppressWarnings("unused")
    private void deleteStream(int stream) throws RemoteException {
        mUser.deleteStream(stream);
        Surface surface = mSurfaces.remove(stream);
        if (surface != null) {
            surface.release();
        }
    }

    @SuppressWarnings("unused")
    private void endConfigure(long parameters) throws RemoteException {
        mUser.endConfigure(ICameraDeviceUser.NORMAL_MODE,
                parameters != 0 ? give(parameters) : new CameraMetadataNative(), System.currentTimeMillis());
    }

    /** Whether the camera takes a session with these outputs; the surfaces are released. */
    @SuppressWarnings("unused")
    private boolean isSupported(Surface[] surfaces) throws RemoteException {
        try {
            List<OutputConfiguration> outputs = new ArrayList<>();
            for (Surface surface : surfaces) {
                outputs.add(new OutputConfiguration(surface));
            }
            return mUser.isSessionConfigurationSupported(
                    new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs));
        } finally {
            for (Surface surface : surfaces) {
                surface.release();
            }
        }
    }

    /** One submission, a request per buffer with its target streams: the sequence's ID and its last frame number. */
    @SuppressWarnings("unused")
    private long[] submit(long[] buffers, int[][] streams, boolean repeating) throws RemoteException {
        CaptureRequest[] requests = new CaptureRequest[buffers.length];
        for (int index = 0; index < buffers.length; index++) {
            CaptureRequest.Builder builder = new CaptureRequest.Builder(give(buffers[index]), false,
                    CameraCaptureSession.SESSION_ID_NONE, mCameraId, null);
            for (int stream : streams[index]) {
                builder.addTarget(mSurfaces.get(stream));
            }
            requests[index] = builder.build();
        }
        SubmitInfo info = mUser.submitRequestList(requests, repeating);
        return new long[] {info.getRequestId(), info.getLastFrameNumber()};
    }

    @SuppressWarnings("unused")
    private long cancel(int requestId) throws RemoteException {
        return mUser.cancelRequest(requestId);
    }

    @SuppressWarnings("unused")
    private long flush() throws RemoteException {
        return mUser.flush();
    }

    @SuppressWarnings("unused")
    private void waitUntilIdle() throws RemoteException {
        mUser.waitUntilIdle();
    }

    @SuppressWarnings("unused")
    private void prepare(int stream) throws RemoteException {
        mUser.prepare(stream);
    }

    @SuppressWarnings("unused")
    private void disconnect() throws RemoteException {
        mUser.disconnect();
        for (Surface surface : mSurfaces.values()) {
            surface.release();
        }
        mSurfaces.clear();
    }

    private final class Callbacks extends ICameraDeviceCallbacks.Default {
        @Override
        public void onDeviceError(int errorCode, CaptureResultExtras extras) {
            nativeError(mDevice, errorCode, extras.getRequestId(), extras.getSubsequenceId(),
                    extras.getFrameNumber(), extras.getErrorStreamId());
        }

        @Override
        public void onDeviceIdle() {
            nativeIdle(mDevice);
        }

        @Override
        public void onCaptureStarted(CaptureResultExtras extras, long timestamp) {
            nativeStarted(mDevice, extras.getRequestId(), extras.getSubsequenceId(), extras.getFrameNumber(),
                    extras.getLastCompletedRegularFrameNumber(), timestamp);
        }

        @Override
        public void onResultReceived(CameraMetadataNative result, CaptureResultExtras extras,
                PhysicalCaptureResultInfo[] physicalResults) {
            nativeResult(mDevice, extras.getRequestId(), extras.getSubsequenceId(), extras.getFrameNumber(),
                    result.getMetadataPtr());
            Reference.reachabilityFence(result);
        }

        @Override
        public void onPrepared(int streamId) {
            nativePrepared(mDevice, streamId);
        }

        @Override
        public void onRepeatingRequestError(long lastFrameNumber, int repeatingRequestId) {
            nativeRepeatingError(mDevice, lastFrameNumber, repeatingRequestId);
        }
    }
}
