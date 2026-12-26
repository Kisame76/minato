// The files of audio alone that libmediandk's AMediaExtractor opens beside mp4 and Ogg: FLAC, WAV and MPEG audio
// (flac_reader.h, wav_reader.h, mp3_reader.h), one of which `open` finds as Android 15's extractors do, FLAC before WAV
// before MPEG audio, by their confidence. Each has one track, or none, whose samples are all sync samples.
#ifndef MINATO_AUDIO_READER_H
#define MINATO_AUDIO_READER_H

#include "audio_format.h"
#include "media_tags.h"

namespace minato::audio {

struct Reader;

// The reader of a source that is one of them into `*out`, else NULL there; kNoMemory without memory.
int open(const mp4::Source& source, bool sized, Reader** out);
void close(Reader* reader);

bool has_track(const Reader* reader);
// Of a source without a track: what the source is (file_mime) at most.
const Format& format(const Reader* reader);

// The next sample: 0, or kEndOfStream or a failure (mp4's status values).
int next(Reader* reader, Sample* sample);
// A seek to `time_us`, in any mode: 0, or a failure.
int seek(Reader* reader, int64_t time_us);
// To the first sample again, as `open` left the reader, also after an end that no seek takes back.
void rewind(Reader* reader);

void read_tags(Reader* reader, tags::Tags* out);

}  // namespace minato::audio

#endif  // MINATO_AUDIO_READER_H
