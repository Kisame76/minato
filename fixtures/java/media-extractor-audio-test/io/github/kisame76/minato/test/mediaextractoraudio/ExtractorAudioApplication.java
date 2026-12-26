package io.github.kisame76.minato.test.mediaextractoraudio;

import android.app.Application;
import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.media.MediaCodec;
import android.media.MediaDataSource;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.os.PersistableBundle;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.TreeSet;
import java.util.zip.CRC32;

/**
 * MediaExtractor on MP3, FLAC and WAV files, as Android 15's MP3Extractor, FLACExtractor and WAVExtractor read them.
 * From a thread that Application.attachBaseContext starts, for media-codec-decoders-test's three tones, each through
 * its asset's descriptor (tone.flac, which the APK holds compressed, from a file by its path), and for files made from
 * them and from a sine here, each through a MediaDataSource:
 * - the track count, the track's format (every key with its value) and, for the assets, the metrics;
 * - the samples: the first four and the last two with their time, size and flags, all of them by CRC32 (a FLAC file's
 *   and a WAV file's samples are 16-bit PCM);
 * - the next samples after seeks to five times (in each sync mode for the assets);
 * - the assets' and one WAV file's samples decoded by MediaCodec with the track's format;
 * - for one file of each format, the samples after its track is unselected and selected again.
 * The files made here: MP3 without its Info frame, with a Xing and with a VBRI table, with an ID3 tag, with other
 * bytes before and between its frames, cut, and of an unknown size; FLAC with an ID3 tag, without its sample count,
 * cut, with a frame changed, and of an unknown size; WAV of 8, 16, 24, 32 and 32-bit float samples, extensible with
 * six channels, A-law, mu-law, MS GSM, with other chunks, and with sizes that do not fit; and three that are none.
 * Each wait is bounded; it logs with the tag media-extractor-audio-test and ends with "done".
 */
public class ExtractorAudioApplication extends Application {
    private static final String TAG = "media-extractor-audio-test";
    private static final long WAIT_US = 10_000;
    private static final int PCM = 1, FLOAT = 3, ALAW = 6, MULAW = 7, GSM = 0x31, EXTENSIBLE = 0xfffe;

    private final List<String> lines = new ArrayList<>();

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            try {
                test(base);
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
        ByteBuffer bytes = buffer.duplicate();
        StringBuilder out = new StringBuilder();
        while (bytes.hasRemaining()) out.append(String.format("%02x", bytes.get() & 0xff));
        return out.toString();
    }

    /** A format's keys in order, each with its value (buffers by their size and bytes). */
    private static String keys(MediaFormat format) {
        StringBuilder out = new StringBuilder();
        for (String key : new TreeSet<>(format.getKeys())) {
            Object value;
            switch (format.getValueTypeForKey(key)) {
                case MediaFormat.TYPE_INTEGER: value = format.getInteger(key); break;
                case MediaFormat.TYPE_LONG: value = format.getLong(key) + "L"; break;
                case MediaFormat.TYPE_FLOAT: value = format.getFloat(key) + "f"; break;
                case MediaFormat.TYPE_STRING: value = "\"" + format.getString(key) + "\""; break;
                case MediaFormat.TYPE_BYTE_BUFFER:
                    ByteBuffer buffer = format.getByteBuffer(key);
                    value = "buffer " + buffer.remaining() + " " + hex(buffer);
                    break;
                default: value = "?";
            }
            out.append(out.length() == 0 ? "" : ", ").append(key).append('=').append(value);
        }
        return out.toString();
    }

