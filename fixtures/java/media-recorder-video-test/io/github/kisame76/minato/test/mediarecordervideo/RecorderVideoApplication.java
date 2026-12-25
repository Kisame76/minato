package io.github.kisame76.minato.test.mediarecordervideo;

import android.app.Application;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.SurfaceTexture;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaRecorder;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;

/**
 * MediaRecorder with a video source of SURFACE as an app meets it: H.264 of what a Canvas draws into getSurface's
 * surface, alone and with the microphone's AAC, in MPEG-4 and 3GPP, and each call out of its order or with a wrong
 * argument once, logged with what it answers or the exception it throws, class and message. The files are read back
 * with MediaExtractor and compared by structure: the tracks in their order, the picture's size, the rotation, a key
 * frame first, times that grow, and lengths and numbers of frames within a tolerance, as the drawing keeps no exact
 * pace; the first frame is decoded and its white bar looked for. Sizes and exact times have the tag's -device. It runs
 * on a thread of its own with RECORD_AUDIO granted and CAMERA not, logs as media-recorder-video-test and ends with
 * "done".
 */
public class RecorderVideoApplication extends Application {
    private static final String TAG = "media-recorder-video-test";
    private static final int WIDTH = 320, HEIGHT = 240, RATE = 30, BAR = 64;
    private static final int KEY = MediaExtractor.SAMPLE_FLAG_SYNC;

    private interface Step {
        Object run() throws Exception;
    }

    /** What an app does with a recorder; `log` releases it. */
    private interface Use {
        Object run(MediaRecorder recorder) throws Exception;
    }

    private static void log(String name, Step step) {
        String result;
        try {
            result = String.valueOf(step.run());
        } catch (Throwable t) {
            result = "throws " + t.getClass().getName() + (t.getMessage() == null ? "" : ": " + t.getMessage());
        }
        Log.i(TAG, name + ": " + result);
    }

    private static void device(String line) {
        Log.i(TAG + "-device", line);
    }

    /** `use` with a new recorder, which has no source yet. */
    private void with(String name, Use use) {
        log(name, () -> {
            MediaRecorder recorder = new MediaRecorder(this);
            try {
                return use.run(recorder);
            } finally {
                recorder.release();
            }
        });
    }

    private File file(String name) {
        return new File(getCacheDir(), name);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(() -> {
            record();
            pauses();
            persistent();
            surfaces();
            orders();
            arguments();
            limits();
            Log.i(TAG, "done");
        }, "media-recorder-video").start();
    }

    // MARK: - Set up and draw

    private static void configure(MediaRecorder r, boolean audio, File output) {
        if (audio) r.setAudioSource(MediaRecorder.AudioSource.MIC);
        r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
        r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
        r.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
        r.setVideoSize(WIDTH, HEIGHT);
        r.setVideoFrameRate(RATE);
        r.setVideoEncodingBitRate(1_000_000);
        if (audio) {
            r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
            r.setAudioSamplingRate(44100);
            r.setAudioEncodingBitRate(64000);
        }
        r.setOutputFile(output);
    }

