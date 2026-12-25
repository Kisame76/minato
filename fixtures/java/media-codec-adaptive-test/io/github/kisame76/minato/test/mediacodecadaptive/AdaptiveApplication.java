package io.github.kisame76.minato.test.mediacodecadaptive;

import android.app.Application;
import android.content.Context;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.zip.CRC32;

/**
 * A video decoder whose stream changes its size, as an adaptive stream's does (HLS and DASH players feed one decoder
 * segments of different sizes and never configure it again), on Minato's own streams (tools/make-h264-sample.sh
 * --sizes): small (320 x 180), large (640 x 360) and moved (large, its SPS under ID 1), 12 frames each, in one decoder
 * configured for small. Every run logs one line: the output formats and the frames in the order they came, frames of
 * one size counted together, and the CRC32 of every frame's time and samples inside its crop. A frame is named by its
 * image's crop; where getOutputFormat(index) names another size, that is said. From Application.attachBaseContext:
 * - the feature adaptive-playback of the H.264 and the HEVC decoder, and an input buffer that holds a unit of
 *   max-width x max-height, wider than the size configured;
 * - small, large, small in ByteBuffer mode, H.264 and HEVC: the format change comes between the last frame of the one
 *   size and the first of the other;
 * - the same with every input queued that the codec takes before a frame is taken, and with three output buffers held,
 *   so that a buffer of the old size is read after the new format came; the format of a buffer given back;
 * - the parameter sets as a buffer of their own (BUFFER_FLAG_CODEC_CONFIG); the new size's SPS under another ID;
 * - a flush, then the other size, as a seek does; the same before the app took the new format;
 * - asynchronous mode (setCallback), where onOutputFormatChanged comes in the same place;
 * - into a Surface: an ImageReader of small's size, whose images have the frames' sizes, and a SurfaceTexture whose
 *   default buffer size the app never set, drawn into a pbuffer: whether the picture's gradient is there.
 * Decoding is exact by the standard, so the samples are every decoder's. The decoder is the first that is not the
 * emulator's goldfish one, which hands frames out in decode order. Each wait is bounded; it logs with the tag
 * media-codec-adaptive-test and ends with "done".
 */
public class AdaptiveApplication extends Application {
    private static final String TAG = "media-codec-adaptive-test";
    private static final String AVC = MediaFormat.MIMETYPE_VIDEO_AVC, HEVC = MediaFormat.MIMETYPE_VIDEO_HEVC;
    private static final long PIECE_US = 400000;

    /** What is queued as one input buffer. */
    private static final class Unit {
        byte[] stream;
        int at, size, flags;
        long time;
    }

    /** What came out of a run, in order. */
    private static final class Order {
        private final StringBuilder line = new StringBuilder();
        private final CRC32 samples = new CRC32();
        private String frame = "", format = "";
        private int count;

        void frame(String size, long time, byte[] bytes) {
            if (!size.equals(frame)) {
                close();
                frame = size;
            }
            count++;
            samples.update(ByteBuffer.allocate(8).putLong(time).array());
            if (bytes != null) samples.update(bytes);
        }

        /** An output format, once while it stays the same (a decoder may announce it again). */
        void format(String size) {
            if (size.equals(format)) return;
            event("format " + size);
            format = size;
        }

        void event(String what) {
            close();
            line.append(line.length() > 0 ? ", " : "").append(what);
        }

        private void close() {
            if (count > 0) line.append(line.length() > 0 ? ", " : "").append(count).append(" frames ").append(frame);
            count = 0;
            frame = "";
        }

        void log(String name) {
            close();
            Log.i(TAG, name + ": " + line + "; samples " + Long.toHexString(samples.getValue()));
        }
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        try {
            String avc = decoder(AVC), hevc = decoder(HEVC);
            capacity(avc);
            List<Unit> sizes = join(load(base, "small"), load(base, "large"), load(base, "small"));
            step("buffers", () -> buffers("buffers", avc, AVC, sizes, false, 1));
            step("HEVC", () -> buffers("HEVC", hevc, HEVC,
                    join(load(base, "small", ".h265", ".idx5"), load(base, "large", ".h265", ".idx5"),
                            load(base, "small", ".h265", ".idx5")), false, 1));
            step("queued ahead", () -> buffers("queued ahead", avc, AVC, sizes, true, 1));
            step("three held", () -> buffers("three held", avc, AVC, sizes, true, 3));
            step("codec config", () -> buffers("codec config", avc, AVC, configs(sizes), false, 1));
            step("another ID", () -> buffers("another ID", avc, AVC,
                    join(load(base, "small"), load(base, "moved"), load(base, "small")), false, 1));
            step("flush", () -> flushed("flush", avc, load(base, "small"), load(base, "large"), 3));
            step("flush of a new format", () -> flushed("flush of a new format", avc,
                    join(load(base, "small"), load(base, "large")), load(base, "large"), 6));
            step("asynchronous", () -> asynchronous("asynchronous", avc, sizes));
            step("reader", () -> reader("reader", avc, sizes));
            step("texture", () -> texture("texture", avc, sizes));
        } catch (Throwable t) {
            failed("setting up", t);
        }
        Log.i(TAG, "done");
    }

