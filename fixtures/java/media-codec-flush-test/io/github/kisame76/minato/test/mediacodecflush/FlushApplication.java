package io.github.kisame76.minato.test.mediacodecflush;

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
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

/**
 * MediaCodec's flush as players seek with it, on an Opus decoder with packets of silence made here:
 * - in asynchronous mode: no callback after flush until start, then the decoder goes on; the calls allowed in between;
 *   start twice; and the mode after stop;
 * - in synchronous mode: start after flush, and the decoder without it;
 * - a dequeue that waits on another thread while flush, stop, reset or release comes, and a release under a thread
 *   that dequeues all the time, fifty times.
 */
public class FlushApplication extends Application {
    private static final String TAG = "media-codec-flush-test";
    private static final String OPUS = MediaFormat.MIMETYPE_AUDIO_OPUS;
    /** 20 ms of silence. */
    private static final byte[] SILENCE = {(byte) 0xf8, (byte) 0xff, (byte) 0xfe};

    private interface Step {
        void run() throws Exception;
    }

    private interface Use {
        void run(MediaCodec codec) throws Exception;
    }

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            step("asynchronous", this::asynchronous);
            step("synchronous", this::synchronous);
            step("waiting: flush", () -> waiting("flush", MediaCodec::flush));
            step("waiting: stop", () -> waiting("stop", MediaCodec::stop));
            step("waiting: reset", () -> waiting("reset", MediaCodec::reset));
            step("waiting: release", () -> waiting("release", MediaCodec::release));
            step("released in use", this::releasedInUse);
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

    /** What a call throws, or "fine". */
    private static String call(Step step) {
        try {
            step.run();
            return "fine";
        } catch (Exception e) {
            return e.getClass().getName();
        }
    }

