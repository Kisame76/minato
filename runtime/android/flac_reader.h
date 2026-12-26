// A FLAC reader of Minato's for libmediandk's AMediaExtractor, in place of Android's FLACExtractor and the libFLAC it
// decodes with, answering as they do [verified at android-15.0.0_r1: FLACExtractor.cpp and libFLAC's
// stream_decoder.c, for behaviour alone; the answers checked against the emulator by media-extractor-audio-test]. The
// decoder is written from the format's description, RFC 9639.
// - A source is FLAC when, after ID3 version 2 tags, "fLaC" and a STREAMINFO block come. It has its track when its
//   metadata blocks end in the source, with 1 to 8 channels, 8, 16, 24 or 32 bits and 8000 to 192000 Hz.
// - The track is the decoded sound, 16-bit PCM (audio/raw): one frame of the file is one sample, its upper 16 bits.
// - A frame whose checksums or values are wrong is searched past. Where samples are missing before the next good one
//   the reading ends, and for good: libFLAC would give silence, which FLACExtractor does not take. A frame of another
//   rate, channels or bits than STREAMINFO's, or longer than its largest block, is an end too.
// - A seek, in any mode, goes to the sample of its time itself: the first sample after it is the rest of its frame.
//   One to the end or past it fails, as every one does without the source's size; one that finds no frame there ends
//   the reading for good. Without a sample count in STREAMINFO every seek goes to the start.
// The source is the app's and untrusted: a frame is at most kMaxFrame bytes and 65535 samples of 8 channels, a
// malformed one is left out whole, and every loop moves on in the source.
#ifndef MINATO_FLAC_READER_H
#define MINATO_FLAC_READER_H

#include "audio_format.h"
#include "media_tags.h"

namespace minato::flac {

// 65535 samples of 8 channels as they are, in 33 bits, are 2.2 MB; a decoder accepts longer codes, up to here.
constexpr size_t kMaxFrame = 8u << 20;

// What one `next` or `seek` spends on frames that turn out wrong, in bytes read and samples made of them (a few bytes
// make up to 65535 of each channel). Past it the reading ends for good, where libFLAC would search on (a named
// departure): only a file made for it has that many frames with a right header and a wrong rest.
constexpr uint64_t kMaxWasted = 32u << 20;

struct Reader;

// The reader of a source that is FLAC into `*out`, else NULL there; kNoMemory without memory.
int open(const mp4::Source& source, bool sized, Reader** out);
void close(Reader* reader);

bool has_track(const Reader* reader);
const audio::Format& format(const Reader* reader);

// The next frame's sound: 0, or kEndOfStream or kNoMemory (mp4's status values).
int next(Reader* reader, audio::Sample* sample);
// A seek to `time_us`, not below 0: 0, or kEndOfStream where it fails.
int seek(Reader* reader, int64_t time_us);

// As `open` left it, whatever ended the reading.
void rewind(Reader* reader);

// The VORBIS_COMMENT blocks' tags and the last PICTURE block's picture, of whatever type.
void read_tags(Reader* reader, tags::Tags* out);

}  // namespace minato::flac

#endif  // MINATO_FLAC_READER_H
