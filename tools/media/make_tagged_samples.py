#!/usr/bin/env python3
"""tools/make-tagged-samples.sh's Python steps for media-retriever-test's files, each written byte for byte the same
every time:

  artwork <out.png>                     Minato's own 32 x 32 PNG, four squares (red, green, blue, white), zlib level 9
                                        and no time chunk.
  xyz <file.mp4> <ISO 6709 string>      appends a udta/\xa9xyz box (string length, language "und", the string) to the
                                        file's udta, which must be moov's last box, and moov the file's last: the
                                        media data before it does not move, so no chunk offset changes.
  long-cover <in.mp4> <out.mp4>         copies the file with the cover's data box (ilst/covr/data) naming 1 MiB more
                                        bytes than its covr box and the file hold.
  ogg <source.ogg> <artwork.png> <out>  copies an Ogg Opus file of ours page for page, with its OpusTags packet
                                        replaced by one of our comments, the artwork among them as a
                                        METADATA_BLOCK_PICTURE (FLAC's picture block in base64); both tag packets
                                        must fit one page, so the audio pages and their sequence numbers stay.
"""
import base64
import struct
import sys
import zlib

SIZE = 32
COLOURS = ((255, 0, 0), (0, 160, 0), (0, 0, 255), (255, 255, 255))
COMMENTS = (
    "TITLE=Ogg Harbour", "ARTIST=Minato Ogg Artist", "ALBUMARTIST=Minato Ogg Album Artist", "ALBUM=Minato Ogg Album",
    "COMPOSER=Minato Ogg Composer", "AUTHOR=Minato Ogg Author", "LYRICIST=Minato Ogg Lyricist",
    "GENRE=Field Recording", "DATE=2024-05-06", "YEAR=2024", "TRACKNUMBER=5", "DISCNUMBER=2", "COMPILATION=1",
)


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)


def artwork(path):
    rows = bytearray()
    for y in range(SIZE):
        rows.append(0)  # filter: none
        for x in range(SIZE):
            rows += bytes(COLOURS[(y >= SIZE // 2) * 2 + (x >= SIZE // 2)])
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 8, 2, 0, 0, 0)) +
           chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))
    with open(path, "wb") as out:
        out.write(png)


def boxes(data, start, end):
    """(offset, size, type) of the boxes from start to end; 32-bit sizes only, as the ones edited here have."""
    found = []
    while start + 8 <= end:
        size, kind = struct.unpack(">I4s", data[start:start + 8])
        if size == 1:
            size = struct.unpack(">Q", data[start + 8:start + 16])[0]
        if size < 8 or start + size > end:
            sys.exit("make_tagged_samples: a box overruns its parent")
        found.append((start, size, kind))
        start += size
    return found


def xyz(path, location):
    data = bytearray(open(path, "rb").read())
    top = boxes(data, 0, len(data))
    moov = top[-1]
    inner = boxes(data, moov[0] + 8, moov[0] + moov[1])
    udta = inner[-1]
    if moov[2] != b"moov" or udta[2] != b"udta" or moov[0] + moov[1] != len(data):
        sys.exit("make_tagged_samples: udta is not the file's last box")
    text = location.encode("ascii")
    box = struct.pack(">I4sHH", 12 + len(text), b"\xa9xyz", len(text), 0x55c4) + text  # 0x55c4 = "und"
    for offset, size, _ in (moov, udta):
        struct.pack_into(">I", data, offset, size + len(box))
    data += box
    with open(path, "wb") as out:
        out.write(data)


def long_cover(source, target):
    data = bytearray(open(source, "rb").read())
    at = data.find(b"covr")
    if at < 4 or data.find(b"covr", at + 4) != -1 or data[at + 8:at + 12] != b"data":
        sys.exit("make_tagged_samples: no single covr box with a data box")
    size = struct.unpack(">I", data[at + 4:at + 8])[0]
    struct.pack_into(">I", data, at + 4, size + (1 << 20))
    with open(target, "wb") as out:
        out.write(data)


def ogg_crc(page):
    crc = 0
    for byte in page:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04c11db7 if crc & 0x80000000 else crc << 1) & 0xffffffff
    return crc


def pages(data):
    found, at = [], 0
    while at < len(data):
        if data[at:at + 4] != b"OggS":
            sys.exit("make_tagged_samples: not an Ogg page")
        count = data[at + 26]
        body = sum(data[at + 27:at + 27 + count])
        found.append(data[at:at + 27 + count + body])
        at += 27 + count + body
    return found


def ogg(source, picture_path, target):
    src = pages(open(source, "rb").read())
    if src[1][27 + src[1][26]:][:8] != b"OpusTags" or src[2][5] & 1:
        sys.exit("make_tagged_samples: the tags are not one page of their own")
    png = open(picture_path, "rb").read()
    mime, description = b"image/png", b"Minato cover"
    block = (struct.pack(">I", 3) + struct.pack(">I", len(mime)) + mime + struct.pack(">I", len(description)) +
             description + struct.pack(">IIII", SIZE, SIZE, 24, 0) + struct.pack(">I", len(png)) + png)
    comments = [c.encode("utf-8") for c in COMMENTS] + [b"METADATA_BLOCK_PICTURE=" + base64.b64encode(block)]
    vendor = b"Minato"
    packet = b"OpusTags" + struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(comments))
    for comment in comments:
        packet += struct.pack("<I", len(comment)) + comment
    lacing = [255] * (len(packet) // 255) + [len(packet) % 255]
    if len(lacing) > 255:
        sys.exit("make_tagged_samples: the tags do not fit one page")
    header = bytearray(src[1][:27])
    header[22:26] = b"\0\0\0\0"
    header[26] = len(lacing)
    page = bytearray(header + bytes(lacing) + packet)
    struct.pack_into("<I", page, 22, ogg_crc(page))
    with open(target, "wb") as out:
        out.write(src[0] + bytes(page) + b"".join(src[2:]))


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "artwork":
        artwork(sys.argv[2])
    elif len(sys.argv) == 4 and sys.argv[1] == "xyz":
        xyz(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 4 and sys.argv[1] == "long-cover":
        long_cover(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 5 and sys.argv[1] == "ogg":
        ogg(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
