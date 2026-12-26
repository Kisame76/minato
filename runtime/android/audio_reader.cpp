// See audio_reader.h.
#include "audio_reader.h"

#include <stdlib.h>

#include "flac_reader.h"
#include "id3.h"
#include "mp3_reader.h"
#include "wav_reader.h"

namespace minato::audio {

// One of the three is there.
struct Reader {
    mp4::Source source;
    bool sized;
    flac::Reader* flac;
    wav::Reader* wav;
    mp3::Reader* mp3;
};

int open(const mp4::Source& source, bool sized, Reader** out) {
    *out = nullptr;
    auto* reader = static_cast<Reader*>(calloc(1, sizeof(Reader)));
    if (reader == nullptr) return mp4::kNoMemory;
    reader->source = source;
    reader->sized = sized;
    int answer = flac::open(source, sized, &reader->flac);
    if (answer == 0 && reader->flac == nullptr) answer = wav::open(source, &reader->wav);
    if (answer == 0 && reader->flac == nullptr && reader->wav == nullptr) {
        answer = mp3::open(source, sized, &reader->mp3);
    }
    if (answer != 0 || (reader->flac == nullptr && reader->wav == nullptr && reader->mp3 == nullptr)) {
        close(reader);
        return answer;
    }
    *out = reader;
    return 0;
}

void close(Reader* reader) {
    if (reader == nullptr) return;
    flac::close(reader->flac);
    wav::close(reader->wav);
    mp3::close(reader->mp3);
    free(reader);
}

bool has_track(const Reader* reader) {
    return reader->flac != nullptr ? flac::has_track(reader->flac)
                                   : reader->wav != nullptr || mp3::has_track(reader->mp3);
}

const Format& format(const Reader* reader) {
    return reader->flac != nullptr  ? flac::format(reader->flac)
           : reader->wav != nullptr ? wav::format(reader->wav)
                                    : mp3::format(reader->mp3);
}

int next(Reader* reader, Sample* sample) {
    return reader->flac != nullptr  ? flac::next(reader->flac, sample)
           : reader->wav != nullptr ? wav::next(reader->wav, sample)
                                    : mp3::next(reader->mp3, sample);
}

int seek(Reader* reader, int64_t time_us) {
    return reader->flac != nullptr  ? flac::seek(reader->flac, time_us)
           : reader->wav != nullptr ? wav::seek(reader->wav, time_us)
                                    : mp3::seek(reader->mp3, time_us);
}

void rewind(Reader* reader) {
    if (reader->flac != nullptr) {
        flac::rewind(reader->flac);
    } else if (reader->wav != nullptr) {
        wav::rewind(reader->wav);
    } else {
        mp3::rewind(reader->mp3);
    }
}

void read_tags(Reader* reader, tags::Tags* out) {
    if (reader->flac != nullptr) {
        flac::read_tags(reader->flac, out);
    } else if (reader->mp3 != nullptr) {
        id3::read_tags(reader->source, reader->sized, out);
    }
}

}  // namespace minato::audio