    /** Fills `surface` with noise, which takes many bytes, every 33 ms for `millis`. */
    private static void noise(Surface surface, long millis) throws InterruptedException {
        Random random = new Random(1);
        int[] pixels = new int[WIDTH * HEIGHT];
        Bitmap bitmap = Bitmap.createBitmap(WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
        for (long end = System.nanoTime() + millis * 1_000_000; System.nanoTime() < end; Thread.sleep(33)) {
            for (int i = 0; i < pixels.length; i++) pixels[i] = random.nextInt() | 0xff000000;
            bitmap.setPixels(pixels, 0, WIDTH, 0, 0, WIDTH, HEIGHT);
            Canvas canvas = surface.lockCanvas(null);
            canvas.drawBitmap(bitmap, 0, 0, null);
            surface.unlockCanvasAndPost(canvas);
        }
    }

    /** Draws a green picture with a white bar at the left into `surface` every 33 ms for `millis`. */
    private static void draw(Surface surface, long millis) throws InterruptedException {
        Paint white = new Paint();
        white.setColor(Color.WHITE);
        long start = System.nanoTime(), count = millis * RATE / 1000;
        for (long frame = 0; frame < count; frame++) {
            Canvas canvas = surface.lockCanvas(null);
            canvas.drawColor(Color.rgb(0, 180, 0));
            canvas.drawRect(0, 0, BAR, HEIGHT, white);
            surface.unlockCanvasAndPost(canvas);
            long next = start + (frame + 1) * 1_000_000_000L / RATE - System.nanoTime();
            if (next > 0) Thread.sleep(next / 1_000_000, (int) (next % 1_000_000));
        }
    }

    // MARK: - Read back

    /** A file's tracks in their order; each with what is the same on every device. */
    private static String tracks(File file, long millis) throws IOException {
        StringBuilder text = new StringBuilder();
        int count = trackCount(file);
        for (int track = 0; track < count; track++) {
            MediaExtractor extractor = new MediaExtractor();
            try {
                extractor.setDataSource(file.getPath());
                extractor.selectTrack(track);
                text.append(track > 0 ? "; " : "").append(track(extractor, extractor.getTrackFormat(track), millis));
            } finally {
                extractor.release();
            }
        }
        device(file.getName() + ": " + file.length() + " bytes");
        return text.toString();
    }

    private static int trackCount(File file) throws IOException {
        MediaExtractor extractor = new MediaExtractor();
        try {
            extractor.setDataSource(file.getPath());
            return extractor.getTrackCount();
        } finally {
            extractor.release();
        }
    }

    /**
     * Whether each track is about as long as asked. Within a fifth: the emulator's microphone starts 0.1 s late, which
     * is 0.3 s of a recording that plays three times slower.
     */
    private static String lengths(File file, long millis) throws IOException {
        MediaExtractor extractor = new MediaExtractor();
        try {
            extractor.setDataSource(file.getPath());
            StringBuilder text = new StringBuilder("each about " + millis + " ms:");
            for (int track = 0; track < extractor.getTrackCount(); track++) {
                long duration = extractor.getTrackFormat(track).getLong(MediaFormat.KEY_DURATION);
                device(file.getName() + ", track " + track + ": " + duration + " us");
                text.append(" ").append(Math.abs(duration / 1000 - millis) < millis / 5);
            }
            return text.toString();
        } finally {
            extractor.release();
        }
    }

    private static String track(MediaExtractor extractor, MediaFormat format, long millis) {
        String mime = format.getString(MediaFormat.KEY_MIME);
        boolean video = mime.startsWith("video/"), grows = true;
        boolean key = (extractor.getSampleFlags() & KEY) != 0;
        long first = extractor.getSampleTime(), last = first;
        int samples = 0;
        for (long time = first; time >= 0; time = extractor.getSampleTime()) {
            grows &= samples == 0 || time > last;
            last = time;
            samples++;
            extractor.advance();
        }
        long duration = format.getLong(MediaFormat.KEY_DURATION) / 1000;
        device(mime + ": " + samples + " samples from " + first + " to " + last + " us, " + duration + " ms, asked "
                + millis + ", " + format);
        String text = mime + (video ? " " + format.getInteger(MediaFormat.KEY_WIDTH) + "x"
                + format.getInteger(MediaFormat.KEY_HEIGHT) + " rotation "
                + (format.containsKey(MediaFormat.KEY_ROTATION) ? format.getInteger(MediaFormat.KEY_ROTATION) : "none")
                : " " + format.getInteger(MediaFormat.KEY_SAMPLE_RATE) + " Hz");
        text += ", a key frame first " + key + ", times grow " + grows + ", about " + millis + " ms "
                + (Math.abs(duration - millis) <= 350);
        long frames = millis * RATE / 1000;
        return video ? text + ", about " + frames + " frames " + (Math.abs(samples - frames) <= frames / 4) : text;
    }

    /** The first frame's bar: the width of the bright part of the middle row. */
    private static String picture(File file) throws IOException {
        MediaExtractor extractor = new MediaExtractor();
        extractor.setDataSource(file.getPath());
        MediaCodec codec = null;
        try {
            extractor.selectTrack(0);
            MediaFormat format = extractor.getTrackFormat(0);
            codec = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME));
            codec.configure(format, null, null, 0);
            codec.start();
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long deadline = System.nanoTime() + 10_000_000_000L;
            while (System.nanoTime() < deadline) {
                int input = codec.dequeueInputBuffer(10_000);
                if (input >= 0) {
                    int size = extractor.readSampleData(codec.getInputBuffer(input), 0);
                    codec.queueInputBuffer(input, 0, Math.max(size, 0), Math.max(extractor.getSampleTime(), 0),
                            size < 0 ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                    extractor.advance();
                }
                int output = codec.dequeueOutputBuffer(info, 10_000);
                if (output < 0) continue;
                int width = bright(codec.getOutputImage(output));
                codec.releaseOutputBuffer(output, false);
                device("bar: " + width);
                return "a bar in its place " + (Math.abs(width - BAR) <= 4);
            }
            return "no frame";
        } finally {
            if (codec != null) codec.release();
            extractor.release();
        }
    }

