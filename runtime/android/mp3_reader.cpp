// See mp3_reader.h.
#include "mp3_reader.h"

#include <stdlib.h>
#include <string.h>

#include "id3.h"

namespace minato::mp3 {

namespace {

using audio::be16;
using audio::be24;
using audio::be32;
using audio::read_all;
using audio::read_at;

// The bits of a header in which a stream's frames agree: sync, version, layer and rate.
constexpr uint32_t kSame = 0xfffe0c00;
constexpr uint64_t kMaxSearch = 128 * 1024;
constexpr size_t kMaxFrame = 4096;  // the largest is layer 2's of 160 kbit/s at 8000 Hz: 2881 bytes

struct Header {
    size_t size;  // the frame's bytes
    int32_t rate, channels, kbps, samples;
    int layer;
};

// avc_utils's GetMPEGAudioFrameSize: false for a header of no frame, or of one without a bit rate.
bool parse(uint32_t header, Header* out) {
    const unsigned version = header >> 19 & 3, layer = header >> 17 & 3;  // version 3 is 1, layer 3 is 1
    const unsigned bitrate = header >> 12 & 15, rate = header >> 10 & 3;
    if (header >> 21 != 0x7ff || version == 1 || layer == 0 || bitrate == 0 || bitrate == 15 || rate == 3) return false;
    static const uint16_t kRates[3] = {44100, 48000, 32000};
    static const uint16_t kKbps[5][14] = {
        {32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},  // version 1, layer 1
        {32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},     // version 1, layer 2
        {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320},      // version 1, layer 3
        {32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},     // versions 2 and 2.5, layer 1
        {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},          // versions 2 and 2.5, layers 2 and 3
    };
    const bool first = version == 3;
    out->layer = static_cast<int>(4 - layer);
    out->rate = kRates[rate] / (first ? 1 : version == 2 ? 2 : 4);
    out->channels = (header >> 6 & 3) == 3 ? 1 : 2;
    out->kbps = kKbps[first ? out->layer - 1 : out->layer == 1 ? 3 : 4][bitrate - 1];
    const int32_t padding = header >> 9 & 1;
    if (out->layer == 1) {
        out->samples = 384;
        out->size = static_cast<size_t>(12000 * out->kbps / out->rate + padding) * 4;
        return true;
    }
    out->samples = out->layer == 3 && !first ? 576 : 1152;
    out->size = static_cast<size_t>((out->samples == 576 ? 72000 : 144000) * out->kbps / out->rate + padding);
    return true;
}

// Whether the three frames after the one at `position` agree with it.
bool followed(const mp4::Source& source, uint64_t position, uint32_t header, const Header& frame) {
    position += frame.size;
    for (int i = 0; i < 3; i++) {
        uint8_t bytes[4];
        Header next{};
        if (!read_all(source, position, bytes, sizeof bytes)) return false;
        const uint32_t found = be32(bytes);
        if ((found & kSame) != (header & kSame) || !parse(found, &next)) return false;
        position += next.size;
    }
    return true;
}

// MP3Extractor's Resync: the first frame from `*position` on that three others follow, one that agrees with `match`
// unless that is 0. At the source's start the ID3 tags there are skipped first, to `*after_tags`.
bool resync(const mp4::Source& source, uint32_t match, uint64_t* position, uint64_t* after_tags, uint32_t* header) {
    uint64_t start = *position;
    uint8_t first[id3::kHeaderBytes];
    if (start == 0 && !id3::skip_tags(source, &start, first)) return false;
    if (after_tags != nullptr) *after_tags = *position == 0 ? start : 0;
    uint8_t bytes[1024];
    size_t at = 0, left = 0;
    bool ended = false;
    for (uint64_t place = start; place < start + kMaxSearch; place++, at++, left--) {
        if (left < 4) {
            if (ended) return false;
            memmove(bytes, bytes + at, left);
            const size_t room = sizeof bytes - left;
            const ssize_t got = read_at(source, place + left, bytes + left, room);
            if (got <= 0) return false;
            ended = static_cast<size_t>(got) != room;
            left += static_cast<size_t>(got);
            at = 0;
            if (left < 4) return false;
        }
        const uint32_t found = be32(bytes + at);
        Header frame{};
        if ((match != 0 && (found & kSame) != (match & kSame)) || !parse(found, &frame)) continue;
        if (!followed(source, place, found, frame)) continue;
        *position = place;
        *header = found;
        return true;
    }
    return false;
}

}  // namespace

struct Reader {
    mp4::Source source;
    audio::Format format;
    bool track;
    uint64_t first;   // the first played frame's place
    uint32_t header;  // and its header
    int32_t kbps;     // and its bit rate

