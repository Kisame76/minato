#!/usr/bin/env bash
# Makes the streams of fixtures/apps/media-codec-vp9-av1-test: ffmpeg's own moving test picture (testsrc2), encoded by
# its libvpx-vp9 and SVT-AV1, 4:2:0 in 8 bits, 30 frames a second. small is 320 x 180 and large 640 x 360, 12 frames
# each from a key frame on; hidden (VP9) is 160 x 96, 48 frames in two passes, so that the encoder makes frames that are
# decoded and never shown, each a unit of its own here instead of a superframe's part. Beside each stream (.vp9, .av1)
# its units, a line each: offset, size, time in microseconds, flags (1 for a key frame) (.idx9, .idx1). small.mp4 is
# VP9's small in an MP4 file.
# The streams are in the repository; this is how they were made. Another version of the encoders gives other bytes.
# Usage: tools/make-vp9-av1-sample.sh [<output directory>]
set -euo pipefail
cd "$(dirname "$0")/.."
out="${1:-fixtures/apps/media-codec-vp9-av1-test/assets}"
work=$(mktemp -d "${TMPDIR:-/tmp}/vp9-av1.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir -p "$out"

encode() {  # <file> <size> <seconds> <encoder's options...>
  local file="$1" size="$2" seconds="$3"
  shift 3
  ffmpeg -loglevel error -y -f lavfi -i "testsrc2=size=$size:rate=30:duration=$seconds" -pix_fmt yuv420p "$@" "$file" \
    2>/dev/null
}

for size in small:320x180 large:640x360; do
  encode "$work/${size%%:*}.vp9.ivf" "${size#*:}" 0.4 -c:v libvpx-vp9 -b:v 200k -auto-alt-ref 0
  encode "$work/${size%%:*}.av1.ivf" "${size#*:}" 0.4 -c:v libsvtav1 -preset 6 -b:v 200k
done
ffmpeg -loglevel error -y -i "$work/small.vp9.ivf" -c copy -fflags +bitexact -movflags +faststart "$out/small.mp4"
for pass in 1 2; do
  encode "$work/hidden.vp9.ivf" 160x96 1.6 -c:v libvpx-vp9 -b:v 60k -auto-alt-ref 1 -lag-in-frames 25 -pass "$pass" \
    -passlogfile "$work/pass"
done

python3 - "$work" "$out" <<'PYTHON'
import struct
import sys

work, out = sys.argv[1:3]


def frames(unit):
    """A VP9 unit's frames: a superframe's by its index (Annex B), or the unit itself."""
    marker = unit[-1]
    count, width = (marker & 7) + 1, (marker >> 3 & 3) + 1
    index = unit[-(2 + count * width):]
    if marker & 0xE0 != 0xC0 or index[0] != marker:
        return [unit]
    parts, at = [], 0
    for number in range(count):
        size = int.from_bytes(index[1 + number * width:1 + (number + 1) * width], "little")
        parts.append(unit[at:at + size])
        at += size
    return parts


for name, kind in (("small", "vp9"), ("large", "vp9"), ("hidden", "vp9"), ("small", "av1"), ("large", "av1")):
    with open(f"{work}/{name}.{kind}.ivf", "rb") as source:
        data = source.read()
    at, number, stream, lines, alone = 32, 0, b"", [], 0
    while at + 12 <= len(data):
        size, = struct.unpack("<I", data[at:at + 4])
        unit = data[at + 12:at + 12 + size]
        at += 12 + size
        parts = frames(unit) if name == "hidden" else [unit]
        alone += len(parts) - 1
        for part in parts:
            lines.append(f"{len(stream)} {len(part)} {number * 1000000 // 30} {1 if number == 0 else 0}\n")
            stream += part
        number += 1
    with open(f"{out}/{name}.{kind}", "wb") as target:
        target.write(stream)
    with open(f"{out}/{name}.idx{'9' if kind == 'vp9' else '1'}", "w", encoding="utf-8") as target:
        target.writelines(lines)
    print(f"{name}.{kind}: {number} pictures in {len(lines)} units, {alone} never shown, {len(stream)} bytes")
PYTHON
