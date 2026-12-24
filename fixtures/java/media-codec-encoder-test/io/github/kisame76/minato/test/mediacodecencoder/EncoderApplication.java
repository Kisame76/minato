package io.github.kisame76.minato.test.mediacodecencoder;

import android.app.Application;
import android.content.Context;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The test of MediaCodec's AAC encoder (c2.android.aac.encoder). Encoders differ in their bytes and in their delay,
 * so the units are compared by their structure: the order of the first outputs (the format change with csd-0, the
 * codec config buffer, the first units) with their sizes, flags and times; the unit count against a second's frames;
 * the times' steps; the end. The units are decoded back with the AAC decoder and compared coarsely: the tone's
 * frequency by rising zero crossings and its level by RMS, in the middle of the stream. Counts go to the device tag.
 * From a thread that Application.attachBaseContext starts:
 * - MediaCodecList: the encoders of audio/mp4a-latm by name, alias and flags, the first one's AAC-LC profile, rates,
 *   channels and bit rate, and findEncoderForFormat;
 * - a second of a 440 Hz sine encoded synchronously, in buffers of 1024 frames at the times of their first frames and
 *   the end on an empty buffer: 48000 Hz stereo at 128 kbit/s, and 44100 Hz mono at 64 kbit/s;
 * - a flush after some units and one before any output was taken, with later times after it: what comes first then;
 * - the same second in asynchronous mode;
 * - a configure at a rate the encoder does not take.
 * Each wait is bounded; it logs with the tag media-codec-encoder-test and ends with "done".
 */
