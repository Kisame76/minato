package io.github.kisame76.minato.test.mediacodecinputsurface;

import android.app.Application;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo.CodecCapabilities;
import android.media.MediaFormat;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The test of MediaCodec's input surface with an H.264 encoder: what draws into it, and what the encoder makes of it.
 * As encoders differ in their bytes, the outputs are compared by structure (their order, count, times and key frames,
 * the end), and the units are decoded back: each frame's white bar must be where it was drawn, on the green around
 * it, whose luma tells the matrix of the conversion (BT.601 or BT.709). What OpenGL ES drew is not in the pictures that
 * the encoder of Android's emulator gets (glReadPixels before the swap has it, the decoded frames are black), so the
 * lines on those pictures have the tag's -device, and tools/media-codec-video-encoder-check.sh looks at them; the
 * canvas's pictures are compared. From a thread that Application.attachBaseContext starts:
 * - 30 frames of OpenGL ES at 640x360 and ten at 1280x720, with eglPresentationTimeANDROID's times from 0 on, the
 *   outputs taken on the same thread between the frames, the end by signalEndOfInputStream;
 * - frames of Surface.lockCanvas, whose times are the clock's; the asynchronous mode;
 * - a persistent surface that two encoders take one after the other;
 * - setParameters' time offset and suspension; a frame repeated while nothing is drawn;
 * - a decoder that renders into the surface;
 * - calls out of order, and the surface after its encoder's release.
 * Each wait is bounded; it logs with the tag media-codec-input-surface-test and ends with "done".
 */
public class InputSurfaceApplication extends Application {
    private static final String TAG = "media-codec-input-surface-test";
    private static final String AVC = MediaFormat.MIMETYPE_VIDEO_AVC;
    private static final long WAIT_US = 10_000;
    private static final int RATE = 30, GREEN = 180;
    private static final int CONFIG = MediaCodec.BUFFER_FLAG_CODEC_CONFIG;
    private static final int KEY = MediaCodec.BUFFER_FLAG_KEY_FRAME;
    private static final int END = MediaCodec.BUFFER_FLAG_END_OF_STREAM;

    private final List<String> lines = new ArrayList<>();
    private Encoded kept;

    private interface Step {
        void run() throws Exception;
    }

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
        String end = "none";
        boolean ended;
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            step("640x360", () -> kept = drawn("640x360", 640, 360, 30));
            step("1280x720", () -> drawn("1280x720", 1280, 720, 10));
            step("canvas", this::canvas);
            step("asynchronous", this::asynchronous);
            step("persistent", this::persistent);
            step("parameters", this::parameters);
            step("repeat", this::repeat);
            step("decoder", this::decoder);
            step("order", this::order);
            step("released", this::released);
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

    /** OpenGL ES into a window surface on an encoder's input surface, with the config that recording apps ask for. */
    private static class Drawer {
        private static final int RECORDABLE = 0x3142;  // EGL_RECORDABLE_ANDROID
        private final EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        private final EGLContext context;
        private final EGLSurface window;
        private final int width, height;

        Drawer(Surface surface, int width, int height) {
            this.width = width;
            this.height = height;
            int[] version = new int[2], count = new int[1];
            EGLConfig[] configs = new EGLConfig[1];
            check(EGL14.eglInitialize(display, version, 0, version, 1), "eglInitialize");
            int[] wanted = {EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8,
                    EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, RECORDABLE, 1, EGL14.EGL_NONE};
            check(EGL14.eglChooseConfig(display, wanted, 0, configs, 0, 1, count, 0) && count[0] > 0,
                    "eglChooseConfig");
            context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                    new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
            check(context != EGL14.EGL_NO_CONTEXT, "eglCreateContext");
            window = EGL14.eglCreateWindowSurface(display, configs[0], surface, new int[] {EGL14.EGL_NONE}, 0);
            check(window != EGL14.EGL_NO_SURFACE, "eglCreateWindowSurface");
            check(EGL14.eglMakeCurrent(display, window, window, context), "eglMakeCurrent");
        }

        private static void check(boolean done, String call) {
            if (!done) throw new IllegalStateException(call + ": 0x" + Integer.toHexString(EGL14.eglGetError()));
        }

