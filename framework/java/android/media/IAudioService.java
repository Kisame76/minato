/*
 * The audio service's binder interface as framework.jar's code calls it: of AOSP's IAudioService.aidl at
 * android-15.0.0_r1, only the members a taken file names, in AIDL's shape (DESCRIPTOR, a Stub with asInterface), so
 * that its Stub and the local service (LocalAudioService) are real classes. AOSP's interface has some 320 members
 * over 53 types that Minato does not take. The callers: LoudnessCodecDispatcher (its seven loudness calls),
 * Spatializer (its 31), AudioManager.getAudioDevicesForAttributes, the legacy Camera (whether the shutter sound is
 * forced) and PlayerBase, whose patch never asks for the service.
 */
package android.media;

import android.os.Binder;
import android.os.IBinder;
import android.os.IInterface;
import android.os.PersistableBundle;
import android.os.RemoteException;

import java.util.List;

/** @hide */
public interface IAudioService extends IInterface {
    String DESCRIPTOR = "android.media.IAudioService";

    boolean isCameraSoundForced() throws RemoteException;

    // PlayerBase's, which its patch never calls (playerbase-without-audio-service).
    int trackPlayer(PlayerBase.PlayerIdCard pic) throws RemoteException;

    void playerAttributes(int piid, AudioAttributes attr) throws RemoteException;

    void playerSessionId(int piid, int sessionId) throws RemoteException;

    void playerEvent(int piid, int event, int eventValue) throws RemoteException;

    void releasePlayer(int piid) throws RemoteException;

    // LoudnessCodecDispatcher's.
    void registerLoudnessCodecUpdatesDispatcher(ILoudnessCodecUpdatesDispatcher dispatcher) throws RemoteException;

    void unregisterLoudnessCodecUpdatesDispatcher(ILoudnessCodecUpdatesDispatcher dispatcher) throws RemoteException;

    void startLoudnessCodecUpdates(int sessionId) throws RemoteException;

    void stopLoudnessCodecUpdates(int sessionId) throws RemoteException;

    void addLoudnessCodecInfo(int sessionId, int mediaCodecHash, LoudnessCodecInfo codecInfo) throws RemoteException;

    void removeLoudnessCodecInfo(int sessionId, LoudnessCodecInfo codecInfo) throws RemoteException;

    PersistableBundle getLoudnessParams(LoudnessCodecInfo codecInfo) throws RemoteException;

    // AudioManager.getAudioDevicesForAttributes'.
    List<AudioDeviceAttributes> getDevicesForAttributesUnprotected(AudioAttributes attributes) throws RemoteException;

    // Spatializer's.
    boolean isSpatializerEnabled() throws RemoteException;

    boolean isSpatializerAvailable() throws RemoteException;

    boolean isSpatializerAvailableForDevice(AudioDeviceAttributes device) throws RemoteException;

    boolean hasHeadTracker(AudioDeviceAttributes device) throws RemoteException;

    void setHeadTrackerEnabled(boolean enabled, AudioDeviceAttributes device) throws RemoteException;

    boolean isHeadTrackerEnabled(AudioDeviceAttributes device) throws RemoteException;

    boolean isHeadTrackerAvailable() throws RemoteException;

    void registerSpatializerHeadTrackerAvailableCallback(ISpatializerHeadTrackerAvailableCallback cb, boolean register)
            throws RemoteException;

    void setSpatializerEnabled(boolean enabled) throws RemoteException;

    boolean canBeSpatialized(AudioAttributes aa, AudioFormat af) throws RemoteException;

    void registerSpatializerCallback(ISpatializerCallback cb) throws RemoteException;

    void unregisterSpatializerCallback(ISpatializerCallback cb) throws RemoteException;

    void registerSpatializerHeadTrackingCallback(ISpatializerHeadTrackingModeCallback cb) throws RemoteException;

    void unregisterSpatializerHeadTrackingCallback(ISpatializerHeadTrackingModeCallback cb) throws RemoteException;

    void registerHeadToSoundstagePoseCallback(ISpatializerHeadToSoundStagePoseCallback cb) throws RemoteException;

    void unregisterHeadToSoundstagePoseCallback(ISpatializerHeadToSoundStagePoseCallback cb) throws RemoteException;

    List<AudioDeviceAttributes> getSpatializerCompatibleAudioDevices() throws RemoteException;

    void addSpatializerCompatibleAudioDevice(AudioDeviceAttributes ada) throws RemoteException;

    void removeSpatializerCompatibleAudioDevice(AudioDeviceAttributes ada) throws RemoteException;

    void setDesiredHeadTrackingMode(int mode) throws RemoteException;

    int getDesiredHeadTrackingMode() throws RemoteException;

    int[] getSupportedHeadTrackingModes() throws RemoteException;

    int getActualHeadTrackingMode() throws RemoteException;

    void setSpatializerGlobalTransform(float[] transform) throws RemoteException;

    void recenterHeadTracker() throws RemoteException;

    void setSpatializerParameter(int key, byte[] value) throws RemoteException;

    void getSpatializerParameter(int key, byte[] value) throws RemoteException;

    int getSpatializerOutput() throws RemoteException;

    void registerSpatializerOutputCallback(ISpatializerOutputCallback cb) throws RemoteException;

    void unregisterSpatializerOutputCallback(ISpatializerOutputCallback cb) throws RemoteException;

    int getSpatializerImmersiveAudioLevel() throws RemoteException;

    /** The local side, as AIDL's: a Binder that carries the interface. */
    abstract class Stub extends Binder implements IAudioService {
        protected Stub() {
            attachInterface(this, DESCRIPTOR);
        }

        /** The interface a binder carries, null for null or a binder of another interface. */
        public static IAudioService asInterface(IBinder obj) {
            if (obj == null) {
                return null;
            }
            IInterface local = obj.queryLocalInterface(DESCRIPTOR);
            return local instanceof IAudioService ? (IAudioService) local : null;
        }

        @Override
        public IBinder asBinder() {
            return this;
        }
    }
}