public class EncoderApplication extends Application {
    private static final String TAG = "media-codec-encoder-test";
    private static final String AAC = MediaFormat.MIMETYPE_AUDIO_AAC;
    private static final long WAIT_US = 10_000;
    private static final int TONE_HZ = 440;

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            try {
                test();
            } catch (Throwable t) {
                add("failed: " + t);
                add("device " + Log.getStackTraceString(t));
            }
            add("done");
            flush();
        }, TAG).start();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** The lines, those that start with "device " to the device tag, a pause after every 10 (liblog drops lines). */
    private void flush() {
        int count = 0;
        for (String line : lines) {
            for (String part : line.split("\n")) {
                if (line.startsWith("device ")) {
                    Log.i(TAG + "-device", part.startsWith("device ") ? part.substring(7) : part);
                } else {
                    Log.i(TAG, part);
                }
                if (++count % 10 == 0) pause(5);
            }
        }
        lines.clear();
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static String hex(ByteBuffer buffer) {
        StringBuilder out = new StringBuilder();
        ByteBuffer copy = buffer.duplicate();
        while (copy.hasRemaining()) out.append(String.format("%02x", copy.get() & 0xff));
        return out.toString();
    }

    /** The keys an app reads from an encoder's format: its type, rate, channels and csd-0. */
    private static String described(MediaFormat format) {
        return "mime=" + format.getString(MediaFormat.KEY_MIME)
                + " sample-rate=" + (format.containsKey(MediaFormat.KEY_SAMPLE_RATE)
                        ? format.getInteger(MediaFormat.KEY_SAMPLE_RATE) : "none")
                + " channel-count=" + (format.containsKey(MediaFormat.KEY_CHANNEL_COUNT)
                        ? format.getInteger(MediaFormat.KEY_CHANNEL_COUNT) : "none")
                + " csd-0=" + (format.containsKey("csd-0") ? hex(format.getByteBuffer("csd-0")) : "none");
    }

    private static MediaFormat format(int rate, int channels, int bitrate) {
        MediaFormat format = MediaFormat.createAudioFormat(AAC, rate, channels);
        format.setInteger(MediaFormat.KEY_BIT_RATE, bitrate);
        format.setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC);
        return format;
    }

    /** A second of the tone at half of full scale, 16-bit, the same in every channel. */
    private static short[] tone(int rate, int channels) {
        short[] samples = new short[rate * channels];
        for (int frame = 0; frame < rate; frame++) {
            short value = (short) Math.round(Math.sin(2 * Math.PI * TONE_HZ * frame / rate) * 16384);
            for (int channel = 0; channel < channels; channel++) samples[frame * channels + channel] = value;
        }
        return samples;
    }

    private void test() throws Exception {
        list();
        encode("48000 Hz stereo", 48000, 2, 128000);
        encode("44100 Hz mono", 44100, 1, 64000);
        flushed("flush after units", 2);
        flushed("flush before any output", 0);
        asynchronous();
        MediaCodec codec = MediaCodec.createEncoderByType(AAC);
        try {
            codec.configure(format(96000, 2, 128000), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            add("96000 Hz: configured, sample-rate " + codec.getOutputFormat().getInteger(
                    MediaFormat.KEY_SAMPLE_RATE) + " out, " + codec.getInputFormat().getInteger(
                    MediaFormat.KEY_SAMPLE_RATE) + " in");
        } catch (Exception e) {
            add("96000 Hz: " + e.getClass().getName());
        } finally {
            codec.release();
        }
    }

    /** The list's AAC encoders, the first one's capabilities, and the one found for the stereo format. */
    private void list() {
        MediaCodecList codecs = new MediaCodecList(MediaCodecList.ALL_CODECS);
        boolean first = true;
        for (MediaCodecInfo info : codecs.getCodecInfos()) {
            if (!info.isEncoder() || !Arrays.asList(info.getSupportedTypes()).contains(AAC)) continue;
            add("encoder " + info.getName() + ": canonical " + info.getCanonicalName() + ", alias " + info.isAlias()
                    + ", software " + info.isSoftwareOnly() + ", hardware " + info.isHardwareAccelerated()
                    + ", vendor " + info.isVendor());
            if (!first) continue;
            first = false;
            MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(AAC);
            boolean lc = false;
            for (MediaCodecInfo.CodecProfileLevel level : caps.profileLevels) {
                lc |= level.profile == MediaCodecInfo.CodecProfileLevel.AACObjectLC;
            }
            MediaCodecInfo.AudioCapabilities audio = caps.getAudioCapabilities();
            add("  AAC-LC " + lc + ", 48000 Hz " + audio.isSampleRateSupported(48000) + ", 44100 Hz "
                    + audio.isSampleRateSupported(44100) + ", stereo " + (audio.getMaxInputChannelCount() >= 2)
                    + ", 128 kbit/s " + audio.getBitrateRange().contains(128000) + ", encoder capabilities "
                    + (caps.getEncoderCapabilities() != null));
        }
        add("found for 48000 Hz stereo: " + codecs.findEncoderForFormat(format(48000, 2, 128000)));
    }

    /** One second of the tone encoded, logged by structure, and decoded back. */
    private void encode(String label, int rate, int channels, int bitrate) throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AAC);
        add(label + ": encoder " + codec.getName());
        codec.configure(format(rate, channels, bitrate), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        short[] samples = tone(rate, channels);
        int chunk = 1024 * channels;  // samples a buffer
        int fed = 0;  // samples queued
        boolean endQueued = false, ended = false, roomy = true;
        int outputs = 0, units = 0, empty = 0;
        long lastTime = -1;
        boolean stepping = true;
        long lowStep = 1024L * 1_000_000 / rate, highStep = (1024L * 1_000_000 + rate - 1) / rate;
        MediaFormat csdFormat = null;
        List<byte[]> encoded = new ArrayList<>();
        List<Long> times = new ArrayList<>();
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (!ended && System.nanoTime() < deadline) {
            if (!endQueued) {
                int index = codec.dequeueInputBuffer(WAIT_US);
                if (index >= 0) {
                    ByteBuffer input = codec.getInputBuffer(index);
                    long time = (long) (fed / channels) * 1_000_000 / rate;
                    if (fed >= samples.length) {
                        codec.queueInputBuffer(index, 0, 0, time, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                        endQueued = true;
                    } else {
                        int count = Math.min(chunk, samples.length - fed);
                        roomy &= input.capacity() >= count * 2;
                        input.clear();
                        input.order(ByteOrder.nativeOrder()).asShortBuffer().put(samples, fed, count);
                        codec.queueInputBuffer(index, 0, count * 2, time, 0);
                        fed += count;
                    }
                }
            }
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                if (outputs < 5) add(label + ": output " + outputs + ": format " + described(codec.getOutputFormat()));
                if (csdFormat == null) csdFormat = codec.getOutputFormat();
                outputs++;
            } else if (index >= 0) {
                ByteBuffer output = codec.getOutputBuffer(index);
                byte[] bytes = new byte[info.size];
                output.position(info.offset);
                output.get(bytes);
                boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (outputs < 5) {
                    add(label + ": output " + outputs + ": " + (config ? "config" : "unit") + " size "
                            + (config ? String.valueOf(info.size) : info.size > 0 ? "> 0" : "0") + ", flags "
                            + info.flags + ", time " + info.presentationTimeUs);
                }
                if (!config && info.size > 0) {
                    units++;
                    if (lastTime >= 0) {
                        long step = info.presentationTimeUs - lastTime;
                        stepping &= step >= lowStep && step <= highStep;
                    }
                    lastTime = info.presentationTimeUs;
                    encoded.add(bytes);
                    times.add(info.presentationTimeUs);
                } else if (!config && !ended) {
                    empty++;
                }
                if (ended) {
                    add(label + ": end: size " + (info.size > 0 ? "> 0" : "0") + ", time " + info.presentationTimeUs);
                }
                outputs++;
                codec.releaseOutputBuffer(index, false);
            }
        }
        add(label + ": ended " + ended + ", input buffers hold 1024 frames " + roomy);
        int least = rate / 1024 - 3, most = (rate + 2112 + 1023) / 1024 + 1;
        add(label + ": units about a second " + (units >= least && units <= most) + ", times step by 1024 frames "
                + stepping + ", empty ones before the end " + empty);
        add("device " + label + ": " + units + " units, last time " + lastTime);
        add(label + ": output format " + described(codec.getOutputFormat()));
        codec.stop();
        codec.release();
        if (csdFormat != null && csdFormat.containsKey("csd-0")) decode(label, csdFormat, encoded, times, rate,
                channels);
    }

    /** Buffer `count` of 1024 stereo frames of the tone queued at `time`; false when no input buffer came. */
    private static boolean queue(MediaCodec codec, short[] samples, int count, long time) {
        int index = codec.dequeueInputBuffer(1_000_000);
        if (index < 0) return false;
        codec.getInputBuffer(index).order(ByteOrder.nativeOrder()).asShortBuffer().put(samples, count * 2048, 2048);
        codec.queueInputBuffer(index, 0, 4096, time, 0);
        return true;
    }

    private static String described(MediaCodec.BufferInfo info) {
        return ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0 ? "config size " + info.size
                : "unit size " + (info.size > 0 ? "> 0" : "0")) + ", flags " + info.flags + ", time "
                + info.presentationTimeUs;
    }

    /** A flush once `units` units came out, then the first outputs of input whose times begin at 5 s. */
    private void flushed(String label, int units) throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AAC);
        codec.configure(format(48000, 2, 128000), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        short[] samples = tone(48000, 2);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean queued = true;
        for (int count = 0; count < 4; count++) queued &= queue(codec, samples, count, count * 21333L);
        for (int seen = 0, tries = 0; seen < units && tries < 200; tries++) {
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index < 0) continue;
            if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) seen++;
            codec.releaseOutputBuffer(index, false);
        }
        if (units == 0) pause(300);
        codec.flush();
        for (int count = 4; count < 10; count++) queued &= queue(codec, samples, count, 5_000_000 + count * 21333L);
        add(label + ": input buffers came " + queued);
        for (int seen = 0, tries = 0; seen < 4 && tries < 200; tries++) {
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                add(label + ": then format " + described(codec.getOutputFormat()));
                seen++;
            } else if (index >= 0) {
                add(label + ": then " + described(info));
                seen++;
                codec.releaseOutputBuffer(index, false);
            }
        }
        codec.stop();
        codec.release();
    }

    /** The second of the tone through callbacks: the first ones for outputs, the units' count and the end. */
    private void asynchronous() throws Exception {
        String label = "asynchronous";
        HandlerThread thread = new HandlerThread("encoder-callbacks");
        thread.start();
        CountDownLatch done = new CountDownLatch(1);
        List<String> outputs = Collections.synchronizedList(new ArrayList<>());
        int[] counts = new int[2];  // the buffers queued, the units
        short[] samples = tone(48000, 2);
        MediaCodec codec = MediaCodec.createEncoderByType(AAC);
        codec.setCallback(new MediaCodec.Callback() {
            @Override
            public void onInputBufferAvailable(MediaCodec codec, int index) {
                int count = counts[0]++;
                if (count > 46) return;
                if (count == 46) {
                    codec.queueInputBuffer(index, 0, 0, count * 21333L, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                    return;
                }
                codec.getInputBuffer(index).order(ByteOrder.nativeOrder()).asShortBuffer()
                        .put(samples, count * 2048, 2048);
                codec.queueInputBuffer(index, 0, 4096, count * 21333L, 0);
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec codec, int index, MediaCodec.BufferInfo info) {
                boolean end = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (outputs.size() < 4 || end) outputs.add(described(info));
                if (info.size > 0 && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) counts[1]++;
                codec.releaseOutputBuffer(index, false);
                if (end) done.countDown();
            }

            @Override
            public void onOutputFormatChanged(MediaCodec codec, MediaFormat format) {
                outputs.add("format " + described(format));
            }

            @Override
            public void onError(MediaCodec codec, MediaCodec.CodecException e) {
                outputs.add("error");
                done.countDown();
            }
        }, new Handler(thread.getLooper()));
        codec.configure(format(48000, 2, 128000), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        boolean ended = done.await(20, TimeUnit.SECONDS);
        codec.stop();
        codec.release();
        thread.quit();
        for (String output : outputs) add(label + ": " + output);
        add(label + ": ended " + ended + ", units about 46 " + (counts[1] >= 44 && counts[1] <= 50));
        add("device " + label + ": " + counts[1] + " units");
    }

    /** The units decoded with csd-0; the tone's frequency and level in the middle half second. */
    private void decode(String label, MediaFormat encoded, List<byte[]> units, List<Long> times, int rate,
            int channels) throws Exception {
        MediaFormat format = MediaFormat.createAudioFormat(AAC, rate, channels);
        format.setByteBuffer("csd-0", encoded.getByteBuffer("csd-0"));
        MediaCodec codec = MediaCodec.createDecoderByType(AAC);
        codec.configure(format, null, null, 0);
        codec.start();
        ByteArrayOutputStream pcm = new ByteArrayOutputStream();
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int next = 0;
        boolean ended = false;
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (!ended && System.nanoTime() < deadline) {
            if (next <= units.size()) {
                int index = codec.dequeueInputBuffer(WAIT_US);
                if (index >= 0) {
                    ByteBuffer input = codec.getInputBuffer(index);
                    input.clear();
                    if (next == units.size()) {
                        codec.queueInputBuffer(index, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                    } else {
                        input.put(units.get(next));
                        codec.queueInputBuffer(index, 0, units.get(next).length, times.get(next), 0);
                    }
                    next++;
                }
            }
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index >= 0) {
                ByteBuffer output = codec.getOutputBuffer(index);
                byte[] bytes = new byte[info.size];
                output.position(info.offset);
                output.get(bytes);
                pcm.write(bytes);
                ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                codec.releaseOutputBuffer(index, false);
            }
        }
        codec.stop();
        codec.release();
        short[] decoded = new short[pcm.size() / 2];
        ByteBuffer.wrap(pcm.toByteArray()).order(ByteOrder.nativeOrder()).asShortBuffer().get(decoded);
        int frames = decoded.length / channels;
        int from = rate / 4, to = from + rate / 2;  // the middle half second of the input's second
        if (to > frames) {
            add(label + ": decoded too short");
            add("device " + label + ": " + frames + " frames decoded");
            return;
        }
        int crossings = 0;
        boolean below = false;
        double sum = 0;
        for (int frame = from; frame < to; frame++) {
            int value = decoded[frame * channels];
            if (value < -1024) below = true;
            if (below && value >= 0) {
                crossings++;
                below = false;
            }
            sum += (double) value * value;
        }
        double hz = crossings * 2.0;  // in half a second
        double level = Math.sqrt(sum / (to - from)) / (16384 / Math.sqrt(2));
        add(label + ": decoded: tone near " + TONE_HZ + " Hz " + (Math.abs(hz - TONE_HZ) <= 4) + ", level kept "
                + (level > 0.8 && level < 1.25));
        add("device " + label + ": " + frames + " frames decoded, " + hz + " Hz, level " + level);
    }
}
