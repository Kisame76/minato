// See wav_reader.h.
#include "wav_reader.h"

#include <stdlib.h>
#include <string.h>

namespace minato::wav {

namespace {

using audio::le16;
using audio::le32;
using audio::read_all;
using audio::read_at;

enum Kind : uint16_t { kPcm = 1, kFloat = 3, kALaw = 6, kMuLaw = 7, kGsm = 0x31, kExtensible = 0xfffe };

constexpr size_t kMaxRead = 32768;                      // WAVSource's kMaxFrameSize
constexpr size_t kGsmRead = 1024 / 65 * 65;             // whole blocks of 65 bytes, which are 320 samples each
constexpr int64_t kGsmBlock = 65, kGsmSamples = 320;
constexpr int kMaxChunks = 65536;  // before the data; a file with more has no track (a named departure)

struct Spec {
    uint16_t kind, channels, bits;
    uint32_t rate, mask;
};

// The "fmt " chunk at `offset`, of `size` bytes: false for one WAVExtractor refuses.
bool read_spec(const mp4::Source& source, uint64_t offset, uint32_t size, Spec* out) {
    uint8_t bytes[40];
    if (size < 16 || !read_all(source, offset, bytes, 2)) return false;
    out->kind = le16(bytes);
    const bool extensible = out->kind == kExtensible;
    if (!read_all(source, offset, bytes, extensible ? 40 : 16)) return false;
    out->channels = le16(bytes + 2);
    out->rate = le32(bytes + 4);
    out->bits = le16(bytes + 14);
    out->mask = 0;
    if (out->channels < 1 || out->channels > 12 || out->rate == 0) return false;
    if (extensible) {
        const uint16_t valid = le16(bytes + 18);
        if (valid != 0 && valid != out->bits) return false;
        out->mask = le32(bytes + 20);
        if (out->mask >> 18 != 0) return false;
        if (out->mask != 0 && __builtin_popcount(out->mask) != out->channels) return false;
        // The kind, then the rest of the GUID: the plain formats' or ambisonics'.
        out->kind = le16(bytes + 24);
        static const uint8_t kPlain[14] = {0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
        static const uint8_t kAmbisonic[14] = {0, 0, 0x21, 7, 0xd3, 0x11, 0x86, 0x44, 0xc8, 0xc1, 0xca, 0, 0, 0};
        if (memcmp(bytes + 26, kPlain, 14) != 0 && memcmp(bytes + 26, kAmbisonic, 14) != 0) return false;
    }
    switch (out->kind) {
        case kPcm: return out->bits == 8 || out->bits == 16 || out->bits == 24 || out->bits == 32;
        case kFloat: return out->bits == 32;
        case kALaw:
        case kMuLaw: return out->bits == 8;
        case kGsm: return out->bits == 0;
        default: return false;
    }
}

// audio_utils's clamp16_from_float: rounded away from 0 at a half; not a number is the largest value.
int16_t from_float(float value) {
    const double scaled = static_cast<double>(value) * 32768;
    if (!(scaled < 32767)) return 32767;
    if (scaled <= -32768) return -32768;
    return static_cast<int16_t>(scaled < 0 ? scaled - 0.5 : scaled + 0.5);
}

}  // namespace

struct Reader {
    mp4::Source source;
    audio::Format format;
    Spec spec;
    uint64_t start;  // of the data
    int64_t size, position;
    uint8_t bytes[kMaxRead];
    int16_t pcm[kMaxRead / 2];
};

int open(const mp4::Source& source, Reader** out) {
    *out = nullptr;
    uint8_t header[12];
    if (!read_all(source, 0, header, sizeof header)) return 0;
    if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) return 0;
    uint64_t left = le32(header + 4), offset = sizeof header;
    Spec spec{};
    bool known = false;
    for (int chunks = 0;; chunks++) {
        uint8_t chunk[8];
        if (chunks == kMaxChunks || left < 8 || !read_all(source, offset, chunk, sizeof chunk)) return 0;
        left -= 8;
        offset += 8;
        const uint32_t size = le32(chunk + 4);
        if (size > left) return 0;
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (!read_spec(source, offset, size, &spec)) return 0;
            known = true;
        } else if (known && memcmp(chunk, "data", 4) == 0) {
            left = size;
            break;
        }
        // As WAVExtractor: a chunk's own bytes do not lessen what the RIFF size leaves.
        offset += size;
    }
    auto* reader = static_cast<Reader*>(malloc(sizeof(Reader)));
    if (reader == nullptr) return mp4::kNoMemory;
    reader->source = source;
    reader->spec = spec;
    reader->start = offset;
    reader->size = static_cast<int64_t>(left);
    reader->position = 0;
    audio::Format& format = reader->format;
    format = audio::Format{};
    format.mime = spec.kind == kALaw    ? "audio/g711-alaw"
                  : spec.kind == kMuLaw ? "audio/g711-mlaw"
                  : spec.kind == kGsm   ? "audio/gsm"
                                        : "audio/raw";
    format.file_mime = "audio/x-wav";
    format.channels = spec.channels;
    format.channel_mask = static_cast<int32_t>(spec.mask);
    format.sample_rate = static_cast<int32_t>(spec.rate);
    format.bits_per_sample = spec.bits;
    format.pcm_encoding = audio::kPcm16;
    format.duration_us = spec.kind == kGsm
                                 ? reader->size / kGsmBlock * kGsmSamples * 1000000 / 8000
                                 : reader->size / (spec.channels * (spec.bits / 8)) * 1000000 / spec.rate;
    *out = reader;
    return 0;
}

