package io.github.kisame76.minato.test.mediamuxer;

import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.zip.CRC32;

/** An MP4 file's movie as lines: what MediaMuxer decided about the tracks and their samples' times. */
final class Boxes {
    private final ByteBuffer file;
    final List<String> lines = new ArrayList<>();
    /** Every box's name, in order, containers with their content in brackets. */
    final StringBuilder names = new StringBuilder();

    Boxes(byte[] bytes) {
        file = ByteBuffer.wrap(bytes);
        walk(0, bytes.length);
    }

    private String text(int at, int size) {
        return new String(file.array(), at, size, StandardCharsets.ISO_8859_1);
    }

    private String hex(int at, int size) {
        StringBuilder out = new StringBuilder();
        for (int index = 0; index < size; index++) out.append(String.format("%02x", file.get(at + index)));
        return out.toString();
    }

    private String runs(int at, int size) {
        StringBuilder out = new StringBuilder();
        int count = file.getInt(at + 4);
        for (int run = 0; run < Math.min(count, 12); run++) {
            out.append(' ').append(file.getInt(at + 8 + 8 * run)).append('x').append(file.getInt(at + 12 + 8 * run));
        }
        if (count > 12) {
            CRC32 crc = new CRC32();
            crc.update(file.array(), at + 8, size - 8);
            out.append(" ... ").append(count).append(" runs, crc ").append(Long.toHexString(crc.getValue()));
        }
        return out.toString();
    }

    private void walk(int from, int to) {
        int at = from;
        while (at + 8 <= to) {
            long size = file.getInt(at) & 0xffffffffL;
            String name = text(at + 4, 4);
            int head = 8;
            if (size == 1) {
                size = file.getLong(at + 8);
                head = 16;
            }
            if (size < head || at + size > to) {
                names.append(" bad:").append(name);
                return;
            }
            names.append(' ').append(name.charAt(0) == 0xa9 ? "(c)" + name.substring(1) : name);
            box(name, at + head, (int) size - head);
            at += (int) size;
        }
    }

    private void inside(int from, int to) {
        names.append(" [");
        walk(from, to);
        names.append(" ]");
    }

    private void box(String name, int at, int size) {
        switch (name) {
            case "moov": case "trak": case "mdia": case "minf": case "stbl": case "edts": case "udta":
                if (name.equals("trak")) lines.add("track");
                inside(at, at + size);
                break;
            case "ftyp":
                lines.add("ftyp " + text(at, 4) + " " + file.getInt(at + 4) + " " + text(at + 8, size - 8));
                break;
            case "mvhd":
                lines.add("movie: " + file.getInt(at + 16) + " ticks at " + file.getInt(at + 12) + ", next track "
                        + file.getInt(at + size - 4));
                break;
            case "tkhd":
                lines.add("  tkhd flags " + file.getInt(at) + ", id " + file.getInt(at + 12) + ", "
                        + file.getInt(at + 20) + " ticks, volume " + file.getShort(at + 36) + ", matrix "
                        + hex(at + 40, 36) + ", " + (file.getInt(at + 76) >>> 16) + "x"
                        + (file.getInt(at + 80) >>> 16));
                break;
            case "elst": {
                StringBuilder out = new StringBuilder("  edits:");
                for (int entry = 0; entry < file.getInt(at + 4); entry++) {
                    out.append(' ').append(file.getInt(at + 8 + 12 * entry)).append('@')
                            .append(file.getInt(at + 12 + 12 * entry));
                }
                lines.add(out.toString());
                break;
            }
            case "mdhd":
                lines.add("  media: " + file.getInt(at + 16) + " ticks at " + file.getInt(at + 12) + ", language "
                        + Integer.toHexString(file.getShort(at + 20) & 0xffff));
                break;
            case "hdlr":
                if (text(at + 8, 4).equals("vide") || text(at + 8, 4).equals("soun")) {
                    lines.add("  handler " + text(at + 8, 4) + " " + text(at + 24, size - 25));
                }
                break;
            case "stsd":
                names.append(" [");
                walk(at + 8, at + size);
                names.append(" ]");
                break;
            case "avc1": case "hvc1":
                lines.add("  " + name + " " + file.getShort(at + 24) + "x" + file.getShort(at + 26) + ", depth "
                        + file.getShort(at + 74));
                inside(at + 78, at + size);
                break;
            case "mp4a":
                lines.add("  mp4a " + file.getShort(at + 16) + " channels of " + file.getShort(at + 18) + " bits at "
                        + (file.getInt(at + 24) >>> 16));
                inside(at + 28, at + size);
                break;
            case "avcC": case "hvcC": case "esds": case "colr": case "pasp":
                lines.add("  " + name + " " + hex(at, size));
                break;
            case "stts": case "ctts":
                lines.add("  " + name + runs(at, size));
                break;
            case "stss": {
                StringBuilder out = new StringBuilder("  stss");
                for (int key = 0; key < file.getInt(at + 4); key++) {
                    out.append(' ').append(file.getInt(at + 8 + 4 * key));
                }
                lines.add(out.toString());
                break;
            }
            case "stsz":
                lines.add("  " + file.getInt(at + 8) + " samples" + (file.getInt(at + 4) != 0
                        ? " of " + file.getInt(at + 4) : ""));
                break;
            case "\u00a9xyz":
                lines.add("location " + hex(at, 4) + " " + text(at + 4, size - 4));
                break;
            default:
                break;
        }
    }
}