    private interface Step {
        void run() throws Exception;
    }

    private static void step(String name, Step step) {
        try {
            step.run();
        } catch (Throwable t) {
            failed(name, t);
        }
    }

    private static void failed(String name, Throwable t) {
        Log.i(TAG, name + " failed: " + t.getClass().getName());
        Log.i(TAG + "-device", name + ": " + Log.getStackTraceString(t));
    }

    private static List<Unit> load(Context context, String name) throws IOException {
        return load(context, name, ".h264", ".idx");
    }

    private static List<Unit> load(Context context, String name, String bytes, String index) throws IOException {
        byte[] stream = read(context.getAssets().open(name + bytes));
        List<Unit> units = new ArrayList<>();
        for (String line : new String(read(context.getAssets().open(name + index)), "UTF-8").split("\n")) {
            String[] parts = line.split(" ");
            if (parts.length != 4) continue;
            Unit unit = new Unit();
            unit.stream = stream;
            unit.at = Integer.parseInt(parts[0]);
            unit.size = Integer.parseInt(parts[1]);
            unit.time = Long.parseLong(parts[2]);
            units.add(unit);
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
            for (Unit from : pieces[piece]) {
                Unit unit = new Unit();
                unit.stream = from.stream;
                unit.at = from.at;
                unit.size = from.size;
                unit.time = from.time + piece * PIECE_US;
                all.add(unit);
            }
        }
        return all;
    }

    /** The same H.264 units with the parameter sets that begin one queued before it, flagged as codec config. */
    private static List<Unit> configs(List<Unit> units) {
        List<Unit> all = new ArrayList<>();
        for (Unit from : units) {
            int sets = 0;
            ByteBuffer bytes = ByteBuffer.wrap(from.stream, from.at, from.size).slice();
            while (sets + 5 < from.size && ((bytes.get(sets + 4) & 31) == 7 || (bytes.get(sets + 4) & 31) == 8)) {
                sets += 4;
                while (sets + 4 <= from.size && bytes.getInt(sets) != 1) sets++;  // the next start code
            }
            if (sets > 0) {
                Unit config = new Unit();
                config.stream = from.stream;
                config.at = from.at;
                config.size = sets;
                config.time = from.time;
                config.flags = MediaCodec.BUFFER_FLAG_CODEC_CONFIG;
                all.add(config);
            }
            Unit rest = new Unit();
            rest.stream = from.stream;
            rest.at = from.at + sets;
            rest.size = from.size - sets;
            rest.time = from.time;
            all.add(rest);
        }
        return all;
    }

