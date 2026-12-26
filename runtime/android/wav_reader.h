// A WAV reader of Minato's for libmediandk's AMediaExtractor, in place of Android's WAVExtractor, answering as it does
// [verified at android-15.0.0_r1: WAVExtractor.cpp and audio_utils' primitives; the answers checked against the
// emulator by media-extractor-audio-test]:
// - A source is WAV when its RIFF chunks reach a "data" chunk after a "fmt " one that it takes: PCM of 8, 16, 24 or 32
//   bits, floats of 32, A-law, mu-law or Microsoft's GSM, plain or extensible, of 1 to 12 channels. Every chunk must
//   fit the RIFF size, and the next one follows it at once (a chunk of an odd size has no pad byte).
// - PCM and floats come out as 16-bit PCM (audio/raw), at most 32768 bytes of the source a sample and whole frames
//   only; the other formats as they are.
// - A seek, in any mode, goes to the frame of its time, or for GSM to the block of 320 samples.
#ifndef MINATO_WAV_READER_H
#define MINATO_WAV_READER_H

#include "audio_format.h"

namespace minato::wav {

struct Reader;

// The reader of a source that is WAV into `*out`, else NULL there; kNoMemory without memory.
int open(const mp4::Source& source, Reader** out);
void close(Reader* reader);

const audio::Format& format(const Reader* reader);

// The next sample: 0, or kEndOfStream (mp4's status values).
int next(Reader* reader, audio::Sample* sample);
// A seek to `time_us`, not below 0: 0, or kMalformed for a time past any size.
int seek(Reader* reader, int64_t time_us);
// To the first sample again, as `open` left it.
void rewind(Reader* reader);

}  // namespace minato::wav

#endif  // MINATO_WAV_READER_H
