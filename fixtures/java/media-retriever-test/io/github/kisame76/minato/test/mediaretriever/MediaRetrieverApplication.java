package io.github.kisame76.minato.test.mediaretriever;

import android.app.Application;
import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.media.MediaDataSource;
import android.media.MediaMetadataRetriever;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.zip.CRC32;

/**
 * media-retriever-test: android.media.MediaMetadataRetriever on Minato's own files (tools/make-tagged-samples.sh says
 * how each is made: tagged.mp4 with iTunes and 3GPP tags, cover art, two locations and a turned video; tagged.3gp with
 * 3GPP tags; plain.mp4 with no tag; tagged.ogg, Ogg Opus with comments and a picture; long-cover.mp4, whose cover names
 * more bytes than the file has; tagged.mp3 with an ID3v2.3 tag and a cover, tagged-v1.mp3 with an ID3v1.1 tag,
 * tagged.flac with comments and a picture that is no front cover, titled.wav with a LIST INFO title). On a thread
 * that Application.attachBaseContext starts, each file is read from the APK's asset as a file descriptor with an offset
 * and a length (tagged.flac, which the APK holds compressed, from a copy), and every key that answers is logged with
 * the embedded picture's length and CRC-32; then the same file from a copy by its path, by a file Uri, by a whole-file
 * descriptor, by setDataSource(String, Map) and from its bytes through a MediaDataSource, each logged as "same" when
 * its answers are the fd's. Then the refusals: no source yet, a missing path, a file that is not media, tagged.mp4 cut
 * after its first 4096 bytes and before its last 400, a null path, an http address nobody serves, a data source that
 * fails, a null data source, a second source, the calls after release, and whether release closes the data source.
 * Frames are not asked here. It logs with the tag media-retriever-test and ends with "done".
 */
public class MediaRetrieverApplication extends Application {
    private static final String TAG = "media-retriever-test";
    private static final String[] FILES = {"tagged.mp4", "tagged.3gp", "plain.mp4", "tagged.ogg",
            "long-cover.mp4", "tagged.mp3", "tagged-v1.mp3", "tagged.flac", "titled.wav"};
    private static int sLines;