    /** The first decoder of the type that is not the emulator's goldfish one. */
    private static String decoder(String type) {
        for (MediaCodecInfo info : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
            if (info.isEncoder() || info.getName().contains(".goldfish.")) continue;
            if (!Arrays.asList(info.getSupportedTypes()).contains(type)) continue;
            Log.i(TAG, "a decoder of " + type + ", adaptive playback: " + info.getCapabilitiesForType(type)
                    .isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_AdaptivePlayback));
            Log.i(TAG + "-device", type + ": " + info.getName());
            return info.getName();
        }
        Log.i(TAG, "no decoder of " + type);
        return null;
    }

    private static MediaFormat small(String type) {
        MediaFormat format = MediaFormat.createVideoFormat(type, 320, 180);
        format.setInteger(MediaFormat.KEY_MAX_WIDTH, 640);
        format.setInteger(MediaFormat.KEY_MAX_HEIGHT, 360);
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

    /** An input buffer of a decoder configured for 320 x 180 at most 3840 x 2160: half of the largest frame's bytes. */
    private static void capacity(String name) throws IOException {
        MediaFormat format = MediaFormat.createVideoFormat(AVC, 320, 180);
        format.setInteger(MediaFormat.KEY_MAX_WIDTH, 3840);
        format.setInteger(MediaFormat.KEY_MAX_HEIGHT, 2160);
        MediaCodec codec = started(name, format, null);
        int capacity = codec.getInputBuffer(codec.dequeueInputBuffer(5000000)).capacity();
        Log.i(TAG, "an input buffer holds half of the largest frame: " + (capacity >= 3840 * 2160 * 3 / 4));
        Log.i(TAG + "-device", "input buffers of " + capacity);
        end(codec);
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
    private static byte[] samples(Image image) {
        Rect crop = image.getCropRect();
        int width = crop.width(), height = crop.height(), at = 0;
        byte[] samples = new byte[width * height + 2 * ((width + 1) / 2) * ((height + 1) / 2)];
        Image.Plane[] planes = image.getPlanes();
        for (int p = 0; p < planes.length; p++) {
            int shift = p == 0 ? 0 : 1, row = planes[p].getRowStride(), pixel = planes[p].getPixelStride();
            ByteBuffer buffer = planes[p].getBuffer();
            for (int y = crop.top >> shift; y < (crop.bottom + shift) >> shift; y++) {
                for (int x = crop.left >> shift; x < (crop.right + shift) >> shift; x++) {
                    samples[at++] = buffer.get(y * row + x * pixel);
                }
            }
        }
        return samples;
    }

    /** An output buffer's frame into `order`, by its image and its own format. */
    private static void take(Order order, MediaCodec codec, int index, long time) {
        String format = size(codec.getOutputFormat(index));
        Image image = codec.getOutputImage(index);
        if (image == null) {
            order.frame("without an image, format " + format, time, null);
            return;
        }
        String size = size(image);
        order.frame(size.equals(format) ? size : size + " but format " + format, time, samples(image));
        image.close();
    }

    private static void queue(MediaCodec codec, int index, List<Unit> units, int next) {
        if (next == units.size()) {
            codec.queueInputBuffer(index, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
            return;
        }
        Unit unit = units.get(next);
        ByteBuffer input = codec.getInputBuffer(index);
        input.clear();
        input.put(unit.stream, unit.at, unit.size);
        codec.queueInputBuffer(index, 0, unit.size, unit.time, unit.flags);
    }

    /** Queues units from `next` on, the end after the last, as long as the codec takes them; the next one's number. */
    private static int ahead(MediaCodec codec, List<Unit> units, int next) {
        while (next <= units.size()) {
            int in = codec.dequeueInputBuffer(next == 0 ? 1000000 : 100000);
            if (in < 0) break;
            queue(codec, in, units, next++);
        }
        return next;
    }

    /**
     * Decodes the units from `next` on and the end into `order`, reading each buffer once `held` are out, until the end
     * came or `wanted` frames did.
     */
    private static void run(Order order, MediaCodec codec, List<Unit> units, int next, int held, int wanted) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        ArrayDeque<long[]> out = new ArrayDeque<>();
        int frames = 0;
        boolean ended = false;
        long deadline = System.currentTimeMillis() + 20000;
        while (!ended && frames < wanted && System.currentTimeMillis() < deadline) {
            if (next <= units.size()) {
                int in = codec.dequeueInputBuffer(5000);
                if (in >= 0) queue(codec, in, units, next++);
            }
            int index = codec.dequeueOutputBuffer(info, 5000);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) order.format(size(codec.getOutputFormat()));
            if (index < 0) continue;
            ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
            if (ended && info.size == 0) {
                codec.releaseOutputBuffer(index, false);
            } else {
                out.add(new long[] {index, info.presentationTimeUs});
                frames++;
            }
            while (out.size() >= (ended ? 1 : held)) {
                long[] first = out.remove();
                take(order, codec, (int) first[0], first[1]);
                codec.releaseOutputBuffer((int) first[0], false);
            }
        }
        if (ended) order.event("end");
    }

    private static void buffers(String name, String decoder, String type, List<Unit> units, boolean ahead, int held)
            throws IOException {
        Order order = new Order();
        MediaCodec codec = started(decoder, small(type), null);
        run(order, codec, units, ahead ? ahead(codec, units, 0) : 0, held, Integer.MAX_VALUE);
        order.log(name);
        if (held > 1) {
            try {
                Log.i(TAG, name + ": the format of a buffer given back: " + size(codec.getOutputFormat(0)));
            } catch (IllegalStateException e) {
                Log.i(TAG, name + ": the format of a buffer given back: " + e.getClass().getSimpleName());
            }
        }
        end(codec);
    }

    /** As much of `before` as the codec takes, `wanted` of its frames, a flush, and `after` to its end. */
    private static void flushed(String name, String decoder, List<Unit> before, List<Unit> after, int wanted)
            throws IOException {
        Order order = new Order();
        MediaCodec codec = started(decoder, small(AVC), null);
        ahead(codec, before, 0);
        run(order, codec, before, before.size() + 1, 1, wanted);
        codec.flush();
        order.event("flush");
        run(order, codec, after, 0, 1, Integer.MAX_VALUE);
        order.log(name);
        end(codec);
    }

    private static void asynchronous(String name, String decoder, List<Unit> units) throws Exception {
        HandlerThread thread = new HandlerThread(TAG);
        thread.start();
        CountDownLatch ended = new CountDownLatch(1);
        Order order = new Order();
        int[] next = {0};
        MediaCodec codec = MediaCodec.createByCodecName(decoder);
        codec.setCallback(new MediaCodec.Callback() {
            @Override
            public void onInputBufferAvailable(MediaCodec c, int index) {
                if (next[0] <= units.size()) queue(c, index, units, next[0]++);
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec c, int index, MediaCodec.BufferInfo info) {
                boolean end = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (!end || info.size > 0) take(order, c, index, info.presentationTimeUs);
                c.releaseOutputBuffer(index, false);
                if (end) {
                    order.event("end");
                    ended.countDown();
                }
            }

            @Override
            public void onError(MediaCodec c, MediaCodec.CodecException e) {
                order.event("onError");
                ended.countDown();
            }

            @Override
            public void onOutputFormatChanged(MediaCodec c, MediaFormat format) {
                order.format(size(format));
            }
        }, new Handler(thread.getLooper()));
        codec.configure(small(AVC), null, null, 0);
        codec.start();
        ended.await(30, TimeUnit.SECONDS);
        CountDownLatch released = new CountDownLatch(1);
        new Handler(thread.getLooper()).post(() -> {  // after the callback that runs
            order.log(name);
            end(codec);
            released.countDown();
        });
        released.await(10, TimeUnit.SECONDS);
        thread.quitSafely();
    }

    /** What a surface's consumer does with a frame rendered into it. */
    private interface Consumer {
        void take(Order order) throws Exception;
    }

    /** Decodes the units into the surface, each frame rendered and taken by `consumer` before the next. */
    private static void render(String name, String decoder, List<Unit> units, Surface surface, Consumer consumer)
            throws Exception {
        Order order = new Order();
        MediaCodec codec = started(decoder, small(AVC), surface);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int next = 0;
        boolean ended = false;
        long deadline = System.currentTimeMillis() + 30000;
        while (!ended && System.currentTimeMillis() < deadline) {
            if (next <= units.size()) {
                int in = codec.dequeueInputBuffer(5000);
                if (in >= 0) queue(codec, in, units, next++);
            }
            int index = codec.dequeueOutputBuffer(info, 5000);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) order.format(size(codec.getOutputFormat()));
            if (index < 0) continue;
            ended = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
            boolean frame = !ended || info.size > 0;
            codec.releaseOutputBuffer(index, frame);
            if (frame) consumer.take(order);
        }
        if (ended) order.event("end");
        order.log(name);
        end(codec);
    }

    private static void reader(String name, String decoder, List<Unit> units) throws Exception {
        ImageReader reader = ImageReader.newInstance(320, 180, ImageFormat.YUV_420_888, 3);
        render(name, decoder, units, reader.getSurface(), order -> {
            Image image = null;
            for (long wait = System.currentTimeMillis() + 2000; image == null && System.currentTimeMillis() < wait; ) {
                image = reader.acquireNextImage();
                if (image == null) Thread.sleep(2);
            }
            if (image == null) {
                order.event("no image");
                return;
            }
            Rect crop = image.getCropRect();
            String size = size(image);
            boolean whole = image.getWidth() == crop.width() && image.getHeight() == crop.height();
            order.frame(whole ? size : size + " in an image of " + image.getWidth() + "x" + image.getHeight(),
                    image.getTimestamp() / 1000, samples(image));
            image.close();
        });
        reader.close();
    }

    private static final String VERTEX = "attribute vec2 position;\n"
            + "uniform mat4 transform;\n"
            + "varying vec2 coordinate;\n"
            + "void main() {\n"
            + "  coordinate = (transform * vec4(position * 0.5 + 0.5, 0.0, 1.0)).xy;\n"
            + "  gl_Position = vec4(position, 0.0, 1.0);\n"
            + "}\n";
    private static final String FRAGMENT = "#extension GL_OES_EGL_image_external : require\n"
            + "precision mediump float;\n"
            + "uniform samplerExternalOES image;\n"
            + "varying vec2 coordinate;\n"
            + "void main() { gl_FragColor = texture2D(image, coordinate); }\n";

    private static void attach(int program, int type, String source) {
        int shader = GLES20.glCreateShader(type);
        GLES20.glShaderSource(shader, source);
        GLES20.glCompileShader(shader);
        GLES20.glAttachShader(program, shader);
    }

    /**
     * A SurfaceTexture without setDefaultBufferSize, as a video renderer makes it, taken and drawn on this thread. The
     * picture is red by its column and green by its row, so four points tell it from one flat colour (within 40 of
     * 255, as the encoder and the device's conversion move them by up to 20).
     */
    private static void texture(String name, String decoder, List<Unit> units) throws Exception {
        EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        EGL14.eglInitialize(display, new int[1], 0, new int[1], 0);
        int[] spec = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE,
                EGL14.EGL_PBUFFER_BIT, EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_NONE};
        EGLConfig[] configs = new EGLConfig[1];
        EGL14.eglChooseConfig(display, spec, 0, configs, 0, 1, new int[1], 0);
        EGLSurface pbuffer = EGL14.eglCreatePbufferSurface(display, configs[0],
                new int[] {EGL14.EGL_WIDTH, 100, EGL14.EGL_HEIGHT, 100, EGL14.EGL_NONE}, 0);
        EGLContext context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
        EGL14.eglMakeCurrent(display, pbuffer, pbuffer, context);
        int program = GLES20.glCreateProgram();
        attach(program, GLES20.GL_VERTEX_SHADER, VERTEX);
        attach(program, GLES20.GL_FRAGMENT_SHADER, FRAGMENT);
        GLES20.glBindAttribLocation(program, 0, "position");
        GLES20.glLinkProgram(program);
        int[] names = new int[1];
        GLES20.glGenTextures(1, names, 0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, names[0]);
        SurfaceTexture texture = new SurfaceTexture(names[0]);
        Surface surface = new Surface(texture);
        FloatBuffer quad = ByteBuffer.allocateDirect(8 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(new float[] {-1, -1, 1, -1, -1, 1, 1, 1}).position(0);
        long[] last = {-1};
        render(name, decoder, units, surface, order -> {
            for (long wait = System.currentTimeMillis() + 2000; System.currentTimeMillis() < wait; Thread.sleep(2)) {
                texture.updateTexImage();
                if (texture.getTimestamp() != last[0]) break;
            }
            if (texture.getTimestamp() == last[0]) {
                order.event("no frame");
                return;
            }
            last[0] = texture.getTimestamp();
            float[] matrix = new float[16];
            texture.getTransformMatrix(matrix);
            GLES20.glViewport(0, 0, 100, 100);
            GLES20.glUseProgram(program);
            GLES20.glUniformMatrix4fv(GLES20.glGetUniformLocation(program, "transform"), 1, false, matrix, 0);
            GLES20.glVertexAttribPointer(0, 2, GLES20.GL_FLOAT, false, 0, quad);
            GLES20.glEnableVertexAttribArray(0);
            GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            ByteBuffer rgba = ByteBuffer.allocateDirect(100 * 100 * 4);
            GLES20.glReadPixels(0, 0, 100, 100, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, rgba);
            boolean gradient = true;
            StringBuilder points = new StringBuilder();
            for (int[] point : new int[][] {{10, 10}, {90, 10}, {10, 90}, {90, 90}}) {  // column, row from the top
                int at = ((99 - point[1]) * 100 + point[0]) * 4;
                int red = rgba.get(at) & 0xff, green = rgba.get(at + 1) & 0xff;
                gradient &= Math.abs(red - point[0] * 255 / 100) <= 40
                        && Math.abs(green - point[1] * 255 / 100) <= 40;
                points.append(' ').append(red).append('/').append(green);
            }
            order.frame(gradient ? "with the gradient" : "without the gradient", last[0] / 1000, null);
            Log.i(TAG + "-device", name + ": " + last[0] / 1000 + points + " " + Arrays.toString(matrix));
        });
        surface.release();
        texture.release();
        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
        EGL14.eglDestroySurface(display, pbuffer);
        EGL14.eglDestroyContext(display, context);
    }
}