    private static int bright(Image image) {
        Image.Plane luma = image.getPlanes()[0];
        ByteBuffer buffer = luma.getBuffer();
        int row = image.getCropRect().height() / 2 * luma.getRowStride(), width = 0;
        while (width < image.getCropRect().width()
                && (buffer.get(row + width * luma.getPixelStride()) & 0xff) > 180) width++;
        return width;
    }

    // MARK: - The steps

    private void record() {
        with("record: a second of video", r -> {
            configure(r, false, file("video.mp4"));
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 1000);
            r.stop();
            return tracks(file("video.mp4"), 1000) + "; " + picture(file("video.mp4"));
        });
        with("record: a second and a half of video and sound, turned by 90, with a place", r -> {
            configure(r, true, file("both.mp4"));
            r.setOrientationHint(90);
            r.setLocation(52.5f, 13.25f);
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 1500);
            r.stop();
            String bytes = new String(Files.readAllBytes(file("both.mp4").toPath()), StandardCharsets.ISO_8859_1);
            return tracks(file("both.mp4"), 1500) + "; the place " + bytes.contains("+52.5000+013.2500/");
        });
        with("record: 3GPP with the default encoder, after a reset", r -> {
            configure(r, true, file("never.mp4"));
            r.prepare();
            r.reset();
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setOutputFormat(MediaRecorder.OutputFormat.THREE_GPP);
            r.setVideoEncoder(MediaRecorder.VideoEncoder.DEFAULT);
            r.setVideoSize(WIDTH, HEIGHT);
            r.setVideoFrameRate(RATE);
            r.setOutputFile(file("video.3gp"));
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 1000);
            r.stop();
            return tracks(file("video.3gp"), 1000);
        });
        with("record: pictures of 10 a second played at 30, without the sound", r -> {
            configure(r, true, file("lapse.mp4"));
            r.setCaptureRate(10);
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 1500);
            r.stop();
            return trackCount(file("lapse.mp4")) + " track, " + lengths(file("lapse.mp4"), 500);
        });
        with("record: pictures of 90 a second played at 30, with the sound", r -> {
            configure(r, true, file("slow.mp4"));
            r.setCaptureRate(90);
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 1000);
            r.stop();
            return trackCount(file("slow.mp4")) + " tracks, " + lengths(file("slow.mp4"), 3000);
        });
        with("record: no picture", r -> {
            configure(r, false, file("none.mp4"));
            r.prepare();
            r.start();
            Thread.sleep(300);
            r.stop();
            return "stopped";
        });
    }

    private void pauses() {
        for (boolean audio : new boolean[] {false, true}) {
            with("pause: a second, a second's pause, a second" + (audio ? ", with sound" : ""), r -> {
                configure(r, audio, file("pause.mp4"));
                r.prepare();
                Surface surface = r.getSurface();
                r.start();
                draw(surface, 1000);
                r.pause();
                draw(surface, 1000);
                r.resume();
                draw(surface, 1000);
                r.stop();
                return tracks(file("pause.mp4"), 2000);
            });
        }
    }

    private void persistent() {
        log("persistent: two recordings with one surface", () -> {
            Surface surface = MediaCodec.createPersistentInputSurface();
            StringBuilder text = new StringBuilder();
            for (int i = 0; i < 2; i++) {
                MediaRecorder r = new MediaRecorder(this);
                try {
                    configure(r, false, file("persistent.mp4"));
                    r.setInputSurface(surface);
                    r.prepare();
                    r.start();
                    draw(surface, 1000);
                    r.stop();
                } finally {
                    r.release();
                }
                text.append(i > 0 ? "; " : "").append(tracks(file("persistent.mp4"), 1000));
            }
            surface.release();
            return text;
        });
        with("persistent: getSurface", r -> {
            Surface surface = MediaCodec.createPersistentInputSurface();
            try {
                configure(r, false, file("never.mp4"));
                r.setInputSurface(surface);
                r.prepare();
                return r.getSurface() != null;
            } finally {
                surface.release();
            }
        });
        with("persistent: another surface", r -> {
            Surface surface = new Surface(new SurfaceTexture(false));
            try {
                r.setInputSurface(surface);
                return "set";
            } finally {
                surface.release();
            }
        });
        with("persistent: after prepare", r -> {
            Surface surface = MediaCodec.createPersistentInputSurface();
            try {
                configure(r, false, file("never.mp4"));
                r.prepare();
                r.setInputSurface(surface);
                return "set";
            } finally {
                surface.release();
            }
        });
    }

    private void surfaces() {
        with("surface: on a new recorder", r -> r.getSurface() != null);
        with("surface: before prepare", r -> {
            configure(r, false, file("never.mp4"));
            return r.getSurface() != null;
        });
        with("surface: valid after prepare, and twice", r -> {
            configure(r, false, file("never.mp4"));
            r.prepare();
            return r.getSurface().isValid() + ", " + r.getSurface().isValid();
        });
        with("surface: after stop", r -> {
            configure(r, false, file("stopped.mp4"));
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            draw(surface, 300);
            r.stop();
            return r.getSurface() != null;
        });
        with("surface: of a recorder without a video source", r -> {
            r.setAudioSource(MediaRecorder.AudioSource.MIC);
            r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
            r.setOutputFile(file("never.mp4"));
            r.prepare();
            return r.getSurface() != null;
        });
    }

    /** With a surface as the source and MPEG-4 as the format. */
    private static void formatted(MediaRecorder r) {
        r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
        r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
    }

    private void orders() {
        with("order: setVideoSource twice", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            return "set";
        });
        with("order: setVideoSource after setOutputFormat", r -> {
            r.setAudioSource(MediaRecorder.AudioSource.MIC);
            r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            return "set";
        });
        with("order: setVideoEncoder before setOutputFormat", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
            return "set";
        });
        with("order: setVideoEncoder twice", r -> {
            formatted(r);
            r.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
            r.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
            return "set";
        });
        with("order: setVideoEncoder without a video source", r -> {
            r.setAudioSource(MediaRecorder.AudioSource.MIC);
            r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            r.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
            return "set";
        });
        with("order: setVideoSize before setOutputFormat", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setVideoSize(WIDTH, HEIGHT);
            return "set";
        });
        with("order: setVideoFrameRate before setOutputFormat", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setVideoFrameRate(RATE);
            return "set";
        });
        with("order: an audio format for a video source", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            r.setOutputFormat(MediaRecorder.OutputFormat.AAC_ADTS);
            return "set";
        });
        with("order: prepare without a video encoder", r -> {
            formatted(r);
            r.setOutputFile(file("never.mp4"));
            r.prepare();
            return "prepared";
        });
        with("order: setVideoEncodingBitRate, setOrientationHint and setCaptureRate on a new recorder", r -> {
            r.setVideoEncodingBitRate(100_000);
            r.setOrientationHint(180);
            r.setCaptureRate(15);
            return "set";
        });
        with("order: setOrientationHint after prepare", r -> {
            configure(r, false, file("never.mp4"));
            r.prepare();
            r.setOrientationHint(90);
            return "set";
        });
    }

    private void arguments() {
        log("argument: the largest audio source", MediaRecorder::getAudioSourceMax);
        with("argument: video source 99", r -> {
            r.setVideoSource(99);
            return "set";
        });
        with("argument: a camera without its permission", r -> {
            r.setVideoSource(MediaRecorder.VideoSource.CAMERA);
            return "set";
        });
        with("argument: video encoder 99", r -> {
            formatted(r);
            r.setVideoEncoder(99);
            return "set";
        });
        with("argument: a size of 0x240", r -> {
            formatted(r);
            r.setVideoSize(0, HEIGHT);
            return "set";
        });
        for (int rate : new int[] {0, 1001}) {
            with("argument: a frame rate of " + rate, r -> {
                formatted(r);
                r.setVideoFrameRate(rate);
                return "set";
            });
        }
        with("argument: a bit rate of 0", r -> {
            r.setVideoEncodingBitRate(0);
            return "set";
        });
        with("argument: profile -1", r -> {
            r.setVideoEncodingProfileLevel(-1, 1);
            return "set";
        });
        with("argument: level -1", r -> {
            r.setVideoEncodingProfileLevel(1, -1);
            return "set";
        });
        with("argument: a capture rate of 0", r -> {
            r.setCaptureRate(0);
            return "set";
        });
        with("argument: an angle of 45", r -> {
            r.setOrientationHint(45);
            return "set";
        });
        with("argument: a latitude of 91", r -> {
            r.setLocation(91, 0);
            return "set";
        });
        with("argument: a longitude of -181", r -> {
            r.setLocation(0, -181);
            return "set";
        });
    }

    /** What the listener hears, sorted, as the two tracks tell theirs on threads of their own. */
    private void limits() {
        log("limit: none, a stop after half a second", () -> told(false, 0, 0));
        log("limit: none, with sound", () -> told(true, 0, 0));
        log("limit: a duration of 1 s", () -> told(false, 1000, 0));
        log("limit: a duration of 1 s, with sound", () -> told(true, 1000, 0));
        log("limit: a file of 60000 bytes", () -> told(false, 0, 60_000));
    }

    /** The recorder comes from a thread with a looper of its own, where its listener is called then. */
    private String told(boolean audio, int duration, long size) throws Exception {
        List<String> heard = Collections.synchronizedList(new ArrayList<>());
        CountDownLatch reached = new CountDownLatch(audio ? 2 : 1);
        HandlerThread callbacks = new HandlerThread("recorder-callbacks");
        callbacks.start();
        FutureTask<MediaRecorder> made = new FutureTask<>(() -> new MediaRecorder(this));
        new Handler(callbacks.getLooper()).post(made);
        MediaRecorder r;
        try {
            r = made.get();
        } catch (ExecutionException e) {
            callbacks.quit();
            throw (Exception) e.getCause();
        }
        File output = file("told.mp4");
        try {
            configure(r, audio, output);
            if (duration > 0) r.setMaxDuration(duration);
            if (size > 0) r.setMaxFileSize(size);
            r.setOnInfoListener((recorder, what, extra) -> {
                heard.add(what + "/" + extra);
                if (what == MediaRecorder.MEDIA_RECORDER_INFO_MAX_DURATION_REACHED
                        || what == MediaRecorder.MEDIA_RECORDER_INFO_MAX_FILESIZE_REACHED) reached.countDown();
            });
            r.prepare();
            Surface surface = r.getSurface();
            r.start();
            boolean limited = duration > 0 || size > 0;
            try {
                for (int i = 0; i < (limited ? 200 : 5) && reached.getCount() > 0; i++) {
                    if (size > 0) noise(surface, 100);
                    else draw(surface, 100);
                }
            } catch (RuntimeException e) {  // the recorder may have let its surface go at the limit
                device("the surface at the limit: " + e);
            }
            boolean all = !limited || reached.await(2, TimeUnit.SECONDS);
            r.stop();
            Thread.sleep(300);
            List<String> sorted = new ArrayList<>(heard);
            Collections.sort(sorted);
            device("told in this order: " + heard + ", " + output.length() + " bytes");
            return "all told " + all + " " + sorted + (size > 0 ? ", within it " + (output.length() <= size)
                    : ", " + tracks(output, duration > 0 ? duration : 500));
        } finally {
            r.release();
            callbacks.quit();
        }
    }
}
