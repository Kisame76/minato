package io.github.kisame76.minato.test.mediacodecreset;

import android.app.Application;
import android.content.Context;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * MediaCodec's reset: after an error, from each state, with a callback set and after release, and what the codec does
 * when it is configured again. An Opus decoder with packets of silence made here, and an AAC encoder.
 */
public class ResetApplication extends Application {
    private static final String TAG = "media-codec-reset-test";
    private static final String OPUS = MediaFormat.MIMETYPE_AUDIO_OPUS;
    private static final String AAC = MediaFormat.MIMETYPE_AUDIO_AAC;
    /** 20 ms of silence, and a packet of code 3 that says it has no frames, which no decoder takes. */
    private static final byte[] SILENCE = {(byte) 0xf8, (byte) 0xff, (byte) 0xfe}, WRONG = {(byte) 0xfb, 0};

    private interface Step {
        void run() throws Exception;
    }

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            step("error", this::afterAnError);
            step("states", this::states);
            step("callback", this::callback);
            step("encoder", this::encoder);
            step("released", this::released);
            step("formats", this::formats);
            add("done");
            flush();
        }, TAG).start();
    }

    private void step(String name, Step step) {
        try {
            step.run();
        } catch (Throwable t) {
            add(name + ": failed: " + t.getClass().getName());
            add("device " + name + ": " + Log.getStackTraceString(t));
        }
        flush();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** The lines, those that start with "device " to the device tag. */
    private void flush() {
        for (String line : lines) {
            if (line.startsWith("device ")) Log.i(TAG + "-device", line.substring(7));
            else Log.i(TAG, line);
        }
        lines.clear();
    }

    private static ByteBuffer nanos(long value) {
        ByteBuffer out = ByteBuffer.allocate(8).order(ByteOrder.nativeOrder()).putLong(value);
        out.flip();
        return out;
    }

    private static MediaFormat opus() {
        ByteBuffer head = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN);
        head.put("OpusHead".getBytes()).put((byte) 1).put((byte) 1).putShort((short) 0).putInt(48000);
        head.putShort((short) 0).put((byte) 0).flip();
        MediaFormat format = MediaFormat.createAudioFormat(OPUS, 48000, 1);
        format.setByteBuffer("csd-0", head);
        format.setByteBuffer("csd-1", nanos(0));
        format.setByteBuffer("csd-2", nanos(80_000_000));
        return format;
    }

    private static MediaFormat aac() {
        MediaFormat format = MediaFormat.createAudioFormat(AAC, 48000, 1);
        format.setInteger(MediaFormat.KEY_BIT_RATE, 64000);
        return format;
    }

    /** What a call throws, or "fine". */
    private static String call(Step step) {
        try {
            step.run();
            return "fine";
        } catch (Exception e) {
            return e.getClass().getName();
        }
    }

    /** `count` units and the end queued to a started codec, and its output's bytes until the end or an error. */
    private static String use(MediaCodec codec, byte[] unit, int count) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long deadline = System.nanoTime() + 10_000_000_000L;
        int queued = 0, bytes = 0;
        try {
            while (System.nanoTime() < deadline) {
                int index = queued <= count ? codec.dequeueInputBuffer(10_000) : -1;
                if (index >= 0) {
                    if (queued < count) codec.getInputBuffer(index).put(unit);
                    codec.queueInputBuffer(index, 0, queued < count ? unit.length : 0, queued * 20_000L,
                            queued < count ? 0 : MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                    queued++;
                }
                index = codec.dequeueOutputBuffer(info, 10_000);
                if (index < 0) continue;
                bytes += info.size;
                codec.releaseOutputBuffer(index, false);
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return bytes + " bytes, then the end";
            }
        } catch (Exception e) {
            return e.getClass().getName();
        }
        return "no end";
    }

    private static String again(MediaCodec codec) throws Exception {
        codec.configure(opus(), null, null, 0);
        codec.start();
        return use(codec, SILENCE, 5);
    }

    private void afterAnError() throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        String name = codec.getName();
        codec.configure(opus(), null, null, 0);
        codec.start();
        add("error: a wrong packet: " + use(codec, WRONG, 5));
        add("error: stop: " + call(codec::stop) + ", flush: " + call(codec::flush));
        add("error: reset: " + call(codec::reset) + ", the same name " + name.equals(codec.getName()));
        add("error: start without configure: " + call(codec::start));
        add("error: a second reset: " + call(codec::reset));
        add("error: used again: " + again(codec));
        add("error: stop: " + call(codec::stop));
        codec.release();
    }

    private void states() throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        add("states: made: " + call(codec::reset) + ", used again: " + again(codec));
        add("states: at its end: " + call(codec::reset) + ", used again: " + again(codec));
        codec.stop();
        add("states: stopped: " + call(codec::reset) + ", used again: " + again(codec));
        codec.reset();
        codec.configure(opus(), null, null, 0);
        add("states: configured: " + call(codec::reset) + ", used again: " + again(codec));
        codec.reset();
        codec.configure(opus(), null, null, 0);
        codec.start();
        int index = codec.dequeueInputBuffer(1_000_000);
        add("states: with an input buffer out: " + (index >= 0) + ", " + call(codec::reset) + ", queued then: "
                + call(() -> codec.queueInputBuffer(index, 0, 0, 0, 0)) + ", used again: " + again(codec));
        codec.release();
    }

    /** Whether getInputFormat and getOutputFormat answer, or how they refuse. */
    private static String formats(MediaCodec codec) {
        String answer = "";
        for (Step step : new Step[] {codec::getInputFormat, codec::getOutputFormat}) {
            try {
                step.run();
                answer += answer.isEmpty() ? "input fine" : ", output fine";
            } catch (Exception e) {
                answer += (answer.isEmpty() ? "input " : ", output ")
                        + (e instanceof IllegalStateException ? "refused" : e.getClass().getName());
            }
        }
        return answer;
    }

    private void formats() throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        add("formats: made: " + formats(codec));
        codec.configure(opus(), null, null, 0);
        add("formats: configured: " + formats(codec));
        codec.start();
        add("formats: started: " + formats(codec));
        use(codec, SILENCE, 5);
        add("formats: at the end: " + formats(codec));
        codec.flush();
        add("formats: flushed: " + formats(codec));
        codec.stop();
        add("formats: stopped: " + formats(codec));
        codec.configure(opus(), null, null, 0);
        codec.start();
        codec.reset();
        add("formats: reset: " + formats(codec));
        codec.configure(opus(), null, null, 0);
        codec.start();
        use(codec, WRONG, 5);
        add("formats: after an error: " + formats(codec));
        codec.release();
        add("formats: released: " + formats(codec));
    }

    private void callback() throws Exception {
        HandlerThread thread = new HandlerThread("codec");
        thread.start();
        CountDownLatch input = new CountDownLatch(1);
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        codec.setCallback(new MediaCodec.Callback() {
            @Override
            public void onInputBufferAvailable(MediaCodec c, int index) {
                input.countDown();
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec c, int index, MediaCodec.BufferInfo info) {}

            @Override
            public void onError(MediaCodec c, MediaCodec.CodecException e) {}

            @Override
            public void onOutputFormatChanged(MediaCodec c, MediaFormat format) {}
        }, new Handler(thread.getLooper()));
        codec.configure(opus(), null, null, 0);
        codec.start();
        add("callback: an input buffer: " + input.await(5, TimeUnit.SECONDS) + ", dequeueInputBuffer: "
                + call(() -> codec.dequeueInputBuffer(0)));
        add("callback: reset: " + call(codec::reset) + ", used again without one: " + again(codec));
        codec.release();
        thread.quit();
    }

    private void encoder() throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AAC);
        codec.configure(aac(), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        add("encoder: reset: " + call(codec::reset));
        codec.configure(aac(), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        String used = use(codec, new byte[1920], 10);
        add("encoder: used again: " + (used.endsWith("then the end") ? "to the end" : used));
        add("device encoder: " + used);
        codec.release();
    }

    private void released() throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        codec.release();
        add("released: reset: " + call(codec::reset));
    }
}
