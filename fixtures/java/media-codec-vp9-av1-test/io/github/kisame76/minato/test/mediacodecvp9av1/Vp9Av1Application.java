package io.github.kisame76.minato.test.mediacodecvp9av1;

import android.app.Application;
import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaPlayer;
import android.util.Log;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.zip.CRC32;

/**
 * MediaCodec's VP9 and AV1 decoders on Minato's own streams (tools/make-vp9-av1-sample.sh). Decoding is exact by the
 * standards, so every frame's samples are every decoder's. From Application.onCreate, first small's VP9 in an
 * MP4 file, which MediaPlayer prepares before anything asked for a codec; then for both types:
 * - the list has a decoder of the type, with adaptive playback and the 8-bit main profile;
 * - small (320 x 180) and large (640 x 360) in ByteBuffer mode, and VP9's hidden, whose never shown frames are units
 *   of their own and give no output: each frame's time and the CRC32s of its planes inside the crop;
 * - small, large, small in one decoder: the format changes, the frames of each size and all their samples;
 * - three frames, a flush, and the other size from its key frame, as a seek does;
 * - the container's record (WebM's CodecPrivate, MP4's av1C) as csd-0, and again as a buffer flagged as codec config:
 *   no output of its own, the frames unchanged;
 * - into an ImageReader's surface;
 * - a stream without its key frame, and (VP9) a key frame or a later one cut in half: the frames before it, the
 *   exception, and the same decoder after a reset. Android's AV1 decoder never ends after a cut key frame: left out.
 * The decoder is the first that is not the emulator's goldfish one. Each wait is bounded; it logs with the tag
 * media-codec-vp9-av1-test and ends with "done".
 */
public class Vp9Av1Application extends Application {
    private static final String TAG = "media-codec-vp9-av1-test";
    private static final String VP9 = MediaFormat.MIMETYPE_VIDEO_VP9, AV1 = MediaFormat.MIMETYPE_VIDEO_AV1;
    private static final long PIECE_US = 400000;

    /** What is queued as one input buffer. */
    private static final class Unit {
        byte[] bytes;
        long time;
        int flags;

        Unit(byte[] bytes, long time, int flags) {
            this.bytes = bytes;
            this.time = time;
            this.flags = flags;
        }
    }

    /** What came out of a run, in order: formats and frames of one size counted together, and all samples' CRC32. */
    private static final class Order {
        private final StringBuilder line = new StringBuilder();
        private final CRC32 samples = new CRC32();
        private String size = "", format = "";
        private int count;

        void frame(String frame, long time, byte[][] planes) {
            if (!frame.equals(size)) close();
            size = frame;
            count++;
            samples.update(ByteBuffer.allocate(8).putLong(time).array());
            for (byte[] plane : planes) samples.update(plane);
        }

        void format(String next) {
            if (!next.equals(format)) event("format " + next);
            format = next;
        }

        void event(String what) {
            close();
            line.append(line.length() > 0 ? ", " : "").append(what);
        }

        private void close() {
            if (count > 0) line.append(line.length() > 0 ? ", " : "").append(count).append(" frames ").append(size);
            count = 0;
            size = "";
        }

        void log(String name) {
            close();
            Log.i(TAG, name + ": " + line + "; samples " + Long.toHexString(samples.getValue()));
        }
    }

    private interface Frames {
        void frame(String size, long time, byte[][] planes);
    }

    private interface Step {
        void run() throws Exception;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        step("VP9 file", () -> file(this));
        step("VP9", () -> decode(this, "VP9", VP9, ".vp9", ".idx9"));
        step("AV1", () -> decode(this, "AV1", AV1, ".av1", ".idx1"));
        Log.i(TAG, "done");
    }

    private static void step(String name, Step step) {
        try {
            step.run();
        } catch (Throwable t) {
            Log.i(TAG, name + " failed: " + t.getClass().getName());
            Log.i(TAG + "-device", name + ": " + Log.getStackTraceString(t));
        }
    }

    private static void file(Context context) throws IOException {
        MediaPlayer player = new MediaPlayer();
        try (AssetFileDescriptor file = context.getAssets().openFd("small.mp4")) {
            player.setDataSource(file.getFileDescriptor(), file.getStartOffset(), file.getLength());
            player.prepare();
            Log.i(TAG, "VP9 file: " + player.getVideoWidth() + "x" + player.getVideoHeight() + ", "
                    + player.getDuration() + " ms");
        } finally {
            player.release();
        }
    }