void close(Reader* reader) { free(reader); }

const audio::Format& format(const Reader* reader) { return reader->format; }

int next(Reader* reader, audio::Sample* sample) {
    const Spec& spec = reader->spec;
    const int64_t left = reader->size - reader->position;
    const size_t frame = spec.kind == kGsm ? static_cast<size_t>(kGsmBlock)
                                           : static_cast<size_t>(spec.channels) * (spec.bits / 8);
    // 8 bits, which grow to 16, are read half as much, the laws too.
    size_t size = spec.kind == kGsm ? kGsmRead : spec.bits == 8 ? kMaxRead / 2 : kMaxRead;
    if (static_cast<uint64_t>(left) < size) size = static_cast<size_t>(left);
    size -= size % frame;
    const uint64_t offset = reader->start + static_cast<uint64_t>(reader->position);
    const ssize_t got = read_at(reader->source, offset, reader->bytes, size);
    if (got <= 0 || static_cast<size_t>(got) > size) return mp4::kEndOfStream;
    const auto rate = static_cast<int64_t>(spec.rate);
    if (spec.kind == kGsm) {
        sample->time_us = 1000000 * reader->position * kGsmSamples / kGsmBlock / rate;
    } else {
        sample->time_us = 1000000 * reader->position / static_cast<int64_t>(frame) / rate;
    }
    reader->position += got;
    sample->data = reader->bytes;
    sample->size = static_cast<size_t>(got);
    if (spec.kind != kPcm && spec.kind != kFloat) return 0;
    const size_t width = spec.bits / 8;
    // Whole frames of PCM; of floats, whole samples.
    const size_t count = spec.kind == kPcm ? static_cast<size_t>(got) / frame * spec.channels
                                           : static_cast<size_t>(got) / width;
    for (size_t i = 0; i < count; i++) {
        const uint8_t* at = reader->bytes + i * width;
        if (spec.kind == kFloat) {
            float value;
            memcpy(&value, at, sizeof value);
            reader->pcm[i] = from_float(value);
        } else if (width == 1) {
            reader->pcm[i] = static_cast<int16_t>((at[0] - 0x80) * 256);
        } else {
            reader->pcm[i] = static_cast<int16_t>(le16(at + width - 2));  // the upper 16 bits
        }
    }
    sample->data = reinterpret_cast<const uint8_t*>(reader->pcm);
    sample->size = count * 2;
    return 0;
}

void rewind(Reader* reader) { reader->position = 0; }

int seek(Reader* reader, int64_t time_us) {
    const Spec& spec = reader->spec;
    int64_t number = 0, position = 0;
    if (__builtin_mul_overflow(time_us, static_cast<int64_t>(spec.rate), &number)) return mp4::kMalformed;
    number /= 1000000;
    if (spec.kind == kGsm) {
        position = number / kGsmSamples * kGsmBlock;
    } else if (__builtin_mul_overflow(number, static_cast<int64_t>(spec.channels) * (spec.bits / 8), &position)) {
        return mp4::kMalformed;
    }
    reader->position = position < reader->size ? position : reader->size;
    return 0;
}

}  // namespace minato::wav