    /** A source handed to a new retriever. */
    private interface Source {
        void set(MediaMetadataRetriever retriever) throws Exception;
    }

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> test(base), TAG).start();
    }

    private static void test(Context base) {
        try {
            Map<Integer, String> keys = keyNames();
            byte[] artwork = read(base, "artwork.png");
            log("artwork.png: " + artwork.length + " bytes, crc " + crc(artwork));
            for (String name : FILES) {
                file(base, name, keys, artwork);
            }
            refusals(base, keys);
        } catch (Throwable t) {
            log("failed: " + t);
            Log.i(TAG + "-device", Log.getStackTraceString(t));
        }
        log("done");
    }

    private static void file(Context base, String name, Map<Integer, String> keys, byte[] artwork) throws Exception {
        byte[] bytes = read(base, name);
        File copy = new File(base.getCacheDir(), name);
        try (FileOutputStream out = new FileOutputStream(copy)) {
            out.write(bytes);
        }
        List<String> first;
        try (AssetFileDescriptor asset = name.endsWith(".flac") ? new AssetFileDescriptor(
                ParcelFileDescriptor.open(copy, ParcelFileDescriptor.MODE_READ_ONLY), 0, bytes.length)
                : base.getAssets().openFd(name)) {
            first = answers(r -> r.setDataSource(asset.getFileDescriptor(), asset.getStartOffset(),
                    asset.getLength()), keys, artwork);
        }
        for (String line : first) log(name + " fd: " + line);
        same(name + " path", first, answers(r -> r.setDataSource(copy.getPath()), keys, artwork));
        same(name + " file Uri", first, answers(r -> r.setDataSource(base, Uri.fromFile(copy)), keys, artwork));
        same(name + " whole fd", first, answers(r -> {
            try (FileInputStream in = new FileInputStream(copy)) {
                r.setDataSource(in.getFD());
            }
        }, keys, artwork));
        same(name + " path and headers", first,
                answers(r -> r.setDataSource(copy.getPath(), new HashMap<>()), keys, artwork));
        same(name + " data source", first,
                answers(r -> r.setDataSource(new BytesSource(bytes, false)), keys, artwork));
    }

    /** A retriever's answers on one source: every key that answers, then the picture; or what setDataSource threw. */
    private static List<String> answers(Source source, Map<Integer, String> keys, byte[] artwork) {
        List<String> lines = new ArrayList<>();
        try (MediaMetadataRetriever retriever = new MediaMetadataRetriever()) {
            try {
                source.set(retriever);
            } catch (Exception e) {
                lines.add("setDataSource: " + thrown(e));
                return lines;
            }
            for (Map.Entry<Integer, String> key : keys.entrySet()) {
                String value = retriever.extractMetadata(key.getKey());
                if (value != null) lines.add(key.getValue() + " = " + value);
            }
            lines.add("picture: " + picture(retriever.getEmbeddedPicture(), artwork));
        } catch (Exception e) {
            lines.add("failed: " + thrown(e));
        }
        return lines;
    }

    private static void same(String what, List<String> first, List<String> lines) {
        if (lines.equals(first)) {
            log(what + ": same");
        } else {
            for (String line : lines) log(what + ": " + line);
        }
    }

    private static void refusals(Context base, Map<Integer, String> keys) throws Exception {
        try (MediaMetadataRetriever retriever = new MediaMetadataRetriever()) {
            log("no source: title " + call(() -> retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_TITLE))
                    + ", picture " + call(() -> retriever.getEmbeddedPicture() == null ? "null" : "bytes"));
        }
        File text = new File(base.getCacheDir(), "not-media.mp4");
        try (FileOutputStream out = new FileOutputStream(text)) {
            out.write("This is a text file, not a movie.\n".getBytes("UTF-8"));
        }
        byte[] tagged = read(base, "tagged.mp4");
        File cut = new File(base.getCacheDir(), "cut.mp4");
        try (FileOutputStream out = new FileOutputStream(cut)) {
            out.write(tagged, 0, 4096);
        }
        File cutEnd = new File(base.getCacheDir(), "cut-end.mp4");
        try (FileOutputStream out = new FileOutputStream(cutEnd)) {
            out.write(tagged, 0, tagged.length - 400);
        }
        String missing = new File(base.getCacheDir(), "missing.mp4").getPath();
        for (String[] path : new String[][] {{"missing path", missing}, {"not media", text.getPath()},
                {"cut after 4096 bytes", cut.getPath()}, {"cut before the last 400", cutEnd.getPath()},
                {"null path", null}, {"http", "http://127.0.0.1:1/none.mp4"}}) {
            for (String line : answers(r -> r.setDataSource(path[1]), keys, null)) log(path[0] + ": " + line);
        }
        for (String line : answers(r -> r.setDataSource(new BytesSource(tagged, true)), keys, null)) {
            log("failing data source: " + line);
        }
        for (String line : answers(r -> r.setDataSource((MediaDataSource) null), keys, null)) {
            log("null data source: " + line);
        }
        try (MediaMetadataRetriever retriever = new MediaMetadataRetriever()) {
            retriever.setDataSource(new File(base.getCacheDir(), "plain.mp4").getPath());
            log("second source: " + call(() -> {
                retriever.setDataSource(new File(base.getCacheDir(), "tagged.ogg").getPath());
                return "taken, mime " + retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_MIMETYPE);
            }));
        }
        BytesSource source = new BytesSource(tagged, false);
        MediaMetadataRetriever retriever = new MediaMetadataRetriever();
        retriever.setDataSource(source);
        log("before release: data source closed " + source.closed);
        retriever.release();
        log("after release: data source closed " + source.closed);
        log("after release: title " + call(() -> retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_TITLE)));
        log("after release: picture " + call(() -> retriever.getEmbeddedPicture() == null ? "null" : "bytes"));
        log("after release: setDataSource " + call(() -> {
            retriever.setDataSource(new File(base.getCacheDir(), "plain.mp4").getPath());
            return "taken";
        }));
        log("after release: release again " + call(() -> {
            retriever.release();
            return "returned";
        }));
        log("after release: close " + call(() -> {
            retriever.close();
            return "returned";
        }));
    }

    /** The bytes as a MediaDataSource; a failing one throws from readAt after the first 1024 bytes. */
    private static final class BytesSource extends MediaDataSource {
        private final byte[] mBytes;
        private final boolean mFails;
        boolean closed;

        BytesSource(byte[] bytes, boolean fails) {
            mBytes = bytes;
            mFails = fails;
        }

        @Override
        public int readAt(long position, byte[] buffer, int offset, int size) throws IOException {
            if (mFails && position + size > 1024) throw new IOException("the source fails past 1024 bytes");
            if (position >= mBytes.length) return -1;
            int count = (int) Math.min(size, mBytes.length - position);
            System.arraycopy(mBytes, (int) position, buffer, offset, count);
            return count;
        }

        @Override
        public long getSize() {
            return mBytes.length;
        }

        @Override
        public void close() {
            closed = true;
        }
    }

    private interface Call {
        Object run() throws Exception;
    }

    private static String call(Call call) {
        try {
            return String.valueOf(call.run());
        } catch (Exception e) {
            return thrown(e);
        }
    }

    private static String thrown(Throwable e) {
        return e.getClass().getName() + ": " + e.getMessage();
    }

    private static String picture(byte[] bytes, byte[] artwork) {
        if (bytes == null) return "null";
        String line = bytes.length + " bytes, crc " + crc(bytes);
        return artwork != null && java.util.Arrays.equals(bytes, artwork) ? line + ", the artwork" : line;
    }

    private static String crc(byte[] bytes) {
        CRC32 crc = new CRC32();
        crc.update(bytes);
        return String.format("%08x", crc.getValue());
    }

    /**
     * MediaMetadataRetriever's METADATA_KEY_ constants of the SDK (API 35) by value, and the values up to two past the
     * last. Named in the source, not found by reflection: the hidden ones (IS_DRM, TIMED_TEXT_LANGUAGES,
     * VIDEO_CODEC_MIME_TYPE) are left out of getFields on Android, by its hidden API policy, and stay numbers here.
     */
    private static Map<Integer, String> keyNames() {
        Map<Integer, String> keys = new TreeMap<>();
        keys.put(MediaMetadataRetriever.METADATA_KEY_CD_TRACK_NUMBER, "CD_TRACK_NUMBER");
        keys.put(MediaMetadataRetriever.METADATA_KEY_ALBUM, "ALBUM");
        keys.put(MediaMetadataRetriever.METADATA_KEY_ARTIST, "ARTIST");
        keys.put(MediaMetadataRetriever.METADATA_KEY_AUTHOR, "AUTHOR");
        keys.put(MediaMetadataRetriever.METADATA_KEY_COMPOSER, "COMPOSER");
        keys.put(MediaMetadataRetriever.METADATA_KEY_DATE, "DATE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_GENRE, "GENRE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_TITLE, "TITLE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_YEAR, "YEAR");
        keys.put(MediaMetadataRetriever.METADATA_KEY_DURATION, "DURATION");
        keys.put(MediaMetadataRetriever.METADATA_KEY_NUM_TRACKS, "NUM_TRACKS");
        keys.put(MediaMetadataRetriever.METADATA_KEY_WRITER, "WRITER");
        keys.put(MediaMetadataRetriever.METADATA_KEY_MIMETYPE, "MIMETYPE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_ALBUMARTIST, "ALBUMARTIST");
        keys.put(MediaMetadataRetriever.METADATA_KEY_DISC_NUMBER, "DISC_NUMBER");
        keys.put(MediaMetadataRetriever.METADATA_KEY_COMPILATION, "COMPILATION");
        keys.put(MediaMetadataRetriever.METADATA_KEY_HAS_AUDIO, "HAS_AUDIO");
        keys.put(MediaMetadataRetriever.METADATA_KEY_HAS_VIDEO, "HAS_VIDEO");
        keys.put(MediaMetadataRetriever.METADATA_KEY_VIDEO_WIDTH, "VIDEO_WIDTH");
        keys.put(MediaMetadataRetriever.METADATA_KEY_VIDEO_HEIGHT, "VIDEO_HEIGHT");
        keys.put(MediaMetadataRetriever.METADATA_KEY_BITRATE, "BITRATE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_LOCATION, "LOCATION");
        keys.put(MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION, "VIDEO_ROTATION");
        keys.put(MediaMetadataRetriever.METADATA_KEY_CAPTURE_FRAMERATE, "CAPTURE_FRAMERATE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_HAS_IMAGE, "HAS_IMAGE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_IMAGE_COUNT, "IMAGE_COUNT");
        keys.put(MediaMetadataRetriever.METADATA_KEY_IMAGE_PRIMARY, "IMAGE_PRIMARY");
        keys.put(MediaMetadataRetriever.METADATA_KEY_IMAGE_WIDTH, "IMAGE_WIDTH");
        keys.put(MediaMetadataRetriever.METADATA_KEY_IMAGE_HEIGHT, "IMAGE_HEIGHT");
        keys.put(MediaMetadataRetriever.METADATA_KEY_IMAGE_ROTATION, "IMAGE_ROTATION");
        keys.put(MediaMetadataRetriever.METADATA_KEY_VIDEO_FRAME_COUNT, "VIDEO_FRAME_COUNT");
        keys.put(MediaMetadataRetriever.METADATA_KEY_EXIF_OFFSET, "EXIF_OFFSET");
        keys.put(MediaMetadataRetriever.METADATA_KEY_EXIF_LENGTH, "EXIF_LENGTH");
        keys.put(MediaMetadataRetriever.METADATA_KEY_COLOR_STANDARD, "COLOR_STANDARD");
        keys.put(MediaMetadataRetriever.METADATA_KEY_COLOR_TRANSFER, "COLOR_TRANSFER");
        keys.put(MediaMetadataRetriever.METADATA_KEY_COLOR_RANGE, "COLOR_RANGE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_SAMPLERATE, "SAMPLERATE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_BITS_PER_SAMPLE, "BITS_PER_SAMPLE");
        keys.put(MediaMetadataRetriever.METADATA_KEY_XMP_OFFSET, "XMP_OFFSET");
        keys.put(MediaMetadataRetriever.METADATA_KEY_XMP_LENGTH, "XMP_LENGTH");
        int last = ((TreeMap<Integer, String>) keys).lastKey();
        for (int value = 0; value <= last + 2; value++) keys.putIfAbsent(value, "key " + value);
        log("keys: " + keys.size() + " up to " + (last + 2));
        return keys;
    }

    private static byte[] read(Context context, String asset) throws IOException {
        try (InputStream in = context.getAssets().open(asset)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] chunk = new byte[8192];
            for (int count; (count = in.read(chunk)) > 0;) out.write(chunk, 0, count);
            return out.toByteArray();
        }
    }

    /** One line, with a pause after every 10, so that logd takes every line of the reference run. */
    private static void log(String line) {
        Log.i(TAG, line);
        if (++sLines % 10 == 0) {
            try {
                Thread.sleep(50);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }
}
