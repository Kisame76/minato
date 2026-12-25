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
import android.media.FaceDetector;
import android.media.MediaScannerConnection;
import android.media.ThumbnailUtils;
import android.net.Uri;
import android.os.Environment;
import android.provider.MediaStore;
import android.util.Log;
import android.util.Size;

import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The first step of the SDK gap row A1: android.media's MediaScannerConnection, ThumbnailUtils and FaceDetector,
 * each through its public calls with inputs the app makes itself (bitmaps drawn here, a PNG it writes, files in its
 * own folders). The lines compared say what Android decides; a content URI's row number varies by device and goes to
 * the tag media-sdk-test-device. A video's and an audio file's thumbnails only for a file that is not there. It runs
 * on a thread of its own and ends with "done".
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