    enum Table { kNone, kXing, kVbri } table;
    int64_t table_duration_us;  // -1 for none, and with it no seek by the table
    uint64_t table_base;        // where the frames start for the table
    int32_t bytes;              // Xing's size of the frames, 0 for none
    bool has_toc;
    uint8_t toc[99];            // Xing's table without its first entry
    uint32_t* entries;          // VBRI's
    size_t entry_count;

    uint64_t position;
    int64_t time_us, basis_us, samples;
    bool by_bit_rate;  // the last seek's: the next frame's time is that of its place
    uint8_t frame[kMaxFrame];
};

namespace {

// XINGSeeker::CreateFromSource for the frame at `reader->first`.
bool read_xing(Reader* reader) {
    const mp4::Source& source = reader->source;
    Header frame{};
    if (!parse(reader->header, &frame)) return false;
    const bool version1 = reader->header >> 19 & 1;
    const unsigned side = version1 ? (frame.channels == 1 ? 17 : 32) : (frame.channels == 1 ? 9 : 17);
    const uint64_t base = reader->first + 4 + side;
    uint8_t bytes[8];
    if (!read_all(source, base, bytes, sizeof bytes)) return false;
    if (memcmp(bytes, "Xing", 4) != 0 && memcmp(bytes, "Info", 4) != 0) return false;
    const uint32_t flags = be32(bytes + 4);
    uint64_t at = base + 8;
    int64_t duration_us = -1;
    int32_t size = 0;
    uint8_t toc[sizeof reader->toc];
    if (flags & 1) {
        if (!read_all(source, at, bytes, 4)) return false;
        const auto frames = static_cast<int32_t>(be32(bytes));
        if (frames != 0) duration_us = static_cast<int64_t>(frames) * frame.samples * 1000000 / frame.rate;
        at += 4;
    }
    if (flags & 2) {
        if (!read_all(source, at, bytes, 4)) return false;
        size = static_cast<int32_t>(be32(bytes));
        at += 4;
    }
    if (flags & 4) {
        if (!read_all(source, at + 1, toc, sizeof toc)) return false;
        memcpy(reader->toc, toc, sizeof toc);
    }
    reader->table = Reader::kXing;
    reader->table_duration_us = duration_us < 0 ? -1 : duration_us;
    reader->table_base = reader->first + frame.size;
    reader->bytes = size;
    reader->has_toc = flags & 4;
    if (read_all(source, base + 0xb1 - 0x24, bytes, 3)) {  // LAME's delay and padding, 12 bits each
        const int32_t delay = bytes[0] << 4 | bytes[1] >> 4, padding = (bytes[1] & 15) << 8 | bytes[2];
        if (delay != 0 || padding != 0) {
            reader->format.encoder_delay = delay;
            reader->format.encoder_padding = padding;
        }
    }
    return true;
}

// VBRISeeker::CreateFromSource for the frame at `start`, where the ID3 tags end.
bool read_vbri(Reader* reader, uint64_t start) {
    const mp4::Source& source = reader->source;
    uint8_t bytes[26];
    Header frame{};
    if (!read_all(source, start, bytes, 4) || !parse(be32(bytes), &frame)) return false;
    const uint64_t base = start + 4 + 32;
    if (!read_all(source, base, bytes, sizeof bytes) || memcmp(bytes, "VBRI", 4) != 0) return false;
    const uint64_t frames = be32(bytes + 14);
    const size_t count = be16(bytes + 18), scale = be16(bytes + 20), width = be16(bytes + 22);
    if (width < 1 || width > 4) return false;
    auto* table = static_cast<uint8_t*>(malloc(count * width + 1));
    auto* entries = static_cast<uint32_t*>(malloc(count * sizeof(uint32_t) + 1));
    if (table == nullptr || entries == nullptr || !read_all(source, base + sizeof bytes, table, count * width)) {
        free(table);
        free(entries);
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        uint32_t value = 0;
        for (size_t byte = 0; byte < width; byte++) value = value << 8 | table[i * width + byte];
        entries[i] = value * static_cast<uint32_t>(scale);
    }
    free(table);
    const auto rate = static_cast<uint64_t>(frame.rate);
    const auto duration_us = static_cast<int64_t>(frames * 1000000 * (rate >= 32000 ? 1152 : 576) / rate);
    reader->table = Reader::kVbri;
    reader->table_duration_us = duration_us == 0 ? -1 : duration_us;
    reader->table_base = start + frame.size;
    reader->entries = entries;
    reader->entry_count = count;
    return true;
}

// XINGSeeker::getOffsetForTime, in its single precision.
uint64_t xing_position(const Reader* reader, int64_t time_us) {
    const float percent = static_cast<float>(time_us) * 100 / static_cast<float>(reader->table_duration_us);
    float place = 0;  // of 256
    if (percent >= 100.0f) {
        place = 256.0f;
    } else if (percent > 0.0f && !reader->has_toc) {
        place = percent * 2.56f;
    } else if (percent > 0.0f) {
        const int entry = static_cast<int>(percent);
        const float from = entry == 0 ? 0.0f : reader->toc[entry - 1];
        const float to = entry < 99 ? reader->toc[entry] : 256.0f;
        place = from + (to - from) * (percent - static_cast<float>(entry));
    }
    const float bytes = (1.0f / 256.0f) * place * static_cast<float>(reader->bytes);
    const int32_t whole = bytes >= 2147483648.0f ? INT32_MAX : static_cast<int32_t>(bytes);
    return reader->table_base + static_cast<uint64_t>(static_cast<int64_t>(whole));  // past the source where negative
}

}  // namespace

int open(const mp4::Source& source, bool sized, Reader** out) {
    *out = nullptr;
    uint8_t start[5];
    if (!read_all(source, 0, start, sizeof start)) return 0;
    if (memcmp(start, "\x00\x00\x01\xba", 4) == 0 && start[4] >> 4 == 2) return 0;  // an MPEG-1 program stream
    uint64_t position = 0, after_tags = 0;
    uint32_t header = 0;
    if (!resync(source, 0, &position, &after_tags, &header)) return 0;
    auto* reader = static_cast<Reader*>(calloc(1, sizeof(Reader)));
    if (reader == nullptr) return mp4::kNoMemory;
    reader->source = source;
    reader->format = audio::Format{};
    reader->table_duration_us = -1;
    reader->first = position;
    reader->header = header;
    *out = reader;
    Header frame{};
    if (read_xing(reader) || read_vbri(reader, after_tags)) {
        // The table's own frame is not played.
        if (!parse(header, &frame)) return 0;
        position += frame.size;
        if (!resync(source, 0, &position, nullptr, &header)) return 0;
        reader->first = position;
        reader->header = header;
    }
    if (!parse(header, &frame)) return 0;
    static const char* const kMimes[] = {"audio/mpeg-L1", "audio/mpeg-L2", "audio/mpeg"};
    audio::Format& format = reader->format;
    format.mime = kMimes[frame.layer - 1];
    format.file_mime = "audio/mpeg";
    format.sample_rate = frame.rate;
    format.bit_rate = frame.kbps * 1000;
    format.channels = frame.channels;
    if (reader->table_duration_us >= 0) {
        format.duration_us = reader->table_duration_us;
    } else if (sized && source.length >= reader->first) {
        const uint64_t bytes = source.length - reader->first;
        format.duration_us = bytes > static_cast<uint64_t>(INT64_MAX / 8000)
                                     ? INT64_MAX
                                     : static_cast<int64_t>(bytes * 8000) / frame.kbps;
    }
    id3::read_gapless(source, &format.encoder_delay, &format.encoder_padding);
    reader->kbps = frame.kbps;
    reader->position = reader->first;
    reader->track = true;
    return 0;
}

void close(Reader* reader) {
    if (reader == nullptr) return;
    free(reader->entries);
    free(reader);
}

bool has_track(const Reader* reader) { return reader->track; }

const audio::Format& format(const Reader* reader) { return reader->format; }

int next(Reader* reader, audio::Sample* sample) {
    const mp4::Source& source = reader->source;
    Header frame{};
    // A frame found by a search is there at the next try, unless the source changes under the reader.
    for (int tries = 0;; tries++) {
        const ssize_t got = read_at(source, reader->position, reader->frame, 4);
        if (got < 4) return got < 0 ? mp4::kUnknown : mp4::kEndOfStream;
        const uint32_t header = be32(reader->frame);
        if ((header & kSame) == (reader->header & kSame) && parse(header, &frame)) break;
        uint32_t found = 0;
        if (tries == 4 || !resync(source, reader->header, &reader->position, nullptr, &found)) {
            return mp4::kEndOfStream;
        }
    }
    if (reader->by_bit_rate) {
        reader->time_us = static_cast<int64_t>(reader->position - reader->first) * 8000 / frame.kbps;
        reader->basis_us = reader->time_us;
        reader->by_bit_rate = false;
    }
    const ssize_t got = read_at(source, reader->position, reader->frame, frame.size);
    if (got < static_cast<ssize_t>(frame.size)) return got < 0 ? mp4::kUnknown : mp4::kEndOfStream;
    *sample = audio::Sample{reader->frame, frame.size, reader->time_us};
    reader->position += frame.size;
    reader->samples += frame.samples;
    // A seek to a time near the largest there is, in a file whose table puts it before the end.
    if (__builtin_add_overflow(reader->basis_us, reader->samples * 1000000 / frame.rate, &reader->time_us)) {
        reader->time_us = INT64_MAX;
    }
    return 0;
}

void rewind(Reader* reader) {
    reader->position = reader->first;
    reader->time_us = reader->basis_us = reader->samples = 0;
    reader->by_bit_rate = false;
}

int seek(Reader* reader, int64_t time_us) {
    reader->by_bit_rate = false;
    if (reader->table == Reader::kXing && reader->bytes != 0 && reader->table_duration_us >= 0) {
        reader->position = xing_position(reader, time_us);
    } else if (reader->table == Reader::kVbri && reader->entry_count != 0 && reader->table_duration_us >= 0) {
        const int64_t step = reader->table_duration_us / static_cast<int64_t>(reader->entry_count);
        int64_t now = 0;
        reader->position = reader->table_base;
        for (size_t i = 0; i < reader->entry_count && now < time_us; i++) {
            now += step;
            reader->position += reader->entries[i];
        }
        time_us = now;
    } else {
        int64_t bits = 0;
        if (__builtin_mul_overflow(time_us, static_cast<int64_t>(reader->kbps) * 1000, &bits)) return mp4::kUnsupported;
        reader->position = reader->first + static_cast<uint64_t>(bits / 8000000);
        reader->by_bit_rate = true;
    }
    reader->time_us = reader->basis_us = time_us;
    reader->samples = 0;
    return 0;
}

}  // namespace minato::mp3
