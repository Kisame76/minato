package io.github.kisame76.minato.test.mediasdk;

import android.app.Application;
import android.content.ContentResolver;
import android.content.ContentUris;
import android.content.ContentValues;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.media.AudioManager;
import android.media.FaceDetector;
import android.media.MediaActionSound;
import android.media.MediaScannerConnection;
import android.media.ThumbnailUtils;
import android.media.ToneGenerator;
import android.net.Uri;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.MediaStore;
import android.provider.Settings;
import android.util.Log;
import android.util.Size;

import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The SDK's media classes: android.media's MediaScannerConnection, ThumbnailUtils, MediaActionSound, ToneGenerator,
 * AudioManager's sound effects and FaceDetector, each through its public calls with inputs the app makes itself
 * (bitmaps drawn here, a PNG it writes, files in its own folders). The lines compared say what Android decides; a
 * content URI's row number and an audio session's number vary by device and go to the tag media-sdk-test-device. A
 * video's and an audio file's thumbnails only for a file that is not there; the sounds only by what the calls answer.
 * It runs on a thread of its own and ends with "done".
 */
public class MediaSdkApplication extends Application {
    static final String TAG = "media-sdk-test";

    private static void log(String line) {
        Log.i(TAG, line);
    }

    private static void device(String line) {
        Log.i(TAG + "-device", line);
    }

    private interface Action {
        Object run() throws Exception;
    }

    /** What an action returns, or the throwable it throws, with its cause. */
    private static String outcome(Action action) {
        try {
            return String.valueOf(action.run());
        } catch (Throwable e) {
            String cause = e.getCause() == null ? "" : " (" + e.getCause() + ")";
            return e.getClass().getName() + ": " + e.getMessage() + cause;
        }
    }