    private static MediaCodec started() throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        codec.configure(opus(), null, null, 0);
        codec.start();
        return codec;
    }

    /** The callbacks' buffers, for the test's thread. */
    private static final class Events extends MediaCodec.Callback {
        final LinkedBlockingQueue<Integer> inputs = new LinkedBlockingQueue<>();
        final LinkedBlockingQueue<Object[]> outputs = new LinkedBlockingQueue<>();
        volatile int count;

        @Override
        public void onInputBufferAvailable(MediaCodec codec, int index) {
            count++;
            inputs.add(index);
        }

        @Override
        public void onOutputBufferAvailable(MediaCodec codec, int index, MediaCodec.BufferInfo info) {
            count++;
            outputs.add(new Object[] {index, info});
        }

        @Override
        public void onOutputFormatChanged(MediaCodec codec, MediaFormat format) {
            count++;
        }

        @Override
        public void onError(MediaCodec codec, MediaCodec.CodecException e) {
            count++;
        }
    }

    /** `packets` packets queued from `timeUs` on, 20 ms each, and what comes out until the last one's time. */
    private static String decode(MediaCodec codec, Events events, int packets, long timeUs) throws Exception {
        long last = timeUs + (packets - 1) * 20_000L, end = System.nanoTime() + 10_000_000_000L;
        int packet = 0;
        while (System.nanoTime() < end) {
            Integer index = packet < packets ? events.inputs.poll() : null;
            if (index != null) {
                codec.getInputBuffer(index).put(SILENCE);
                codec.queueInputBuffer(index, 0, SILENCE.length, timeUs + packet * 20_000L, 0);
                packet++;
            }
            // An output that is kept stops the input sooner or later, by the number of the codec's buffers.
            Object[] output = events.outputs.poll(10, TimeUnit.MILLISECONDS);
            if (output == null) continue;
            MediaCodec.BufferInfo info = (MediaCodec.BufferInfo) output[1];
            codec.releaseOutputBuffer((Integer) output[0], false);
            if (info.presentationTimeUs < timeUs && info.size > 0) return "an output of before the flush";
            if (info.presentationTimeUs >= last) return "up to the last packet";
        }
        return "only " + packet + " packets in, or not the last one's output";
    }

    private void asynchronous() throws Exception {
        HandlerThread thread = new HandlerThread("codec-callbacks");
        thread.start();
        Handler handler = new Handler(thread.getLooper());
        Events events = new Events();
        MediaCodec codec = MediaCodec.createDecoderByType(OPUS);
        codec.setCallback(events, handler);
        codec.configure(opus(), null, null, 0);
        codec.start();
        add("asynchronous: decoded " + decode(codec, events, 10, 0));
        for (int round = 1; round <= 2; round++) {
            add("asynchronous: flush " + round + ": " + call(codec::flush));
            pause(100);
            CountDownLatch before = new CountDownLatch(1);  // the callbacks posted before the flush
            handler.post(before::countDown);
            before.await();
            events.inputs.clear();
            events.outputs.clear();
            int count = events.count;
            pause(300);
            add("asynchronous: callbacks until start: " + (events.count - count));
            if (round == 1) {
                add("asynchronous: flushed: dequeueInputBuffer: " + call(() -> codec.dequeueInputBuffer(0))
                        + ", setCallback: " + call(() -> codec.setCallback(events, handler)) + ", getOutputFormat: "
                        + call(codec::getOutputFormat) + ", flush: " + call(codec::flush));
            }
            add("asynchronous: start: " + call(codec::start));
            add("asynchronous: decoded " + decode(codec, events, 10, round * 10_000_000L));
        }
        add("asynchronous: start again: " + call(codec::start));
        add("asynchronous: decoded " + decode(codec, events, 10, 30_000_000L));
        add("asynchronous: flush, then stop: " + call(codec::flush) + ", " + call(codec::stop));
        codec.configure(opus(), null, null, 0);
        codec.start();
        add("asynchronous: after stop without a callback: dequeueInputBuffer: "
                + call(() -> codec.dequeueInputBuffer(1_000_000)));
        codec.release();
        thread.quit();
    }

    private void synchronous() throws Exception {
        MediaCodec codec = started();
        add("synchronous: an input buffer: " + (codec.dequeueInputBuffer(5_000_000) >= 0));
        add("synchronous: flush: " + call(codec::flush) + ", start: " + call(codec::start));
        add("synchronous: an input buffer: " + (codec.dequeueInputBuffer(5_000_000) >= 0));
        codec.release();
    }

    /** What a dequeue without a limit on another thread does when `use` comes. */
    private void waiting(String name, Use use) throws Exception {
        MediaCodec codec = started();
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        // The configuration's format may come first.
        while (codec.dequeueOutputBuffer(info, 300_000) != MediaCodec.INFO_TRY_AGAIN_LATER) pause(1);
        String[] ended = {"still waiting"};
        Thread waiter = new Thread(() -> ended[0] = call(() -> codec.dequeueOutputBuffer(info, -1)), "waiter");
        waiter.start();
        pause(300);
        boolean waits = waiter.isAlive();
        String called = call(() -> use.run(codec));
        waiter.join(5_000);
        add("waiting: " + name + ": it waits " + waits + ", " + name + " " + called + ", the dequeue then "
                + ended[0]);
        codec.release();
        waiter.join(5_000);
    }

    private void releasedInUse() throws Exception {
        int rounds = 50, thrown = 0;
        for (int round = 0; round < rounds; round++) {
            MediaCodec codec = started();
            String[] ended = {"still running"};
            Thread user = new Thread(() -> ended[0] = call(() -> {
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                while (true) {
                    codec.dequeueInputBuffer(0);
                    int index = codec.dequeueOutputBuffer(info, 3_000);
                    if (index >= 0) codec.releaseOutputBuffer(index, false);
                }
            }), "user");
            user.start();
            pause(2 + round % 7);
            codec.release();
            user.join(5_000);
            if (ended[0].equals("java.lang.IllegalStateException")) thrown++;
            else add("device released in use: round " + round + ": " + ended[0]);
        }
        add("released in use: IllegalStateException on the other thread " + thrown + " times of " + rounds);
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }
}