    private static void decode(Context context, String name, String type, String bytes, String index)
            throws IOException {
        String decoder = decoder(type);
        if (decoder == null) return;
        List<Unit> small = load(context, "small", bytes, index), large = load(context, "large", bytes, index);
        step(name + " small", () -> every(name + " small", decoder, type, small));
        step(name + " large", () -> every(name + " large", decoder, type, large));
        if (type.equals(VP9)) {
            List<Unit> hidden = load(context, "hidden", bytes, index);
            step(name + " hidden", () -> every(name + " hidden", decoder, type, hidden));
        }
        step(name + " sizes", () -> {
            Order order = new Order();
            MediaCodec codec = started(decoder, format(type, null), null);
            run(codec, join(small, large, small), order, order::frame, Integer.MAX_VALUE);
            order.log(name + " sizes");
            end(codec);
        });
        step(name + " flush", () -> {
            Order order = new Order();
            MediaCodec codec = started(decoder, format(type, null), null);
            run(codec, small, order, order::frame, 3);
            codec.flush();
            order.event("flush");
            run(codec, large, order, order::frame, Integer.MAX_VALUE);
            order.log(name + " flush");
            end(codec);
        });
        byte[] record = record(type, small.get(0).bytes);
        step(name + " csd-0", () -> {
            Order order = new Order();
            MediaCodec codec = started(decoder, format(type, record), null);
            run(codec, small, order, order::frame, Integer.MAX_VALUE);
            order.log(name + " csd-0");
            end(codec);
        });
        step(name + " codec config", () -> {
            Order order = new Order();
            MediaCodec codec = started(decoder, format(type, null), null);
            List<Unit> units = new ArrayList<>(small);
            units.add(0, new Unit(record, 0, MediaCodec.BUFFER_FLAG_CODEC_CONFIG));
            run(codec, units, order, order::frame, Integer.MAX_VALUE);
            order.log(name + " codec config");
            end(codec);
        });
        step(name + " reader", () -> reader(name + " reader", decoder, type, join(small, large)));
        step(name + " no key frame",
                () -> broken(name + " no key frame", decoder, type, small.subList(3, small.size()), small));
        if (type.equals(VP9)) {
            step(name + " cut key frame", () -> broken(name + " cut key frame", decoder, type, cut(small, 0), small));
            step(name + " cut frame", () -> broken(name + " cut frame", decoder, type, cut(small, 4), small));
        }
    }

    /** The units with the half of one of them. */
    private static List<Unit> cut(List<Unit> units, int which) {
        List<Unit> all = new ArrayList<>(units);
        Unit unit = units.get(which);
        all.set(which, new Unit(Arrays.copyOf(unit.bytes, unit.bytes.length / 2), unit.time, unit.flags));
        return all;
    }

    /** Units a decoder cannot decode, then a reset and the whole stream. */
    private static void broken(String name, String decoder, String type, List<Unit> units, List<Unit> whole)
            throws IOException {
        Order order = new Order();
        MediaCodec codec = started(decoder, format(type, null), null);
        try {
            if (!run(codec, units, order, order::frame, Integer.MAX_VALUE, 2000, 100000)) {
                order.event("nothing more");
            }
        } catch (MediaCodec.CodecException e) {
            order.event("CodecException, recoverable " + e.isRecoverable() + ", transient " + e.isTransient());
            Log.i(TAG + "-device", name + ": " + e + ", " + e.getErrorCode() + ", " + e.getDiagnosticInfo());
        } catch (IllegalStateException e) {
            order.event(e.getClass().getSimpleName());
        }
        try {
            codec.dequeueOutputBuffer(new MediaCodec.BufferInfo(), 0);
            order.event("goes on");
        } catch (IllegalStateException e) {
            order.event("then " + e.getClass().getSimpleName());
        }
        order.log(name);
        codec.reset();
        codec.configure(format(type, null), null, null, 0);
        codec.start();
        Order again = new Order();
        run(codec, whole, again, again::frame, Integer.MAX_VALUE);
        again.log(name + ", after a reset");
        end(codec);
    }

