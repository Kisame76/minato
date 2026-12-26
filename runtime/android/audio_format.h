// What the readers of files of audio alone (mp3_reader.h, wav_reader.h, flac_reader.h) have in common: the track's
// format as Android 15's extractors give it, one sample, and a read of the source. The source is the app's file and
// untrusted; bionic's C library alone, as the rest of runtime/android.
#ifndef MINATO_AUDIO_FORMAT_H
#define MINATO_AUDIO_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#include "mp4_extractor.h"

namespace minato::audio {

constexpr int32_t kNoKey = INT32_MIN;  // of a key the track has not

// The one track's keys.
struct Format {
    const char* mime = nullptr;       // the track's
    const char* file_mime = nullptr;  // the file's
    int64_t duration_us = -1;         // below 0 for none
    int32_t channels = kNoKey, channel_mask = kNoKey, sample_rate = kNoKey;
    int32_t bit_rate = kNoKey, bits_per_sample = kNoKey, pcm_encoding = kNoKey;
    int32_t encoder_delay = kNoKey, encoder_padding = kNoKey;
    int32_t max_input_size = kNoKey;
};

constexpr int32_t kPcm16 = 2;  // AudioFormat.ENCODING_PCM_16BIT

// One sample, each a sync sample: the reader's bytes, valid until its next call.
struct Sample {
    const uint8_t* data;
    size_t size;
    int64_t time_us;
};

// One read of the source, as an extractor's DataSourceHelper::readAt gives it: the bytes read, or below 0.
inline ssize_t read_at(const mp4::Source& source, uint64_t offset, void* data, size_t size) {
    return offset > static_cast<uint64_t>(INT64_MAX) ? -1 : source.read(source.context, offset, data, size);
}

// Whether all of `size` bytes are there.
inline bool read_all(const mp4::Source& source, uint64_t offset, void* data, size_t size) {
    return read_at(source, offset, data, size) == static_cast<ssize_t>(size);
}

inline uint32_t be32(const uint8_t* at) {
    return static_cast<uint32_t>(at[0]) << 24 | static_cast<uint32_t>(at[1]) << 16 |
           static_cast<uint32_t>(at[2]) << 8 | at[3];
}

inline uint32_t be24(const uint8_t* at) {
    return static_cast<uint32_t>(at[0]) << 16 | static_cast<uint32_t>(at[1]) << 8 | at[2];
}

inline uint16_t be16(const uint8_t* at) { return static_cast<uint16_t>(at[0] << 8 | at[1]); }

inline uint32_t le32(const uint8_t* at) {
    return static_cast<uint32_t>(at[3]) << 24 | static_cast<uint32_t>(at[2]) << 16 |
           static_cast<uint32_t>(at[1]) << 8 | at[0];
}

inline uint16_t le16(const uint8_t* at) { return static_cast<uint16_t>(at[1] << 8 | at[0]); }

}  // namespace minato::audio

#endif  // MINATO_AUDIO_FORMAT_H
