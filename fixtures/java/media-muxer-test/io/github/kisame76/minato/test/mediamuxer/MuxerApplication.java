package io.github.kisame76.minato.test.mediamuxer;

import android.app.Application;
import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.zip.CRC32;

/**
 * MediaMuxer and the NDK's AMediaMuxer: what they refuse, streams with frames out of order and an encoder's priming
 * copied into new files, made units for each rule of what becomes a sample and when it plays, H.265's parameter sets,
 * and what an H.264 and an AAC encoder give. Each file's movie is logged box by box, and its samples as MediaExtractor
 * reads them.
 */
public class MuxerApplication extends Application {
    private static final String TAG = "media-muxer-test";
    private static final String AVC = MediaFormat.MIMETYPE_VIDEO_AVC, AAC = MediaFormat.MIMETYPE_AUDIO_AAC;
    private static final int KEY = MediaCodec.BUFFER_FLAG_KEY_FRAME, END = MediaCodec.BUFFER_FLAG_END_OF_STREAM;
    private static final int CONFIG = MediaCodec.BUFFER_FLAG_CODEC_CONFIG;
    private static final int MP4 = MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4;

    static {
        System.loadLibrary("media-muxer-test");
    }

    private interface Step {
        void run() throws Exception;
    }

    private static final class Unit {
        final byte[] bytes;
        final long time;
        final int flags;

        Unit(byte[] bytes, long time, int flags) {
            this.bytes = bytes;
            this.time = time;
            this.flags = flags;
        }
    }

    private final List<String> lines = new ArrayList<>();
    private File folder;
    /** main.mp4's parameter sets, which the made units go with. */
    private byte[] sps, pps;