    /** The first decoder of the type that is not the emulator's goldfish one. */
    private static String decoder(String type) {
        for (MediaCodecInfo info : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
            if (info.isEncoder() || info.getName().contains(".goldfish.")) continue;
            if (!Arrays.asList(info.getSupportedTypes()).contains(type)) continue;
            MediaCodecInfo.CodecCapabilities capabilities = info.getCapabilitiesForType(type);
            boolean main = false;
            for (MediaCodecInfo.CodecProfileLevel level : capabilities.profileLevels) {
                main |= level.profile == MediaCodecInfo.CodecProfileLevel.VP9Profile0;  // AV1ProfileMain8 is 1 too
            }
            Log.i(TAG, "a decoder of " + type + ", adaptive playback: "
                    + capabilities.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_AdaptivePlayback)
                    + ", the main profile: " + main + ", 640x360: "
                    + capabilities.getVideoCapabilities().isSizeSupported(640, 360));
            Log.i(TAG + "-device", type + ": " + info.getName());
            return info.getName();
        }
        Log.i(TAG, "no decoder of " + type);
        return null;
    }

    /** WebM's CodecPrivate of VP9 (profile 0, level 1, 8 bits, 4:2:0), or av1C with the stream's sequence header. */
    private static byte[] record(String type, byte[] first) {
        if (type.equals(VP9)) return new byte[] {1, 1, 0, 2, 1, 10, 3, 1, 8, 4, 1, 1};
        // The first unit: a temporal delimiter (12 00), the sequence header with its size, the frame.
        int size = 2 + first[3];
        byte[] record = new byte[4 + size];
        record[0] = (byte) 0x81;
        record[2] = 0x0c;  // Main, level 2.0, 8 bits, 4:2:0
        System.arraycopy(first, 2, record, 4, size);
        return record;
    }

    private static MediaFormat format(String type, byte[] record) {
        MediaFormat format = MediaFormat.createVideoFormat(type, 320, 180);
        format.setInteger(MediaFormat.KEY_MAX_WIDTH, 640);
        format.setInteger(MediaFormat.KEY_MAX_HEIGHT, 360);
        if (record != null) format.setByteBuffer("csd-0", ByteBuffer.wrap(record));
        return format;
    }

    private static MediaCodec started(String name, MediaFormat format, Surface surface) throws IOException {
        MediaCodec codec = MediaCodec.createByCodecName(name);
        codec.configure(format, surface, null, 0);
        codec.start();
        return codec;
    }

    private static void end(MediaCodec codec) {
        codec.stop();
        codec.release();
    }

    private static List<Unit> load(Context context, String name, String bytes, String index) throws IOException {
        byte[] stream = read(context.getAssets().open(name + bytes));
        List<Unit> units = new ArrayList<>();
        for (String line : new String(read(context.getAssets().open(name + index)), "UTF-8").split("\n")) {
            String[] parts = line.split(" ");
            int at = Integer.parseInt(parts[0]);
            units.add(new Unit(Arrays.copyOfRange(stream, at, at + Integer.parseInt(parts[1])),
                    Long.parseLong(parts[2]), 0));
        }
        return units;
    }

    private static byte[] read(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] chunk = new byte[8192];
        for (int n; (n = in.read(chunk)) > 0; ) {
            out.write(chunk, 0, n);
        }
        in.close();
        return out.toByteArray();
    }

    /** The streams one after another, each later by a piece's time than the one before. */
    @SafeVarargs
    private static List<Unit> join(List<Unit>... pieces) {
        List<Unit> all = new ArrayList<>();
        for (int piece = 0; piece < pieces.length; piece++) {
            for (Unit unit : pieces[piece]) all.add(new Unit(unit.bytes, unit.time + piece * PIECE_US, unit.flags));
        }
        return all;
    }

    private static String size(MediaFormat format) {
        if (!format.containsKey("crop-right")) {
            return format.getInteger(MediaFormat.KEY_WIDTH) + "x" + format.getInteger(MediaFormat.KEY_HEIGHT);
        }
        return (format.getInteger("crop-right") - format.getInteger("crop-left") + 1) + "x"
                + (format.getInteger("crop-bottom") - format.getInteger("crop-top") + 1);
    }

    private static String size(Image image) {
        Rect crop = image.getCropRect();
        return crop.width() + "x" + crop.height();
    }

    /** Each plane's samples inside the crop. */
    private static byte[][] samples(Image image) {
        Rect crop = image.getCropRect();
        Image.Plane[] planes = image.getPlanes();
        byte[][] samples = new byte[planes.length][];
        for (int p = 0; p < planes.length; p++) {
            int shift = p == 0 ? 0 : 1, row = planes[p].getRowStride(), pixel = planes[p].getPixelStride(), at = 0;
            int left = crop.left >> shift, right = (crop.right + shift) >> shift;
            int top = crop.top >> shift, bottom = (crop.bottom + shift) >> shift;
            ByteBuffer buffer = planes[p].getBuffer();
            samples[p] = new byte[(right - left) * (bottom - top)];
            for (int y = top; y < bottom; y++) {
                for (int x = left; x < right; x++) samples[p][at++] = buffer.get(y * row + x * pixel);
            }
        }
        return samples;
    }

    private static String crc(byte[] bytes) {
        CRC32 crc = new CRC32();
        crc.update(bytes);
        return Long.toHexString(crc.getValue());
    }

    /** Decodes the units to their end, or until `wanted` frames came, each frame's image to `frames`. */
    private static void run(MediaCodec codec, List<Unit> units, Order order, Frames frames, int wanted) {
        if (!run(codec, units, order, frames, wanted, 20000, 5000) && order != null) order.event("no end");
    }

    /**
     * False when neither the end nor `wanted` frames have come and nothing came for `patience` ms. A `wait` in us
     * longer than a decode gives each unit's frame before the next unit.
     */
    private static boolean run(MediaCodec codec, List<Unit> units, Order order, Frames frames, int wanted,
            int patience, long wait) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean ended = false;
        long last = System.currentTimeMillis();
        int count = 0;
        for (int next = 0; !ended && count < wanted; ) {
            if (System.currentTimeMillis() - last > patience) return false;
            int in = next <= units.size() ? codec.dequeueInputBuffer(5000) : -1;
            if (in >= 0 && next == units.size()) {
                codec.queueInputBuffer(in, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                next++;
            } else if (in >= 0) {
                Unit unit = units.get(next++);
                codec.getInputBuffer(in).put(unit.bytes);
                codec.queueInputBuffer(in, 0, unit.bytes.length, unit.time, unit.flags);
            }
            int out = codec.dequeueOutputBuffer(info, wait);
            while (out < 0 && out != MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED && order != null) {
                    order.format(size(codec.getOutputFormat()));
                }
                out = codec.dequeueOutputBuffer(info, wait);  // the frame that the format is for
            }
            if (out < 0) continue;
            last = System.currentTimeMillis();
            ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
            if (info.size > 0) {
                Image image = codec.getOutputImage(out);
                frames.frame(size(image), info.presentationTimeUs, samples(image));
                image.close();
                count++;
            }
            codec.releaseOutputBuffer(out, false);
        }
        if (ended && order != null) order.event("end");
        return true;
    }

    /** A stream in ByteBuffer mode, a line for every frame. */
    private static void every(String name, String decoder, String type, List<Unit> units) throws IOException {
        int[] count = {0};
        MediaCodec codec = started(decoder, format(type, null), null);
        run(codec, units, null, (size, time, planes) -> {
            count[0]++;
            Log.i(TAG, name + ": pts " + time + ", " + size + ", Y " + crc(planes[0]) + " U " + crc(planes[1]) + " V "
                    + crc(planes[2]));
        }, Integer.MAX_VALUE);
        Log.i(TAG, name + ": " + count[0] + " frames");
        end(codec);
    }

    /** Every frame rendered into an ImageReader's surface, and read from its image. */
    private static void reader(String name, String decoder, String type, List<Unit> units) throws Exception {
        Order order = new Order();
        ImageReader reader = ImageReader.newInstance(320, 180, ImageFormat.YUV_420_888, 3);
        MediaCodec codec = started(decoder, format(type, null), reader.getSurface());
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean ended = false;
        long deadline = System.currentTimeMillis() + 20000;
        for (int next = 0; !ended && System.currentTimeMillis() < deadline; ) {
            int in = next <= units.size() ? codec.dequeueInputBuffer(5000) : -1;
            if (in >= 0 && next == units.size()) {
                codec.queueInputBuffer(in, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                next++;
            } else if (in >= 0) {
                Unit unit = units.get(next++);
                codec.getInputBuffer(in).put(unit.bytes);
                codec.queueInputBuffer(in, 0, unit.bytes.length, unit.time, unit.flags);
            }
            int out = codec.dequeueOutputBuffer(info, 5000);
            if (out < 0) continue;
            ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
            boolean frame = info.size > 0;
            codec.releaseOutputBuffer(out, frame);
            Image image = null;
            for (int tries = 0; frame && image == null && tries < 400; tries++) {
                image = reader.acquireNextImage();
                if (image == null) Thread.sleep(5);
            }
            if (image != null) {
                order.frame(size(image), image.getTimestamp() / 1000, samples(image));
                image.close();
            } else if (frame) {
                order.event("no image");
            }
        }
        if (ended) order.event("end");
        order.log(name);
        end(codec);
        reader.close();
    }
}
