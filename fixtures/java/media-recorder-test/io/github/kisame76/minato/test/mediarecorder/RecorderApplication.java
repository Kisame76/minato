package io.github.kisame76.minato.test.mediarecorder;

import android.app.Application;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.MediaRecorder;
import android.os.SystemClock;
import android.util.Log;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;

/**
 * MediaRecorder's audio recording to a file as an app meets it: the sequence that records a second of AAC in MPEG-4,
 * and each call out of its order or with a wrong argument once, each logged with what it answers or the exception it
 * throws, class and message. media-recorder-test has no RECORD_AUDIO grant, so setAudioSource fails and the recorder
 * stays in its error state; its twin media-recorder-test-granted, from these sources, gets the grant before its start
 * and records. Each logs under its label, on a thread of its own, and ends with "done"; tools/android-reference.sh
 * takes the logs from Android 15, and tools/media-recorder-check.sh compares Minato's. The file's size and how long the
 * microphone takes to its first samples differ by device and encoder, so they are only shown, under <label>-device.
 */
public class RecorderApplication extends Application {
    static String TAG = "media-recorder-test";

    private interface Step {
        Object run() throws Exception;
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

    @Override
    public void onCreate() {
        super.onCreate();
        TAG = getApplicationInfo().loadLabel(getPackageManager()).toString();
        new Thread(() -> {
            record();
            firstSamples();
            wrongOrders();
            wrongArguments();
            pauseAndAmplitude();
            limits();
            ends();
            Log.i(TAG, "done");
        }, "media-recorder").start();
    }

    private MediaRecorder configured(File output) throws IOException {
        MediaRecorder recorder = new MediaRecorder(this);
        recorder.setAudioSource(MediaRecorder.AudioSource.MIC);
        recorder.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
        recorder.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
        recorder.setAudioSamplingRate(44100);
        recorder.setAudioChannels(1);
        recorder.setAudioEncodingBitRate(64000);
        recorder.setOutputFile(output);
        return recorder;
    }

