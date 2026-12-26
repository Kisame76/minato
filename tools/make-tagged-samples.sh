#!/usr/bin/env bash
# Makes media-retriever-test's files from Minato's own media, none from elsewhere:
# - artwork.png: tools/media/make_tagged_samples.py's 32 x 32 PNG of four squares;
# - tagged.mp4: media-extractor-test's baseline.mp4 (H.264 and AAC of ours) copied without re-encoding by
#   tools/media/make_tagged_mp4.m's AVAssetWriter with iTunes tags, the artwork as cover art, AVAssetWriter's 3GPP
#   titl, perf and loci boxes, the video turned by 90 degrees, and a udta/\xa9xyz location of another place added by
#   make_tagged_samples.py (which of the two places a reader takes is part of the reference);
# - long-cover.mp4: tagged.mp4 with its cover's data box naming 1 MiB more bytes than the file holds;
# - tagged.3gp: the same streams with 3GPP user data tags (titl, perf, auth, gnre, yrrc);
# - plain.mp4: media-extractor-test's main.mp4 (H.264 alone, no tag) as it is;
# - tagged.ogg: media-extractor-ogg-test's opus-mono.ogg with its comments replaced by ours and the artwork as a
#   METADATA_BLOCK_PICTURE;
# - tagged.mp3, tagged-v1.mp3 and tagged.flac: media-extractor-audio-test's tone-mono.mp3 and tone.flac with an ID3v2.3
#   tag, an ID3v1.1 tag, and FLAC's comment and picture blocks, the artwork in the first and the last;
# - titled.wav: a tone of make_tagged_samples.py's with a title that Android does not read.
# AVAssetWriter stamps the movie's creation time, so the files are committed and only remade on purpose.
# Usage: tools/make-tagged-samples.sh [<output directory>]   (default: fixtures/apps/media-retriever-test/assets)
set -euo pipefail
cd "$(dirname "$0")/.."
OUT="${1:-fixtures/apps/media-retriever-test/assets}"
WORK=build/make-tagged-samples
mkdir -p "$WORK" "$OUT"
clang -fobjc-arc -Wall -Wextra -Werror -O2 -framework Foundation -framework AVFoundation -framework CoreMedia \
  -framework CoreGraphics tools/media/make_tagged_mp4.m -o "$WORK/make-tagged-mp4"
python3 tools/media/make_tagged_samples.py artwork "$OUT/artwork.png"
"$WORK/make-tagged-mp4" fixtures/apps/media-extractor-test/assets/baseline.mp4 "$OUT/artwork.png" "$OUT"
python3 tools/media/make_tagged_samples.py xyz "$OUT/tagged.mp4" '+48.8584+002.2945/'
python3 tools/media/make_tagged_samples.py long-cover "$OUT/tagged.mp4" "$OUT/long-cover.mp4"
cp fixtures/apps/media-extractor-test/assets/main.mp4 "$OUT/plain.mp4"
python3 tools/media/make_tagged_samples.py ogg fixtures/apps/media-extractor-ogg-test/assets/opus-mono.ogg \
  "$OUT/artwork.png" "$OUT/tagged.ogg"
AUDIO=fixtures/apps/media-extractor-audio-test/assets
python3 tools/media/make_tagged_samples.py mp3 "$AUDIO/tone-mono.mp3" "$OUT/artwork.png" "$OUT/tagged.mp3"
python3 tools/media/make_tagged_samples.py mp3-v1 "$AUDIO/tone-mono.mp3" "$OUT/tagged-v1.mp3"
python3 tools/media/make_tagged_samples.py flac "$AUDIO/tone.flac" "$OUT/artwork.png" "$OUT/tagged.flac"
python3 tools/media/make_tagged_samples.py wav "$OUT/titled.wav"