        /** The green picture with frame `frame`'s white bar, at the time given in microseconds. */
        void draw(int frame, long timeUs) {
            GLES20.glDisable(GLES20.GL_SCISSOR_TEST);
            GLES20.glClearColor(0, GREEN / 255f, 0, 1);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            GLES20.glEnable(GLES20.GL_SCISSOR_TEST);
            GLES20.glScissor(barOf(frame, width), 0, 32, height);
            GLES20.glClearColor(1, 1, 1, 1);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            EGLExt.eglPresentationTimeANDROID(display, window, timeUs * 1000);
            check(EGL14.eglSwapBuffers(display, window), "eglSwapBuffers");
        }

        void release() {
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
            EGL14.eglDestroySurface(display, window);
            EGL14.eglDestroyContext(display, context);
        }
    }

    private static MediaFormat format(int width, int height) {
        MediaFormat format = MediaFormat.createVideoFormat(AVC, width, height);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, CodecCapabilities.COLOR_FormatSurface);
        format.setInteger(MediaFormat.KEY_BIT_RATE, width * height * 4);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, RATE);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        return format;
    }

    private static MediaCodec configured(MediaFormat format) throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AVC);
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        return codec;
    }

    private static void end(MediaCodec codec) {
        codec.stop();
        codec.release();
    }

    private static long timeOf(int frame) {
        return frame * 1_000_000L / RATE;
    }

    /** The bar's left edge in a frame: 32 pixels wide, 8 pixels further each frame. */
    private static int barOf(int frame, int width) {
        return frame * 8 % (width - 32);
    }

    /** Takes the outputs that are ready, waiting `wait` for the first; true at the end of the stream. */
    private static boolean drain(MediaCodec codec, Encoded out, long wait) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (!out.ended) {
            int index = codec.dequeueOutputBuffer(info, wait);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                out.order.add("format");
                out.format = codec.getOutputFormat();
                continue;
            }
            if (index < 0) return false;
            take(codec, out, index, info);
            wait = 0;
        }
        return true;
    }

    private static void take(MediaCodec codec, Encoded out, int index, MediaCodec.BufferInfo info) {
        Unit unit = new Unit();
        ByteBuffer buffer = codec.getOutputBuffer(index).duplicate();
        buffer.position(info.offset).limit(info.offset + info.size);
        unit.bytes = new byte[info.size];
        buffer.get(unit.bytes);
        unit.flags = info.flags;
        unit.time = info.presentationTimeUs;
        codec.releaseOutputBuffer(index, false);
        if ((unit.flags & CONFIG) != 0) {
            out.order.add("config");
            out.config = unit;
        } else if (unit.bytes.length > 0) {
            out.order.add("unit");
            out.units.add(unit);
        }
        if ((unit.flags & END) != 0) {
            out.end = (unit.bytes.length > 0 ? "on a unit" : "on an empty buffer") + ", flags " + unit.flags
                    + ", time " + unit.time;
            out.ended = true;
        }
    }

    /** Outputs until the end of the stream, or 20 seconds. */
    private static void drainToEnd(MediaCodec codec, Encoded out) {
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (!drain(codec, out, WAIT_US) && System.nanoTime() < deadline) continue;
    }

    /** Outputs until there are `units` units, or 5 seconds. */
    private static void drainUnits(MediaCodec codec, Encoded out, int units) {
        long deadline = System.nanoTime() + 5_000_000_000L;
        while (out.units.size() < units && System.nanoTime() < deadline) drain(codec, out, WAIT_US);
    }

    private static String keys(Encoded out) {
        StringBuilder keys = new StringBuilder();
        for (int i = 0; i < out.units.size(); i++) {
            if ((out.units.get(i).flags & KEY) != 0) keys.append(keys.length() > 0 ? " " : "").append(i);
        }
        return keys.toString();
    }

    private static boolean timed(Encoded out, long offset) {
        boolean times = true;
        for (int i = 0; i < out.units.size(); i++) times &= out.units.get(i).time == timeOf(i) + offset;
        return times;
    }

    private static String times(Encoded out) {
        StringBuilder times = new StringBuilder();
        for (Unit unit : out.units) times.append(times.length() > 0 ? " " : "").append(unit.time);
        return times.toString();
    }

    private Encoded drawn(String label, int width, int height, int count) throws Exception {
        MediaCodec codec = configured(format(width, height));
        Surface surface = codec.createInputSurface();
        codec.start();
        add("device " + label + ": input format " + codec.getInputFormat());
        Drawer drawer = new Drawer(surface, width, height);
        Encoded out = new Encoded();
        for (int frame = 0; frame < count; frame++) {
            drain(codec, out, 0);
            drawer.draw(frame, timeOf(frame));
        }
        codec.signalEndOfInputStream();
        drainToEnd(codec, out);
        drawer.release();
        end(codec);
        surface.release();
        add(label + ": first outputs " + String.join(", ", out.order.subList(0, Math.min(4, out.order.size()))));
        add(label + ": " + out.units.size() + " units, each at its frame's time " + timed(out, 0) + ", key frames "
                + keys(out) + ", end " + out.end);
        add("device " + label + ": output format " + out.format);
        add("device " + label + ": times " + times(out));
        decode(label, out, width, height, null);
        return out;
    }

    /** The units decoded, onto `target` or, with null, to bytes: the bar's place in each, the green's matrix. */
    private void decode(String label, Encoded encoded, int width, int height, Surface target) throws Exception {
        MediaCodec codec = MediaCodec.createDecoderByType(AVC);
        codec.configure(MediaFormat.createVideoFormat(AVC, width, height), target, null, 0);
        codec.start();
        List<Unit> units = new ArrayList<>();
        if (encoded.config != null) units.add(encoded.config);
        units.addAll(encoded.units);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        int next = 0, frames = 0, placed = 0, luma = 0;
        boolean ended = false;
        long deadline = System.nanoTime() + 20_000_000_000L;
        while (!ended && System.nanoTime() < deadline) {
            int input = next <= units.size() ? codec.dequeueInputBuffer(WAIT_US) : -1;
            if (input >= 0 && next == units.size()) {
                codec.queueInputBuffer(input, 0, 0, 0, END);
                next++;
            } else if (input >= 0) {
                Unit unit = units.get(next++);
                codec.getInputBuffer(input).put(unit.bytes);
                codec.queueInputBuffer(input, 0, unit.bytes.length, unit.time, unit.flags & CONFIG);
            }
            int index = codec.dequeueOutputBuffer(info, WAIT_US);
            if (index < 0) continue;
            ended = (info.flags & END) != 0;
            if (target != null) {
                codec.releaseOutputBuffer(index, info.size > 0 || !ended);
                if (!ended) frames++;
                continue;
            }
            if (info.size > 0) {
                Image image = codec.getOutputImage(index);
                if (Math.abs(leftEdge(image) - barOf(frames, width)) <= 2) placed++;
                if (frames == 0) luma = sample(image);
                frames++;
            }
            codec.releaseOutputBuffer(index, false);
        }
        end(codec);
        if (target != null) return;
        // 0, 180, 0 in video range: 107 by BT.601, 127 by BT.709.
        add((label.equals("canvas") ? "" : "device ") + label + ": decoded " + frames
                + " frames, the bar in its place in " + placed + ", the green by "
                + (Math.abs(luma - 107) <= 5 ? "BT.601" : Math.abs(luma - 127) <= 5 ? "BT.709" : "neither"));
        add("device " + label + ": green luma " + luma);
    }

    /** The first bright pixel of the middle row, -100 for none. */
    private static int leftEdge(Image image) {
        Image.Plane luma = image.getPlanes()[0];
        ByteBuffer buffer = luma.getBuffer();
        int row = image.getCropRect().height() / 2 * luma.getRowStride();
        for (int x = 0; x < image.getCropRect().width(); x++) {
            if ((buffer.get(row + x * luma.getPixelStride()) & 0xff) > 180) return x;
        }
        return -100;
    }

    /** The luma right of the middle, where the first frames have no bar. */
    private static int sample(Image image) {
        Image.Plane luma = image.getPlanes()[0];
        int row = image.getCropRect().height() / 2, column = image.getCropRect().width() * 3 / 4;
        return luma.getBuffer().get(row * luma.getRowStride() + column * luma.getPixelStride()) & 0xff;
    }

    /** Five frames of a Canvas, whose times are the clock's of their post. */
    private void canvas() throws Exception {
        final int width = 320, height = 240;
        MediaCodec codec = configured(format(width, height));
        Surface surface = codec.createInputSurface();
        codec.start();
        Encoded out = new Encoded();
        Paint white = new Paint();
        white.setColor(Color.WHITE);
        long before = System.nanoTime() / 1000;
        for (int frame = 0; frame < 5; frame++) {
            Canvas canvas = surface.lockCanvas(null);
            canvas.drawColor(Color.rgb(0, GREEN, 0));
            canvas.drawRect(barOf(frame, width), 0, barOf(frame, width) + 32, height, white);
            surface.unlockCanvasAndPost(canvas);
            drain(codec, out, 0);
            pause(20);
        }
        long after = System.nanoTime() / 1000;
        codec.signalEndOfInputStream();
        drainToEnd(codec, out);
        end(codec);
        boolean grows = true, clock = true;
        for (int i = 0; i < out.units.size(); i++) {
            long time = out.units.get(i).time;
            grows &= i == 0 || time > out.units.get(i - 1).time;
            clock &= time >= before && time <= after;
        }
        add("canvas: " + out.units.size() + " units, times grow " + grows + ", the clock's " + clock);
        decode("canvas", out, width, height, null);
    }

    /** Ten frames through a callback on a handler of its own: no input buffers come. */
    private void asynchronous() throws Exception {
        HandlerThread thread = new HandlerThread("encoder-callbacks");
        thread.start();
        CountDownLatch done = new CountDownLatch(1);
        Encoded out = new Encoded();
        int[] inputs = new int[1];
        MediaCodec codec = MediaCodec.createEncoderByType(AVC);
        codec.setCallback(new MediaCodec.Callback() {
            @Override
            public void onInputBufferAvailable(MediaCodec codec, int index) {
                inputs[0]++;
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec codec, int index, MediaCodec.BufferInfo info) {
                take(codec, out, index, info);
                if (out.ended) done.countDown();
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
        codec.configure(format(320, 240), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        Surface surface = codec.createInputSurface();
        codec.start();
        Drawer drawer = new Drawer(surface, 320, 240);
        for (int frame = 0; frame < 10; frame++) drawer.draw(frame, timeOf(frame));
        codec.signalEndOfInputStream();
        boolean ended = done.await(20, TimeUnit.SECONDS);
        drawer.release();
        end(codec);
        thread.quitSafely();
        add("asynchronous: ended " + ended + ", " + inputs[0] + " input buffers, " + out.units.size()
                + " units, each at its frame's time " + timed(out, 0) + ", end " + out.end);
    }

    /** One surface that two encoders take one after the other. */
    private void persistent() throws Exception {
        Surface surface = MediaCodec.createPersistentInputSurface();
        add("persistent: valid " + surface.isValid());
        for (int round = 0; round < 2; round++) {
            MediaCodec codec = configured(format(320, 240));
            codec.setInputSurface(surface);
            codec.start();
            Drawer drawer = new Drawer(surface, 320, 240);
            Encoded out = new Encoded();
            for (int frame = 0; frame < 5; frame++) {
                drawer.draw(frame, timeOf(frame));
                drain(codec, out, 0);
            }
            codec.signalEndOfInputStream();
            drainToEnd(codec, out);
            drawer.release();
            end(codec);
            add("persistent: encoder " + round + ": " + out.units.size() + " units, each at its frame's time "
                    + timed(out, 0) + ", first outputs "
                    + String.join(", ", out.order.subList(0, Math.min(3, out.order.size()))) + ", end " + out.end);
        }
        surface.release();
    }

    private static void set(MediaCodec codec, String key, long value, boolean wide) {
        Bundle parameters = new Bundle();
        if (wide) parameters.putLong(key, value);
        else parameters.putInt(key, (int) value);
        codec.setParameters(parameters);
    }

    /** 15 frames with a later time asked, which Android does not take, frames 5 to 9 while the input is suspended. */
    private void parameters() throws Exception {
        MediaCodec codec = configured(format(320, 240));
        Surface surface = codec.createInputSurface();
        codec.start();
        set(codec, MediaCodec.PARAMETER_KEY_OFFSET_TIME, 1_000_000, true);
        pause(100);
        Drawer drawer = new Drawer(surface, 320, 240);
        Encoded out = new Encoded();
        for (int frame = 0; frame < 15; frame++) {
            if (frame == 5 || frame == 10) {
                pause(300);
                set(codec, MediaCodec.PARAMETER_KEY_SUSPEND, frame == 5 ? 1 : 0, false);
                pause(100);
            }
            drawer.draw(frame, timeOf(frame));
            drain(codec, out, 0);
        }
        codec.signalEndOfInputStream();
        drainToEnd(codec, out);
        drawer.release();
        end(codec);
        add("parameters: " + out.units.size() + " units at " + times(out));
    }

    /** One frame, then nothing for 700 ms with a repeat after 100 ms. */
    private void repeat() throws Exception {
        MediaFormat format = format(320, 240);
        format.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 100_000);
        MediaCodec codec = configured(format);
        Surface surface = codec.createInputSurface();
        codec.start();
        Drawer drawer = new Drawer(surface, 320, 240);
        Encoded out = new Encoded();
        drawer.draw(0, System.nanoTime() / 1000);
        long until = System.nanoTime() + 700_000_000L;
        while (System.nanoTime() < until) drain(codec, out, WAIT_US);
        codec.signalEndOfInputStream();
        drainToEnd(codec, out);
        drawer.release();
        end(codec);
        boolean grows = true;
        for (int i = 1; i < out.units.size(); i++) grows &= out.units.get(i).time > out.units.get(i - 1).time;
        add("repeat: three units or more " + (out.units.size() >= 3) + ", times grow " + grows);
        add("device repeat: " + out.units.size() + " units at " + times(out));
    }

    /** The first step's units decoded into another encoder's surface. */
    private void decoder() throws Exception {
        MediaCodec codec = configured(format(640, 360));
        Surface surface = codec.createInputSurface();
        codec.start();
        Encoded out = new Encoded();
        Thread taker = new Thread(() -> drainToEnd(codec, out));
        taker.start();
        decode("decoder", kept, 640, 360, surface);
        codec.signalEndOfInputStream();
        taker.join(25_000);
        end(codec);
        surface.release();
        add("decoder: " + out.units.size() + " units, each at its frame's time " + timed(out, 0) + ", end " + out.end);
        decode("decoder", out, 640, 360, null);
    }

    private void refused(String label, Step step) {
        try {
            step.run();
            add("order: " + label + ": done");
        } catch (Throwable t) {
            add("order: " + label + ": " + t.getClass().getName());
            add("device order: " + label + ": " + t);
        }
    }

    private void order() throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(AVC);
        refused("a surface before configure", codec::createInputSurface);
        codec.configure(format(320, 240), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        Surface surface = codec.createInputSurface();
        refused("a second surface", codec::createInputSurface);
        codec.start();
        refused("a surface after start", codec::createInputSurface);
        refused("an input buffer with a surface", () -> codec.dequeueInputBuffer(0));
        refused("the end", codec::signalEndOfInputStream);
        refused("the end again", codec::signalEndOfInputStream);
        end(codec);
        surface.release();
        MediaFormat flexible = format(320, 240);
        flexible.setInteger(MediaFormat.KEY_COLOR_FORMAT, CodecCapabilities.COLOR_FormatYUV420Flexible);
        MediaCodec buffers = configured(flexible);
        buffers.start();
        refused("the end without a surface", buffers::signalEndOfInputStream);
        end(buffers);
        MediaCodec other = configured(flexible);
        refused("a surface for a YUV format", other::createInputSurface);
        other.release();
        MediaCodec third = configured(format(320, 240));
        refused("a surface that is not persistent", () -> third.setInputSurface(new Surface(
                new android.graphics.SurfaceTexture(false))));
        third.release();
        MediaCodec none = configured(format(320, 240));
        refused("start without the surface", none::start);
        none.release();
    }

    /** The surface once its encoder is gone. */
    private void released() throws Exception {
        MediaCodec codec = configured(format(320, 240));
        Surface surface = codec.createInputSurface();
        codec.start();
        end(codec);
        add("released: valid " + surface.isValid());
        try {
            surface.unlockCanvasAndPost(surface.lockCanvas(null));
            add("released: a canvas posted");
        } catch (Throwable t) {
            add("released: a canvas: " + t.getClass().getName());
        }
        surface.release();
    }
}
