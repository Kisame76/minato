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
  mp3 <source.mp3> <artwork.png> <out>  an ID3v2.3 tag before an MP3 file of ours without one: a title in UTF-16, the
                                        rest in 8-bit text, the genre as a number in brackets, the artwork as APIC.
  mp3-v1 <source.mp3> <out>             an ID3v1.1 tag after the same file.
  flac <source.flac> <artwork.png> <out>
                                        copies a FLAC file of ours with a comment block of our own and the artwork as a
                                        PICTURE block of type 0 (other), not a front cover.
  wav <out.wav>                         a quarter of a second of a 440 Hz tone, 16-bit mono at 8 kHz, with a title in a
                                        LIST INFO chunk.
"""
import base64
import math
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
ID3_FRAMES = (
    (b"TPE1", "Minato MP3 Artist"), (b"TPE2", "Minato MP3 Album Artist"), (b"TALB", "Minato MP3 Album"),
    (b"TCOM", "Minato MP3 Composer"), (b"TEXT", "Minato MP3 Lyricist"), (b"TCON", "(26)"), (b"TYER", "2023"),
    (b"TRCK", "4/9"), (b"TPOS", "1/2"), (b"TCMP", "1"),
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


def flac_picture(kind, png):
    mime, description = b"image/png", b"Minato cover"
    return (struct.pack(">I", kind) + struct.pack(">I", len(mime)) + mime + struct.pack(">I", len(description)) +
            description + struct.pack(">IIII", SIZE, SIZE, 24, 0) + struct.pack(">I", len(png)) + png)


def comment_block(comments):
    vendor = b"Minato"
    return (struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(comments)) +
            b"".join(struct.pack("<I", len(comment)) + comment for comment in comments))


def ogg(source, picture_path, target):
    src = pages(open(source, "rb").read())
    if src[1][27 + src[1][26]:][:8] != b"OpusTags" or src[2][5] & 1:
        sys.exit("make_tagged_samples: the tags are not one page of their own")
    png = open(picture_path, "rb").read()
    picture = b"METADATA_BLOCK_PICTURE=" + base64.b64encode(flac_picture(3, png))
    packet = b"OpusTags" + comment_block([c.encode("utf-8") for c in COMMENTS] + [picture])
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


def mp3(source, picture_path, target):
    def frame(kind, body):
        return kind + struct.pack(">IH", len(body), 0) + body

    title = b"\x01\xff\xfe" + "Harbour \u6e2f MP3".encode("utf-16-le")
    frames = frame(b"TIT2", title) + b"".join(frame(kind, b"\0" + text.encode("ascii")) for kind, text in ID3_FRAMES)
    frames += frame(b"APIC", b"\0image/png\0\x03Minato cover\0" + open(picture_path, "rb").read())
    size = bytes(len(frames) >> shift & 0x7f for shift in (21, 14, 7, 0))
    with open(target, "wb") as out:
        out.write(b"ID3\x03\0\0" + size + frames + open(source, "rb").read())


def mp3_v1(source, target):
    texts = b"".join(text.encode("ascii").ljust(30, b"\0") for text in ("Old Harbour", "Old Artist", "Old Album"))
    tag = b"TAG" + texts + b"1999" + b"a comment".ljust(28, b"\0") + bytes((0, 7, 12))  # track 7, genre 12
    with open(target, "wb") as out:
        out.write(open(source, "rb").read() + tag)


def flac(source, picture_path, target):
    data = open(source, "rb").read()
    if data[:4] != b"fLaC" or data[4] & 0x7f != 0:
        sys.exit("make_tagged_samples: not a FLAC file")
    at, last = 4, False
    while not last:  # past the blocks, of which the first alone, STREAMINFO, is kept
        last, at = data[at] & 0x80 != 0, at + 4 + int.from_bytes(data[at + 1:at + 4], "big")
    comments = [c.replace("Ogg", "FLAC").encode("utf-8") for c in COMMENTS]
    out = b"fLaC\0" + data[5:8 + 34]
    for kind, body in ((4, comment_block(comments)), (0x80 | 6, flac_picture(0, open(picture_path, "rb").read()))):
        out += struct.pack(">I", kind << 24 | len(body)) + body
    with open(target, "wb") as file:
        file.write(out + data[at:])


def wav(target):
    sound = b"".join(struct.pack("<h", round(12000 * math.sin(2 * math.pi * 440 * n / 8000))) for n in range(2000))
    title = b"Harbour WAV\0"
    body = (b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 16000, 2, 16) +
            b"LIST" + struct.pack("<I", 12 + len(title)) + b"INFOINAM" + struct.pack("<I", len(title)) + title +
            b"data" + struct.pack("<I", len(sound)) + sound)
    with open(target, "wb") as out:
        out.write(b"RIFF" + struct.pack("<I", len(body)) + body)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "artwork":
        artwork(sys.argv[2])
    elif len(sys.argv) == 4 and sys.argv[1] == "xyz":
        xyz(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 4 and sys.argv[1] == "long-cover":
        long_cover(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 5 and sys.argv[1] == "ogg":
        ogg(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 5 and sys.argv[1] == "mp3":
        mp3(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 4 and sys.argv[1] == "mp3-v1":
        mp3_v1(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 5 and sys.argv[1] == "flac":
        flac(sys.argv[2], sys.argv[3], sys.argv[4])
    elif len(sys.argv) == 3 and sys.argv[1] == "wav":
        wav(sys.argv[2])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