    /** The NDK's muxer: writes ndk.mp4 and ndk-deleted.mp4 into `folder`, answers what each call did. */
    private static native String ndk(String folder, byte[] sps, byte[] pps);

    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(base);
        new Thread(() -> {
            folder = getFilesDir();
            step("refused", this::refused);
            step("main", () -> copy("main.mp4"));
            step("baseline", () -> copy("baseline.mp4"));
            step("rules", this::rules);
            step("malformed", this::malformed);
            step("hevc", this::hevc);
            step("ends", this::ends);
            step("ndk", this::ndk);
            step("encoders", this::encoders);
            add("done");
            flush();
        }, TAG).start();
    }

    private void step(String name, Step step) {
        add("== " + name);
        try {
            step.run();
        } catch (Throwable t) {
            add(name + ": failed: " + t);
            add("device " + name + ": " + Log.getStackTraceString(t));
        }
        flush();
    }

    private void add(String line) {
        lines.add(line);
    }

    /** The lines, those that start with "device " to the device tag. */
    private void flush() {
        for (String line : lines) {
            if (line.startsWith("device ")) Log.i(TAG + "-device", line.substring(7));
            else Log.i(TAG, line);
        }
        lines.clear();
    }

    /** What a call does: "ok", or its exception with the message. */
    private boolean call(String label, Step step) {
        try {
            step.run();
            add(label + ": ok");
            return true;
        } catch (Throwable t) {
            add(label + ": " + t.getClass().getName() + ": " + t.getMessage());
            return false;
        }
    }

    private static void pause(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException e) {
            throw new IllegalStateException(e);
        }
    }

    private static void write(MediaMuxer muxer, int track, byte[] bytes, long time, int flags) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        info.set(0, bytes.length, time, flags);
        muxer.writeSampleData(track, ByteBuffer.wrap(bytes), info);
    }

    private static byte[] unit(int type, int fill, int size) {
        byte[] out = new byte[size];
        Arrays.fill(out, (byte) fill);
        out[0] = out[1] = out[2] = 0;
        out[3] = 1;
        out[4] = (byte) type;
        return out;
    }

    private static final byte[] KEY_UNIT = unit(0x65, 7, 50), UNIT = unit(0x41, 9, 20);

    private MediaFormat video() {
        MediaFormat format = MediaFormat.createVideoFormat(AVC, 320, 180);
        format.setByteBuffer("csd-0", ByteBuffer.wrap(sps));
        format.setByteBuffer("csd-1", ByteBuffer.wrap(pps));
        return format;
    }

    private static MediaFormat audio() {
        MediaFormat format = MediaFormat.createAudioFormat(AAC, 48000, 2);
        format.setInteger(MediaFormat.KEY_BIT_RATE, 128000);
        format.setByteBuffer("csd-0", ByteBuffer.wrap(new byte[] {0x11, (byte) 0x90}));
        return format;
    }

    private MediaMuxer muxer(String name) throws Exception {
        File file = new File(folder, name);
        file.delete();
        return new MediaMuxer(file.getPath(), MP4);
    }

    /** The file's movie box by box, and each track's samples as MediaExtractor gives them. */
    private void show(String name, boolean detailed) throws Exception {
        File file = new File(folder, name);
        Boxes boxes = new Boxes(Files.readAllBytes(file.toPath()));
        for (String line : boxes.lines) add((detailed ? "" : "device ") + name + " " + line);
        add("device " + name + " boxes" + boxes.names);
        MediaExtractor extractor = new MediaExtractor();
        try {
            extractor.setDataSource(file.getPath());
        } catch (java.io.IOException e) {
            add(name + ": no source: " + e.getMessage());
            return;
        }
        for (int track = 0; track < extractor.getTrackCount(); track++) {
            MediaFormat format = extractor.getTrackFormat(track);
            StringBuilder out = new StringBuilder(name + " read " + format.getString(MediaFormat.KEY_MIME));
            for (String key : new String[] {"width", "height", "rotation-degrees", "display-width", "display-height",
                    "sar-width", "sar-height", "color-standard", "color-range", "color-transfer", "sample-rate",
                    "channel-count"}) {
                if (format.containsKey(key)) out.append(' ').append(key).append('=').append(format.getInteger(key));
            }
            if (format.containsKey("language")) out.append(" language=").append(format.getString("language"));
            if (detailed && format.containsKey("durationUs")) {
                out.append(" durationUs=").append(format.getLong("durationUs"));
            }
            extractor.selectTrack(track);
            extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
            ByteBuffer buffer = ByteBuffer.allocateDirect(1 << 20);
            StringBuilder times = new StringBuilder();
            CRC32 crc = new CRC32();
            int count = 0, keys = 0;
            for (; extractor.getSampleTime() != -1 || extractor.getSampleTrackIndex() >= 0; count++) {
                boolean key = (extractor.getSampleFlags() & MediaExtractor.SAMPLE_FLAG_SYNC) != 0;
                if (key) keys++;
                if (count < 8) times.append(' ').append(extractor.getSampleTime()).append(key ? "*" : "");
                buffer.clear();
                int size = extractor.readSampleData(buffer, 0);
                byte[] bytes = new byte[Math.max(size, 0)];
                buffer.position(0);
                buffer.get(bytes);
                crc.update(bytes);
                extractor.advance();
            }
            extractor.unselectTrack(track);
            out.append(": ").append(count).append(" samples");
            if (detailed) out.append(", ").append(keys).append(" keys, crc ").append(Long.toHexString(crc.getValue()));
            add(out + "," + times);
        }
        extractor.release();
    }

    private void refused() throws Exception {
        call("no folder", () -> new MediaMuxer("/nonexistent/x.mp4", MP4));
        File file = new File(folder, "refused.mp4");
        new FileOutputStream(file).close();
        try (FileInputStream in = new FileInputStream(file)) {
            call("a descriptor for reading", () -> new MediaMuxer(in.getFD(), MP4));
        }
        call("no descriptor", () -> new MediaMuxer(new java.io.FileDescriptor(), MP4));
        call("another format", () -> new MediaMuxer(file.getPath(), 9));
        MediaMuxer muxer = muxer("refused.mp4");
        call("start without a track", muxer::start);
        call("stop after it", muxer::stop);
        muxer.release();
        call("start after release", muxer::start);

        MediaMuxer second = muxer("refused.mp4");
        MediaFormat bare = new MediaFormat();
        call("an empty format", () -> second.addTrack(bare));
        bare.setString(MediaFormat.KEY_MIME, AVC);
        call("no width", () -> second.addTrack(bare));
        call("no channel count", () -> {
            MediaFormat format = new MediaFormat();
            format.setString(MediaFormat.KEY_MIME, AAC);
            format.setInteger(MediaFormat.KEY_SAMPLE_RATE, 48000);
            second.addTrack(format);
        });
        call("another type", () -> second.addTrack(MediaFormat.createVideoFormat("video/x-minato", 16, 16)));
        call("orientation 45", () -> second.setOrientationHint(45));
        call("latitude 91", () -> second.setLocation(91, 0));
        call("a write before start", () -> write(second, 0, KEY_UNIT, 0, KEY));
        call("stop before start", second::stop);
        call("a track", () -> add("index " + second.addTrack(audio())));
        call("start", second::start);
        call("start again", second::start);
        call("a track after start", () -> second.addTrack(audio()));
        call("orientation after start", () -> second.setOrientationHint(90));
        call("location after start", () -> second.setLocation(1, 1));
        call("track 1", () -> write(second, 1, UNIT, 0, 0));
        call("more than the buffer", () -> {
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            info.set(10, 20, 0, 0);
            second.writeSampleData(0, ByteBuffer.wrap(new byte[20]), info);
        });
        call("a read-only buffer", () -> {
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            info.set(0, 20, 0, 0);
            second.writeSampleData(0, ByteBuffer.wrap(new byte[20]).asReadOnlyBuffer(), info);
        });
        call("a unit", () -> write(second, 0, UNIT, 0, KEY));
        call("stop", second::stop);
        call("stop again", second::stop);
        call("a write after stop", () -> write(second, 0, UNIT, 0, KEY));
        second.release();
        second.release();
        show("refused.mp4", true);
    }

    /** An asset's tracks into a new file, as an app copies or cuts a video. */
    private void copy(String asset) throws Exception {
        MediaExtractor extractor = new MediaExtractor();
        try (AssetFileDescriptor source = getAssets().openFd(asset)) {
            extractor.setDataSource(source.getFileDescriptor(), source.getStartOffset(), source.getLength());
        }
        MediaMuxer muxer = muxer("copy-" + asset);
        for (int track = 0; track < extractor.getTrackCount(); track++) {
            MediaFormat format = extractor.getTrackFormat(track);
            if (sps == null) {
                sps = bytes(format.getByteBuffer("csd-0"));
                pps = bytes(format.getByteBuffer("csd-1"));
            }
            add("track " + muxer.addTrack(format));
            extractor.selectTrack(track);
        }
        muxer.start();
        ByteBuffer buffer = ByteBuffer.allocateDirect(1 << 20);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (extractor.getSampleTrackIndex() >= 0) {
            int size = extractor.readSampleData(buffer, 0);
            info.set(0, size, extractor.getSampleTime(), extractor.getSampleFlags());
            muxer.writeSampleData(extractor.getSampleTrackIndex(), buffer, info);
            extractor.advance();
        }
        extractor.release();
        muxer.stop();
        muxer.release();
        show("copy-" + asset, true);
    }

    private static byte[] bytes(ByteBuffer buffer) {
        ByteBuffer copy = buffer.duplicate();
        byte[] out = new byte[copy.remaining()];
        copy.get(out);
        return out;
    }

    /** The rules of the samples' times, a file of all the values a format gives, and a 3GP file. */
    private void rules() throws Exception {
        MediaMuxer muxer = muxer("rules.mp4");
        MediaFormat video = MediaFormat.createVideoFormat(AVC, 320, 180);
        video.setInteger("sar-width", 4);
        video.setInteger("sar-height", 3);
        video.setInteger("display-width", 426);
        video.setInteger("display-height", 180);
        video.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709);
        video.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
        video.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
        MediaFormat audio = audio();
        audio.setString(MediaFormat.KEY_LANGUAGE, "deu");
        audio.setInteger("max-bitrate", 160000);
        muxer.addTrack(video);
        muxer.addTrack(audio);
        muxer.setOrientationHint(90);
        muxer.setLocation(52.52f, -13.405f);
        muxer.start();
        byte[] sets = new byte[sps.length + pps.length];
        System.arraycopy(sps, 0, sets, 0, sps.length);
        System.arraycopy(pps, 0, sets, sps.length, pps.length);
        call("the parameter sets as a unit", () -> write(muxer, 0, sets, 0, CONFIG));
        call("a frame before the first key frame", () -> write(muxer, 0, UNIT, 0, 0));
        call("the key frame", () -> write(muxer, 0, KEY_UNIT, 1000000, KEY));
        call("a frame", () -> write(muxer, 0, UNIT, 1040000, 0));
        call("no bytes", () -> write(muxer, 0, new byte[0], 1050000, 0));
        call("50 us off", () -> write(muxer, 0, UNIT, 1080050, 0));
        call("a time twice", () -> write(muxer, 0, KEY_UNIT, 1080050, KEY));
        call("the end's time", () -> write(muxer, 0, new byte[0], 1180000, END));
        pause(100);
        call("a frame after the end", () -> write(muxer, 0, UNIT, 1200000, 0));
        call("audio below 0", () -> write(muxer, 1, new byte[] {1, 1, 1, 1}, -20000, 0));
        call("audio at 0", () -> write(muxer, 1, new byte[] {2, 2, 2, 2}, 0, 0));
        call("audio at 20 ms", () -> write(muxer, 1, new byte[] {3, 3, 3}, 20000, 0));
        call("stop", muxer::stop);
        muxer.release();
        show("rules.mp4", true);

        // One frame each, the audio 0.5 s later; the last unit has the end's flag itself.
        File file = new File(folder, "one.3gp");
        MediaMuxer second = new MediaMuxer(file.getPath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_3GPP);
        second.addTrack(video());
        second.addTrack(audio());
        second.start();
        write(second, 0, KEY_UNIT, 2000000, KEY | END);
        write(second, 1, new byte[] {1, 2, 3, 4}, 2500000, KEY | END);
        call("stop", second::stop);
        second.release();
        show("one.3gp", true);
    }

    private void malformed() throws Exception {
        MediaMuxer muxer = muxer("backwards.mp4");
        muxer.addTrack(video());
        muxer.addTrack(audio());
        muxer.start();
        write(muxer, 0, KEY_UNIT, 0, KEY);
        write(muxer, 0, UNIT, 40000, 0);
        write(muxer, 1, new byte[] {1, 1, 1, 1}, 40000, 0);
        call("audio before the unit before it", () -> write(muxer, 1, new byte[] {2, 2, 2, 2}, 20000, 0));
        pause(100);
        call("audio after that", () -> write(muxer, 1, new byte[] {3, 3, 3, 3}, 60000, 0));
        call("video after that", () -> write(muxer, 0, UNIT, 80000, 0));
        call("stop", muxer::stop);
        muxer.release();
        show("backwards.mp4", true);

        MediaMuxer second = muxer("no-csd.mp4");
        second.addTrack(video());
        MediaFormat bare = MediaFormat.createAudioFormat(AAC, 48000, 2);
        second.addTrack(bare);
        second.start();
        write(second, 0, KEY_UNIT, 0, KEY);
        write(second, 0, UNIT, 40000, 0);
        call("audio without its configuration", () -> write(second, 1, new byte[] {1, 1, 1, 1}, 0, 0));
        call("stop", second::stop);
        second.release();
        show("no-csd.mp4", true);
    }

    private static byte[] sets(String... hex) {
        ByteBuffer out = ByteBuffer.allocate(256);
        for (String set : hex) {
            out.putInt(1);
            for (int at = 0; at < set.length(); at += 2) {
                out.put((byte) Integer.parseInt(set.substring(at, at + 2), 16));
            }
        }
        return Arrays.copyOf(out.array(), out.position());
    }

    /** An H.265 track: its parameter sets in the format, as a unit in another order, and without the first of them. */
    private void hevc() throws Exception {
        // An encoder's VPS, SPS and PPS for 320x180: Main profile, level 2.
        String vps = "40010c01ffff016000000300b0000003000003003c15c090";
        String sps = "420101016000000300b0000003000003003ca00a080c1f3e2057b9165440";
        String pps = "4401c02cbd14d9";
        byte[] key = unit(0x26, 1, 50), other = unit(0x02, 1, 20);
        for (String name : new String[] {"format", "unit", "no-vps"}) {
            MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_HEVC, 320, 180);
            if (name.equals("format")) format.setByteBuffer("csd-0", ByteBuffer.wrap(sets(vps, sps, pps)));
            if (name.equals("no-vps")) format.setByteBuffer("csd-0", ByteBuffer.wrap(sets(sps, pps)));
            MediaMuxer muxer = muxer("hevc-" + name + ".mp4");
            call("track " + name, () -> muxer.addTrack(format));
            muxer.start();
            if (name.equals("unit")) write(muxer, 0, sets(pps, sps, vps), 0, CONFIG);
            write(muxer, 0, key, 0, KEY);
            write(muxer, 0, other, 80000, 0);
            write(muxer, 0, other, 40000, 0);
            call("stop " + name, muxer::stop);
            muxer.release();
            show("hevc-" + name + ".mp4", true);
        }
    }

    private void ends() throws Exception {
        MediaMuxer muxer = muxer("empty-track.mp4");
        muxer.addTrack(video());
        muxer.addTrack(audio());
        muxer.start();
        write(muxer, 0, KEY_UNIT, 0, KEY);
        write(muxer, 0, UNIT, 40000, 0);
        call("stop with a track without samples", muxer::stop);
        muxer.release();
        show("empty-track.mp4", true);

        MediaMuxer second = muxer("no-key.mp4");
        second.addTrack(video());
        second.start();
        write(second, 0, UNIT, 0, 0);
        write(second, 0, UNIT, 40000, 0);
        call("stop without a key frame", second::stop);
        second.release();
        show("no-key.mp4", true);

        MediaMuxer third = muxer("released.mp4");
        third.addTrack(audio());
        third.start();
        write(third, 0, new byte[] {1, 1, 1, 1}, 0, 0);
        write(third, 0, new byte[] {2, 2, 2, 2}, 21333, 0);
        call("release without stop", third::release);
        show("released.mp4", true);
    }

    private void ndk() throws Exception {
        for (String line : ndk(folder.getPath(), sps, pps).split("\n")) add(line);
        show("ndk.mp4", true);
        show("ndk-deleted.mp4", true);
    }

    /** What a codec gives for its input: the format its output changes to, and its units without the config one. */
    private static MediaFormat encode(MediaFormat format, int inputs, long step, int size, List<Unit> out)
            throws Exception {
        MediaCodec codec = MediaCodec.createEncoderByType(format.getString(MediaFormat.KEY_MIME));
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        codec.start();
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        MediaFormat changed = null;
        int given = 0;
        boolean ended = false;
        for (long end = System.nanoTime() + 20_000_000_000L; !ended && System.nanoTime() < end;) {
            int index = given <= inputs ? codec.dequeueInputBuffer(10000) : -1;
            if (index >= 0) {
                ByteBuffer input = codec.getInputBuffer(index).order(ByteOrder.nativeOrder());
                boolean last = given == inputs;
                for (int at = 0; !last && at < size; at++) input.put((byte) (at * (given + 3) >> 5));
                codec.queueInputBuffer(index, 0, last ? 0 : size, given * step, last ? END : 0);
                given++;
            }
            index = codec.dequeueOutputBuffer(info, 10000);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) changed = codec.getOutputFormat();
            if (index < 0) continue;
            byte[] bytes = new byte[info.size];
            ByteBuffer output = codec.getOutputBuffer(index);
            output.position(info.offset);
            output.get(bytes);
            if ((info.flags & CONFIG) == 0 && info.size > 0) {
                out.add(new Unit(bytes, info.presentationTimeUs, info.flags & ~END));
            }
            ended = (info.flags & END) != 0;
            codec.releaseOutputBuffer(index, false);
        }
        codec.stop();
        codec.release();
        if (!ended) throw new IllegalStateException("no end after " + out.size() + " units");
        return changed;
    }

    private void encoders() throws Exception {
        MediaFormat video = MediaFormat.createVideoFormat(AVC, 320, 240);
        video.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar);
        video.setInteger(MediaFormat.KEY_BIT_RATE, 500000);
        video.setInteger(MediaFormat.KEY_FRAME_RATE, 25);
        video.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        MediaFormat audio = MediaFormat.createAudioFormat(AAC, 48000, 1);
        audio.setInteger(MediaFormat.KEY_BIT_RATE, 64000);
        List<Unit> frames = new ArrayList<>(), sounds = new ArrayList<>();
        MediaFormat frame = encode(video, 30, 40000, 320 * 240 * 3 / 2, frames);
        MediaFormat sound = encode(audio, 40, 20000, 960 * 2, sounds);
        MediaMuxer muxer = muxer("encoders.mp4");
        int picture = muxer.addTrack(frame), voice = muxer.addTrack(sound);
        muxer.start();
        // The video and the audio on a thread each, as an app that records has them. 36 units of the audio: its input
        // is 37.5 of them, and Android's encoder drops what is left at the end, where Minato's gives it.
        Thread other = new Thread(() -> {
            for (Unit unit : sounds.subList(0, 36)) write(muxer, voice, unit.bytes, unit.time, unit.flags);
        });
        other.start();
        for (Unit unit : frames) write(muxer, picture, unit.bytes, unit.time, unit.flags);
        other.join();
        call("stop", muxer::stop);
        muxer.release();
        add("device encoders gave " + frames.size() + " and " + sounds.size() + " units");
        show("encoders.mp4", false);
    }
}
