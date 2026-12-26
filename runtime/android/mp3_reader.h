// An MPEG audio (MP3, also layers 1 and 2) reader of Minato's for libmediandk's AMediaExtractor, in place of Android's
// MP3Extractor, answering as it does [verified at android-15.0.0_r1: MP3Extractor.cpp, XINGSeeker.cpp,
// VBRISeeker.cpp and avc_utils.cpp; the answers checked against the emulator by media-extractor-audio-test]:
// - A source is MPEG audio when, after the ID3 version 2 tags at its start, four frames follow each other whose headers
//   agree, the first of them in the next 128 KiB. Free bit rates are none.
// - A first frame with a Xing or Info header, or a VBRI header where a tag ends, is not played: it gives the duration,
//   its table for seeks, and a Xing or Info header the encoder's delay and padding, which iTunes's comment replaces.
//   Without one, the duration comes from the source's size and the first frame's bit rate.
// - One frame is one sample. Where a frame does not follow, the next four that agree are searched as at the start; the
//   end of the source or 128 KiB without one is the end. Times count the frames' samples from the start or the seek.
// - A seek, in any mode, goes to the byte the table gives for the time, or the bit rate, and on to the next frame. With
//   a Xing table the sample there has the time asked for, with VBRI's its entry's, else the time of its place.
#ifndef MINATO_MP3_READER_H
#define MINATO_MP3_READER_H

#include "audio_format.h"

namespace minato::mp3 {

struct Reader;

// The reader of a source that is MPEG audio into `*out`, else NULL there; kNoMemory without memory.
int open(const mp4::Source& source, bool sized, Reader** out);
void close(Reader* reader);

// Whether frames follow a first one with a Xing or VBRI header; without, the source has no track.
bool has_track(const Reader* reader);
const audio::Format& format(const Reader* reader);

// The next frame: 0, or kEndOfStream or a failure (mp4's status values).
int next(Reader* reader, audio::Sample* sample);
// A seek to `time_us`, not below 0: 0, or a failure.
int seek(Reader* reader, int64_t time_us);
// To the first sample again, as `open` left it.
void rewind(Reader* reader);

}  // namespace minato::mp3

#endif  // MINATO_MP3_READER_H