    private static void sleep(long millis) {
        try {
            Thread.sleep(millis);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static String size(Bitmap bitmap) {
        return bitmap == null ? "null" : bitmap.getWidth() + "x" + bitmap.getHeight() + " " + bitmap.getConfig();
    }

    /** A content URI with its row number as "#": the form Android gives, without the device's count. */
    private static String form(Uri uri) {
        if (uri == null) {
            return "null";
        }
        device("uri " + uri);
        String text = uri.toString();
        String last = uri.getLastPathSegment();
        return last != null && last.matches("[0-9]+") ? text.substring(0, text.length() - last.length()) + "#" : text;
    }

    private static Bitmap drawn(int width, int height, Bitmap.Config config) {
        Bitmap bitmap = Bitmap.createBitmap(width, height, config);
        Canvas canvas = new Canvas(bitmap);
        canvas.drawColor(Color.rgb(200, 180, 160));
        Paint paint = new Paint();
        paint.setColor(Color.rgb(40, 40, 60));
        canvas.drawRect(width / 4f, height / 4f, width * 3 / 4f, height * 3 / 4f, paint);
        return bitmap;
    }

    private static File png(File folder, String name, int width, int height) throws Exception {
        folder.mkdirs();
        File file = new File(folder, name);
        try (FileOutputStream out = new FileOutputStream(file)) {
            drawn(width, height, Bitmap.Config.ARGB_8888).compress(Bitmap.CompressFormat.PNG, 100, out);
        }
        return file;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        new Thread(() -> {
            try {
                scanner();
                thumbnails();
                actionSound();
                tones();
                effects();
                faces();
            } catch (Throwable e) {
                log("failed: " + e);
            }
            log("done");
        }, "media-sdk-test").start();
    }

    /** One scan through the static call, with the callback's path and URI. */
    private void scan(String label, String path, String type) {
        CountDownLatch done = new CountDownLatch(1);
        String[] answer = new String[1];
        MediaScannerConnection.scanFile(this, new String[] {path}, type == null ? null : new String[] {type},
                (scanned, uri) -> {
                    answer[0] = (path.equals(scanned) ? "its path" : "path " + scanned) + ", uri " + form(uri);
                    done.countDown();
                });
        boolean called = false;
        try {
            called = done.await(10, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        log("scan " + label + ": " + (called ? answer[0] : "no callback"));
    }

    private void scanner() throws Exception {
        File own = getExternalFilesDir(Environment.DIRECTORY_PICTURES);
        scan("a PNG in the app's external files", png(own, "scan.png", 64, 48).getPath(), "image/png");
        scan("a PNG in the app's internal files", png(getFilesDir(), "scan.png", 64, 48).getPath(), null);
        scan("a missing file", new File(own, "missing.png").getPath(), "image/png");
        // The app's own image in the shared Pictures, inserted through MediaStore: the scan of its file finds its row.
        ContentResolver resolver = getContentResolver();
        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, "media-sdk-test.png");
        values.put(MediaStore.MediaColumns.MIME_TYPE, "image/png");
        values.put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_PICTURES + "/");
        Uri item = resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values);
        log("inserted: " + form(item));
        try (OutputStream out = resolver.openOutputStream(item)) {
            drawn(64, 48, Bitmap.Config.ARGB_8888).compress(Bitmap.CompressFormat.PNG, 100, out);
        }
        String data = null;
        try (Cursor cursor = resolver.query(item, new String[] {MediaStore.MediaColumns.DATA}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                data = cursor.getString(0);
            }
        }
        device("its file " + data);
        if (data != null) {
            String path = data;
            CountDownLatch done = new CountDownLatch(1);
            Uri[] found = new Uri[1];
            MediaScannerConnection.scanFile(this, new String[] {path}, null, (scanned, uri) -> {
                found[0] = uri;
                done.countDown();
            });
            log("scan the inserted image: " + (done.await(10, TimeUnit.SECONDS)
                    ? form(found[0]) + ", its row " + (found[0] != null
                            && ContentUris.parseId(found[0]) == ContentUris.parseId(item)) : "no callback"));
        }
        log("deleted: " + resolver.delete(item, null, null));
        // The connection object: connect, a scan, its callbacks, disconnect.
        CountDownLatch connected = new CountDownLatch(1);
        CountDownLatch scanned = new CountDownLatch(1);
        String[] answer = new String[1];
        MediaScannerConnection[] holder = new MediaScannerConnection[1];
        holder[0] = new MediaScannerConnection(this, new MediaScannerConnection.MediaScannerConnectionClient() {
            @Override
            public void onMediaScannerConnected() {
                connected.countDown();
            }

            @Override
            public void onScanCompleted(String path, Uri uri) {
                answer[0] = form(uri);
                scanned.countDown();
            }
        });
        log("connected before connect: " + holder[0].isConnected());
        holder[0].connect();
        log("onMediaScannerConnected: " + connected.await(10, TimeUnit.SECONDS)
                + ", connected " + holder[0].isConnected());
        holder[0].scanFile(new File(own, "scan.png").getPath(), "image/png");
        log("onScanCompleted: " + (scanned.await(10, TimeUnit.SECONDS) ? answer[0] : "no callback"));
        holder[0].disconnect();
        log("connected after disconnect: " + holder[0].isConnected());
        log("scan after disconnect: " + outcome(() -> {
            holder[0].scanFile(new File(own, "scan.png").getPath(), "image/png");
            return "no throw";
        }));
    }

    private void thumbnails() throws Exception {
        Bitmap source = drawn(400, 300, Bitmap.Config.ARGB_8888);
        log("extract 96x96: " + size(ThumbnailUtils.extractThumbnail(source, 96, 96)));
        log("extract 200x50: " + size(ThumbnailUtils.extractThumbnail(source, 200, 50)));
        log("extract 800x600: " + size(ThumbnailUtils.extractThumbnail(source, 800, 600)));
        log("source recycled: " + source.isRecycled());
        Bitmap recycled = ThumbnailUtils.extractThumbnail(source, 96, 96, ThumbnailUtils.OPTIONS_RECYCLE_INPUT);
        log("extract with OPTIONS_RECYCLE_INPUT: " + size(recycled) + ", source recycled " + source.isRecycled());
        log("extract of null: " + outcome(() -> size(ThumbnailUtils.extractThumbnail(null, 96, 96))));
        File file = png(getFilesDir(), "thumb.png", 640, 480);
        log("image 160x160: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(file, new Size(160, 160),
                null))));
        log("image 1000x1000: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(file, new Size(1000, 1000),
                null))));
        log("image MINI_KIND: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(file.getPath(),
                MediaStore.Images.Thumbnails.MINI_KIND))));
        log("image MICRO_KIND: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(file.getPath(),
                MediaStore.Images.Thumbnails.MICRO_KIND))));
        log("image of a missing file: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(
                new File(getFilesDir(), "missing.png"), new Size(160, 160), null))));
        log("image of a missing path: " + outcome(() -> size(ThumbnailUtils.createImageThumbnail(
                new File(getFilesDir(), "missing.png").getPath(), MediaStore.Images.Thumbnails.MINI_KIND))));
        File clip = new File(getFilesDir(), "missing.mp4");
        log("video of a missing file: " + outcome(() -> size(ThumbnailUtils.createVideoThumbnail(clip,
                new Size(160, 160), null))));
        log("video of a missing path: " + outcome(() -> size(ThumbnailUtils.createVideoThumbnail(clip.getPath(),
                MediaStore.Video.Thumbnails.MINI_KIND))));
        File song = new File(getFilesDir(), "missing.mp3");
        log("audio of a missing file: " + outcome(() -> size(ThumbnailUtils.createAudioThumbnail(song,
                new Size(160, 160), null))));
        log("audio of a missing path: " + outcome(() -> size(ThumbnailUtils.createAudioThumbnail(song.getPath(),
                MediaStore.Images.Thumbnails.MINI_KIND))));
    }

    private void actionSound() {
        log("mustPlayShutterSound: " + outcome(MediaActionSound::mustPlayShutterSound));
        MediaActionSound sound = new MediaActionSound();
        log("load SHUTTER_CLICK: " + outcome(() -> {
            sound.load(MediaActionSound.SHUTTER_CLICK);
            return "loaded";
        }));
        log("load 4: " + outcome(() -> {
            sound.load(4);
            return "loaded";
        }));
        log("play FOCUS_COMPLETE unloaded: " + outcome(() -> {
            sound.play(MediaActionSound.FOCUS_COMPLETE);
            return "played";
        }));
        sleep(300);
        log("play SHUTTER_CLICK: " + outcome(() -> {
            sound.play(MediaActionSound.SHUTTER_CLICK);
            return "played";
        }));
        log("play -1: " + outcome(() -> {
            sound.play(-1);
            return "played";
        }));
        sleep(300);
        sound.release();
        log("play after release: " + outcome(() -> {
            sound.play(MediaActionSound.START_VIDEO_RECORDING);
            return "played";
        }));
    }

    private void tones() {
        ToneGenerator tones = new ToneGenerator(AudioManager.STREAM_MUSIC, 40);
        device("tone session " + tones.getAudioSessionId());
        log("session id positive: " + (tones.getAudioSessionId() > 0));
        log("start TONE_PROP_BEEP 200 ms: " + tones.startTone(ToneGenerator.TONE_PROP_BEEP, 200));
        sleep(300);
        log("start TONE_DTMF_1: " + tones.startTone(ToneGenerator.TONE_DTMF_1));
        sleep(150);
        tones.stopTone();
        log("start TONE_CDMA_PIP: " + tones.startTone(ToneGenerator.TONE_CDMA_PIP, 100));
        sleep(200);
        // A negative type is left out: Android 15's native ToneGenerator crashes the process on it (SIGSEGV).
        log("start 9999: " + tones.startTone(9999, 100));
        log("stop twice: " + outcome(() -> {
            tones.stopTone();
            tones.stopTone();
            return "stopped";
        }));
        tones.release();
        log("start after release: " + outcome(() -> tones.startTone(ToneGenerator.TONE_PROP_ACK)));
        log("session after release: " + outcome(tones::getAudioSessionId));
        log("volume 150: " + outcome(() -> {
            ToneGenerator loud = new ToneGenerator(AudioManager.STREAM_MUSIC, 150);
            boolean started = loud.startTone(ToneGenerator.TONE_PROP_ACK, 50);
            sleep(100);
            loud.release();
            return started;
        }));
        log("stream 99: " + outcome(() -> {
            ToneGenerator odd = new ToneGenerator(99, 50);
            boolean started = odd.startTone(ToneGenerator.TONE_PROP_ACK, 50);
            sleep(100);
            odd.release();
            return started;
        }));
    }

    /**
     * AudioManager's sound effects, which Android's audio service plays: the setting they play under, and that every
     * effect, one out of range on either side and the volume form are taken without a throw.
     */
    private void effects() {
        AudioManager audio = getSystemService(AudioManager.class);
        log("sound effects enabled: " + Settings.System.getInt(getContentResolver(),
                Settings.System.SOUND_EFFECTS_ENABLED, -1));
        log("load: " + outcome(() -> {
            audio.loadSoundEffects();
            return "loaded";
        }));
        StringBuilder played = new StringBuilder();
        for (int effect = -1; effect <= 16; effect++) {
            int fx = effect;
            played.append(effect == -1 ? "" : ", ").append(fx).append(" ").append(outcome(() -> {
                audio.playSoundEffect(fx);
                return "played";
            }));
        }
        log("play -1 to 16: " + played);
        log("play FX_KEY_CLICK at 0.5, -1 and 2: " + outcome(() -> {
            audio.playSoundEffect(AudioManager.FX_KEY_CLICK, 0.5f);
            audio.playSoundEffect(AudioManager.FX_KEY_CLICK, -1.0f);
            audio.playSoundEffect(AudioManager.FX_KEY_CLICK, 2.0f);
            return "played";
        }));
        sleep(300);
        log("unload: " + outcome(() -> {
            audio.unloadSoundEffects();
            return "unloaded";
        }));
        quickClicks(audio);
    }

    /**
     * Fifty clicks one right after another on the main thread, as a fast tapper gives them: none holds that thread up,
     * and once they have played and the sound effects have had time to go idle, the process has no more threads than
     * before them (a stream or a pool left open keeps its thread).
     */
    private void quickClicks(AudioManager audio) {
        int before = threads();
        long[] slowest = {0};
        CountDownLatch done = new CountDownLatch(1);
        new Handler(Looper.getMainLooper()).post(() -> {
            for (int i = 0; i < 50; i++) {
                long start = System.nanoTime();
                audio.playSoundEffect(AudioManager.FX_KEY_CLICK);
                slowest[0] = Math.max(slowest[0], System.nanoTime() - start);
            }
            done.countDown();
        });
        log("50 clicks on the main thread: " + outcome(() -> {
            if (!done.await(10, TimeUnit.SECONDS)) return "not done in 10 s";
            return slowest[0] < 250_000_000L ? "each returned within 250 ms"
                    : "one took " + slowest[0] / 1_000_000 + " ms";
        }));
        sleep(4000);
        int after = threads();
        log("threads 4 s after the clicks: " + (after <= before ? "no more than before" : after - before + " more"));
        device("threads before and after the clicks: " + before + ", " + after);
    }

    /** The process's threads, as /proc/self/status counts them; -1 where it cannot be read. */
    private static int threads() {
        try {
            for (String line : Files.readAllLines(Paths.get("/proc/self/status"))) {
                if (line.startsWith("Threads:")) return Integer.parseInt(line.substring(8).trim());
            }
        } catch (Exception e) {
            return -1;
        }
        return -1;
    }

    private void faces() {
        Bitmap plain = drawn(120, 100, Bitmap.Config.RGB_565);
        FaceDetector detector = new FaceDetector(120, 100, 3);
        log("faces in a drawn square: " + outcome(() -> detector.findFaces(plain, new FaceDetector.Face[3])));
        log("faces in a bitmap of another size: " + outcome(() -> detector.findFaces(
                drawn(60, 100, Bitmap.Config.RGB_565), new FaceDetector.Face[3])));
        log("faces with a short array: " + outcome(() -> detector.findFaces(plain, new FaceDetector.Face[2])));
        log("faces in ARGB_8888: " + outcome(() -> detector.findFaces(drawn(120, 100, Bitmap.Config.ARGB_8888),
                new FaceDetector.Face[3])));
        log("detector of odd width: " + outcome(() -> new FaceDetector(121, 100, 1).findFaces(
                drawn(121, 100, Bitmap.Config.RGB_565), new FaceDetector.Face[1])));
        log("Face constants: " + FaceDetector.Face.CONFIDENCE_THRESHOLD + " " + FaceDetector.Face.EULER_X + " "
                + FaceDetector.Face.EULER_Y + " " + FaceDetector.Face.EULER_Z);
    }
}
