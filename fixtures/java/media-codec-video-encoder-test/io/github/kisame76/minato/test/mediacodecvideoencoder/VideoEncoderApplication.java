package io.github.kisame76.minato.test.mediacodecvideoencoder;

import android.app.Application;
import android.content.Context;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecInfo.CodecCapabilities;
import android.media.MediaCodecInfo.CodecProfileLevel;
import android.media.MediaCodecInfo.EncoderCapabilities;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The test of MediaCodec's H.264 encoder with ByteBuffer input. Encoders differ in their bytes, names and strides, so
 * what an app builds on is compared: the order of the first outputs (the format change with csd-0 and csd-1, the codec
 * config buffer, the first units) with their NAL unit types, flags and times; the unit count; which units are key
 * frames; the end. The units are decoded back with the H.264 decoder, and each frame's bar must be where the app drew
 * it. Names, sizes and strides go to the device tag. From a thread that Application.attachBaseContext starts:
 * - MediaCodecList: an encoder of video/avc, its color formats, profile, sizes and bit rate modes;
 * - 60 frames through getInputImage at 640x360 and 1280x720, a key frame each second;
 * - frames through getInputBuffer as NV12 and as I420, whose colours must come back the right way round;
 * - a sync frame asked for with setParameters, a flush in the middle, the asynchronous mode;
 * - formats the encoder refuses.
 * Each wait is bounded; it logs with the tag media-codec-video-encoder-test and ends with "done".
 */
public class VideoEncoderApplication extends Application {
    private static final String TAG = "media-codec-video-encoder-test";
    private static final String AVC = MediaFormat.MIMETYPE_VIDEO_AVC;
    private static final long WAIT_US = 10_000;
    private static final int RATE = 30;
    private static final int CONFIG = MediaCodec.BUFFER_FLAG_CODEC_CONFIG;
    private static final int KEY = MediaCodec.BUFFER_FLAG_KEY_FRAME;
    private static final int END = MediaCodec.BUFFER_FLAG_END_OF_STREAM;

    private final List<String> lines = new ArrayList<>();

    private interface Step {
        void run() throws Exception;
    }

    /** One output with bytes: a unit or the config buffer. */
    private static class Unit {
        byte[] bytes;
        int flags;
        long time;
    }

