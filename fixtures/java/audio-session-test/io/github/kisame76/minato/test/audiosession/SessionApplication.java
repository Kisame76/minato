package io.github.kisame76.minato.test.audiosession;

import android.app.Application;
import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.media.MediaPlayer;
import android.media.audiofx.Equalizer;
import android.media.audiofx.LoudnessEnhancer;
import android.util.Log;

import java.util.LinkedHashMap;
import java.util.Map;

/**
 * audio-session-test: on Android every audio session id comes from one counter of the audio server
 * (AudioFlinger::nextUniqueId for AUDIO_UNIQUE_ID_USE_SESSION: a new positive id each time, its low three bits 1,
 * each one larger than the one before), whoever asks: AudioManager.generateAudioSessionId, an AudioTrack built
 * with AUDIO_SESSION_ID_GENERATE, a MediaPlayer, and an AAudio stream opened with AAUDIO_SESSION_ID_ALLOCATE
 * (the JNI part). An AudioTrack given an id plays in that session, an AAudio stream with AAUDIO_SESSION_ID_NONE
 * has none, and audio effects take any of those sessions and session 0, the whole output. The test logs what it
 * finds about the ids, never the ids themselves, which differ from boot to boot. No microphone, so no AudioRecord.
 */
public final class SessionApplication extends Application {
    private static final String TAG = "audio-session-test";

    static {
        System.loadLibrary("audio-session-test");
    }

    /** The session of an AAudio output stream opened with that session id asked for, or the open's error. */
    private static native int aaudioSession(int asked);

    @Override
    public void onCreate() {
        super.onCreate();
        AudioManager manager = (AudioManager) getSystemService(Context.AUDIO_SERVICE);
        Log.i(TAG, "AUDIO_SESSION_ID_GENERATE: " + AudioManager.AUDIO_SESSION_ID_GENERATE);
        Map<String, Integer> ids = new LinkedHashMap<>();
        int first = manager.generateAudioSessionId();
        ids.put("generateAudioSessionId", first);
        ids.put("generateAudioSessionId again", manager.generateAudioSessionId());
        AudioTrack generated = track(AudioManager.AUDIO_SESSION_ID_GENERATE);
        ids.put("an AudioTrack's generated session", generated.getAudioSessionId());
        MediaPlayer player = new MediaPlayer();
        ids.put("a MediaPlayer's session", player.getAudioSessionId());
        ids.put("an AAudio stream's allocated session", aaudioSession(0));  // AAUDIO_SESSION_ID_ALLOCATE
        int previous = 0;
        boolean larger = true;
        for (Map.Entry<String, Integer> id : ids.entrySet()) {
            int value = id.getValue();
            Log.i(TAG, id.getKey() + ": positive " + (value > 0) + ", low bits 1 " + ((value & 7) == 1));
            larger &= value > previous;
            previous = value;
        }
        Log.i(TAG, "all different: " + (ids.values().stream().distinct().count() == ids.size()));
        Log.i(TAG, "each later one larger: " + larger);
        AudioTrack given = track(first);
        Log.i(TAG, "an AudioTrack given generateAudioSessionId's id plays in it: "
                + (given.getAudioSessionId() == first));
        Log.i(TAG, "an AAudio stream with AAUDIO_SESSION_ID_NONE: " + aaudioSession(-1));
        effects(generated.getAudioSessionId(), player.getAudioSessionId());
        given.release();
        generated.release();
        player.release();
        Log.i(TAG, "done");
    }

    private static AudioTrack track(int session) {
        AudioTrack.Builder builder = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build())
                .setAudioFormat(new AudioFormat.Builder().setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                .setBufferSizeInBytes(48000);
        if (session != AudioManager.AUDIO_SESSION_ID_GENERATE) {
            builder.setSessionId(session);
        }
        return builder.build();
    }

    /**
     * An Equalizer on a track's session, a LoudnessEnhancer on a player's session, and an Equalizer on session 0,
     * the whole output, which Android gives only an app that holds MODIFY_AUDIO_SETTINGS (AudioFlinger's
     * createEffect: no permission for AUDIO_SESSION_OUTPUT_MIX); this app does not ask for it.
     */
    private static void effects(int trackSession, int playerSession) {
        try {
            Equalizer onTrack = new Equalizer(0, trackSession);
            Log.i(TAG, "an Equalizer on the track's session: enabled " + onTrack.getEnabled() + ", bands "
                    + onTrack.getNumberOfBands());
            onTrack.release();
        } catch (RuntimeException e) {
            Log.i(TAG, "an Equalizer on the track's session: throws " + e);
        }
        try {
            LoudnessEnhancer onPlayer = new LoudnessEnhancer(playerSession);
            Log.i(TAG, "a LoudnessEnhancer on the player's session: gain " + onPlayer.getTargetGain());
            onPlayer.release();
        } catch (RuntimeException e) {
            Log.i(TAG, "a LoudnessEnhancer on the player's session: throws " + e);
        }
        try {
            Equalizer onOutput = new Equalizer(0, 0);
            Log.i(TAG, "an Equalizer on session 0 without MODIFY_AUDIO_SETTINGS: bands "
                    + onOutput.getNumberOfBands());
            onOutput.release();
        } catch (RuntimeException e) {
            Log.i(TAG, "an Equalizer on session 0 without MODIFY_AUDIO_SETTINGS: throws " + e);
        }
    }
}
