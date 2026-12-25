package io.github.kisame76.minato.test.loudness;

import android.app.Application;
import android.media.AudioManager;
import android.media.LoudnessCodecController;
import android.media.MediaCasException;
import android.media.MediaCasStateException;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.TreeMap;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * LoudnessCodecController as Media3's ExoPlayer uses it on API 35, in its order and on a playback thread of its own
 * that catches nothing, as ExoPlayer's does not catch an Error: create with the session's id, a direct executor and a
 * listener; addMediaCodec after the decoder's configure and before its start; the decoder plays AAC (encoded here
 * from a second of a sine by the AAC encoder); removeMediaCodec at the codec's release; close. Around it what an app
 * can also ask: an encoder (refused), the same decoder twice, the parameters before, while and after, and a session
 * no one generated. Then whether the listener was ever called, the CAS exception classes, and "done".
 */
public class LoudnessApplication extends Application {
    private static final String TAG = "loudness-codec-test";
    private static final String AAC = MediaFormat.MIMETYPE_AUDIO_AAC;
    private static final int RATE = 44100;
    private static final int CHANNELS = 2;
    private static final long TIMEOUT_US = 10_000;

    private final AtomicInteger mUpdates = new AtomicInteger();

    interface Probe {
        Object call() throws Throwable;
    }

    static void log(String name, Probe probe) {
        String result;
        try {
            result = String.valueOf(probe.call());
        } catch (Throwable e) {
            result = "throws " + e.getClass().getName();
        }
        Log.i(TAG, name + ": " + result);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        HandlerThread playback = new HandlerThread("playback");
        playback.start();
        new Handler(playback.getLooper()).post(() -> {
            play();
            Log.i(TAG, "done");
        });
    }

    private void play() {
        int session = getSystemService(AudioManager.class).generateAudioSessionId();
        LoudnessCodecController controller = LoudnessCodecController.create(session, Runnable::run,
                new LoudnessCodecController.OnLoudnessCodecUpdateListener() {
                    @Override
                    public Bundle onLoudnessCodecUpdate(MediaCodec codec, Bundle values) {
                        mUpdates.incrementAndGet();
                        return values;
                    }
                });
        Log.i(TAG, "created: " + (controller != null));

        List<byte[]> frames = new ArrayList<>();
        ByteBuffer[] config = new ByteBuffer[1];
        encode(controller, frames, config);

        MediaCodec decoder = decoder(config[0]);
        log("add the decoder", () -> controller.addMediaCodec(decoder));
        log("add the decoder again", () -> controller.addMediaCodec(decoder));
        log("parameters", () -> text(controller.getLoudnessCodecParams(decoder)));
        decoder.start();
        log("played", () -> decode(decoder, frames) > 0);
        log("parameters while playing", () -> text(controller.getLoudnessCodecParams(decoder)));
        log("remove the decoder", () -> {
            controller.removeMediaCodec(decoder);
            return "removed";
        });
        log("remove the decoder again", () -> {
            controller.removeMediaCodec(decoder);
            return "removed";
        });
        log("parameters after the remove", () -> text(controller.getLoudnessCodecParams(decoder)));
        decoder.stop();
        decoder.release();
        controller.close();
        Log.i(TAG, "closed");

        LoudnessCodecController unknown = LoudnessCodecController.create(0x7fff0001);
        MediaCodec other = decoder(config[0]);
        log("unknown session: add", () -> unknown.addMediaCodec(other));
        log("unknown session: parameters", () -> text(unknown.getLoudnessCodecParams(other)));
        log("unknown session: remove", () -> {
            unknown.removeMediaCodec(other);
            return "removed";
        });
        unknown.close();
        other.release();

        SystemClock.sleep(500);
        log("listener calls", mUpdates::get);
        log("CAS exceptions", () -> MediaCasException.UnsupportedCasException.class.getSuperclass().getName() + ", "
                + MediaCasStateException.class.getSuperclass().getName());
    }

