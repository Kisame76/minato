package io.github.kisame76.minato.test.mediacodecencoderbackground;

import android.app.Activity;
import android.media.MediaCodec;
import android.media.MediaCodecInfo.CodecCapabilities;
import android.media.MediaFormat;
import android.os.Bundle;
import android.util.Log;

import java.nio.ByteBuffer;
import java.util.Random;

/**
 * MediaCodec's H.264 encoder while its app goes to the background and comes back: 1280x720 at 30 frames a second, as a
 * camera gives them, from the start until the encoder's answer after the return. On Android the encoder goes on. iOS
 * ends VideoToolbox's session in the background, so there the encoder may go on (30 units of frames queued after the
 * return) or throw; each call has a timeout, so a hang is a call that does not come back, or neither a unit nor an
 * error in 10 seconds. Then an encoder made after the return must give its 10 units.
 * The lines are the same for both allowed answers; which one came, and where a hang is, goes to the device tag. The
 * encoder's thread may be the one that hangs, so another one watches it, says the verdict and "done", and finishes.
 */
public class EncoderActivity extends Activity {
    private static final String TAG = "media-codec-encoder-background-test";
    private static final int WIDTH = 1280, HEIGHT = 720, RATE = 30;
    private static final int UNITS = 30, NEW_UNITS = 10;
    private static final long WAIT_US = 10_000;
    private static final long ANSWER_MS = 10_000, RETURN_MS = 90_000, REST_MS = 15_000;

    private final byte[] noise = new byte[WIDTH * HEIGHT * 2];
    private volatile String call = "none";
    private volatile boolean encoding;
    private volatile boolean away;
    /** When the activity started again, in ms of nanoTime; 0 before. */
    private volatile long returned;
    /** What the encoder did after the return, null as long as it has not answered. */
    private volatile String answer;
    /** The units of the encoder made after the return, -1 for an error. */
    private volatile int newUnits = -1;
    private volatile boolean finished;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        new Thread(this::encode, "encoder").start();
        new Thread(this::watch, "watcher").start();
    }

    @Override
    protected void onStop() {
        super.onStop();
        if (returned != 0) return;
        Log.i(TAG, encoding ? "away while it encodes" : "away before it encodes");
        away = true;
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (!away || returned != 0) return;
        Log.i(TAG, "back");
        returned = now();
    }

    private static long now() {
        return System.nanoTime() / 1_000_000;
    }

    private static void pause(long ms) {
        try {
            if (ms > 0) Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static long timeOf(int frame) {
        return frame * 1_000_000L / RATE;
    }

    private MediaCodec started() throws Exception {
        MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, WIDTH, HEIGHT);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, CodecCapabilities.COLOR_FormatYUV420Flexible);
        format.setInteger(MediaFormat.KEY_BIT_RATE, 4_000_000);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, RATE);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        call = "createEncoderByType";
        MediaCodec codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        call = "configure";
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        call = "start";
        codec.start();
        return codec;
    }

    /** Queues frame `frame` when a buffer is free: part of the noise, another one each frame. */
    private boolean queue(MediaCodec codec, int frame) {
        call = "dequeueInputBuffer";
        int index = codec.dequeueInputBuffer(WAIT_US);
        if (index < 0) return false;
        ByteBuffer buffer = codec.getInputBuffer(index);
        int size = Math.min(buffer.remaining(), WIDTH * HEIGHT * 3 / 2);
        buffer.put(noise, frame % 64 * 64, size);
        call = "queueInputBuffer";
        codec.queueInputBuffer(index, 0, size, timeOf(frame), 0);
        return true;
    }

    /** The time of the next unit, -1 when none is ready. */
    private long unit(MediaCodec codec, long wait) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (true) {
            call = "dequeueOutputBuffer";
            int index = codec.dequeueOutputBuffer(info, wait);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) continue;
            if (index < 0) return -1;
            call = "releaseOutputBuffer";
            codec.releaseOutputBuffer(index, false);
            if (info.size > 0 && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                return info.presentationTimeUs;
            }
        }
    }

    private void encode() {
        new Random(1).nextBytes(noise);
        try {
            MediaCodec codec = started();
            String said = across(codec);
            call = "release";
            codec.release();
            // An error may have come in the background, where iOS gives no new session either.
            while (returned == 0) pause(50);
            answer = said;
            codec = started();
            int units = 0, frame = 0;
            for (long end = now() + ANSWER_MS; units < NEW_UNITS && now() < end;) {
                if (queue(codec, frame)) frame++;
                while (unit(codec, 0) >= 0) units++;
            }
            newUnits = Math.min(units, NEW_UNITS);
            call = "release";
            codec.release();
        } catch (Throwable t) {
            if (answer == null) answer = "gives no session: " + t + " in " + call;
            Log.i(TAG + "-device", "a new encoder: " + t + " in " + call);
        }
        finished = true;
    }

    /** Encodes from the start until the encoder's answer after the return; null when none came in time. */
    private String across(MediaCodec codec) {
        int frame = 0, before = 0, units = 0, first = -1;
        long firstUnit = 0;
        try {
            while (true) {
                long began = now();
                if (first < 0 && returned != 0) first = frame;
                if (queue(codec, frame)) frame++;
                for (long time; (time = unit(codec, 0)) >= 0;) {
                    if (first < 0 || time < timeOf(first)) {
                        if (++before == UNITS) {
                            encoding = true;
                            Log.i(TAG, "encoding");
                        }
                    } else if (++units == 1) {
                        firstUnit = now() - returned;
                    }
                }
                if (units >= UNITS) {
                    return "goes on: " + units + " units after the return, the first after " + firstUnit + " ms; "
                            + first + " frames and " + before + " units before";
                }
                if (returned != 0 && now() - returned > ANSWER_MS) return null;
                pause(1000 / RATE - (now() - began));
            }
        } catch (IllegalStateException e) {
            return "answers an error: " + e + " in " + call + (returned == 0 ? ", in the background" : ", "
                    + (now() - returned) + " ms after the return") + "; " + frame + " frames and " + before
                    + " units before";
        }
    }

    /** The verdict and "done", also when the encoder's thread hangs. */
    private void watch() {
        long began = now();
        while (returned == 0 && now() - began < RETURN_MS) pause(50);
        if (returned != 0) {
            while (!finished && now() - returned < ANSWER_MS + REST_MS) pause(50);
        }
        String said = answer;
        if (said == null) {
            said = returned == 0 ? "saw no return from the background" : "gives neither a unit nor an error"
                    + (finished ? "" : ", its thread in " + call);
        }
        Log.i(TAG + "-device", "the encoder " + said);
        boolean answered = said.startsWith("goes on") || said.startsWith("answers an error");
        Log.i(TAG, "the encoder goes on or answers an error: " + answered);
        String made = !finished ? "hangs in " + call : newUnits < 0 ? "an error" : newUnits + " units";
        Log.i(TAG, "an encoder made after the return: " + made);
        Log.i(TAG, "done");
        runOnUiThread(this::finish);
    }
}
