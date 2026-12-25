/*
 * The audio service of the app's process: the IAudioService that ServiceManager's table gives as "audio" and
 * AudioManager.getService returns. It answers what framework.jar asks of it as Android 15's AudioService answers a
 * phone whose media plays on its built-in speaker, the only output Minato reports:
 * - loudness (LoudnessCodecHelper at android-15.0.0_r1): a speaker without the SPL range property is a small one
 *   (SPL_RANGE_SMALL, the phone's default), so an AAC codec's parameters are a target reference level of 64 and, for
 *   MPEG-4 metadata, heavy compression on (MPEG-D: DRC effect type 3); a codec added to a started session gets them
 *   at once through the session's dispatchers, one way, as the helper's first update for a session with no playback
 *   configuration [verified: loudness-codec-test on the AVD];
 * - the spatializer (AudioService and SpatializerHelper): Minato has no spatializer effect, so its immersive level is
 *   NONE, it is neither available nor enabled, nothing can be spatialized, there is no head tracker, its listeners
 *   are kept by Spatializer and never told of a change, and the calls that need MODIFY_DEFAULT_AUDIO_EFFECTS, which
 *   an app never holds, throw SecurityException as AudioService's enforcement does [verified: audio-capabilities-test
 *   on the AVD, an emulator whose audio HAL has no spatializer either];
 * - media goes to the built-in speaker, getDevices' one output (getDevicesForAttributesUnprotected);
 * - the camera's shutter sound is not forced (config_camera_sound_forced is false);
 * - players are not tracked: PlayerBase's patch never asks.
 */
package android.media;

import android.Manifest;
import android.os.IBinder;
import android.os.PersistableBundle;
import android.os.RemoteException;
import android.util.Log;

import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** @hide */
public final class LocalAudioService extends IAudioService.Stub {
    private static final String TAG = "LocalAudioService";
    private static final String ACCESS_DENIED = "Access denied, requires: ";
    /** AudioPlaybackConfiguration.PLAYER_PIID_INVALID. */
    private static final int PLAYER_PIID_INVALID = -1;

    private final List<ILoudnessCodecUpdatesDispatcher> mDispatchers = new CopyOnWriteArrayList<>();
    /** The started sessions and the codec infos added to each, under the map's lock. */
    private final Map<Integer, Set<LoudnessCodecInfo>> mStarted = new HashMap<>();
    /** One-way calls to the dispatchers, as a binder's oneway calls arrive: after the caller's call returned. */
    private final ExecutorService mOneway = Executors.newSingleThreadExecutor(runnable -> {
        Thread thread = new Thread(runnable, "LocalAudioService");
        thread.setDaemon(true);
        return thread;
    });

    private LocalAudioService() {
    }

    /** ServiceManager's maker for "audio": the Binder that carries a new service. */
    public static IBinder newBinder() {
        return new LocalAudioService().asBinder();
    }

    @Override
    public boolean isCameraSoundForced() {
        return false;
    }

    @Override
    public int trackPlayer(PlayerBase.PlayerIdCard pic) {
        return PLAYER_PIID_INVALID;
    }

    @Override
    public void playerAttributes(int piid, AudioAttributes attr) {
    }

    @Override
    public void playerSessionId(int piid, int sessionId) {
    }

    @Override
    public void playerEvent(int piid, int event, int eventValue) {
    }

    @Override
    public void releasePlayer(int piid) {
    }

    @Override
    public void registerLoudnessCodecUpdatesDispatcher(ILoudnessCodecUpdatesDispatcher dispatcher) {
        mDispatchers.add(dispatcher);
    }

    @Override
    public void unregisterLoudnessCodecUpdatesDispatcher(ILoudnessCodecUpdatesDispatcher dispatcher) {
        mDispatchers.remove(dispatcher);
    }

    @Override
    public void startLoudnessCodecUpdates(int sessionId) {
        synchronized (mStarted) {
            if (mStarted.containsKey(sessionId)) {
                Log.w(TAG, "Already started loudness updates for session " + sessionId);
                return;
            }
            mStarted.put(sessionId, new HashSet<>());
        }
    }

    @Override
    public void stopLoudnessCodecUpdates(int sessionId) {
        synchronized (mStarted) {
            if (mStarted.remove(sessionId) == null) {
                Log.w(TAG, "Loudness updates are already stopped for session " + sessionId);
            }
        }
    }

    @Override
    public void addLoudnessCodecInfo(int sessionId, int mediaCodecHash, LoudnessCodecInfo codecInfo) {
        synchronized (mStarted) {
            Set<LoudnessCodecInfo> infos = mStarted.get(sessionId);
            if (infos == null) {
                Log.w(TAG, "Cannot add new loudness info for stopped session " + sessionId);
                return;
            }
            infos.add(codecInfo);
        }
        PersistableBundle update = new PersistableBundle();
        update.putPersistableBundle(Integer.toString(mediaCodecHash), getLoudnessParams(codecInfo));
        mOneway.execute(() -> {
            for (ILoudnessCodecUpdatesDispatcher dispatcher : mDispatchers) {
                try {
                    dispatcher.dispatchLoudnessCodecParameterChange(sessionId, update);
                } catch (RemoteException e) {
                    Log.e(TAG, "Error dispatching for sessionId " + sessionId, e);
                }
            }
        });
    }