    private static byte[] read(Context context, String name) throws Exception {
        try (InputStream in = context.getAssets().open(name)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] chunk = new byte[8192];
            for (int count; (count = in.read(chunk)) > 0;) out.write(chunk, 0, count);
            return out.toByteArray();
        }
    }

    /** An app's source of bytes in memory, with its size or with -1 (unknown). */
    private static final class MemorySource extends MediaDataSource {
        final byte[] bytes;
        final boolean sized;

        MemorySource(byte[] bytes, boolean sized) {
            this.bytes = bytes;
            this.sized = sized;
        }

        @Override
        public int readAt(long position, byte[] buffer, int offset, int size) {
            if (position >= bytes.length) return -1;
            int count = (int) Math.min(size, bytes.length - position);
            System.arraycopy(bytes, (int) position, buffer, offset, count);
            return count;
        }

        @Override
        public long getSize() {
            return sized ? bytes.length : -1;
        }

        @Override
        public void close() {
        }
    }

    private interface Setter {
        void set(MediaExtractor extractor) throws IOException;
    }

    private static byte[] join(byte[]... parts) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (byte[] part : parts) out.write(part, 0, part.length);
        return out.toByteArray();
    }

    /** An ID3v2.4 tag of one title and `padding` bytes of nothing. */
    private static byte[] id3(int padding) {
        byte[] frame = join("TIT2".getBytes(), new byte[] {0, 0, 0, 5, 0, 0, 3}, "Tone".getBytes(), new byte[padding]);
        int size = frame.length;
        return join("ID3".getBytes(), new byte[] {4, 0, 0, (byte) (size >> 21 & 0x7f), (byte) (size >> 14 & 0x7f),
            (byte) (size >> 7 & 0x7f), (byte) (size & 0x7f)}, frame);
    }

    /** The size of tone.mp3's frame at `at`: MPEG-1 Layer III at 44100 Hz. */
    private static int mp3Frame(byte[] data, int at) {
        int[] rates = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
        return 144000 * rates[(data[at + 2] >> 4 & 15) - 1] / 44100 + (data[at + 2] >> 1 & 1);
    }

    /** `tone`'s first frame with a Xing header of `flags` in place of its Info header, then its other frames. */
    private static byte[] xing(byte[] tone, int flags, int frames) {
        int first = mp3Frame(tone, 0);
        byte[] out = tone.clone();
        Arrays.fill(out, 36, first, (byte) 0);
        ByteBuffer header = ByteBuffer.wrap(out, 36, first - 36);
        header.put("Xing".getBytes()).putInt(flags);
        if ((flags & 1) != 0) header.putInt(frames);
        if ((flags & 2) != 0) header.putInt(tone.length - first);
        if ((flags & 4) != 0) {
            for (int i = 0; i < 100; i++) header.put((byte) (i * i * 256 / 10000));  // slow at the start
        }
        return out;
    }

    /** `tone`'s first frame with a VBRI header: a table of `entries` entries of two bytes, each of `step` bytes. */
    private static byte[] vbri(byte[] tone, int entries, int step) {
        int first = mp3Frame(tone, 0);
        byte[] out = tone.clone();
        Arrays.fill(out, 36, first, (byte) 0);
        ByteBuffer.wrap(out, 36, first - 36).put("VBRI".getBytes()).putShort((short) 1).putShort((short) 0)
                .putShort((short) 0).putInt(tone.length).putInt(20).putShort((short) entries).putShort((short) 1)
                .putShort((short) 2).putShort((short) 4);
        for (int i = 0; i < entries; i++) {
            out[62 + 2 * i] = (byte) (step >> 8);
            out[63 + 2 * i] = (byte) step;
        }
        return out;
    }

    private static byte[] chunk(String name, byte[] body, int size) {
        return join(name.getBytes(), ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(size).array(), body);
    }

    private static byte[] riff(byte[]... chunks) {
        byte[] body = join(chunks);
        return join(chunk("RIFF", "WAVE".getBytes(), body.length + 4), body);
    }

    /** A WAV format chunk; for EXTENSIBLE, of `kind` samples and of the speakers in `mask`. */
    private static byte[] fmt(int format, int channels, int rate, int bits, int kind, int mask) {
        boolean extensible = format == EXTENSIBLE;
        ByteBuffer out = ByteBuffer.allocate(extensible ? 40 : 16).order(ByteOrder.LITTLE_ENDIAN);
        int frame = channels * bits / 8;
        out.putShort((short) format).putShort((short) channels).putInt(rate).putInt(rate * frame)
                .putShort((short) frame).putShort((short) bits);
        if (extensible) {
            out.putShort((short) 22).putShort((short) bits).putInt(mask).putShort((short) kind)
                    .put(new byte[] {0, 0, 0, 0, 0x10, 0, (byte) 0x80, 0, 0, (byte) 0xaa, 0, 0x38, (byte) 0x9b, 0x71});
        }
        return chunk("fmt ", out.array(), out.capacity());
    }

    /** `frames` frames of a 441 Hz sine of `channels` channels, each at its own level, with full-scale ends. */
    private static byte[] pcm(int frames, int channels, int rate, int bits, boolean real) {
        ByteBuffer out = ByteBuffer.allocate(frames * channels * bits / 8).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < frames; i++) {
            for (int c = 0; c < channels; c++) {
                double value = Math.sin(2 * Math.PI * 441 * i / rate) * 0.8 / (c + 1);
                if (i == 0) value = c % 2 == 0 ? 1.0 : -1.0;
                if (real) {
                    out.putFloat((float) (i == 1 ? 2.5 : i == 2 ? Double.NaN : value));
                    continue;
                }
                long whole = Math.max(-(1L << bits - 1), Math.min((1L << bits - 1) - 1,
                        Math.round(value * (1L << bits - 1))));
                if (bits == 8) out.put((byte) (whole + 128));
                if (bits == 16) out.putShort((short) whole);
                if (bits == 24) out.put((byte) whole).put((byte) (whole >> 8)).put((byte) (whole >> 16));
                if (bits == 32) out.putInt((int) whole);
            }
        }
        return out.array();
    }

    private static byte[] wav(int format, int channels, int rate, int bits, byte[] data) {
        return riff(fmt(format, channels, rate, bits, 0, 0), chunk("data", data, data.length));
    }

    private static Setter memory(byte[] bytes, boolean sized) {
        return extractor -> extractor.setDataSource(new MemorySource(bytes, sized));
    }

    private void test(Context context) throws Exception {
        for (String name : new String[] {"tone.mp3", "tone-mono.mp3", "tone.flac"}) {
            File file = new File(context.getCacheDir(), name);
            Files.write(file.toPath(), read(context, name));
            Setter asset = name.endsWith("flac") ? extractor -> extractor.setDataSource(file.getPath()) : extractor -> {
                try (AssetFileDescriptor fd = context.getAssets().openFd(name)) {
                    extractor.setDataSource(fd.getFileDescriptor(), fd.getStartOffset(), fd.getLength());
                }
            };
            MediaExtractor extractor = open(name, asset);
            if (extractor != null) {
                metrics(name, extractor.getMetrics());
                samples(name, extractor);
                seeks(name, extractor, true);
                extractor.release();
            }
            decode(name, open(name + " to decode", asset), -1);
            decode(name + " across a seek", open(name + " to decode across a seek", asset), 300_000);
        }
        mp3(read(context, "tone.mp3"));
        flac(read(context, "tone.flac"));
        wav();
        selections(context);
        run("no file", new byte[0], true);
        run("three bytes", new byte[] {(byte) 0xff, (byte) 0xfb, (byte) 0x90}, true);
        run("a RIFF file that is no WAVE", join(chunk("RIFF", "AVI ".getBytes(), 4), new byte[64]), true);
    }

    private void mp3(byte[] tone) {
        int first = mp3Frame(tone, 0);
        byte[] frames = Arrays.copyOfRange(tone, first, tone.length);
        int second = mp3Frame(frames, 0), third = second + mp3Frame(frames, second);
        byte[] junk = new byte[1500];
        for (int i = 0; i < junk.length; i++) junk[i] = (byte) (i * 7);
        run("mp3 without its Info frame", frames, true);
        run("mp3 without its Info frame, of unknown size", frames, false);
        run("mp3 of unknown size", tone, false);
        run("mp3 with an ID3 tag", join(id3(300), tone), true);
        run("mp3 with two ID3 tags", join(id3(0), id3(20), frames), true);
        run("mp3 with Xing's table", xing(tone, 7, 20), true);
        run("mp3 with Xing's sizes", xing(tone, 3, 20), true);
        run("mp3 with Xing's frame count of 0", xing(tone, 7, 0), true);
        run("mp3 with Xing and no field", xing(tone, 0, 0), true);
        run("mp3 with VBRI's table", vbri(tone, 10, 800), true);
        run("mp3 with VBRI and no entry", vbri(tone, 0, 0), true);
        run("mp3 after other bytes", join(junk, frames), true);
        run("mp3 with other bytes between", join(Arrays.copyOf(frames, third), junk,
                Arrays.copyOfRange(frames, third, frames.length)), true);
        run("mp3 cut in a frame", Arrays.copyOf(frames, third * 2 + 100), true);
        run("mp3 of three frames", Arrays.copyOf(frames, third + mp3Frame(frames, third)), true);
        run("mp3 ending with an ID3v1 tag", join(frames, "TAG".getBytes(), new byte[125]), true);
    }

    private void flac(byte[] tone) {
        run("flac of unknown size", tone, false);
        run("flac with an ID3 tag", join(id3(50), tone), true);
        run("flac cut in a frame", Arrays.copyOf(tone, 5000), true);
        run("flac cut in its header", Arrays.copyOf(tone, 30), true);
        byte[] counted = tone.clone();
        counted[21] &= (byte) 0xf0;
        Arrays.fill(counted, 22, 26, (byte) 0);
        run("flac without its sample count", counted, true);
        byte[] changed = tone.clone();
        for (int i = 5000; i < 5010; i++) changed[i] ^= 0x55;
        run("flac with a frame changed", changed, true);
        byte[] rate = tone.clone();
        rate[18] = 0;
        rate[19] = 1;
        run("flac of a rate below 8000", rate, true);
        byte[] junk = new byte[200];
        run("flac with other bytes after it", join(tone, junk), true);
    }

    private void wav() throws Exception {
        for (int bits : new int[] {8, 16, 24, 32}) {
            run("wav of " + bits + " bits", wav(PCM, bits == 8 ? 1 : 2, 44100, bits,
                    pcm(20_000, bits == 8 ? 1 : 2, 44100, bits, false)), true);
        }
        byte[] stereo = pcm(20_000, 2, 44100, 16, false);
        decode("wav", open("wav to decode", memory(wav(PCM, 2, 44100, 16, stereo), true)), -1);
        run("wav of floats", wav(FLOAT, 2, 48000, 32, pcm(9_000, 2, 48000, 32, true)), true);
        run("wav of unknown size", wav(PCM, 2, 44100, 16, stereo), false);
        byte[] six = pcm(6_000, 6, 48000, 16, false);
        run("wav, extensible, of six channels", riff(fmt(EXTENSIBLE, 6, 48000, 16, PCM, 0x3f),
                chunk("data", six, six.length)), true);
        run("wav, extensible, with a mask of other channels", riff(fmt(EXTENSIBLE, 6, 48000, 16, PCM, 0x3),
                chunk("data", six, six.length)), true);
        run("wav of six channels", wav(PCM, 6, 48000, 16, six), true);
        byte[] bytes = new byte[8_000];
        for (int i = 0; i < bytes.length; i++) bytes[i] = (byte) (i * 3);
        run("wav of A-law", wav(ALAW, 1, 8000, 8, bytes), true);
        run("wav of mu-law", wav(MULAW, 1, 8000, 8, bytes), true);
        run("wav of MS GSM", wav(GSM, 1, 8000, 0, bytes), true);
        run("wav of ADPCM", wav(2, 1, 8000, 4, bytes), true);
        run("wav of 12 bits", wav(PCM, 1, 8000, 12, bytes), true);
        run("wav of 13 channels", wav(PCM, 13, 8000, 16, bytes), true);
        run("wav of rate 0", wav(PCM, 1, 0, 16, bytes), true);
        byte[] format = fmt(PCM, 2, 44100, 16, 0, 0), data = chunk("data", stereo, stereo.length);
        byte[] list = new byte[] {1, 2, 3};
        run("wav with a chunk of 4 bytes before", riff(chunk("LIST", new byte[4], 4), format, data), true);
        run("wav with a chunk of 3 bytes before", riff(format, chunk("LIST", list, 3), data), true);
        run("wav with a chunk of 3 bytes and its pad before", riff(format, chunk("LIST", new byte[4], 3), data), true);
        run("wav with its data before its format", riff(data, format), true);
        run("wav without data", riff(format), true);
        run("wav with data of 0 bytes", riff(format, chunk("data", new byte[0], 0)), true);
        run("wav with data of an odd size", riff(format, chunk("data", Arrays.copyOf(stereo, 1001), 1001)), true);
        run("wav with data past the RIFF size", riff(format, chunk("data", stereo, stereo.length + 100)), true);
        byte[] cut = riff(format, data);
        run("wav cut in its data", Arrays.copyOf(cut, 30_001), true);
        byte[] endless = join(chunk("RIFF", "WAVE".getBytes(), -1), format, chunk("data", stereo, -45));
        run("wav with sizes of a stream", endless, true);
    }

    /** Each format with its track unselected and selected again; two of them where no seek goes back. */
    private void selections(Context context) throws Exception {
        byte[] flac = read(context, "tone.flac"), changed = flac.clone();
        for (int i = 5000; i < 5010; i++) changed[i] ^= 0x55;
        selections("mp3", open("mp3 to select again", memory(read(context, "tone.mp3"), true)));
        selections("flac of unknown size", open("flac of unknown size to select again", memory(flac, false)));
        selections("flac with a frame changed", open("flac with a frame changed to select again",
                memory(changed, true)));
        selections("wav", open("wav to select again", memory(wav(PCM, 2, 44100, 16,
                pcm(20_000, 2, 44100, 16, false)), true)));
    }

    /** The samples after a new selection of the track, once three samples in and once at the end. */
    private void selections(String label, MediaExtractor extractor) {
        ByteBuffer buffer = ByteBuffer.allocate(1 << 17);
        for (int i = 0; i < 3; i++) {
            buffer.clear();
            extractor.readSampleData(buffer, 0);
            extractor.advance();
        }
        for (String when : new String[] {" selected again", " selected again at the end"}) {
            extractor.unselectTrack(0);
            extractor.selectTrack(0);
            samples(label + when, extractor);
        }
        extractor.release();
    }

    /** What the extractor makes of `bytes`: its track, samples and seeks in one mode. */
    private void run(String label, byte[] bytes, boolean sized) {
        MediaExtractor extractor = open(label, memory(bytes, sized));
        if (extractor == null) return;
        samples(label, extractor);
        seeks(label, extractor, false);
        extractor.release();
    }

    /** An extractor on the source with its track selected, its tracks and format logged; null where it fails. */
    private MediaExtractor open(String label, Setter setter) {
        MediaExtractor extractor = new MediaExtractor();
        try {
            setter.set(extractor);
        } catch (Exception e) {
            add(label + ": " + e.getClass().getName() + " " + e.getMessage());
            extractor.release();
            return null;
        }
        add(label + ": " + extractor.getTrackCount() + " tracks");
        if (extractor.getTrackCount() == 0) {
            extractor.release();
            return null;
        }
        add(label + " track 0: " + keys(extractor.getTrackFormat(0)));
        extractor.selectTrack(0);
        return extractor;
    }

    private void metrics(String label, PersistableBundle metrics) {
        if (metrics == null) {
            add(label + " metrics: none");
            return;
        }
        List<String> names = new ArrayList<>(metrics.keySet());
        Collections.sort(names);
        for (String key : names) {
            Object value = metrics.get(key);
            add((key.equals("_uid") ? "device " : "") + label + " metrics " + key + ": "
                    + (value == null ? "null" : value.getClass().getSimpleName() + " " + value));
        }
    }

    /** Every sample from where the extractor is: the first four and the last two, and all of them by CRC32. */
    private void samples(String label, MediaExtractor extractor) {
        ByteBuffer buffer = ByteBuffer.allocate(1 << 17);
        CRC32 data = new CRC32(), times = new CRC32();
        List<String> found = new ArrayList<>();
        long bytes = 0;
        int count = 0;
        for (; count < 10_000; count++) {
            buffer.clear();
            int size = extractor.readSampleData(buffer, 0);
            if (size < 0) break;
            byte[] copy = new byte[size];
            buffer.get(copy, 0, size);
            data.update(copy);
            long time = extractor.getSampleTime();
            times.update(ByteBuffer.allocate(8).putLong(time).array());
            bytes += size;
            found.add("sample " + count + " at " + time + ", " + size + " bytes, flags "
                    + extractor.getSampleFlags() + ", track " + extractor.getSampleTrackIndex());
            extractor.advance();
        }
        for (int i = 0; i < found.size(); i++) {
            if (i < 4 || i >= found.size() - 2) add(label + ": " + found.get(i));
        }
        add(label + ": " + count + " samples, " + bytes + " bytes, their CRC32 " + Long.toHexString(data.getValue())
                + ", their times' " + Long.toHexString(times.getValue()) + "; then the time "
                + extractor.getSampleTime() + ", advance " + extractor.advance());
    }

    /** The next samples (time, size and CRC32) after seeks to five times, in each sync mode or in the closest one. */
    private void seeks(String label, MediaExtractor extractor, boolean modes) {
        ByteBuffer buffer = ByteBuffer.allocate(1 << 17);
        for (long target : new long[] {300_000, 0, 123_456, 499_999, 5_000_000}) {
            for (int mode = modes ? 0 : 2; mode < 3; mode++) {
                extractor.seekTo(target, mode);
                StringBuilder line = new StringBuilder(label + ": seek to " + target + " in mode " + mode + ":");
                for (int i = 0; i < 2; i++) {
                    buffer.clear();
                    int size = extractor.readSampleData(buffer, 0);
                    line.append(' ').append(extractor.getSampleTime()).append('/').append(size);
                    if (size > 0) {
                        CRC32 crc = new CRC32();
                        crc.update(buffer.array(), 0, size);
                        line.append('/').append(Long.toHexString(crc.getValue()));
                    }
                    extractor.advance();
                }
                add(line.toString());
            }
        }
    }

    /**
     * The extractor's samples decoded synchronously with the track's format; where `seek` is not -1, after three
     * samples the extractor seeks there and the codec is flushed. Logged: the output formats, the frames of the first
     * channel with their level (RMS in steps of 1 %) and rising zero crossings.
     */
    private void decode(String label, MediaExtractor extractor, long seek) throws Exception {
        if (extractor == null) return;
        MediaFormat format = extractor.getTrackFormat(0);
        MediaCodec codec = MediaCodec.createDecoderByType(format.getString(MediaFormat.KEY_MIME));
        codec.configure(format, null, null, 0);
        codec.start();
        int channels = format.getInteger(MediaFormat.KEY_CHANNEL_COUNT), queued = 0, crossings = 0;
        long frames = 0;
        double sum = 0;
        boolean inputDone = false, below = false;
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long deadline = System.currentTimeMillis() + 20_000;
        try {
            while (System.currentTimeMillis() < deadline) {
                int index = inputDone ? -1 : codec.dequeueInputBuffer(WAIT_US);
                if (index >= 0) {
                    int size = extractor.readSampleData(codec.getInputBuffer(index), 0);
                    inputDone = size < 0;
                    codec.queueInputBuffer(index, 0, Math.max(size, 0), inputDone ? 0 : extractor.getSampleTime(),
                            inputDone ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                    extractor.advance();
                    if (!inputDone && ++queued == 3 && seek >= 0) {
                        extractor.seekTo(seek, MediaExtractor.SEEK_TO_CLOSEST_SYNC);
                        codec.flush();
                        frames = crossings = 0;
                        sum = 0;
                        add(label + ": flushed after 3 samples, on at " + extractor.getSampleTime());
                        continue;
                    }
                }
                index = codec.dequeueOutputBuffer(info, WAIT_US);
                if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    add(label + ": output format: " + keys(codec.getOutputFormat()));
                } else if (index >= 0) {
                    ByteBuffer samples = codec.getOutputBuffer(index).order(ByteOrder.LITTLE_ENDIAN);
                    for (int at = info.offset; at + channels * 2 <= info.offset + info.size; at += channels * 2) {
                        double value = samples.getShort(at) / 32768.0;
                        frames++;
                        sum += value * value;
                        if (value < -1.0 / 32) {
                            below = true;
                        } else if (below && value >= 0) {
                            below = false;
                            crossings++;
                        }
                    }
                    codec.releaseOutputBuffer(index, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) break;
                }
            }
        } catch (IllegalStateException e) {
            add(label + ": " + e.getClass().getName());
        }
        add(label + ": " + queued + " samples decoded to " + frames + " frames, rms "
                + (frames == 0 ? 0 : Math.round(100 * Math.sqrt(sum / frames))) + " %, " + crossings
                + " rising zero crossings");
        codec.stop();
        codec.release();
        extractor.release();
    }
}
