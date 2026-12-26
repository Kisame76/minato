// See flac_reader.h.
#include "flac_reader.h"

#include <stdlib.h>
#include <string.h>

#include "id3.h"

namespace minato::flac {

namespace {

using audio::be24;
using audio::read_all;
using audio::read_at;

constexpr size_t kChunk = 16 * 1024;  // bytes asked of the source at once
constexpr uint32_t kMaxBlock = 65535;
constexpr uint32_t kMaxOrder = 32;
constexpr uint8_t kComments = 4, kPicture = 6;  // metadata block types
constexpr int kMaxBlocks = 65536;               // of metadata

// The checksums' tables: CRC-8 of polynomial 0x07 and CRC-16 of polynomial 0x8005, both from 0, high bit first.
struct Checksums {
    uint8_t of8[256];
    uint16_t of16[256];

    constexpr Checksums() : of8(), of16() {
        for (unsigned i = 0; i < 256; i++) {
            unsigned small = i, large = i << 8;
            for (int bit = 0; bit < 8; bit++) {
                small = (small << 1) ^ (small & 0x80 ? 0x107 : 0);
                large = (large << 1) ^ (large & 0x8000 ? 0x18005 : 0);
            }
            of8[i] = static_cast<uint8_t>(small);
            of16[i] = static_cast<uint16_t>(large);
        }
    }
};
constexpr Checksums kChecksums;

struct Info {
    uint32_t min_block, max_block, rate, channels, bits;
    uint64_t total;
};

// One frame's header.
struct Frame {
    uint64_t number;  // its first sample's
    uint32_t block, rate, channels, bits;
    uint32_t assignment;  // of the channels: 0 to 7 independent, 8 left and side, 9 side and right, 10 mid and side
};

enum class Found { kFrame, kEnd, kFailed, kNoMemory };

}  // namespace

struct Reader {
    mp4::Source source;
    bool sized, track;
    audio::Format format;
    uint64_t start;   // of "fLaC"
    uint64_t frames;  // where the metadata ends
    Info info;

    // The source's bytes from `base` on, of which the first `at` are done with.
    uint8_t* bytes;
    size_t capacity, filled, at;
    uint64_t base;
    bool ended, failed;  // no byte after them; the source refused to read

    uint64_t wasted;  // on frames that came to nothing, in this `next` or `seek` (kMaxWasted)
    bool dead;      // no frame and no seek any more, as libFLAC's decoder once it is aborted
    bool has_last;  // the frame given last
    Frame last;

    int64_t* samples;  // the frame's, channel after channel
    size_t sample_count;
    int16_t* pcm;
    size_t pcm_count;
    bool held;  // the last seek's sample, which `next` gives
    audio::Sample sample;
};

namespace {

// Bytes up to `index` of the buffer, which grows and is filled for them: false at the end, for a failed read and
// kMaxFrame past where the reader is.
bool have(Reader* reader, size_t index) {
    if (index - reader->at > kMaxFrame) return false;
    while (index >= reader->filled) {
        // Past a known size there is nothing to read, where an app's source may answer a failure.
        if (reader->sized && reader->base + reader->filled >= reader->source.length) reader->ended = true;
        if (reader->ended || reader->failed) return false;
        if (reader->capacity - reader->filled < kChunk) {
            const size_t capacity = reader->capacity == 0 ? 4 * kChunk : reader->capacity * 2;
            auto* bytes = static_cast<uint8_t*>(realloc(reader->bytes, capacity));
            if (bytes == nullptr) return false;
            reader->bytes = bytes;
            reader->capacity = capacity;
        }
        const ssize_t got =
                read_at(reader->source, reader->base + reader->filled, reader->bytes + reader->filled, kChunk);
        if (got < 0 || static_cast<size_t>(got) > kChunk) reader->failed = true;
        else if (got == 0) reader->ended = true;
        else reader->filled += static_cast<size_t>(got);
    }
    return true;
}

// The bytes done with dropped once they are many, and at least as many as the others, which move.
void compact(Reader* reader) {
    if (reader->at < 2 * kChunk || reader->at < reader->filled - reader->at) return;
    memmove(reader->bytes, reader->bytes + reader->at, reader->filled - reader->at);
    reader->base += reader->at;
    reader->filled -= reader->at;
    reader->at = 0;
}

// The reading goes on at `offset` of the source.
void move_to(Reader* reader, uint64_t offset) {
    reader->base = offset;
    reader->filled = reader->at = 0;
    reader->ended = false;
}

// The bits of a frame from byte `next` of the reader's buffer on. A read past the end answers false.
struct Bits {
    Reader* reader;
    size_t next;         // the byte the cache is filled with next
    uint64_t cache = 0;  // the coming bits, from the top
    unsigned count = 0;