    /** What an encoder gave: its units without the config, the config, its outputs' order, the end. */
    private static class Encoded {
        final List<Unit> units = new ArrayList<>();
        final List<String> order = new ArrayList<>();
        Unit config;
        MediaFormat format;
        int configs;
        String end = "none";
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            step("list", this::list);
            step("640x360", () -> images("640x360", 640, 360));
            step("1280x720", () -> images("1280x720", 1280, 720));
            step("NV12", () -> buffers("NV12", CodecCapabilities.COLOR_FormatYUV420SemiPlanar));
            step("I420", () -> buffers("I420", CodecCapabilities.COLOR_FormatYUV420Planar));
            step("intervals", this::intervals);
            step("sync frame", this::syncFrame);
            step("flush", this::flushed);
            step("asynchronous", this::asynchronous);
            step("refused", this::refused);
            add("done");
            log();
        }, TAG).start();
    }

    private void step(String name, Step step) {
        try {
            step.run();
        } catch (Throwable t) {
            add(name + ": failed: " + t.getClass().getName());
            add("device " + name + ": " + Log.getStackTraceString(t));
        }
        log();
    }

    private void add(String line) {
        synchronized (lines) {
            lines.add(line);
        }
    }

    /** The lines, those that start with "device " to the device tag, a pause after every 10 (liblog drops lines). */
    private void log() {
        int count = 0;
        synchronized (lines) {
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
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static MediaFormat format(int width, int height, int color) {
        MediaFormat format = MediaFormat.createVideoFormat(AVC, width, height);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, color);
        format.setInteger(MediaFormat.KEY_BIT_RATE, width * height * 4);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, RATE);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        return format;
    }

    private static MediaFormat flexible(int width, int height) {
        return format(width, height, CodecCapabilities.COLOR_FormatYUV420Flexible);
    }

    private static MediaCodec started(MediaFormat format) throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AVC);
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        return codec;
    }

    private static long timeOf(int frame) {
        return frame * 1_000_000L / RATE;
    }

    /** The bar's left edge in a frame: 32 pixels wide, 4 pixels further each frame, white on dark grey. */
    private static int barOf(int frame, int width) {
        return frame * 4 % (width - 32);
    }

    /** The NAL unit types of Annex B bytes, SEI and delimiters left out (encoders differ in them). */
    private static String types(byte[] bytes) {
        StringBuilder out = new StringBuilder();
        for (int at = 0; at + 3 < bytes.length; at++) {
            if (bytes[at] != 0 || bytes[at + 1] != 0 || bytes[at + 2] != 1) continue;
            int type = bytes[at + 3] & 0x1f;
            if (type == 6 || type == 9) continue;
            if (out.length() > 0) out.append(' ');
            out.append(type);
            at += 3;
        }
        return out.toString();
    }

    private static boolean startCode(byte[] bytes) {
        return bytes.length > 4 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 && bytes[3] == 1;
    }

    private static byte[] bytes(ByteBuffer buffer) {
        ByteBuffer copy = buffer.duplicate();
        byte[] out = new byte[copy.remaining()];
        copy.get(out);
        return out;
    }

    private static String csd(MediaFormat format, String key) {
        if (!format.containsKey(key)) return "none";
        byte[] data = bytes(format.getByteBuffer(key));
        return "NAL " + types(data) + (startCode(data) ? "" : " without a 4-byte start code");
    }

    private void list() {
        MediaCodecList codecs = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        MediaCodecInfo found = null;
        for (MediaCodecInfo info : codecs.getCodecInfos()) {
            if (!info.isEncoder()) continue;
            for (String type : info.getSupportedTypes()) {
                if (type.startsWith("video/")) add("device encoder " + info.getName() + " of " + type);
                if (type.equalsIgnoreCase(AVC) && found == null) found = info;
            }
        }
        add("list: an encoder of video/avc " + (found != null));
        if (found == null) return;
        CodecCapabilities caps = found.getCapabilitiesForType(AVC);
        boolean flexible = false, semi = false, planar = false, surface = false, baseline = false;
        for (int color : caps.colorFormats) {
            flexible |= color == CodecCapabilities.COLOR_FormatYUV420Flexible;
            semi |= color == CodecCapabilities.COLOR_FormatYUV420SemiPlanar;
            planar |= color == CodecCapabilities.COLOR_FormatYUV420Planar;
            surface |= color == CodecCapabilities.COLOR_FormatSurface;
            add("device color format " + color);
        }
        for (CodecProfileLevel level : caps.profileLevels) {
            baseline |= level.profile == CodecProfileLevel.AVCProfileBaseline;
            add("device profile " + level.profile + " level " + level.level);
        }
        add("list: flexible " + flexible + ", semiplanar " + semi + ", planar " + planar + ", surface " + surface
                + ", baseline " + baseline);
        MediaCodecInfo.VideoCapabilities video = caps.getVideoCapabilities();
        add("list: 640x360 at 30 " + video.areSizeAndRateSupported(640, 360, 30) + ", 1280x720 at 30 "
                + video.areSizeAndRateSupported(1280, 720, 30) + ", 2 Mbit/s "
                + video.getBitrateRange().contains(2_000_000));
        EncoderCapabilities encoder = caps.getEncoderCapabilities();
        add("list: VBR " + encoder.isBitrateModeSupported(EncoderCapabilities.BITRATE_MODE_VBR) + ", CBR "
                + encoder.isBitrateModeSupported(EncoderCapabilities.BITRATE_MODE_CBR) + ", CQ "
                + encoder.isBitrateModeSupported(EncoderCapabilities.BITRATE_MODE_CQ));
        add("list: found for 1280x720 " + (codecs.findEncoderForFormat(plain(1280, 720)) != null));
    }

    /** findEncoderForFormat takes no frame rate on some versions; this one has none. */
    private static MediaFormat plain(int width, int height) {
        return MediaFormat.createVideoFormat(AVC, width, height);
    }

    /** Draws frame `frame` into the input image: the bar in luma, Cb 90 and Cr 170 everywhere. */
    private static void draw(Image image, int frame) {
        int width = image.getWidth(), height = image.getHeight(), bar = barOf(frame, width);
        for (int plane = 0; plane < 3; plane++) {
            Image.Plane p = image.getPlanes()[plane];
            ByteBuffer buffer = p.getBuffer();
            int columns = plane == 0 ? width : width / 2, rows = plane == 0 ? height : height / 2;
            for (int row = 0; row < rows; row++) {
                for (int column = 0; column < columns; column++) {
                    int value = plane == 0 ? (column >= bar && column < bar + 32 ? 220 : 40) : plane == 1 ? 90 : 170;
                    buffer.put(row * p.getRowStride() + column * p.getPixelStride(), (byte) value);
                }
            }
        }
    }

    /** Takes the outputs that are ready, waiting `wait` for the first; true at the end of the stream. */
    private static boolean drain(MediaCodec codec, Encoded out, long wait) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (true) {
            int index = codec.dequeueOutputBuffer(info, wait);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                out.order.add("format");
                out.format = codec.getOutputFormat();
                continue;
            }
            if (index < 0) return false;
            Unit unit = new Unit();
            ByteBuffer buffer = codec.getOutputBuffer(index);
            buffer.position(info.offset).limit(info.offset + info.size);
            unit.bytes = bytes(buffer);
            unit.flags = info.flags;
            unit.time = info.presentationTimeUs;
            codec.releaseOutputBuffer(index, false);
            take(out, unit);
            if ((info.flags & END) != 0) return true;
            wait = 0;
        }
    }

    private static void take(Encoded out, Unit unit) {
        if ((unit.flags & CONFIG) != 0) {
            out.order.add("config");
            out.config = unit;
            out.configs++;
        } else if (unit.bytes.length > 0) {
            out.order.add("unit");
            out.units.add(unit);
        }
        if ((unit.flags & END) != 0) {
            out.end = (unit.bytes.length > 0 ? "on a unit" : "on an empty buffer") + ", flags " + unit.flags;
        }
    }

    /** Queues `count` frames through input images and the end on an empty buffer; every output taken. */
    private static Encoded encode(MediaCodec codec, int from, int count) {
        Encoded out = new Encoded();
        long deadline = System.nanoTime() + 60_000_000_000L;
        boolean ended = false;
        for (int frame = from; !ended && System.nanoTime() < deadline;) {
            if (frame <= from + count) {
                int index = codec.dequeueInputBuffer(WAIT_US);
                if (index >= 0 && frame == from + count) {
                    codec.queueInputBuffer(index, 0, 0, timeOf(frame), END);
                    frame++;
                } else if (index >= 0) {
                    int size = codec.getInputBuffer(index).capacity();
                    draw(codec.getInputImage(index), frame);
                    codec.queueInputBuffer(index, 0, size, timeOf(frame), 0);
                    frame++;
                }
            }
            ended = drain(codec, out, frame > from + count ? WAIT_US : 0);
        }
        return out;
    }

    private static String keys(Encoded out) {
        StringBuilder keys = new StringBuilder();
        for (int i = 0; i < out.units.size(); i++) {
            if ((out.units.get(i).flags & KEY) != 0) keys.append(keys.length() > 0 ? " " : "").append(i);
        }
        return keys.toString();
    }

    private void images(String label, int width, int height) throws Exception {
        MediaCodec codec = started(flexible(width, height));
        add("device " + label + ": input format " + codec.getInputFormat());
        Encoded out = encode(codec, 0, 60);
        codec.stop();
        codec.release();
        add(label + ": first outputs " + String.join(", ", out.order.subList(0, Math.min(4, out.order.size()))));
        if (out.format != null) {
            add(label + ": format " + out.format.getString(MediaFormat.KEY_MIME) + " "
                    + out.format.getInteger(MediaFormat.KEY_WIDTH) + "x" + out.format.getInteger(MediaFormat.KEY_HEIGHT)
                    + ", csd-0 " + csd(out.format, "csd-0") + ", csd-1 " + csd(out.format, "csd-1"));
            add("device " + label + ": output format " + out.format);
        }
        if (out.config != null) {
            add(label + ": config NAL " + types(out.config.bytes) + ", flags " + out.config.flags + ", time "
                    + out.config.time + ", configs " + out.configs);
        }
        for (int i = 0; i < Math.min(2, out.units.size()); i++) {
            Unit unit = out.units.get(i);
            add(label + ": unit " + i + " NAL " + types(unit.bytes) + ", flags " + unit.flags + ", time " + unit.time
                    + ", 4-byte start code " + startCode(unit.bytes));
        }
        boolean times = true;
        long size = 0;
        for (int i = 0; i < out.units.size(); i++) {
            times &= out.units.get(i).time == timeOf(i);
            size += out.units.get(i).bytes.length;
        }
        add(label + ": " + out.units.size() + " units, each at its frame's time " + times + ", key frames "
                + keys(out));
        add(label + ": end " + out.end);
        add("device " + label + ": " + size + " bytes");
        decode(label, out, width, height, 0, true);
    }

    /** The units decoded; each frame's bar within 2 pixels of where it was drawn, and the middle chroma. */
    private void decode(String label, Encoded encoded, int width, int height, int from, boolean bar) throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(AVC);
        codec.configure(MediaFormat.createVideoFormat(AVC, width, height), null, null, 0);
        codec.start();
        List<Unit> units = new ArrayList<>();
        if (encoded.config != null) units.add(encoded.config);
        units.addAll(encoded.units);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int next = 0, frames = 0, placed = 0, cb = 0, cr = 0;
        boolean ended = false;
        long deadline = System.nanoTime() + 60_000_000_000L;
        while (!ended && System.nanoTime() < deadline) {
            if (next <= units.size()) {
                int index = codec.dequeueInputBuffer(WAIT_US);
                if (index >= 0) {
                    if (next == units.size()) {
                        codec.queueInputBuffer(index, 0, 0, 0, END);
                    } else {
                        Unit unit = units.get(next);
                        ByteBuffer input = codec.getInputBuffer(index);
                        input.clear();
                        input.put(unit.bytes);
                        codec.queueInputBuffer(index, 0, unit.bytes.length, unit.time, unit.flags & CONFIG);
                    }
                    next++;
                }
            }
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index < 0) continue;
            ended = (info.flags & END) != 0;
            if (info.size > 0) {
                Image image = codec.getOutputImage(index);
                if (Math.abs(leftEdge(image) - barOf(from + frames, width)) <= 2) placed++;
                if (frames == 0) {
                    cb = sample(image, 1);
                    cr = sample(image, 2);
                }
                frames++;
            }
            codec.releaseOutputBuffer(index, false);
        }
        codec.stop();
        codec.release();
        add(label + ": decoded " + frames + " frames" + (bar ? ", the bar in its place in " + placed : "")
                + ", Cb near 90 " + (Math.abs(cb - 90) <= 6) + ", Cr near 170 " + (Math.abs(cr - 170) <= 6));
        add("device " + label + ": Cb " + cb + " Cr " + cr);
    }

    /** The first bright pixel of the middle row, -100 for none. */
    private static int leftEdge(Image image) {
        Image.Plane luma = image.getPlanes()[0];
        ByteBuffer buffer = luma.getBuffer();
        int row = image.getCropRect().height() / 2 * luma.getRowStride();
        for (int x = 0; x < image.getCropRect().width(); x++) {
            if ((buffer.get(row + x * luma.getPixelStride()) & 0xff) > 130) return x;
        }
        return -100;
    }

    private static int sample(Image image, int plane) {
        Image.Plane p = image.getPlanes()[plane];
        int row = image.getCropRect().height() / 4, column = image.getCropRect().width() / 4;
        return p.getBuffer().get(row * p.getRowStride() + column * p.getPixelStride()) & 0xff;
    }

    /** Ten frames of 320x240 laid out by hand, tightly packed. */
    private void buffers(String label, int color) throws Exception {
        final int width = 320, height = 240;
        MediaCodec codec = started(format(width, height, color));
        MediaFormat input = codec.getInputFormat();
        add("device " + label + ": input format " + input);
        Encoded out = new Encoded();
        boolean ended = false;
        long deadline = System.nanoTime() + 30_000_000_000L;
        for (int frame = 0; !ended && System.nanoTime() < deadline;) {
            int index = frame <= 10 ? codec.dequeueInputBuffer(WAIT_US) : -1;
            if (index >= 0 && frame == 10) {
                codec.queueInputBuffer(index, 0, 0, timeOf(frame++), END);
            } else if (index >= 0) {
                byte[] yuv = new byte[width * height * 3 / 2];
                int bar = barOf(frame, width), luma = width * height;
                for (int i = 0; i < luma; i++) {
                    yuv[i] = (byte) (i % width >= bar && i % width < bar + 32 ? 220 : 40);
                }
                for (int i = 0; i < luma / 4; i++) {
                    boolean planar = color == CodecCapabilities.COLOR_FormatYUV420Planar;
                    yuv[planar ? luma + i : luma + 2 * i] = 90;
                    yuv[planar ? luma + luma / 4 + i : luma + 2 * i + 1] = (byte) 170;
                }
                ByteBuffer buffer = codec.getInputBuffer(index);
                buffer.clear();
                buffer.put(yuv);
                codec.queueInputBuffer(index, 0, yuv.length, timeOf(frame++), 0);
            }
            ended = drain(codec, out, frame > 10 ? WAIT_US : 0);
        }
        codec.stop();
        codec.release();
        add(label + ": " + out.units.size() + " units, key frames " + keys(out));
        decode(label, out, width, height, 0, true);
    }

    /** A sync frame asked for before frame 10 of 20: a key frame at 10 or up to four frames later. */
    /** The key frames of an interval of 0, of less than 0, and of half a second as a float. */
    private void intervals() throws Exception {
        Number[] intervals = {0, -1, 0.5f};
        int[] frames = {5, 65, 40};
        for (int i = 0; i < intervals.length; i++) {
            MediaFormat format = flexible(320, 240);
            if (intervals[i] instanceof Float) {
                format.setFloat(MediaFormat.KEY_I_FRAME_INTERVAL, intervals[i].floatValue());
            } else {
                format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, intervals[i].intValue());
            }
            MediaCodec codec = started(format);
            Encoded out = encode(codec, 0, frames[i]);
            codec.stop();
            codec.release();
            add("interval " + intervals[i] + ": " + out.units.size() + " units, key frames " + keys(out));
        }
    }

    private void syncFrame() throws Exception {
        MediaCodec codec = started(flexible(320, 240));
        Encoded out = new Encoded();
        boolean ended = false;
        long deadline = System.nanoTime() + 30_000_000_000L;
        for (int frame = 0; !ended && System.nanoTime() < deadline;) {
            int index = frame <= 20 ? codec.dequeueInputBuffer(WAIT_US) : -1;
            if (index >= 0 && frame == 20) {
                codec.queueInputBuffer(index, 0, 0, timeOf(frame++), END);
            } else if (index >= 0) {
                if (frame == 10) {
                    Bundle parameters = new Bundle();
                    parameters.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    parameters.putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, 200_000);
                    codec.setParameters(parameters);
                }
                int size = codec.getInputBuffer(index).capacity();
                draw(codec.getInputImage(index), frame);
                codec.queueInputBuffer(index, 0, size, timeOf(frame++), 0);
            }
            ended = drain(codec, out, frame > 20 ? WAIT_US : 0);
        }
        codec.stop();
        codec.release();
        boolean asked = false;
        for (int i = 6; i < Math.min(15, out.units.size()); i++) asked |= (out.units.get(i).flags & KEY) != 0;
        add("sync frame: " + out.units.size() + " units, a key frame around the request " + asked);
        add("device sync frame: key frames " + keys(out));
    }

    /**
     * Five frames, a flush, then five more: what comes first after the flush. Whether it is a key frame is the
     * encoder's choice: Android's own goes on without one, though units that it refers to may have gone with the flush.
     */
    private void flushed() throws Exception {
        MediaCodec codec = started(flexible(320, 240));
        Encoded before = new Encoded();
        for (int frame = 0; frame < 5;) {
            int index = codec.dequeueInputBuffer(WAIT_US);
            if (index >= 0) {
                int size = codec.getInputBuffer(index).capacity();
                draw(codec.getInputImage(index), frame);
                codec.queueInputBuffer(index, 0, size, timeOf(frame++), 0);
            }
            drain(codec, before, 0);
        }
        long deadline = System.nanoTime() + 5_000_000_000L;
        while (before.units.isEmpty() && System.nanoTime() < deadline) drain(codec, before, WAIT_US);
        codec.flush();
        Encoded after = encode(codec, 5, 5);
        codec.stop();
        codec.release();
        add("flush: after it " + (after.order.isEmpty() ? "nothing" : after.order.get(0)) + " first, configs "
                + after.configs + ", " + after.units.size() + " units, the first at time "
                + (after.units.isEmpty() ? -1 : after.units.get(0).time));
        add("device flush: the first a key frame "
                + (!after.units.isEmpty() && (after.units.get(0).flags & KEY) != 0));
    }

    /** Ten frames through a callback on a handler of its own. */
    private void asynchronous() throws Exception {
        HandlerThread thread = new HandlerThread("encoder-callbacks");
        thread.start();
        CountDownLatch done = new CountDownLatch(1);
        Encoded out = new Encoded();
        MediaCodec codec = MediaCodec.createEncoderByType(AVC);
        codec.setCallback(new MediaCodec.Callback() {
            private int frame;

            @Override
            public void onInputBufferAvailable(MediaCodec codec, int index) {
                if (frame > 10) return;
                if (frame == 10) {
                    codec.queueInputBuffer(index, 0, 0, timeOf(frame++), END);
                    return;
                }
                int size = codec.getInputBuffer(index).capacity();
                draw(codec.getInputImage(index), frame);
                codec.queueInputBuffer(index, 0, size, timeOf(frame++), 0);
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec codec, int index, MediaCodec.BufferInfo info) {
                Unit unit = new Unit();
                ByteBuffer buffer = codec.getOutputBuffer(index);
                buffer.position(info.offset).limit(info.offset + info.size);
                unit.bytes = bytes(buffer);
                unit.flags = info.flags;
                unit.time = info.presentationTimeUs;
                take(out, unit);
                codec.releaseOutputBuffer(index, false);
                if ((info.flags & END) != 0) done.countDown();
            }

            @Override
            public void onError(MediaCodec codec, MediaCodec.CodecException e) {
                out.order.add("error");
                done.countDown();
            }

            @Override
            public void onOutputFormatChanged(MediaCodec codec, MediaFormat format) {
                out.order.add("format");
                out.format = format;
            }
        }, new Handler(thread.getLooper()));
        codec.configure(flexible(320, 240), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        boolean ended = done.await(30, TimeUnit.SECONDS);
        codec.stop();
        codec.release();
        thread.quitSafely();
        add("asynchronous: ended " + ended + ", first outputs "
                + String.join(", ", out.order.subList(0, Math.min(3, out.order.size()))) + ", " + out.units.size()
                + " units, end " + out.end);
    }

    private void refused() {
        MediaFormat format = flexible(320, 240);
        format.removeKey(MediaFormat.KEY_BIT_RATE);
        configure("without a bit rate", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
        format = flexible(320, 240);
        format.removeKey(MediaFormat.KEY_FRAME_RATE);
        configure("without a frame rate", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
        format = flexible(320, 240);
        format.removeKey(MediaFormat.KEY_I_FRAME_INTERVAL);
        configure("without a key frame interval", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
        format = flexible(320, 240);
        format.removeKey(MediaFormat.KEY_COLOR_FORMAT);
        configure("without a color format", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
        configure("without the encode flag", flexible(320, 240), 0);
        format = flexible(320, 240);
        format.setInteger(MediaFormat.KEY_BITRATE_MODE, EncoderCapabilities.BITRATE_MODE_CQ);
        configure("with constant quality", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
        configure("321x241", flexible(321, 241), MediaCodec.CONFIGURE_FLAG_ENCODE);
        format = flexible(320, 240);
        format.setFloat(MediaFormat.KEY_FRAME_RATE, 29.97f);
        configure("a frame rate as a float", format, MediaCodec.CONFIGURE_FLAG_ENCODE);
    }

    private void configure(String label, MediaFormat format, int flags) {
        MediaCodec codec = null;
        try {
            codec = MediaCodec.createEncoderByType(AVC);
            codec.configure(format, null, null, flags);
            add("refused: " + label + ": configured");
        } catch (Exception e) {
            add("refused: " + label + ": " + e.getClass().getName());
            add("device refused: " + label + ": " + e);
        } finally {
            if (codec != null) codec.release();
        }
    }
}
