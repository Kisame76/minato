package io.github.kisame76.minato.test.audiocapabilities;

import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioAttributes;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioProfile;
import android.media.LoudnessCodecController;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.media.Spatializer;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.Log;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.TreeMap;
import java.util.concurrent.Callable;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * audio-capabilities-test: the audio manager's answers an audio player gets before its first audio track, asked as
 * Media3's ExoPlayer asks on API 32 to 35, in its order, on a HandlerThread of its own ("playback") whose code catches
 * nothing there, as an unexpected exception on ExoPlayer's playback thread ends the playback:
 * <ol>
 *   <li>AudioCapabilitiesReceiver.register: the device callback, the spatializer (its immersive level, a state
 *       listener posted to the thread's handler), the HDMI plug receiver's sticky intent, whether the spatializer is
 *       supported, available and enabled, and the devices for media (API 33's getAudioDevicesForAttributes: the
 *       first one, which must be one of getDevices' outputs);
 *   <li>DefaultTrackSelector's own spatializer and its check of a 5.1 track (canBeSpatialized);
 *   <li>what Media3 asks on a TV besides, as plain answers: getDirectProfilesForAttributes and
 *       getDirectPlaybackSupport;
 *   <li>the loudness controller as Media3's audio renderer uses it on API 35: created, the AAC decoder added before
 *       it starts, its parameters, removed while it runs and then released, the controller closed;
 *   <li>the spatializer's and the manager's rules: a listener added twice, an unknown one removed, null arguments;
 *   <li>the release: the listeners removed, the callback and the receiver unregistered, and what the callbacks were
 *       told meanwhile.
 * </ol>
 * Without the spatializer the thread ends at its first question with NullPointerException.
 */
public class CapabilitiesApplication extends Application {
    private static final String TAG = "audio-capabilities-test";
    /** AudioSpecificConfig of AAC LC at 44100 Hz, two channels. */
    private static final byte[] AAC_CONFIG = {0x12, 0x10};

    private final List<String> mPosted = Collections.synchronizedList(new ArrayList<>());
    private final AtomicInteger mLoudnessUpdates = new AtomicInteger();
    private Handler mPlayback;

    @Override
    public void onCreate() {
        super.onCreate();
        HandlerThread thread = new HandlerThread("playback");
        thread.start();
        mPlayback = new Handler(thread.getLooper());
        mPlayback.post(this::play);
    }

    private void play() {
        AudioManager audioManager = getSystemService(AudioManager.class);
        AudioDeviceCallback callback = new AudioDeviceCallback() {
            @Override
            public void onAudioDevicesAdded(AudioDeviceInfo[] added) {
                mPosted.add("devices added: the built-in speaker among them " + hasSpeaker(added));
            }

            @Override
            public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
                mPosted.add("devices removed: " + removed.length);
            }
        };
        audioManager.registerAudioDeviceCallback(callback, mPlayback);
        Spatializer spatializer = audioManager.getSpatializer();
        int level = spatializer.getImmersiveAudioLevel();
        Log.i(TAG, "spatializer level: " + level);
        Handler handler = new Handler(Looper.myLooper());
        Spatializer.OnSpatializerStateChangedListener listener = new StateListener("the receiver's");
        spatializer.addOnSpatializerStateChangedListener(handler::post, listener);
        Log.i(TAG, "state listener added");
        BroadcastReceiver hdmi = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                mPosted.add("hdmi broadcast, initial sticky " + isInitialStickyBroadcast() + ", plug state "
                        + intent.getIntExtra(AudioManager.EXTRA_AUDIO_PLUG_STATE, -1));
            }
        };
        Intent sticky = registerReceiver(hdmi, new IntentFilter(AudioManager.ACTION_HDMI_AUDIO_PLUG), null, mPlayback);
        Log.i(TAG, "hdmi sticky intent: " + (sticky == null ? "none"
                : "plug state " + sticky.getIntExtra(AudioManager.EXTRA_AUDIO_PLUG_STATE, -1)));
        Log.i(TAG, "supported: " + (level != Spatializer.SPATIALIZER_IMMERSIVE_LEVEL_NONE) + ", available: "
                + spatializer.isAvailable() + ", enabled: " + spatializer.isEnabled());
        AudioAttributes media = mediaAttributes();
        List<AudioDeviceInfo> forMedia = audioManager.getAudioDevicesForAttributes(media);
        Log.i(TAG, "devices for media: " + forMedia.size());
        if (!forMedia.isEmpty()) {
            AudioDeviceInfo first = forMedia.get(0);
            Log.i(TAG, "first device for media: type " + first.getType() + ", sink " + first.isSink()
                    + ", address \"" + first.getAddress() + "\", one of getDevices' outputs "
                    + among(first, audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)));
        }

        Spatializer selectors = audioManager.getSpatializer();
        Log.i(TAG, "a new spatializer per call: " + (selectors != spatializer));
        Spatializer.OnSpatializerStateChangedListener selectorsListener = new StateListener("the track selector's");
        selectors.addOnSpatializerStateChangedListener(handler::post, selectorsListener);
        AudioFormat surround = pcm(AudioFormat.CHANNEL_OUT_5POINT1);
        AudioFormat stereo = pcm(AudioFormat.CHANNEL_OUT_STEREO);
        Log.i(TAG, "5.1 can be spatialized: " + selectors.canBeSpatialized(media, surround));
        Log.i(TAG, "stereo can be spatialized: " + selectors.canBeSpatialized(media, stereo));
        Log.i(TAG, "head tracker available: " + selectors.isHeadTrackerAvailable());

        Log.i(TAG, "direct profiles for media: " + describe(audioManager.getDirectProfilesForAttributes(media)));
        Log.i(TAG, "direct playback of 16-bit stereo at 48000 Hz: "
                + AudioManager.getDirectPlaybackSupport(stereo, media));
        AudioFormat aac = new AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_AAC_LC)
                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setSampleRate(44100).build();
        Log.i(TAG, "direct playback of AAC: " + AudioManager.getDirectPlaybackSupport(aac, media));

        loudness(audioManager);

        log("add the receiver's listener again",
                () -> spatializer.addOnSpatializerStateChangedListener(handler::post, listener));
        log("remove an unknown listener",
                () -> spatializer.removeOnSpatializerStateChangedListener(new StateListener("an unknown")));
        log("a listener without an executor", () -> spatializer.addOnSpatializerStateChangedListener(null,
                new StateListener("another")));
        log("canBeSpatialized without attributes", () -> spatializer.canBeSpatialized(null, stereo));
        log("devices for no attributes", () -> audioManager.getAudioDevicesForAttributes(null).size());
        log("direct profiles for no attributes", () -> audioManager.getDirectProfilesForAttributes(null));
        log("direct playback without a format", () -> AudioManager.getDirectPlaybackSupport(null, media));

        mPlayback.postDelayed(() -> {
            spatializer.removeOnSpatializerStateChangedListener(listener);
            selectors.removeOnSpatializerStateChangedListener(selectorsListener);
            audioManager.unregisterAudioDeviceCallback(callback);
            unregisterReceiver(hdmi);
            Log.i(TAG, "released");
            log("remove the receiver's listener again",
                    () -> spatializer.removeOnSpatializerStateChangedListener(listener));
            synchronized (mPosted) {
                for (String line : mPosted) {
                    Log.i(TAG, "told: " + line);
                }
            }
            Log.i(TAG, "loudness updates: " + mLoudnessUpdates.get());
            Log.i(TAG, "done");
        }, 500);
    }

    /** Media3's audio renderer on API 35: the controller gets the decoder after configure, before start. */
    private void loudness(AudioManager audioManager) {
        LoudnessCodecController controller = LoudnessCodecController.create(audioManager.generateAudioSessionId(),
                Runnable::run, new LoudnessCodecController.OnLoudnessCodecUpdateListener() {
                    @Override
                    public Bundle onLoudnessCodecUpdate(MediaCodec codec, Bundle values) {
                        mLoudnessUpdates.incrementAndGet();
                        return values;
                    }
                });
        MediaCodec decoder;
        try {
            decoder = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_AAC);
        } catch (java.io.IOException e) {
            throw new IllegalStateException(e);
        }
        MediaFormat format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, 44100, 2);
        format.setByteBuffer("csd-0", ByteBuffer.wrap(AAC_CONFIG));
        format.setInteger(MediaFormat.KEY_MAX_OUTPUT_CHANNEL_COUNT, 99);
        format.setInteger(MediaFormat.KEY_IMPORTANCE, 0);
        decoder.configure(format, null, null, 0);
        Log.i(TAG, "loudness: decoder added " + controller.addMediaCodec(decoder));
        Log.i(TAG, "loudness: parameters " + sorted(controller.getLoudnessCodecParams(decoder)));
        decoder.start();
        // AsynchronousMediaCodecAdapter.release on API 35: removed while it runs, then released, never stopped (a
        // stopped codec has no input format, so the controller could not tell which one it is).
        controller.removeMediaCodec(decoder);
        decoder.release();
        controller.close();
        Log.i(TAG, "loudness: closed");
    }

    private static AudioAttributes mediaAttributes() {
        return new AudioAttributes.Builder().setContentType(AudioAttributes.CONTENT_TYPE_UNKNOWN).setFlags(0)
                .setUsage(AudioAttributes.USAGE_MEDIA).setAllowedCapturePolicy(AudioAttributes.ALLOW_CAPTURE_BY_ALL)
                .setSpatializationBehavior(AudioAttributes.SPATIALIZATION_BEHAVIOR_AUTO).build();
    }

    private static AudioFormat pcm(int mask) {
        return new AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_PCM_16BIT).setChannelMask(mask)
                .setSampleRate(48000).build();
    }

    private static boolean hasSpeaker(AudioDeviceInfo[] devices) {
        for (AudioDeviceInfo device : devices) {
            if (device.getType() == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER) {
                return true;
            }
        }
        return false;
    }

    private static boolean among(AudioDeviceInfo device, AudioDeviceInfo[] outputs) {
        for (AudioDeviceInfo output : outputs) {
            if (output.getId() == device.getId() && output.getType() == device.getType()) {
                return true;
            }
        }
        return false;
    }

    private static String describe(List<AudioProfile> profiles) {
        List<String> parts = new ArrayList<>();
        for (AudioProfile profile : profiles) {
            parts.add("format " + profile.getFormat() + " rates " + Arrays.toString(profile.getSampleRates())
                    + " masks " + Arrays.toString(profile.getChannelMasks()) + " index masks "
                    + Arrays.toString(profile.getChannelIndexMasks()) + " encapsulation "
                    + profile.getEncapsulationType());
        }
        return parts.toString();
    }

    private static String sorted(Bundle bundle) {
        TreeMap<String, Object> map = new TreeMap<>();
        for (String key : bundle.keySet()) {
            map.put(key, bundle.get(key));
        }
        return map.toString();
    }

    private static void log(String what, Runnable step) {
        log(what, () -> {
            step.run();
            return "ok";
        });
    }

    private static void log(String what, Callable<Object> step) {
        String answer;
        try {
            Object value = step.call();
            answer = value instanceof List ? String.valueOf(((List<?>) value).size()) : String.valueOf(value);
        } catch (Exception e) {
            answer = "throws " + e.getClass().getName() + (e.getMessage() == null ? "" : ": " + e.getMessage());
        }
        Log.i(TAG, what + ": " + answer);
    }

    private static final class StateListener implements Spatializer.OnSpatializerStateChangedListener {
        private final String mName;

        StateListener(String name) {
            mName = name;
        }

        @Override
        public void onSpatializerEnabledChanged(Spatializer spatializer, boolean enabled) {
            Log.i(TAG, mName + " listener: enabled " + enabled);
        }

        @Override
        public void onSpatializerAvailableChanged(Spatializer spatializer, boolean available) {
            Log.i(TAG, mName + " listener: available " + available);
        }
    }
}