    Bits(Reader* reader, size_t next) : reader(reader), next(next) {}

    // At least `wanted` bits, at most 56, in the cache.
    bool fill(unsigned wanted) {
        while (count < wanted) {
            if (!have(reader, next)) return false;
            // As many bytes as fit and are there already.
            do {
                cache |= static_cast<uint64_t>(reader->bytes[next++]) << (56 - count);
                count += 8;
            } while (count <= 56 && next < reader->filled);
        }
        return true;
    }

    void drop(unsigned bits) {
        cache = bits == 64 ? 0 : cache << bits;
        count -= bits;
    }

    // `bits` bits, 0 to 33.
    bool read(unsigned bits, uint64_t* out) {
        if (bits == 0) {
            *out = 0;
            return true;
        }
        if (!fill(bits)) return false;
        *out = cache >> (64 - bits);
        drop(bits);
        return true;
    }

    bool read_signed(unsigned bits, int64_t* out) {
        uint64_t value = 0;
        if (!read(bits, &value)) return false;
        *out = bits == 0 ? 0 : static_cast<int64_t>(value << (64 - bits)) >> (64 - bits);
        return true;
    }

    // The zeros before the next one, which goes too; false for more than `most`.
    bool unary(uint64_t most, uint64_t* out) {
        uint64_t zeros = 0;
        for (;;) {
            if (!fill(1)) return false;
            if (cache != 0) {
                const auto run = static_cast<unsigned>(__builtin_clzll(cache));
                zeros += run;
                drop(run + 1);
                *out = zeros;
                return zeros <= most;
            }
            zeros += count;
            count = 0;
            if (zeros > most) return false;
        }
    }

    // The rest of the byte, which must be 0.
    bool align() {
        uint64_t rest = 0;
        return read(count % 8, &rest) && rest == 0;
    }