    /** The whole sequence: a second recorded, stopped, the file read back; then reset and recorded again. */
    private void record() {
        File output = new File(getCacheDir(), "recording.m4a");
        MediaRecorder[] recorder = new MediaRecorder[1];
        log("record: setAudioSource", () -> {
            recorder[0] = new MediaRecorder(this);
            recorder[0].setAudioSource(MediaRecorder.AudioSource.MIC);
            return "set";
        });
        log("record: after a failed setAudioSource, setOutputFormat", () -> {
            recorder[0].setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            return "set";
        });
        if (recorder[0] != null) {
            recorder[0].release();
        }
        log("record: the sequence", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                long before = SystemClock.elapsedRealtime();
                r.start();
                Log.i(TAG + "-device", "record: start took " + (SystemClock.elapsedRealtime() - before) + " ms");
                Thread.sleep(1000);
                r.stop();
            } finally {
                r.release();
            }
            Log.i(TAG + "-device", "record: " + output.length() + " bytes");
            return "an MPEG-4 file " + isMpeg4(output);
        });
        log("record: reset after start, then the sequence again", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.start();
                r.reset();
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
                r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
                r.setAudioSamplingRate(44100);
                r.setOutputFile(output);
                r.prepare();
                r.start();
                Thread.sleep(1000);
                r.stop();
            } finally {
                r.release();
            }
            return "an MPEG-4 file " + isMpeg4(output);
        });
    }

    /** How long AudioRecord, which reads the same microphone, takes to its first samples; nothing without the grant. */
    private void firstSamples() {
        long made = SystemClock.elapsedRealtime();
        AudioRecord r = new AudioRecord(MediaRecorder.AudioSource.MIC, 44100, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT, 44100);
        try {
            if (r.getState() != AudioRecord.STATE_INITIALIZED) return;
            long started = SystemClock.elapsedRealtime();
            r.startRecording();
            int read = r.read(new short[441], 0, 441);
            Log.i(TAG + "-device", "AudioRecord: made in " + (started - made) + " ms, the first " + read
                    + " samples " + (SystemClock.elapsedRealtime() - started) + " ms after its start");
        } finally {
            r.release();
        }
    }

    /** Each call out of its order once, on a recorder of its own. */
    private void wrongOrders() {
        log("order: start on a new recorder", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.start();
                return "started";
            } finally {
                r.release();
            }
        });
        log("order: setOutputFormat before setAudioSource", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
                return "set";
            } finally {
                r.release();
            }
        });
        log("order: setAudioEncoder before setOutputFormat", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
                return "set";
            } finally {
                r.release();
            }
        });
        log("order: setAudioSource twice", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                return "set";
            } finally {
                r.release();
            }
        });
        log("order: prepare without an output file", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
                r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
                r.prepare();
                return "prepared";
            } finally {
                r.release();
            }
        });
        log("order: prepare without an audio encoder", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
                r.setOutputFile(new File(getCacheDir(), "never.m4a"));
                r.prepare();
                return "prepared";
            } finally {
                r.release();
            }
        });
        log("order: stop before start", () -> {
            MediaRecorder r = configured(new File(getCacheDir(), "never.m4a"));
            try {
                r.prepare();
                r.stop();
                return "stopped";
            } finally {
                r.release();
            }
        });
        log("order: setAudioSamplingRate after prepare", () -> {
            MediaRecorder r = configured(new File(getCacheDir(), "never.m4a"));
            try {
                r.prepare();
                r.setAudioSamplingRate(16000);
                return "set";
            } finally {
                r.release();
            }
        });
        log("order: setAudioSource after release", () -> {
            MediaRecorder r = new MediaRecorder(this);
            r.release();
            r.setAudioSource(MediaRecorder.AudioSource.MIC);
            return "set";
        });
        log("order: release twice", () -> {
            MediaRecorder r = new MediaRecorder(this);
            r.release();
            r.release();
            return "released";
        });
    }

    /** Each argument check once. */
    private void wrongArguments() {
        log("argument: audio source -5", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(-5);
                return "set";
            } finally {
                r.release();
            }
        });
        log("argument: output format 99", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setOutputFormat(99);
                return "set";
            } finally {
                r.release();
            }
        });
        log("argument: audio channels 0", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioChannels(0);
                return "set";
            } finally {
                r.release();
            }
        });
        log("argument: audio channels 3", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSource(MediaRecorder.AudioSource.MIC);
                r.setAudioChannels(3);
                return "set";
            } finally {
                r.release();
            }
        });
        log("argument: sampling rate 0", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                r.setAudioSamplingRate(0);
                return "set";
            } finally {
                r.release();
            }
        });
    }

    /** A pause, the amplitude and the other containers: what each answers, and how long the file is. */
    private void pauseAndAmplitude() {
        File output = new File(getCacheDir(), "pause.m4a");
        log("pause: before start", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.pause();
                return "paused";
            } finally {
                r.release();
            }
        });
        log("pause: resume before start", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.resume();
                return "resumed";
            } finally {
                r.release();
            }
        });
        log("pause: a second, a second's pause, a second", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.start();
                Thread.sleep(1000);
                r.pause();
                r.pause();
                Thread.sleep(1000);
                r.resume();
                r.resume();
                Thread.sleep(1000);
                r.stop();
            } finally {
                r.release();
            }
            return "about 2 s " + isAbout(output, 2000);
        });
        log("pause: stop while paused", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.start();
                Thread.sleep(1000);
                r.pause();
                Thread.sleep(500);
                r.stop();
            } finally {
                r.release();
            }
            return "about 1 s " + isAbout(output, 1000);
        });
        log("amplitude: on a new recorder", () -> {
            MediaRecorder r = new MediaRecorder(this);
            try {
                return r.getMaxAmplitude();
            } finally {
                r.release();
            }
        });
        log("amplitude: the first call while recording, then a call after 300 ms, then one after the stop", () -> {
            MediaRecorder r = configured(output);
            try {
                r.prepare();
                r.start();
                int first = r.getMaxAmplitude();
                Thread.sleep(300);
                int later = r.getMaxAmplitude();
                r.stop();
                Log.i(TAG + "-device", "amplitude: " + later);
                int left = r.getMaxAmplitude();
                Log.i(TAG + "-device", "amplitude left at the stop: " + left);
                return first + ", in range " + (later >= 0 && later <= 32767) + ", in range " + (left >= 0
                        && left <= 32767) + " and then " + r.getMaxAmplitude();
            } finally {
                r.release();
            }
        });
        log("amplitude: after release", () -> {
            MediaRecorder r = new MediaRecorder(this);
            r.release();
            return r.getMaxAmplitude();
        });
        int[] formats = {MediaRecorder.OutputFormat.THREE_GPP, MediaRecorder.OutputFormat.DEFAULT};
        for (int format : formats) {
            log("container: format " + format + " with AAC", () -> {
                File file = new File(getCacheDir(), "container.3gp");
                MediaRecorder r = new MediaRecorder(this);
                try {
                    r.setAudioSource(MediaRecorder.AudioSource.MIC);
                    r.setOutputFormat(format);
                    r.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
                    r.setAudioSamplingRate(44100);
                    r.setOutputFile(file);
                    r.prepare();
                    r.start();
                    Thread.sleep(1000);
                    r.stop();
                } finally {
                    r.release();
                }
                return "brand " + brand(file) + ", about 1 s " + isAbout(file, 1000);
            });
        }
    }

    /** setMaxDuration and setMaxFileSize: their arguments, and the listener's codes in their order. */
    private void limits() {
        long[][] arguments = {{0, 0}, {-1, -1}, {100, 1024}, {101, 1025}};
        for (long[] pair : arguments) {
            log("limit: setMaxDuration " + pair[0], () -> {
                MediaRecorder r = new MediaRecorder(this);
                try {
                    r.setMaxDuration((int) pair[0]);
                    return "set";
                } finally {
                    r.release();
                }
            });
            log("limit: setMaxFileSize " + pair[1], () -> {
                MediaRecorder r = new MediaRecorder(this);
                try {
                    r.setMaxFileSize(pair[1]);
                    return "set";
                } finally {
                    r.release();
                }
            });
        }
        log("limit: setMaxDuration after prepare", () -> {
            MediaRecorder r = configured(new File(getCacheDir(), "never.m4a"));
            try {
                r.prepare();
                r.setMaxDuration(1000);
                return "set";
            } finally {
                r.release();
            }
        });
        log("limit: none, a stop after half a second", () -> {
            java.util.List<String> heard = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
            android.os.HandlerThread callbacks = new android.os.HandlerThread("recorder-callbacks");
            MediaRecorder r = configuredOn(callbacks, new File(getCacheDir(), "heard.m4a"));
            try {
                r.setOnInfoListener((recorder, what, extra) -> heard.add(what + "/" + extra));
                r.prepare();
                r.start();
                Thread.sleep(500);
                r.stop();
                Thread.sleep(300);
                return "told " + heard;
            } finally {
                r.release();
                callbacks.quit();
            }
        });
        log("limit: a duration of 1 s", () -> limited(1000, 0, 5000));
        log("limit: a file of 120000 bytes", () -> limited(0, 120000, 30000));
    }

    /** What stays: of a longer file under a shorter one, of news before a reset, of a stop beside a release. */
    private void ends() {
        File output = new File(getCacheDir(), "again.m4a");
        log("ends: a second, then half a second into the same file", () -> {
            for (long millis : new long[] {1000, 500}) {
                MediaRecorder r = configured(output);
                try {
                    r.prepare();
                    r.start();
                    Thread.sleep(millis);
                    r.stop();
                } finally {
                    r.release();
                }
            }
            return "about it " + isAbout(output, 500) + ", nothing behind its last box " + isWholeBoxes(output);
        });
        log("ends: a reset with news of a limit on their way", () -> {
            java.util.List<String> heard = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
            android.os.HandlerThread callbacks = new android.os.HandlerThread("recorder-callbacks");
            MediaRecorder r = configuredOn(callbacks, output);
            java.util.concurrent.CountDownLatch held = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.CountDownLatch passed = new java.util.concurrent.CountDownLatch(1);
            try {
                android.os.Handler handler = new android.os.Handler(callbacks.getLooper());
                handler.post(() -> {
                    try {
                        held.await();
                    } catch (InterruptedException e) {
                        Log.e(TAG, "interrupted", e);
                    }
                });
                r.setMaxDuration(300);
                r.setOnInfoListener((recorder, what, extra) -> heard.add(what + "/" + extra));
                r.prepare();
                r.start();
                Thread.sleep(1500);
                r.reset();
                handler.post(passed::countDown);
                held.countDown();
                passed.await();
                return "told " + heard;
            } finally {
                held.countDown();
                r.release();
                callbacks.quit();
            }
        });
        log("ends: a stop and a release at the same time, five times", () -> {
            for (int round = 0; round < 5; round++) {
                MediaRecorder r = configured(output);
                r.prepare();
                r.start();
                Thread.sleep(300);
                Thread stop = new Thread(() -> {
                    try {
                        r.stop();
                    } catch (RuntimeException e) {  // the release was first
                        Log.i(TAG + "-device", "stop beside a release: " + e);
                    }
                });
                stop.start();
                r.release();
                stop.join();
            }
            return "ended";
        });
    }

    /** Whether the file's boxes end where it does. */
    private static boolean isWholeBoxes(File file) throws IOException {
        try (java.io.RandomAccessFile in = new java.io.RandomAccessFile(file, "r")) {
            long at = 0;
            while (at + 8 <= in.length()) {
                in.seek(at);
                long size = in.readInt() & 0xffffffffL;
                in.readInt();
                if (size == 1) {
                    size = in.readLong();
                }
                if (size < 8) {
                    return false;
                }
                at += size;
            }
            return at == in.length();
        }
    }

    /**
     * A configured recorder made on a thread with a looper of its own, where its listener is called then: the main
     * looper of the Mac's runner may wait for a frame of the display that never comes.
     */
    private MediaRecorder configuredOn(android.os.HandlerThread thread, File output) throws Exception {
        java.util.concurrent.FutureTask<MediaRecorder> made =
                new java.util.concurrent.FutureTask<>(() -> configured(output));
        thread.start();
        new android.os.Handler(thread.getLooper()).post(made);
        try {
            return made.get();
        } catch (java.util.concurrent.ExecutionException e) {
            thread.quit();
            throw (Exception) e.getCause();
        }
    }

    /** Records up to a limit; what the listener heard before the stop, and the file against the limit. */
    private String limited(int duration, long size, long patience) throws Exception {
        File output = new File(getCacheDir(), "limited.m4a");
        java.util.List<String> heard = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        java.util.concurrent.CountDownLatch reached = new java.util.concurrent.CountDownLatch(1);
        android.os.HandlerThread callbacks = new android.os.HandlerThread("recorder-callbacks");
        MediaRecorder r = configuredOn(callbacks, output);
        try {
            if (duration > 0) {
                r.setMaxDuration(duration);
            }
            if (size > 0) {
                r.setMaxFileSize(size);
                r.setAudioEncodingBitRate(128000);
            }
            r.setOnInfoListener((recorder, what, extra) -> {
                heard.add(what + "/" + extra + (recorder == r ? "" : " of another recorder")
                        + (Thread.currentThread() == callbacks ? "" : " on another thread"));
                if (what != MediaRecorder.MEDIA_RECORDER_INFO_MAX_FILESIZE_APPROACHING) {
                    reached.countDown();
                }
            });
            r.prepare();
            r.start();
            boolean told = reached.await(patience, java.util.concurrent.TimeUnit.MILLISECONDS);
            r.stop();
            Log.i(TAG + "-device", "limited: " + output.length() + " bytes, " + durationOf(output) + " ms");
            return "told " + told + " " + heard + (duration > 0 ? ", about it " + isAbout(output, duration)
                    : ", within it " + (output.length() <= size));
        } finally {
            r.release();
            callbacks.quit();
        }
    }

    private static long durationOf(File file) throws IOException {
        android.media.MediaExtractor extractor = new android.media.MediaExtractor();
        try {
            extractor.setDataSource(file.getPath());
            return extractor.getTrackFormat(0).getLong(android.media.MediaFormat.KEY_DURATION) / 1000;
        } finally {
            extractor.release();
        }
    }

    /** Whether the file's track is as long as asked, give or take 300 ms. */
    private static boolean isAbout(File file, long millis) throws IOException {
        long duration = durationOf(file);
        Log.i(TAG + "-device", "duration: " + duration + " ms, asked " + millis);
        return Math.abs(duration - millis) <= 300;
    }

    /** The file's major brand. */
    private static String brand(File file) throws IOException {
        byte[] head = new byte[12];
        try (FileInputStream in = new FileInputStream(file)) {
            return in.read(head) == 12 ? new String(head, 8, 4, java.nio.charset.StandardCharsets.US_ASCII) : "none";
        }
    }

    /** Whether the file is an MPEG-4 file: its first box is ftyp. */
    private static boolean isMpeg4(File file) throws IOException {
        byte[] head = new byte[8];
        try (FileInputStream in = new FileInputStream(file)) {
            return in.read(head) == 8 && head[4] == 'f' && head[5] == 't' && head[6] == 'y' && head[7] == 'p';
        }
    }
}
