package io.github.kisame76.minato.test.audiotrackspeed;

import android.app.Application;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTimestamp;
import android.media.AudioTrack;
import android.media.PlaybackParams;
import android.util.Log;

/**
 * An AudioTrack's speed, pitch and playback rate: what a new track answers, what a partly set PlaybackParams changes,
 * which values are refused with which buffer, and how many of the track's frames the position counts for each second of
 * the clock, for a static clip, a stream and a change while it plays. The data is silence. What the device
 * decides (sizes, a low latency track) and the measured speeds go to the tag audiotrack-speed-test-device; the lines
 * compared have a speed to the nearest quarter.
 */
public class SpeedApplication extends Application {
    static final String TAG = "audiotrack-speed-test";
    private static final int RATE = 48000;

    private static void log(String line) {
        Log.i(TAG, line);
    }

    private static void device(String line) {
        Log.i(TAG + "-device", line);
    }

    private interface Action {
        Object run() throws Exception;
    }

    /** What an action returns, or the exception it throws. */
    private static String outcome(Action action) {
        try {
            return String.valueOf(action.run());
        } catch (Exception e) {
            return e.getClass().getName() + ": " + e.getMessage();
        }
    }

    private static void sleep(long millis) {
        try {
            Thread.sleep(millis);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(() -> {
            answers();
            speeds();
            pitches();
            buffers();
            rates();
            clips();
            stream();
            states();
            lowLatency();
            released();
            log("done");
        }, "audiotrack-speed-test").start();
    }

    private static String text(PlaybackParams params) {
        return params == null ? "null" : "speed " + params.getSpeed() + ", pitch " + params.getPitch() + ", fallback "
                + params.getAudioFallbackMode();
    }

    /** A static mono clip of `frames` frames, filled. */
    private static AudioTrack clip(int frames) {
        AudioTrack clip = new AudioTrack(AudioManager.STREAM_MUSIC, RATE, AudioFormat.CHANNEL_OUT_MONO,
                AudioFormat.ENCODING_PCM_16BIT, frames * 2, AudioTrack.MODE_STATIC);
        clip.write(new short[frames], 0, frames);
        return clip;
    }

    private static AudioTrack streaming(int bytes) {
        return new AudioTrack(AudioManager.STREAM_MUSIC, RATE, AudioFormat.CHANNEL_OUT_MONO,
                AudioFormat.ENCODING_PCM_16BIT, bytes, AudioTrack.MODE_STREAM);
    }

    private static String set(AudioTrack track, PlaybackParams params) {
        return outcome(() -> {
            track.setPlaybackParams(params);
            return "set";
        });
    }

    private static void answers() {
        AudioTrack track = clip(1000);
        log("a new track: " + outcome(() -> text(track.getPlaybackParams())) + ", rate " + track.getPlaybackRate());
        log("null: " + set(track, null));
        log("nothing set: " + set(track, new PlaybackParams()) + ", " + outcome(() -> text(track.getPlaybackParams())));
        log("speed alone: " + set(track, new PlaybackParams().setSpeed(1.5f)) + ", "
                + outcome(() -> text(track.getPlaybackParams())));
        log("pitch alone: " + set(track, new PlaybackParams().setPitch(1.25f)) + ", "
                + outcome(() -> text(track.getPlaybackParams())));
        log("defaults: " + set(track, new PlaybackParams().allowDefaults()) + ", "
                + outcome(() -> text(track.getPlaybackParams())));
        log("the sample rate stays: " + track.getSampleRate() + ", playback rate " + track.getPlaybackRate());
        track.release();
        AudioTrack empty = new AudioTrack(AudioManager.STREAM_MUSIC, RATE, AudioFormat.CHANNEL_OUT_MONO,
                AudioFormat.ENCODING_PCM_16BIT, 2000, AudioTrack.MODE_STATIC);
        log("a static track without data: rate " + empty.setPlaybackRate(24000) + ", params "
                + set(empty, new PlaybackParams().setSpeed(2f)) + ", " + empty.getPlaybackRate());
        empty.release();
    }

    private static void speeds() {
        AudioTrack track = clip(1000);
        StringBuilder line = new StringBuilder();
        for (float speed : new float[] {-1f, 0f, 0.05f, 0.1f, 6f, 6.1f, 20f, Float.NaN}) {
            line.append(' ').append(speed).append(' ')
                    .append(set(track, new PlaybackParams().setSpeed(speed)).equals("set") ? "set" : "refused");
        }
        log("speeds:" + line + ", then " + outcome(() -> text(track.getPlaybackParams())));
        log("speed 0: " + set(track, new PlaybackParams().setSpeed(0f)));
        int[] modes = {PlaybackParams.AUDIO_FALLBACK_MODE_DEFAULT, PlaybackParams.AUDIO_FALLBACK_MODE_MUTE,
                PlaybackParams.AUDIO_FALLBACK_MODE_FAIL};
        for (int mode : modes) {
            line.setLength(0);
            for (float speed : new float[] {0f, 0.005f, 0.01f, 20f, 20.1f}) {
                line.append(' ').append(speed).append(' ').append(set(track, new PlaybackParams().setSpeed(speed)
                        .setAudioFallbackMode(mode)).equals("set") ? "set" : "refused");
            }
            log("speeds with fallback " + mode + ":" + line);
        }
        track.release();
    }

    private static void pitches() {
        AudioTrack track = clip(1000);
        StringBuilder line = new StringBuilder();
        for (float pitch : new float[] {0f, 0.1f, 0.2f, 4f, 9f, 11f}) {
            line.append(' ').append(pitch).append(' ')
                    .append(set(track, new PlaybackParams().setPitch(pitch)).equals("set") ? "set" : "refused");
        }
        log("pitches:" + line);
        line.setLength(0);
        for (float pitch : new float[] {0.00001f, 0.01f, 100f, 256f, 257f}) {
            line.append(' ').append(pitch).append(' ').append(set(track, new PlaybackParams().setPitch(pitch)
                    .setSpeed(pitch)).equals("set") ? "set" : "refused");
        }
        log("pitch and speed alike:" + line);
        track.release();
    }

    private static void buffers() {
        int least = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
        int half = AudioTrack.getMinBufferSize(RATE / 2, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
        device("least buffers: " + least + ", at half the rate " + half);
        StringBuilder line = new StringBuilder();
        for (int times = 1; times <= 3; times++) {
            AudioTrack track = streaming(least * times);
            device("a buffer of " + times + ": " + track.getBufferSizeInFrames() + " frames");
            for (float speed : new float[] {0.5f, 1.5f, 2f, 3f}) {
                line.append(' ').append(speed).append(' ')
                        .append(set(track, new PlaybackParams().setSpeed(speed)).equals("set") ? "set" : "refused");
            }
            log("streaming, " + times + " times the least buffer:" + line);
            line.setLength(0);
            log("its pitch 2 with speed 1 and 2: " + set(track, new PlaybackParams().setPitch(2f).setSpeed(1f)) + ", "
                    + set(track, new PlaybackParams().setPitch(2f).setSpeed(2f)));
            track.release();
        }
    }

    private static void rates() {
        AudioTrack track = clip(1000);
        StringBuilder line = new StringBuilder();
        for (int rate : new int[] {0, -1, 1, 24000, 96000, 11000000, Integer.MAX_VALUE}) {
            line.append(' ').append(rate).append(' ').append(track.setPlaybackRate(rate)).append(" (")
                    .append(track.getPlaybackRate()).append(')');
        }
        log("playback rates:" + line);
        log("the sample rate stays: " + track.getSampleRate() + ", format " + track.getFormat().getSampleRate());
        track.release();
        AudioTrack stream = streaming(4096);
        log("a stream's playback rate: " + stream.setPlaybackRate(96000) + ", " + stream.getPlaybackRate());
        stream.release();
    }

    /** The track's frames for each second of the clock over 600 ms, over its rate, once the position moves. */
    private static double pace(AudioTrack track) {
        int start = track.getPlaybackHeadPosition();
        for (int tries = 0; tries < 200 && track.getPlaybackHeadPosition() <= start; tries++) {
            sleep(5);
        }
        sleep(200);
        long begun = System.nanoTime();
        int first = track.getPlaybackHeadPosition();
        sleep(600);
        int last = track.getPlaybackHeadPosition();
        return (last - first) * 1e9 / (System.nanoTime() - begun) / RATE;
    }

    private static String quarter(String what, AudioTrack track) {
        double pace = pace(track);
        device(what + ": " + pace);
        return String.valueOf(Math.round(pace * 4) / 4.0);
    }

    private static void clips() {
        AudioTrack clip = clip(RATE * 6);
        clip.play();
        log("a clip's pace: " + quarter("speed 1", clip));
        float[][] params = {{2f, 1f}, {0.5f, 1f}, {1f, 2f}, {1f, 0.5f}, {1.5f, 1.5f}};
        for (float[] p : params) {
            String set = set(clip, new PlaybackParams().setSpeed(p[0]).setPitch(p[1]));
            log("speed " + p[0] + ", pitch " + p[1] + ": " + set + ", pace "
                    + quarter("speed " + p[0] + ", pitch " + p[1], clip));
        }
        stamp("speed 1.5, pitch 1.5", clip);
        clip.stop();
        clip.setPlaybackParams(new PlaybackParams().setSpeed(1f).setPitch(1f));
        clip.play();
        for (int rate : new int[] {RATE / 2, RATE * 2}) {
            log("playback rate " + rate + ": " + clip.setPlaybackRate(rate) + ", pace "
                    + quarter("rate " + rate, clip));
        }
        log("and speed 0.5: " + set(clip, new PlaybackParams().setSpeed(0.5f)) + ", pace "
                + quarter("rate 96000, speed 0.5", clip));
        clip.release();

        AudioTrack half = clip(RATE);
        log("a second at speed 4: " + set(half, new PlaybackParams().setSpeed(4f)));
        long begun = System.nanoTime();
        half.play();
        while (half.getPlaybackHeadPosition() < RATE && System.nanoTime() - begun < 2000000000L) {
            sleep(5);
        }
        long took = (System.nanoTime() - begun) / 1000000;
        device("a second at speed 4 took " + took + " ms");
        log("at its end: head " + half.getPlaybackHeadPosition() + ", in time " + (took > 150 && took < 600));
        half.stop();
        half.play();
        sleep(500);
        log("again: head " + half.getPlaybackHeadPosition() + ", "
                + outcome(() -> text(half.getPlaybackParams())));
        half.release();
    }

    /** The pace of the timestamps, for the device's tag. */
    private static void stamp(String what, AudioTrack track) {
        AudioTimestamp first = new AudioTimestamp();
        AudioTimestamp last = new AudioTimestamp();
        boolean one = track.getTimestamp(first);
        int head = track.getPlaybackHeadPosition();
        sleep(400);
        boolean two = track.getTimestamp(last);
        double pace = (last.framePosition - first.framePosition) * 1e9 / Math.max(last.nanoTime - first.nanoTime, 1)
                / RATE;
        device(what + ": timestamps " + one + " " + two + ", pace " + pace + ", behind the head "
                + (head - first.framePosition));
    }

    private static void stream() {
        int least = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT);
        AudioTrack track = streaming(least * 4);
        track.play();
        final boolean[] going = {true};
        Thread writer = new Thread(() -> {
            short[] silence = new short[4800];
            while (going[0] && track.write(silence, 0, silence.length) > 0) {
                Thread.yield();
            }
        }, "writer");
        writer.start();
        log("a stream's pace: " + quarter("stream", track));
        for (float speed : new float[] {2f, 0.5f, 1f}) {
            log("at speed " + speed + ": " + set(track, new PlaybackParams().setSpeed(speed)) + ", pace "
                    + quarter("stream at " + speed, track));
        }
        stamp("stream", track);
        going[0] = false;
        track.pause();
        try {
            writer.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        track.release();
    }

    private static void states() {
        AudioTrack track = streaming(40000);
        track.setPlaybackParams(new PlaybackParams().setSpeed(2f));
        track.write(new short[20000], 0, 20000);
        track.play();
        sleep(100);
        track.pause();
        sleep(100);  // the mixer fades the track out first
        int paused = track.getPlaybackHeadPosition();
        sleep(100);
        log("paused at speed 2: still " + (track.getPlaybackHeadPosition() == paused) + ", "
                + outcome(() -> text(track.getPlaybackParams())));
        track.flush();
        log("flushed: head " + track.getPlaybackHeadPosition() + ", " + outcome(() -> text(track.getPlaybackParams())));
        track.release();

        AudioTrack last = streaming(40000);
        last.setPlaybackParams(new PlaybackParams().setSpeed(2f));
        last.write(new short[20000], 0, 20000);
        last.play();
        for (int tries = 0; tries < 200 && last.getPlaybackHeadPosition() < 20000; tries++) {
            sleep(10);
        }
        log("a stream's end at speed 2: head " + last.getPlaybackHeadPosition());
        last.stop();
        log("stopped: head " + last.getPlaybackHeadPosition() + ", " + outcome(() -> text(last.getPlaybackParams())));
        last.release();
    }

    private static void lowLatency() {
        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).build())
                .setAudioFormat(new AudioFormat.Builder().setSampleRate(AudioTrack.getNativeOutputSampleRate(
                        AudioManager.STREAM_MUSIC)).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(64000).setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY).build();
        device("low latency: mode " + track.getPerformanceMode() + ", speed 1.5 "
                + set(track, new PlaybackParams().setSpeed(1.5f)) + ", rate " + track.setPlaybackRate(24000));
        track.release();
    }

    private static void released() {
        AudioTrack track = clip(1000);
        track.release();
        log("released: " + set(track, new PlaybackParams().setSpeed(2f)) + "; "
                + outcome(() -> text(track.getPlaybackParams())) + "; " + track.setPlaybackRate(24000) + "; "
                + outcome(track::getPlaybackRate) + "; null: " + set(track, null));
    }
}
