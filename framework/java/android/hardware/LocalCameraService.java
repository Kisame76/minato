/*
 * The camera service (ADR-0073 decision 5): cameraserver's ICameraService, local in the app's process, which
 * ServiceManager's table gives as "media.camera" and AOSP's CameraManager asks. Its cameras are the host's (the
 * camera call, guest_interface.h): "0", "1"... in the host's order, each there from the start, none concurrent, no
 * vendor tags. A camera's characteristics are built by the natives from its facts as a LIMITED device lists them
 * (camera_characteristics.cpp); without the app's CAMERA grant the keys that need it are left out, as cameraservice
 * leaves them out for such a client [read: CameraService.cpp at android-15.0.0_r1]. An ID that is not a camera is
 * refused with cameraservice's ILLEGAL_ARGUMENT and its message. The torch of a camera with a flash unit
 * (setTorchMode, the camera call's TORCH): its status goes to every listener on a thread of their own, as
 * cameraservice's oneway calls arrive (and so does the camera's own: NOT_AVAILABLE once a device holds it, PRESENT
 * after its close, each after the torch's): AVAILABLE_OFF for each such camera once a listener is added, AVAILABLE_ON
 * or AVAILABLE_OFF at a change, NOT_AVAILABLE while a device holds the camera (a torch that was on goes off before the
 * device opens) and AVAILABLE_OFF after its close. Every other call is AIDL's Default answer. Not under
 * com.android.minato, whose classes tools/framework-host-check.sh compiles on the host without android.*.
 */
package android.hardware;

import android.app.ActivityThread;
import android.app.Application;
import android.content.pm.PackageManager;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.ICameraDeviceCallbacks;
import android.hardware.camera2.ICameraDeviceUser;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.utils.ConcurrentCameraIdCombination;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.os.ServiceSpecificException;