    /** A second of a 440 Hz sine through the AAC encoder, after asking the controller to take the encoder. */
    private static void encode(LoudnessCodecController controller, List<byte[]> frames, ByteBuffer[] config) {
        MediaCodec encoder;
        try {
            encoder = MediaCodec.createEncoderByType(AAC);
        } catch (java.io.IOException e) {
            throw new IllegalStateException(e);
        }
        MediaFormat format = MediaFormat.createAudioFormat(AAC, RATE, CHANNELS);
        format.setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC);
        format.setInteger(MediaFormat.KEY_BIT_RATE, 128_000);
        encoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        log("add an encoder", () -> controller.addMediaCodec(encoder));
        encoder.start();
        short[] pcm = new short[RATE * CHANNELS];
        for (int i = 0; i < RATE; i++) {
            short value = (short) (Math.sin(2 * Math.PI * 440 * i / RATE) * 8000);
            pcm[2 * i] = value;
            pcm[2 * i + 1] = value;
        }
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int offset = 0;
        boolean inputDone = false;
        long end = SystemClock.uptimeMillis() + 5000;
        while (SystemClock.uptimeMillis() < end) {
            if (!inputDone) {
                int in = encoder.dequeueInputBuffer(TIMEOUT_US);
                if (in >= 0) {
                    ByteBuffer buffer = encoder.getInputBuffer(in);
                    int count = Math.min(buffer.remaining() / 2, pcm.length - offset);
                    for (int i = 0; i < count; i++) {
                        buffer.putShort(pcm[offset + i]);
                    }
                    long time = (offset / CHANNELS) * 1_000_000L / RATE;
                    offset += count;
                    inputDone = offset >= pcm.length;
                    encoder.queueInputBuffer(in, 0, count * 2, time,
                            inputDone ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                }
            }
            int out = encoder.dequeueOutputBuffer(info, TIMEOUT_US);
            if (out >= 0) {
                ByteBuffer buffer = encoder.getOutputBuffer(out);
                byte[] bytes = new byte[info.size];
                buffer.position(info.offset);
                buffer.get(bytes);
                if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                    config[0] = ByteBuffer.wrap(bytes);
                } else if (bytes.length > 0) {
                    frames.add(bytes);
                }
                encoder.releaseOutputBuffer(out, false);
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    break;
                }
            }
        }
        encoder.stop();
        encoder.release();
    }

    /** An AAC decoder configured as Media3's audio renderer configures one on API 35. */
    private static MediaCodec decoder(ByteBuffer config) {
        MediaCodec decoder;
        try {
            decoder = MediaCodec.createDecoderByType(AAC);
        } catch (java.io.IOException e) {
            throw new IllegalStateException(e);
        }
        MediaFormat format = MediaFormat.createAudioFormat(AAC, RATE, CHANNELS);
        if (config != null) {
            format.setByteBuffer("csd-0", config.duplicate());
        }
        format.setInteger(MediaFormat.KEY_MAX_OUTPUT_CHANNEL_COUNT, 99);
        format.setInteger(MediaFormat.KEY_IMPORTANCE, 0);
        decoder.configure(format, null, null, 0);
        return decoder;
    }

    /** The decoded bytes of the frames, till the end of the stream or two seconds. */
    private static int decode(MediaCodec decoder, List<byte[]> frames) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int next = 0;
        int bytes = 0;
        long time = 0;
        boolean inputDone = false;
        long end = SystemClock.uptimeMillis() + 2000;
        while (SystemClock.uptimeMillis() < end) {
            if (!inputDone) {
                int in = decoder.dequeueInputBuffer(TIMEOUT_US);
                if (in >= 0) {
                    if (next < frames.size()) {
                        byte[] frame = frames.get(next++);
                        decoder.getInputBuffer(in).put(frame);
                        decoder.queueInputBuffer(in, 0, frame.length, time, 0);
                        time += 1024 * 1_000_000L / RATE;
                    } else {
                        decoder.queueInputBuffer(in, 0, 0, time, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                        inputDone = true;
                    }
                }
            }
            int out = decoder.dequeueOutputBuffer(info, TIMEOUT_US);
            if (out >= 0) {
                bytes += info.size;
                decoder.releaseOutputBuffer(out, false);
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    break;
                }
            }
        }
        return bytes;
    }

    /** A bundle's keys in order, each with its value. */
    private static String text(Bundle bundle) {
        TreeMap<String, Object> sorted = new TreeMap<>();
        for (String key : bundle.keySet()) {
            sorted.put(key, bundle.get(key));
        }
        return sorted.toString();
    }
}