    size_t position() const { return next - count / 8; }
};

// The header of the frame at byte `at` of the buffer, whose two sync bytes are there, and its size; false for none.
bool read_header(Reader* reader, size_t at, Frame* out, size_t* size) {
    if (!have(reader, at + 4)) return false;
    size_t next = at + 4;
    const uint8_t second = reader->bytes[at + 1], sizes = reader->bytes[at + 2], layout = reader->bytes[at + 3];
    const uint32_t block = sizes >> 4, rate = sizes & 15, bits = layout >> 1 & 7;
    out->assignment = layout >> 4;
    if (block == 0 || rate == 15 || out->assignment > 10 || bits == 3 || (layout & 1)) return false;
    out->channels = out->assignment < 8 ? out->assignment + 1 : 2;
    static const uint8_t kBits[] = {0, 8, 12, 0, 16, 20, 24, 32};
    out->bits = bits == 0 ? reader->info.bits : kBits[bits];

    // The frame's number, or its first sample's where blocks differ in size, as UTF-8 writes a code point, up to 36
    // bits.
    const bool by_sample = (second & 1) || reader->info.min_block != reader->info.max_block;
    const uint8_t first = reader->bytes[next++];
    int more = 0;
    uint64_t number = first;
    if (first >= 0x80) {
        if (first < 0xc0 || first == 0xff || (first == 0xfe && !by_sample)) return false;
        while (first & (0x40 >> more)) more++;
        number = more >= 6 ? 0 : first & (0x3f >> more);
        if (!have(reader, next + static_cast<size_t>(more) - 1)) return false;
        for (int i = 0; i < more; i++) {
            const uint8_t byte = reader->bytes[next++];
            if ((byte & 0xc0) != 0x80) return false;
            number = number << 6 | (byte & 0x3f);
        }
    }
    if (block == 6 || block == 7) {
        const size_t width = block - 5;
        if (!have(reader, next + width - 1)) return false;
        out->block = 1;
        out->block += width == 1 ? reader->bytes[next]
                                 : static_cast<uint32_t>(reader->bytes[next] << 8 | reader->bytes[next + 1]);
        next += width;
        if (out->block > kMaxBlock) return false;
    } else {
        out->block = block == 1 ? 192 : block < 6 ? 576u << (block - 2) : 256u << (block - 8);
    }
    if (rate >= 12) {
        const size_t width = rate == 12 ? 1 : 2;
        if (!have(reader, next + width - 1)) return false;
        const uint32_t value = width == 1 ? reader->bytes[next]
                                          : static_cast<uint32_t>(reader->bytes[next] << 8 | reader->bytes[next + 1]);
        out->rate = rate == 12 ? value * 1000 : rate == 13 ? value : value * 10;
        next += width;
    } else {
        static const uint32_t kRates[] = {0,     88200, 176400, 192000, 8000,  16000,
                                          22050, 24000, 32000,  44100,  48000, 96000};
        out->rate = rate == 0 ? reader->info.rate : kRates[rate];
    }
    if (!have(reader, next)) return false;
    uint8_t sum = 0;
    for (size_t i = at; i < next; i++) sum = kChecksums.of8[sum ^ reader->bytes[i]];
    if (sum != reader->bytes[next]) return false;
    out->number = by_sample ? number : number * reader->info.min_block;
    *size = next + 1 - at;
    return true;
}

// The residual of a subframe after its `order` first samples: Rice codes in partitions.
bool read_residual(Bits* bits, uint32_t block, uint32_t order, int64_t* out) {
    uint64_t method = 0, partition_order = 0;
    if (!bits->read(2, &method) || method > 1 || !bits->read(4, &partition_order)) return false;
    const uint32_t partitions = 1u << partition_order, each = block >> partition_order;
    if (each < order || block % partitions != 0) return false;
    const unsigned width = method == 0 ? 4 : 5;
    const uint64_t escape = (1u << width) - 1;
    int64_t* at = out + order;
    for (uint32_t partition = 0; partition < partitions; partition++) {
        uint64_t parameter = 0;
        if (!bits->read(width, &parameter)) return false;
        const int64_t* end = out + static_cast<size_t>(partition + 1) * each;
        if (parameter == escape) {
            uint64_t plain = 0;
            if (!bits->read(5, &plain)) return false;
            while (at < end) {
                if (!bits->read_signed(static_cast<unsigned>(plain), at++)) return false;
            }
            continue;
        }
        const auto low = static_cast<unsigned>(parameter);
        while (at < end) {
            uint64_t high = 0, rest = 0;
            if (!bits->unary(0xffffffffu >> low, &high) || !bits->read(low, &rest)) return false;
            const uint64_t code = high << low | rest;
            *at++ = static_cast<int64_t>(code >> 1) ^ -static_cast<int64_t>(code & 1);
        }
    }
    return true;
}

// Each residual in `samples` from `order` on made the sample it stands for: itself and the prediction from the
// `order` samples before. False for a sample that is none of `width` bits.
bool predict(int64_t* samples, uint32_t block, const int32_t* weights, uint32_t order, unsigned shift, unsigned width) {
    const int64_t limit = static_cast<int64_t>(1) << (width - 1);
    for (uint32_t i = 0; i < order; i++) {
        if (samples[i] < -limit || samples[i] >= limit) return false;
    }
    for (uint32_t i = order; i < block; i++) {
        int64_t sum = 0;  // 32 products of 15 and 33 bits at most
        for (uint32_t k = 0; k < order; k++) sum += weights[k] * samples[i - 1 - k];
        const int64_t sample = samples[i] + (sum >> shift);
        if (sample < -limit || sample >= limit) return false;
        samples[i] = sample;
    }
    return true;
}

// One channel's `block` samples of `width` bits.
bool read_subframe(Bits* bits, uint32_t block, unsigned width, int64_t* out) {
    uint64_t head = 0, wasted = 0;
    if (!bits->read(8, &head) || (head & 0x80)) return false;
    if (head & 1) {
        if (!bits->unary(width, &wasted) || ++wasted >= width) return false;
        width -= static_cast<unsigned>(wasted);
    }
    const auto type = static_cast<uint32_t>(head >> 1);
    if (type == 0) {
        if (!bits->read_signed(width, out)) return false;
        for (uint32_t i = 1; i < block; i++) out[i] = out[0];
    } else if (type == 1) {
        for (uint32_t i = 0; i < block; i++) {
            if (!bits->read_signed(width, out + i)) return false;
        }
    } else {
        const bool fixed = type >= 8 && type <= 12, linear = type >= 32;
        if (!fixed && !linear) return false;
        const uint32_t order = fixed ? type - 8 : type - 31;
        if (block <= order) return false;
        for (uint32_t i = 0; i < order; i++) {
            if (!bits->read_signed(width, out + i)) return false;
        }
        int32_t weights[kMaxOrder] = {};
        uint64_t shift = 0;
        if (fixed) {
            static const int8_t kFixed[5][4] = {{}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
            for (uint32_t i = 0; i < order; i++) weights[i] = kFixed[order][i];
        } else {
            uint64_t precision = 0;
            if (!bits->read(4, &precision) || precision == 15 || !bits->read(5, &shift) || shift > 15) return false;
            for (uint32_t i = 0; i < order; i++) {
                int64_t weight = 0;
                if (!bits->read_signed(static_cast<unsigned>(precision) + 1, &weight)) return false;
                weights[i] = static_cast<int32_t>(weight);
            }
        }
        if (!read_residual(bits, block, order, out)) return false;
        if (!predict(out, block, weights, order, static_cast<unsigned>(shift), width)) return false;
    }
    if (wasted != 0) {
        for (uint32_t i = 0; i < block; i++) out[i] *= static_cast<int64_t>(1) << wasted;
    }
    return true;
}

// The two channels from one and the difference, or their middle and the difference. False for a sample past `bits`.
bool rejoin(const Frame& frame, int64_t* first, int64_t* second) {
    const int64_t limit = static_cast<int64_t>(1) << (frame.bits - 1);
    for (uint32_t i = 0; i < frame.block; i++) {
        int64_t left = first[i], right = second[i];
        if (frame.assignment == 8) {
            right = left - right;
        } else if (frame.assignment == 9) {
            left += right;
        } else {
            const int64_t sum = left * 2 | (right & 1);
            left = (sum + right) >> 1;
            right = (sum - right) >> 1;
        }
        if (left < -limit || left >= limit || right < -limit || right >= limit) return false;
        first[i] = left;
        second[i] = right;
    }
    return true;
}

// The whole frame at byte `at` of the buffer into reader->samples, and its size: kEnd for none there.
Found read_frame(Reader* reader, size_t at, Frame* frame, size_t* size) {
    size_t header = 0;
    if (!read_header(reader, at, frame, &header)) return Found::kEnd;
    const size_t count = static_cast<size_t>(frame->block) * frame->channels;
    if (count > reader->sample_count) {
        auto* samples = static_cast<int64_t*>(realloc(reader->samples, count * sizeof(int64_t)));
        if (samples == nullptr) return Found::kNoMemory;
        reader->samples = samples;
        reader->sample_count = count;
    }
    Bits bits(reader, at + header);
    uint32_t begun = 0;  // channels
    const auto wrong = [&] {
        reader->wasted += bits.position() - at + static_cast<size_t>(begun) * frame->block;
        return Found::kEnd;
    };
    for (uint32_t channel = 0; channel < frame->channels; channel++) {
        begun++;
        // A difference has one bit more than its channels.
        const bool side = frame->assignment >= 8 && channel == (frame->assignment == 9 ? 0u : 1u);
        if (!read_subframe(&bits, frame->block, frame->bits + (side ? 1 : 0),
                           reader->samples + static_cast<size_t>(channel) * frame->block)) {
            return wrong();
        }
    }
    if (!bits.align()) return wrong();
    const size_t end = bits.position();
    if (!have(reader, end + 1)) return wrong();
    uint16_t sum = 0;
    for (size_t i = at; i < end + 2; i++) {
        sum = static_cast<uint16_t>(sum << 8 ^ kChecksums.of16[sum >> 8 ^ reader->bytes[i]]);
    }
    if (sum != 0) return wrong();  // the sum of the bytes with their own checksum
    if (frame->assignment >= 8 && !rejoin(*frame, reader->samples, reader->samples + frame->block)) return wrong();
    *size = end + 2 - at;
    return Found::kFrame;
}

// The next whole frame from where the reader is, which moves past it. One that starts at `limit` of the source or
// after is not looked for. kFailed too once kMaxWasted is spent.
Found find_frame(Reader* reader, uint64_t limit, Frame* frame) {
    for (;; reader->at++) {
        compact(reader);
        if (reader->base + reader->at >= limit) return Found::kEnd;
        if (!have(reader, reader->at + 1)) return reader->failed ? Found::kFailed : Found::kEnd;
        const uint8_t* bytes = reader->bytes + reader->at;
        if (bytes[0] != 0xff || bytes[1] >> 1 != 0x7c) continue;
        size_t size = 0;
        const Found found = read_frame(reader, reader->at, frame, &size);
        if (found == Found::kFrame) reader->at += size;
        if (found != Found::kEnd) return found;
        if (reader->failed || reader->wasted > kMaxWasted) return Found::kFailed;
    }
}

// The rest of `frame` from its sample `skip` on as 16-bit PCM.
int give(Reader* reader, const Frame& frame, uint32_t skip, audio::Sample* sample) {
    const Info& info = reader->info;
    const uint32_t block = frame.block - skip;
    if (block > info.max_block || frame.rate != info.rate || frame.channels != info.channels ||
        frame.bits != info.bits) {
        return mp4::kEndOfStream;
    }
    const size_t count = static_cast<size_t>(block) * info.channels;
    if (count > reader->pcm_count) {
        auto* pcm = static_cast<int16_t*>(realloc(reader->pcm, count * sizeof(int16_t)));
        if (pcm == nullptr) return mp4::kNoMemory;
        reader->pcm = pcm;
        reader->pcm_count = count;
    }
    int16_t* out = reader->pcm;
    for (uint32_t i = skip; i < frame.block; i++) {
        for (uint32_t channel = 0; channel < info.channels; channel++) {
            const int64_t value = reader->samples[static_cast<size_t>(channel) * frame.block + i];
            *out++ = static_cast<int16_t>(info.bits == 8 ? value * 256 : value >> (info.bits - 16));
        }
    }
    *sample = audio::Sample{reinterpret_cast<const uint8_t*>(reader->pcm), count * sizeof(int16_t),
                            static_cast<int64_t>((frame.number + skip) * 1000000 / info.rate)};
    return 0;
}

// The next metadata block at `*offset`, which moves past it: its type, body and size. False past the last one (then
// `*offset` is where the frames start and `*whole` is set) and where the source ends in one.
bool next_block(const mp4::Source& source, uint64_t* offset, bool* last, bool* whole, uint8_t* type, uint64_t* body,
                uint32_t* size) {
    if (*last) {
        *whole = true;
        return false;
    }
    uint8_t bytes[4];
    if (!read_all(source, *offset, bytes, sizeof bytes)) return false;
    *last = bytes[0] & 0x80;
    *type = bytes[0] & 0x7f;
    *size = be24(bytes + 1);
    *body = *offset + 4;
    *offset = *body + *size;
    return *size == 0 || read_all(source, *offset - 1, bytes, 1);
}

}  // namespace

int open(const mp4::Source& source, bool sized, Reader** out) {
    *out = nullptr;
    uint8_t header[id3::kHeaderBytes];
    uint64_t start = 0;
    if (!id3::skip_tags(source, &start, header)) return 0;
    // "fLaC", then the STREAMINFO block, of 34 bytes.
    if (memcmp(header, "fLaC", 4) != 0 || (header[4] & 0x7f) != 0 || be24(header + 5) != 34) return 0;
    auto* reader = static_cast<Reader*>(calloc(1, sizeof(Reader)));
    if (reader == nullptr) return mp4::kNoMemory;
    reader->source = source;
    reader->sized = sized;
    reader->format = audio::Format{};
    reader->format.file_mime = "audio/flac";
    reader->start = start;
    *out = reader;
    uint8_t bytes[34];
    if (!read_all(source, start + 8, bytes, sizeof bytes)) return 0;
    Info& info = reader->info;
    info.min_block = audio::be16(bytes);
    info.max_block = audio::be16(bytes + 2);
    info.rate = be24(bytes + 10) >> 4;
    info.channels = (bytes[12] >> 1 & 7) + 1u;
    info.bits = (static_cast<uint32_t>(bytes[12] & 1) << 4 | bytes[13] >> 4) + 1;
    info.total = static_cast<uint64_t>(bytes[13] & 15) << 32 | audio::be32(bytes + 14);
    uint64_t offset = start + 4, body = 0;
    bool last = false, whole = false;
    uint8_t type = 0;
    uint32_t size = 0;
    for (int blocks = 0; next_block(source, &offset, &last, &whole, &type, &body, &size); blocks++) {
        if (blocks == kMaxBlocks) return 0;
    }
    if (!whole || info.rate < 8000 || info.rate > 192000 ||
        (info.bits != 8 && info.bits != 16 && info.bits != 24 && info.bits != 32)) {
        return 0;
    }
    reader->frames = offset;
    audio::Format& format = reader->format;
    format.mime = "audio/raw";
    format.channels = static_cast<int32_t>(info.channels);
    format.sample_rate = static_cast<int32_t>(info.rate);
    format.bits_per_sample = static_cast<int32_t>(info.bits);
    format.pcm_encoding = audio::kPcm16;
    format.duration_us = static_cast<int64_t>(info.total * 1000000 / info.rate);
    format.max_input_size = static_cast<int32_t>(info.max_block * info.channels * 2);
    move_to(reader, reader->frames);
    reader->track = true;
    return 0;
}

void close(Reader* reader) {
    if (reader == nullptr) return;
    free(reader->bytes);
    free(reader->samples);
    free(reader->pcm);
    free(reader);
}

bool has_track(const Reader* reader) { return reader->track; }

const audio::Format& format(const Reader* reader) { return reader->format; }

int next(Reader* reader, audio::Sample* sample) {
    if (reader->held) {
        reader->held = false;
        *sample = reader->sample;
        return 0;
    }
    if (reader->dead) return mp4::kEndOfStream;
    reader->wasted = 0;
    Frame frame{};
    const Found found = find_frame(reader, UINT64_MAX, &frame);
    if (found == Found::kNoMemory) return mp4::kNoMemory;
    if (found == Found::kFailed) reader->dead = true;
    if (found != Found::kFrame) return mp4::kEndOfStream;
    const Frame& last = reader->last;
    if (reader->has_last && last.number + last.block < frame.number && last.block >= 16 && last.rate == frame.rate &&
        last.channels == frame.channels && last.bits == frame.bits) {
        reader->dead = true;  // samples are missing
        return mp4::kEndOfStream;
    }
    reader->last = frame;
    reader->has_last = true;
    return give(reader, frame, 0, sample);
}

void rewind(Reader* reader) {
    move_to(reader, reader->frames);
    reader->failed = reader->dead = reader->has_last = reader->held = false;
}

int seek(Reader* reader, int64_t time_us) {
    const Info& info = reader->info;
    reader->held = false;
    if (reader->dead) return mp4::kEndOfStream;
    reader->wasted = 0;
    uint64_t target = 0;
    if (__builtin_mul_overflow(static_cast<uint64_t>(time_us), info.rate, &target)) target = UINT64_MAX;
    target /= 1000000;
    if (target > info.total) target = info.total;
    if (!reader->sized || (info.total > 0 && target >= info.total)) return mp4::kEndOfStream;
    // The frame is after `from` and before `to`: halved until it is near, then frame after frame.
    uint64_t from = reader->frames, to = reader->source.length;
    Frame frame{};
    Found found = Found::kEnd;
    bool there = false;
    while (!there && to > from && to - from > 4 * kChunk) {
        const uint64_t middle = from + (to - from) / 2;
        move_to(reader, middle);
        found = find_frame(reader, to, &frame);
        if (found == Found::kFailed || found == Found::kNoMemory) break;
        if (found == Found::kEnd || frame.number > target) {
            to = middle;
        } else if (target < frame.number + frame.block) {
            there = true;
        } else {
            from = reader->base + reader->at;
        }
    }
    if (!there && found != Found::kFailed && found != Found::kNoMemory) {
        move_to(reader, from);
        do {
            found = find_frame(reader, UINT64_MAX, &frame);
            there = found == Found::kFrame && frame.number <= target && target < frame.number + frame.block;
        } while (found == Found::kFrame && !there && frame.number <= target);
    }
    if (!there) {
        reader->dead = true;
        return found == Found::kNoMemory ? mp4::kNoMemory : mp4::kEndOfStream;
    }
    const auto skip = static_cast<uint32_t>(target - frame.number);
    const int answer = give(reader, frame, skip, &reader->sample);
    reader->held = answer == 0;
    frame.number += skip;
    frame.block -= skip;
    reader->last = frame;
    reader->has_last = true;
    return answer;
}

void read_tags(Reader* reader, tags::Tags* out) {
    uint64_t offset = reader->start + 4, body = 0;
    bool last = false, whole = false;
    uint8_t type = 0;
    uint32_t size = 0;
    while (out->take_item() && next_block(reader->source, &offset, &last, &whole, &type, &body, &size)) {
        if (type != kComments && type != kPicture) continue;
        auto* bytes = static_cast<uint8_t*>(malloc(size + 1u));  // at most 16 MiB, all of them in the source
        if (bytes == nullptr) return;
        if (read_all(reader->source, body, bytes, size)) {
            if (type == kComments) {
                tags::read_comments(bytes, size, out);
            } else {
                tags::read_flac_picture(bytes, size, false, out);
            }
        }
        free(bytes);
    }
}

}  // namespace minato::flac