import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class LocalCameraService extends ICameraService.Default {
    private static final int EACCES = 13, EBUSY = 16, ENODEV = 19;

    private final Binder mBinder = new Binder();
    /** The open devices by camera index. */
    private final java.util.Map<Integer, LocalCameraDevice> mOpen = new java.util.HashMap<>();
    /** The listeners of addListener. */
    private final List<ICameraServiceListener> mListeners = new CopyOnWriteArrayList<>();
    /** The torch statuses (ICameraServiceListener.TORCH_STATUS_*) by camera index; AVAILABLE_OFF when not here. */
    private final java.util.Map<Integer, Integer> mTorch = new java.util.HashMap<>();
    /** The listeners' thread, made at the first status to tell. */
    private ExecutorService mNotifier;

    private LocalCameraService() {
        mBinder.attachInterface(this, ICameraService.Stub.DESCRIPTOR);
    }

    /** ServiceManager's maker for "media.camera": the Binder that carries a new service. */
    public static IBinder newBinder() {
        return new LocalCameraService().asBinder();
    }

    @Override
    public IBinder asBinder() {
        return mBinder;
    }

    /** The host's cameras (0 without them). */
    private static native int nativeCount();

    /** Camera {@code index}'s characteristics as a compact camera_metadata buffer, or null when its facts fail. */
    private static native byte[] nativeCharacteristics(int index, boolean granted);

    /** The camera call's TORCH: 0 once camera {@code index}'s torch is on or off, else the call's -errno. */
    private static native int nativeTorch(int index, boolean on);

    /** The camera's index for an ID of ours ("0", "1"...), or -1. */
    static int indexOf(String cameraId) {
        if (cameraId == null || cameraId.isEmpty() || cameraId.length() > 3) {
            return -1;
        }
        for (int at = 0; at < cameraId.length(); at++) {
            if (!Character.isDigit(cameraId.charAt(at)) || (at == 0 && cameraId.charAt(0) == '0'
                    && cameraId.length() > 1)) {
                return -1;
            }
        }
        int index = Integer.parseInt(cameraId);
        return index < nativeCount() ? index : -1;
    }

    /** Whether the app holds CAMERA, as cameraservice checks its client's permission. */
    static boolean cameraGranted() {
        Application app = ActivityThread.currentApplication();
        return app != null && app.checkSelfPermission(android.Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED;
    }

    private static volatile Set<String> sFeatures;

    /**
     * The camera features the host's cameras give (SystemFeatures.CAMERA), as Android's camera HAL declares them: a
     * back camera, any camera, a front one, the back camera's autofocus and its flash. Read once per process.
     */
    public static Set<String> features() {
        Set<String> features = sFeatures;
        if (features != null) {
            return features;
        }
        Set<String> found = new HashSet<>();
        for (int index = 0; index < nativeCount(); index++) {
            byte[] bytes = nativeCharacteristics(index, false);
            if (bytes == null) {
                continue;
            }
            CameraCharacteristics characteristics = new CameraCharacteristics(metadata(bytes));
            found.add("android.hardware.camera.any");
            Integer facing = characteristics.get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraMetadata.LENS_FACING_FRONT) {
                found.add("android.hardware.camera.front");
            } else if (facing != null && facing == CameraMetadata.LENS_FACING_BACK) {
                found.add("android.hardware.camera");
                int[] modes = characteristics.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
                if (modes != null && (modes.length > 1 || (modes.length == 1 && modes[0] != 0))) {
                    found.add("android.hardware.camera.autofocus");
                }
                if (Boolean.TRUE.equals(characteristics.get(CameraCharacteristics.FLASH_INFO_AVAILABLE))) {
                    found.add("android.hardware.camera.flash");
                }
            }
        }
        features = Collections.unmodifiableSet(found);
        sFeatures = features;
        return features;
    }

    private static volatile boolean[] sFlashUnits;

    /** Which cameras have a flash unit (FLASH_INFO_AVAILABLE), by index. Read once per process. */
    static boolean[] flashUnits() {
        boolean[] units = sFlashUnits;
        if (units != null) {
            return units;
        }
        units = new boolean[nativeCount()];
        for (int index = 0; index < units.length; index++) {
            byte[] bytes = nativeCharacteristics(index, false);
            units[index] = bytes != null && Boolean.TRUE.equals(
                    new CameraCharacteristics(metadata(bytes)).get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
        }
        sFlashUnits = units;
        return units;
    }

    /** A camera_metadata buffer in through the metadata's parcel form, one byte array of it (its natives). */
    static CameraMetadataNative metadata(byte[] bytes) {
        Parcel parcel = Parcel.obtain();
        try {
            parcel.writeByteArray(bytes);
            parcel.setDataPosition(0);
            return CameraMetadataNative.CREATOR.createFromParcel(parcel);
        } finally {
            parcel.recycle();
        }
    }

    @Override
    public int getNumberOfCameras(int type, int deviceId, int devicePolicy) {
        return nativeCount();
    }

    @Override
    public CameraStatus[] addListener(ICameraServiceListener listener) {
        CameraStatus[] statuses = new CameraStatus[nativeCount()];
        for (int index = 0; index < statuses.length; index++) {
            CameraStatus status = new CameraStatus();
            status.cameraId = Integer.toString(index);
            status.status = cameraStatus(index);
            status.unavailablePhysicalCameras = new String[0];
            status.clientPackage = "";
            status.deviceId = 0;
            statuses[index] = status;
        }
        if (listener != null) {
            mListeners.add(listener);
            // cameraservice sends its torch map to a new listener at once: each camera with a flash unit.
            boolean[] flash = flashUnits();
            for (int index = 0; index < flash.length; index++) {
                if (flash[index]) {
                    tellTorch(listener, torchStatus(index), index);
                }
            }
        }
        return statuses;
    }

    @Override
    public void removeListener(ICameraServiceListener listener) {
        mListeners.remove(listener);
    }

    @Override
    public void setTorchMode(String cameraId, boolean enabled, IBinder clientBinder, int deviceId,
            int devicePolicy) {
        int index = indexOf(cameraId);
        if (index < 0) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "setTorchMode:2996: Camera ID \"" + cameraId
                    + "\" is a not valid camera ID");
        }
        if (!flashUnits()[index]) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "setTorchMode: Camera \"" + cameraId
                    + "\" does not have a flash unit");
        }
        int answer;
        synchronized (mTorch) {
            answer = torchStatus(index) == ICameraServiceListener.TORCH_STATUS_NOT_AVAILABLE
                    ? -EBUSY : nativeTorch(index, enabled);
            if (answer == 0) {
                mTorch.put(index, enabled ? ICameraServiceListener.TORCH_STATUS_AVAILABLE_ON
                        : ICameraServiceListener.TORCH_STATUS_AVAILABLE_OFF);
            }
        }
        if (answer == -EBUSY) {
            throw new ServiceSpecificException(ERROR_CAMERA_IN_USE, "setTorchMode: Torch for camera \""
                    + cameraId + "\" is not available due to an existing camera user");
        } else if (answer == -ENODEV) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "setTorchMode: Camera \"" + cameraId
                    + "\" does not have a flash unit");
        } else if (answer != 0) {
            throw new ServiceSpecificException(ERROR_INVALID_OPERATION, "setTorchMode: Camera \"" + cameraId
                    + "\": the host could not set its torch (" + answer + ")");
        }
        tellAll(index, enabled ? ICameraServiceListener.TORCH_STATUS_AVAILABLE_ON
                : ICameraServiceListener.TORCH_STATUS_AVAILABLE_OFF);
    }

    /** Camera {@code index}'s torch status. */
    private int torchStatus(int index) {
        synchronized (mTorch) {
            Integer status = mTorch.get(index);
            return status != null ? status : ICameraServiceListener.TORCH_STATUS_AVAILABLE_OFF;
        }
    }

    /** A camera's torch status changes: every listener hears it, once the camera has a flash unit. */
    private void torchChanged(int index, int status) {
        boolean[] flash = flashUnits();
        if (index >= flash.length || !flash[index]) {
            return;
        }
        synchronized (mTorch) {
            mTorch.put(index, status);
        }
        tellAll(index, status);
    }

    private void tellAll(int index, int status) {
        for (ICameraServiceListener listener : mListeners) {
            tellTorch(listener, status, index);
        }
    }

    private void tellTorch(ICameraServiceListener listener, int status, int index) {
        tell(() -> listener.onTorchStatusChanged(status, Integer.toString(index), 0));
    }

    private interface Call {
        void run() throws android.os.RemoteException;
    }

    /**
     * Tells one listener something on the listeners' thread, after the call that caused it, as cameraservice's
     * oneway calls arrive, and never under a lock of this service's (CameraManager's listener takes its own).
     */
    private void tell(Call call) {
        notifier().execute(() -> {
            try {
                call.run();
            } catch (android.os.RemoteException e) {
                // A listener in this process does not throw it.
            }
        });
    }

    private synchronized ExecutorService notifier() {
        if (mNotifier == null) {
            mNotifier = Executors.newSingleThreadExecutor(runnable -> {
                Thread thread = new Thread(runnable, "CameraServiceListeners");
                thread.setDaemon(true);
                return thread;
            });
        }
        return mNotifier;
    }

    @Override
    public ConcurrentCameraIdCombination[] getConcurrentCameraIds() {
        return new ConcurrentCameraIdCombination[0];
    }

    @Override
    public CameraMetadataNative getCameraCharacteristics(String cameraId, int targetSdkVersion,
            int rotationOverride, int deviceId, int devicePolicy) {
        int index = indexOf(cameraId);
        byte[] bytes = index < 0 ? null : nativeCharacteristics(index, cameraGranted());
        if (bytes == null) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "getCameraCharacteristics:1329: Unable to "
                    + "retrieve camera characteristics for unknown device " + cameraId
                    + ": No such file or directory (-2)");
        }
        return metadata(bytes);
    }

    @Override
    public ICameraDeviceUser connectDevice(ICameraDeviceCallbacks callbacks, String cameraId,
            String opPackageName, String featureId, int clientUid, int oomScoreOffset, int targetSdkVersion,
            int rotationOverride, int deviceId, int devicePolicy) {
        if (!cameraGranted()) {
            // cameraservice's validateClientPermissionsLocked, which CameraManager turns into a SecurityException.
            throw new ServiceSpecificException(ERROR_PERMISSION_DENIED,
                    "validateClientPermissionsLocked:1789: Caller \"" + opPackageName + "\" (PID " + Process.myPid()
                    + ", UID " + Process.myUid() + ") cannot open camera \"" + cameraId
                    + "\" without camera permission");
        }
        int index = indexOf(cameraId);
        if (index < 0) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "connectDevice: Camera \"" + cameraId
                    + "\" is not available");
        }
        // One client per camera, the newer one first, as cameraservice evicts an app's older client of a camera.
        LocalCameraDevice older;
        synchronized (mOpen) {
            older = mOpen.get(index);
        }
        if (older != null) {
            older.close(true);
        }
        LocalCameraDevice device = new LocalCameraDevice(this, index, cameraId, callbacks,
                getCameraCharacteristics(cameraId, targetSdkVersion, rotationOverride, deviceId, devicePolicy));
        // cameraservice turns a camera's torch off before a device opens it. The host's open does it too (for every
        // opener, the legacy Camera's as well); here first, so that the status is right when the open fails.
        boolean torchWasOn;
        synchronized (mTorch) {
            torchWasOn = torchStatus(index) == ICameraServiceListener.TORCH_STATUS_AVAILABLE_ON
                    && nativeTorch(index, false) == 0;
        }
        int opened = device.open();
        if (opened != 0 && torchWasOn) {
            torchChanged(index, ICameraServiceListener.TORCH_STATUS_AVAILABLE_OFF);
        }
        if (opened == -EACCES) {
            throw new ServiceSpecificException(ERROR_PERMISSION_DENIED, "connectDevice: Camera \"" + cameraId
                    + "\": the camera is not allowed for this app");
        } else if (opened == -EBUSY) {
            throw new ServiceSpecificException(ERROR_CAMERA_IN_USE, "connectDevice: Camera \"" + cameraId
                    + "\" is already open");
        } else if (opened != 0) {
            throw new ServiceSpecificException(ERROR_DISCONNECTED, "connectDevice: Camera \"" + cameraId
                    + "\": the host could not open it (" + opened + ")");
        }
        synchronized (mOpen) {
            mOpen.put(index, device);
        }
        torchChanged(index, ICameraServiceListener.TORCH_STATUS_NOT_AVAILABLE);
        statusChanged(index, ICameraServiceListener.STATUS_NOT_AVAILABLE);
        return device;
    }

    /** A device's close: the camera is no longer its, and its torch is available again (off, as the close left it). */
    void closed(int index, LocalCameraDevice device) {
        boolean was;
        synchronized (mOpen) {
            was = mOpen.remove(index, device);
        }
        if (was) {
            torchChanged(index, ICameraServiceListener.TORCH_STATUS_AVAILABLE_OFF);
            statusChanged(index, ICameraServiceListener.STATUS_PRESENT);
        }
    }

    /** Camera {@code index}'s status: NOT_AVAILABLE while a device holds it. */
    private int cameraStatus(int index) {
        synchronized (mOpen) {
            return mOpen.containsKey(index) ? ICameraServiceListener.STATUS_NOT_AVAILABLE
                    : ICameraServiceListener.STATUS_PRESENT;
        }
    }

    /** A camera's status changes: every listener hears it, after its torch's, as cameraservice tells them. */
    private void statusChanged(int index, int status) {
        for (ICameraServiceListener listener : mListeners) {
            tell(() -> listener.onStatusChanged(status, Integer.toString(index), 0));
        }
    }

    @Override
    public CameraMetadataNative createDefaultRequest(String cameraId, int templateId, int deviceId,
            int devicePolicy) {
        int index = indexOf(cameraId);
        byte[] bytes = index < 0 ? null : LocalCameraDevice.nativeDefaultRequest(index, templateId);
        if (bytes == null) {
            throw new ServiceSpecificException(ERROR_ILLEGAL_ARGUMENT, "createDefaultRequest: Camera \""
                    + cameraId + "\": Template ID " + templateId + " is invalid or not supported");
        }
        return metadata(bytes);
    }

    @Override
    public boolean supportsCameraApi(String cameraId, int apiVersion) {
        return indexOf(cameraId) >= 0 && (apiVersion == API_VERSION_1 || apiVersion == API_VERSION_2);
    }

    @Override
    public boolean isHiddenPhysicalCamera(String cameraId) {
        return false;
    }
}