    @Override
    public void removeLoudnessCodecInfo(int sessionId, LoudnessCodecInfo codecInfo) {
        synchronized (mStarted) {
            Set<LoudnessCodecInfo> infos = mStarted.get(sessionId);
            if (infos != null) {
                infos.remove(codecInfo);
            }
        }
    }

    @Override
    public List<AudioDeviceAttributes> getDevicesForAttributesUnprotected(AudioAttributes attributes) {
        return Collections.singletonList(new AudioDeviceAttributes(AudioDeviceAttributes.ROLE_OUTPUT,
                AudioDeviceInfo.TYPE_BUILTIN_SPEAKER, ""));
    }

    @Override
    public boolean isSpatializerEnabled() {
        return false;
    }

    @Override
    public boolean isSpatializerAvailable() {
        return false;
    }

    @Override
    public boolean isSpatializerAvailableForDevice(AudioDeviceAttributes device) {
        throw denied();
    }

    @Override
    public boolean hasHeadTracker(AudioDeviceAttributes device) {
        throw denied();
    }

    @Override
    public void setHeadTrackerEnabled(boolean enabled, AudioDeviceAttributes device) {
        throw denied();
    }

    @Override
    public boolean isHeadTrackerEnabled(AudioDeviceAttributes device) {
        throw denied();
    }

    @Override
    public boolean isHeadTrackerAvailable() {
        return false;
    }

    @Override
    public void registerSpatializerHeadTrackerAvailableCallback(ISpatializerHeadTrackerAvailableCallback cb,
            boolean register) {
    }

    @Override
    public void setSpatializerEnabled(boolean enabled) {
        throw denied();
    }

    @Override
    public boolean canBeSpatialized(AudioAttributes aa, AudioFormat af) {
        return false;
    }

    @Override
    public void registerSpatializerCallback(ISpatializerCallback cb) {
    }

    @Override
    public void unregisterSpatializerCallback(ISpatializerCallback cb) {
    }

    @Override
    public void registerSpatializerHeadTrackingCallback(ISpatializerHeadTrackingModeCallback cb) {
        throw denied();
    }

    @Override
    public void unregisterSpatializerHeadTrackingCallback(ISpatializerHeadTrackingModeCallback cb) {
        throw denied();
    }

    @Override
    public void registerHeadToSoundstagePoseCallback(ISpatializerHeadToSoundStagePoseCallback cb) {
        throw denied();
    }

    @Override
    public void unregisterHeadToSoundstagePoseCallback(ISpatializerHeadToSoundStagePoseCallback cb) {
        throw denied();
    }

    @Override
    public List<AudioDeviceAttributes> getSpatializerCompatibleAudioDevices() {
        throw denied();
    }

    @Override
    public void addSpatializerCompatibleAudioDevice(AudioDeviceAttributes ada) {
        throw denied();
    }

    @Override
    public void removeSpatializerCompatibleAudioDevice(AudioDeviceAttributes ada) {
        throw denied();
    }

    @Override
    public void setDesiredHeadTrackingMode(int mode) {
        throw denied();
    }

    @Override
    public int getDesiredHeadTrackingMode() {
        throw denied();
    }

    @Override
    public int[] getSupportedHeadTrackingModes() {
        throw denied();
    }

    @Override
    public int getActualHeadTrackingMode() {
        throw denied();
    }

    @Override
    public void setSpatializerGlobalTransform(float[] transform) {
        throw denied();
    }

    @Override
    public void recenterHeadTracker() {
        throw denied();
    }

    @Override
    public void setSpatializerParameter(int key, byte[] value) {
        throw denied();
    }

    @Override
    public void getSpatializerParameter(int key, byte[] value) {
        throw denied();
    }

    @Override
    public int getSpatializerOutput() {
        throw denied();
    }

    @Override
    public void registerSpatializerOutputCallback(ISpatializerOutputCallback cb) {
        throw denied();
    }

    @Override
    public void unregisterSpatializerOutputCallback(ISpatializerOutputCallback cb) {
        throw denied();
    }

    @Override
    public int getSpatializerImmersiveAudioLevel() {
        return Spatializer.SPATIALIZER_IMMERSIVE_LEVEL_NONE;
    }

    /** AudioService's answer to a call that needs MODIFY_DEFAULT_AUDIO_EFFECTS. */
    private static SecurityException denied() {
        return new SecurityException(ACCESS_DENIED + Manifest.permission.MODIFY_DEFAULT_AUDIO_EFFECTS);
    }

    /** LoudnessCodecHelper's parameters for a small SPL range, the built-in speaker's. */
    @Override
    public PersistableBundle getLoudnessParams(LoudnessCodecInfo codecInfo) {
        PersistableBundle params = new PersistableBundle();
        params.putInt(MediaFormat.KEY_AAC_DRC_TARGET_REFERENCE_LEVEL, 64);
        if (codecInfo.metadataType == LoudnessCodecInfo.CodecMetadataType.CODEC_METADATA_TYPE_MPEG_4) {
            params.putInt(MediaFormat.KEY_AAC_DRC_HEAVY_COMPRESSION, 1);
        } else if (codecInfo.metadataType == LoudnessCodecInfo.CodecMetadataType.CODEC_METADATA_TYPE_MPEG_D) {
            params.putInt(MediaFormat.KEY_AAC_DRC_EFFECT_TYPE, 3);
        }
        return params;
    }
}
