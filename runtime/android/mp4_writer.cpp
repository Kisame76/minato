#include "mp4_writer.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "nal_bits.h"

namespace minato::mp4_writer {
namespace {

constexpr int64_t kSecond = 1000000;  // in µs
// The largest time a unit may have, about 142 years, so that no sum of times or product with a scale overflows.
constexpr int64_t kMaxTime = int64_t{1} << 52;
constexpr int32_t kMaxScale = 1000000;  // of a track, whose audio's is its sample rate

/// A growing array of plain values; `add` answers false without memory.
template <typename T>
struct List {
    T *items = nullptr;
    size_t count = 0, room = 0;

    bool reserve(size_t more) {
        size_t least = 0;
        if (__builtin_add_overflow(count, more, &least)) return false;
        if (least <= room) return true;
        size_t next = room < 64 ? 64 : room + room / 2, bytes = 0;
        if (next < least) next = least;
        if (__builtin_mul_overflow(next, sizeof(T), &bytes)) return false;
        void *grown = realloc(items, bytes);
        if (grown == nullptr) return false;
        items = static_cast<T *>(grown);
        room = next;
        return true;
    }
    bool add(const T &item) {
        if (!reserve(1)) return false;
        items[count++] = item;
        return true;
    }
    void clear() {
        free(items);
        items = nullptr;
        count = room = 0;
    }
};

/// Boxes in memory: their sizes are filled in when they end. A failed allocation stays in `failed`.
struct Boxes {
    List<uint8_t> bytes;
    bool failed = false;

    void put(const void *data, size_t size) {
        if (failed || !bytes.reserve(size)) {
            failed = true;
            return;
        }
        if (size > 0) memcpy(bytes.items + bytes.count, data, size);
        bytes.count += size;
    }
    void u8(uint32_t value) {
        const auto byte = static_cast<uint8_t>(value);
        put(&byte, 1);
    }
    void u16(uint32_t value) {
        u8(value >> 8);
        u8(value);
    }
    void u32(uint32_t value) {
        const uint8_t out[4] = {static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                                static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
        put(out, sizeof out);
    }
    void u64(uint64_t value) {
        u32(static_cast<uint32_t>(value >> 32));
        u32(static_cast<uint32_t>(value));
    }
    void zeros(size_t count) {
        while (count-- > 0) u8(0);
    }
    void name(const char *four) { put(four, 4); }

    size_t begin(const char *four) {
        const size_t at = bytes.count;
        u32(0);
        name(four);
        return at;
    }
    size_t begin_full(const char *four, uint32_t version_and_flags) {
        const size_t at = begin(four);
        u32(version_and_flags);
        return at;
    }
    void end(size_t at) {
        const size_t size = bytes.count - at;
        if (size > UINT32_MAX) failed = true;
        if (failed) return;
        for (size_t byte = 0; byte < 4; byte++) {
            bytes.items[at + byte] = static_cast<uint8_t>(size >> (24 - 8 * byte));
        }
    }
};

struct Run {
    uint32_t count, value;
};

struct Chunk {
    uint64_t offset;
    uint32_t samples;
};

bool add_run(List<Run> &runs, uint32_t value) {
    if (runs.count > 0 && runs.items[runs.count - 1].value == value) {
        runs.items[runs.count - 1].count++;  // at most the samples' count, which is 32-bit
        return true;
    }
    return runs.add(Run{1, value});
}

/// µs in units of `scale` a second (at most kMaxScale), rounded; `time` from 0 to 4 * kMaxTime.
int64_t ticks_of(int64_t time, uint32_t scale) {
    return time / kSecond * scale + (time % kSecond * scale + kSecond / 2) / kSecond;
}

uint32_t clamp32(int64_t value) {
    return value < 0 ? 0 : value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

/// The next NAL unit of `size` bytes at `*at`: whether there is one, its bytes without the start code of three or four
/// bytes before it and without the zeros after it. Bytes without any start code are one unit.
bool next_nal(const uint8_t *data, size_t size, size_t *at, const uint8_t **nal, size_t *nal_size) {
    size_t start = *at;
    if (start >= size) return false;
    size_t zeros = start;
    while (zeros < size && data[zeros] == 0) zeros++;
    if (zeros - start >= 2 && zeros < size && data[zeros] == 1) start = zeros + 1;
    size_t end = start;
    while (end < size && !(size - end >= 3 && data[end] == 0 && data[end + 1] == 0 && data[end + 2] == 1)) end++;
    *at = end;
    if (end < size) {
        while (end > start && data[end - 1] == 0) end--;  // a start code of four bytes, and trailing zeros
    }
    *nal = data + start;
    *nal_size = end - start;
    return true;
}

struct Track {
    WriterTrack format;
    List<uint8_t> config;  // the body of the avcC or hvcC, or the AudioSpecificConfig
    uint32_t timescale;

    List<uint32_t> sizes;
    List<Chunk> chunks;
    List<Run> durations;   // of the samples but the last
    List<Run> shifts;      // the times' distance from the decoding times in ticks, two's complement
    List<uint32_t> keys;   // video's, 1-based

    bool malformed, ended;
    int64_t start;           // the first sample's time
    int64_t lead;            // what a first time below 0 moved every sample by
    int64_t last;            // the last sample's decoding time after the start
    int64_t last_asked;      // the same before it was brought to its duration's ticks
    int64_t last_decoding;   // -1 before the first
    int64_t last_duration;
    int64_t last_ticks;      // the last duration written
    int64_t duration;        // the highest decoding time, at the end with the last sample's duration
    int64_t least_shift, least_shift_ticks, most_shift_ticks;
    int64_t end_time;        // the last sample's duration by the end's time, or -1

    void clear() {
        config.clear();
        sizes.clear();
        chunks.clear();
        durations.clear();
        shifts.clear();
        keys.clear();
    }
    bool video() const { return format.kind != WriterTrack::kAac; }
    bool reordered() const { return least_shift_ticks != most_shift_ticks; }
};

/// HEVC's parameter sets, after start codes, into an hvcC's body (ISO/IEC 14496-15, 8.3.3.1.2) with the values Android
/// writes: the profile and level of the last VPS and the sample format of the last SPS. 0, kWriterMalformed or
/// kWriterNoMemory; `box` is the caller's to clear.
int read_hevc_config(const uint8_t *data, size_t size, Boxes &box) {
    constexpr uint8_t kTypes[] = {32, 33, 34, 39, 40};  // VPS, SPS, PPS and the SEI before and after a picture
    uint8_t general[12] = {};
    uint32_t chroma = 0, luma_depth = 0, chroma_depth = 0, counts[5] = {};
    const uint8_t *nal = nullptr;
    size_t nal_size = 0;
    for (size_t at = 0; next_nal(data, size, &at, &nal, &nal_size);) {
        if (nal_size < 1 || nal_size > UINT16_MAX) return kWriterMalformed;
        const uint32_t type = nal[0] >> 1 & 0x3fu;
        size_t kind = 0;
        while (kind < 5 && kTypes[kind] != type) kind++;
        if (kind == 5 || (kind < 3 && nal_size < 2)) return kWriterMalformed;
        counts[kind]++;
        if (kind > 1) continue;
        mp4::NalBits bits{nal + 2, nal_size - 2};
        if (kind == 0) {
            bits.skip(32);  // its ID, layers, sub-layers and reserved bits
            for (uint8_t &byte : general) byte = static_cast<uint8_t>(bits.get_or(8, 0));
        } else {
            bits.skip(4);  // the VPS's ID
            const uint32_t sub_layers = bits.get_or(3, 0);
            bits.skip(1);
            bits.skip(96);  // the general profile, tier and level
            uint32_t skipped = 0;
            for (uint32_t layer = 0; layer < sub_layers; layer++) {
                if (bits.get_or(1, 0) != 0) skipped += 88;
                if (bits.get_or(1, 0) != 0) skipped += 8;
            }
            if (sub_layers > 0) bits.skip(2 * (8 - sub_layers) + skipped);
            bits.ue(0);  // the SPS's ID
            chroma = bits.ue(0);
            if (chroma == 3) bits.skip(1);
            bits.ue(0);
            bits.ue(0);  // the picture's width and height
            for (int offset = bits.get_or(1, 0) != 0 ? 0 : 4; offset < 4; offset++) bits.ue(0);  // the window
            luma_depth = bits.ue(0);
            chroma_depth = bits.ue(0);
        }
        if (bits.over || chroma > 3 || luma_depth > 7 || chroma_depth > 7) return kWriterMalformed;
    }
    if (counts[0] == 0 || counts[1] == 0 || counts[2] == 0) return kWriterMalformed;
    box.u8(1);
    box.put(general, sizeof general);
    box.u16(0xf000);  // no least size of a segment
    box.u8(0xfc);     // nor a way to decode in parallel
    box.u8(0xfc | chroma);
    box.u8(0xf8 | luma_depth);
    box.u8(0xf8 | chroma_depth);
    box.u16(0);  // no frame rate
    box.u8(3);   // sizes of four bytes
    box.u8(3u + (counts[3] > 0) + (counts[4] > 0));
    for (size_t kind = 0; kind < 5; kind++) {
        if (counts[kind] == 0) continue;
        box.u8(0x80u | kTypes[kind]);  // all of them are here
        box.u16(counts[kind]);
        for (size_t at = 0; next_nal(data, size, &at, &nal, &nal_size);) {
            if ((nal[0] >> 1 & 0x3f) != kTypes[kind]) continue;
            box.u16(static_cast<uint32_t>(nal_size));
            box.put(nal, nal_size);
        }
    }
    return box.failed ? kWriterNoMemory : 0;
}

/// `parts` of a track's configuration into its box's bytes: 0, kWriterMalformed or kWriterNoMemory.
int read_config(Track &track, const uint8_t *const parts[2], const size_t sizes[2]) {
    List<uint8_t> out;
    if (track.format.kind == WriterTrack::kAac) {
        if (sizes[0] < 2 || sizes[0] > kWriterMaxConfig) return kWriterMalformed;
        if (!out.reserve(sizes[0])) return kWriterNoMemory;
        memcpy(out.items, parts[0], sizes[0]);
        out.count = sizes[0];
        track.config.clear();
        track.config = out;
        return 0;
    }
    if (sizes[0] > kWriterMaxConfig || sizes[1] > kWriterMaxConfig) return kWriterMalformed;
    if (track.format.kind == WriterTrack::kHevc) {
        Boxes hvcc;
        const int result = read_hevc_config(parts[0], sizes[0], hvcc);
        if (result != 0) {
            hvcc.bytes.clear();
            return result;
        }
        track.config.clear();
        track.config = hvcc.bytes;
        return 0;
    }
    // The avcC (ISO/IEC 14496-15, 5.3.3.1.2): the SPS, then the PPS, each with its 16-bit size.
    uint8_t head[5] = {1, 0, 0, 0, 0xff};  // the version, the first SPS's profile and level, sizes of four bytes
    size_t counts[2] = {};
    Boxes box;
    for (int kind = 0; kind < 2; kind++) {
        const size_t count_at = box.bytes.count;
        box.u8(0);
        for (int part = 0; part < 2; part++) {
            const uint8_t *nal = nullptr;
            size_t size = 0;
            for (size_t at = 0; next_nal(parts[part], sizes[part], &at, &nal, &size);) {
                if (size < 1 || (nal[0] & 0x1f) != (kind == 0 ? 7 : 8)) continue;
                if (size > UINT16_MAX || (kind == 0 && size < 4)) {
                    box.bytes.clear();
                    return kWriterMalformed;
                }
                if (kind == 0 && counts[0] == 0) memcpy(head + 1, nal + 1, 3);  // profile, constraints, level
                counts[kind]++;
                box.u16(static_cast<uint32_t>(size));
                box.put(nal, size);
            }
        }
        if (counts[kind] < 1 || counts[kind] > (kind == 0 ? 31 : 255)) {
            box.bytes.clear();
            return kWriterMalformed;
        }
        if (!box.failed) box.bytes.items[count_at] = static_cast<uint8_t>(counts[kind]);
    }
    if (box.failed || !out.reserve(sizeof head + box.bytes.count)) {
        box.bytes.clear();
        out.clear();
        return kWriterNoMemory;
    }
    memcpy(out.items, head, sizeof head);
    memcpy(out.items + sizeof head, box.bytes.items, box.bytes.count);
    out.items[sizeof head] |= 0xe0;  // the count of the SPS has three bits set before it
    out.count = sizeof head + box.bytes.count;
    box.bytes.clear();
    track.config.clear();
    track.config = out;
    return 0;
}

struct Lock {
    explicit Lock(pthread_mutex_t *mutex) : mutex_(mutex) { pthread_mutex_lock(mutex); }
    ~Lock() { pthread_mutex_unlock(mutex_); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    pthread_mutex_t *mutex_;
};

}  // namespace

class Writer {
public:
    pthread_mutex_t mutex;
    int fd;
    bool three_gpp;
    enum { kMade, kStarted, kStopped } state;
    int error;  // the file's, kept
    int rotation;
    bool has_location;
    int latitude, longitude;
    uint64_t offset;      // where the next bytes go
    uint64_t mdat;        // the mdat's
    size_t chunk_track;   // whose samples the last chunk has
    size_t track_count;
    Track tracks[kWriterMaxTracks];

    int put(uint64_t at, const void *data, size_t size);
    int append(const void *data, size_t size);
    int write_units(const Track &track, const uint8_t *data, size_t size, uint32_t *written);
    int sample(size_t index, const uint8_t *data, size_t size, int64_t time, bool key);
    int finish();
    void movie(Boxes &out);
    void edit_list(Boxes &out, const Track &track, int64_t late, int64_t ahead);
    void track_box(Boxes &out, const Track &track, uint32_t id, int64_t movie_start, int64_t ahead,
                   uint32_t now);
    void sample_tables(Boxes &out, const Track &track);
};

int Writer::put(uint64_t at, const void *data, size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    while (size > 0) {
        const ssize_t count = pwrite(fd, bytes, size, static_cast<off_t>(at));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return error = kWriterIo;
        bytes += count;
        at += static_cast<uint64_t>(count);
        size -= static_cast<size_t>(count);
    }
    return 0;
}

int Writer::append(const void *data, size_t size) {
    if (offset > static_cast<uint64_t>(INT64_MAX) - size) return error = kWriterIo;
    const int result = put(offset, data, size);
    if (result == 0) offset += size;
    return result;
}

/// A unit's bytes behind the file: video's NAL units with their size in place of the start code.
int Writer::write_units(const Track &track, const uint8_t *data, size_t size, uint32_t *written) {
    const uint64_t before = offset;
    if (!track.video()) {
        const int result = append(data, size);
        *written = static_cast<uint32_t>(size);
        return result;
    }
    const uint8_t *nal = nullptr;
    size_t nal_size = 0;
    for (size_t at = 0; next_nal(data, size, &at, &nal, &nal_size);) {
        if (nal_size == 0) continue;
        const uint8_t head[4] = {static_cast<uint8_t>(nal_size >> 24), static_cast<uint8_t>(nal_size >> 16),
                                 static_cast<uint8_t>(nal_size >> 8), static_cast<uint8_t>(nal_size)};
        int result = append(head, sizeof head);
        if (result == 0) result = append(nal, nal_size);
        if (result != 0) return result;
    }
    *written = static_cast<uint32_t>(offset - before);  // at most 7/4 of a size below 1 GiB
    return 0;
}

/// One sample of a track, with MPEG4Writer's rules for its time.
int Writer::sample(size_t index, const uint8_t *data, size_t size, int64_t time, bool key) {
    Track &track = tracks[index];
    const bool first = track.sizes.count == 0;
    if (track.sizes.count >= UINT32_MAX - 1) return kWriterInvalid;
    if (first) {
        track.lead = time < 0 ? -time : 0;
        track.start = time + track.lead;
    }
    int64_t at = time + track.lead - track.start, shift = 0, shift_ticks = 0;
    if (track.video()) {
        // The time asked for is the one the frame shows at; it decodes after the frame before it.
        const int64_t least = kSecond / track.timescale + 1 > 100 ? kSecond / track.timescale + 1 : 100;
        int64_t decoding = at;
        if (first || track.last_decoding < 0) decoding = at > 0 ? at : 0;
        else if (decoding < track.last_decoding + least) decoding = track.last_decoding + least;
        shift = at - decoding;
        shift_ticks = ticks_of(shift + 1800 * kSecond, track.timescale) - ticks_of(1800 * kSecond, track.timescale);
        // Android's limit of the distance: 30 minutes back.
        if (shift < -1800 * kSecond || shift_ticks > INT32_MAX) {
            track.malformed = true;
            return 0;
        }
        track.last_decoding = decoding;
        at = decoding;
    }
    int64_t ticks = first ? 0 : ticks_of(at, track.timescale) - ticks_of(track.last, track.timescale);
    if (at < 0 || ticks < 0 || ticks > UINT32_MAX) {  // audio out of order, or a gap no duration has
        track.malformed = true;
        return 0;
    }
    // Every list has room before anything changes, so that no table has a sample the others miss.
    const bool new_chunk = chunk_track != index || track.chunks.count == 0;
    if (!track.sizes.reserve(1) || !track.durations.reserve(1) || !track.shifts.reserve(1) ||
        !track.keys.reserve(1) || (new_chunk && !track.chunks.reserve(1))) {
        track.malformed = true;
        return kWriterNoMemory;
    }
    const uint64_t place = offset;
    uint32_t written = 0;
    const int result = write_units(track, data, size, &written);
    if (result != 0) return result;

    if (at > track.duration) track.duration = at;
    const int64_t asked = at;
    if (!first) {
        // A duration less than 0.1 ms off the last one is the last one, as Android's, so that the table stays short.
        if (track.last_ticks != 0 && ticks != track.last_ticks) {
            const int64_t scale = track.timescale;
            const int64_t delta = ((track.last_ticks - ticks) * kSecond + scale / 2) / scale;
            if (delta > -100 && delta < 100) {
                ticks = track.last_ticks;
                at += delta;
            }
        }
        add_run(track.durations, static_cast<uint32_t>(ticks));
        track.last_ticks = ticks;
        track.last_duration = at - track.last;
    }
    track.last = at;
    track.last_asked = asked;
    if (first || shift_ticks < track.least_shift_ticks) {
        track.least_shift = shift;
        track.least_shift_ticks = shift_ticks;
    }
    if (first || shift_ticks > track.most_shift_ticks) track.most_shift_ticks = shift_ticks;
    add_run(track.shifts, static_cast<uint32_t>(static_cast<int32_t>(shift_ticks)));
    track.sizes.add(written);
    if (key && track.video()) track.keys.add(static_cast<uint32_t>(track.sizes.count));
    if (new_chunk) track.chunks.add(Chunk{place, 1});
    else track.chunks.items[track.chunks.count - 1].samples++;
    chunk_track = index;
    return 0;
}

namespace {

void matrix(Boxes &out, int degrees) {
    const uint32_t one = 0x10000, minus = 0xffff0000;
    const uint32_t a = degrees == 0 ? one : degrees == 180 ? minus : 0;
    const uint32_t b = degrees == 90 ? one : degrees == 270 ? minus : 0;
    const uint32_t c = degrees == 90 ? minus : degrees == 270 ? one : 0;
    const uint32_t rows[9] = {a, b, 0, c, a, 0, 0, 0, 0x40000000};
    for (const uint32_t value : rows) out.u32(value);
}

/// An MPEG-4 descriptor's tag and the size of what follows, in one to four bytes of seven bits.
void descriptor(Boxes &out, uint8_t tag, size_t size) {
    out.u8(tag);
    int more = 0;
    for (size_t rest = size >> 7; rest > 0; rest >>= 7) more++;
    for (; more > 0; more--) out.u8(0x80 | (static_cast<uint32_t>(size >> (7 * more)) & 0x7f));
    out.u8(static_cast<uint32_t>(size & 0x7f));
}

size_t descriptor_size(size_t size) {
    size_t bytes = 2;
    for (size_t rest = size >> 7; rest > 0; rest >>= 7) bytes++;
    return bytes + size;
}

void audio_entry(Boxes &out, const Track &track) {
    const size_t entry = out.begin("mp4a");
    out.zeros(6);
    out.u16(1);  // the data reference
    out.zeros(8);
    out.u16(static_cast<uint32_t>(track.format.channels));
    out.u16(16);  // bits a sample
    out.zeros(4);
    out.u32(track.format.sample_rate > UINT16_MAX ? 0 : static_cast<uint32_t>(track.format.sample_rate) << 16);
    const size_t esds = out.begin_full("esds", 0);
    const size_t specific = descriptor_size(track.config.count), decoder = descriptor_size(13 + specific);
    descriptor(out, 3, 3 + decoder + descriptor_size(1));  // ES_Descriptor
    out.zeros(3);
    descriptor(out, 4, 13 + specific);  // DecoderConfigDescriptor
    out.u8(0x40);                       // MPEG-4 audio
    out.u8(0x15);                       // an audio stream
    out.u8(0);
    out.u16(0x300);  // the decoder's buffer, as Android says it
    out.u32(static_cast<uint32_t>(track.format.max_bitrate));
    out.u32(static_cast<uint32_t>(track.format.bitrate));
    descriptor(out, 5, track.config.count);  // DecoderSpecificInfo
    out.put(track.config.items, track.config.count);
    descriptor(out, 6, 1);  // SLConfigDescriptor: MP4's
    out.u8(2);
    out.end(esds);
    out.end(entry);
}

/// MediaFormat's colours as ISO/IEC 23001-8's in a colr box of type nclx.
void colors(Boxes &out, const WriterTrack &format) {
    if (format.color_standard == 0 && format.color_range == 0 && format.color_transfer == 0) return;
    uint32_t primaries = 2, coefficients = 2;  // unspecified
    switch (format.color_standard) {
        case 1: primaries = 1, coefficients = 1; break;  // BT.709
        case 2: primaries = 5, coefficients = 6; break;  // BT.601, 625 lines
        case 4: primaries = 6, coefficients = 6; break;  // BT.601, 525 lines
        case 6: primaries = 9, coefficients = 9; break;  // BT.2020
        default: break;
    }
    const int32_t asked = format.color_transfer;
    const uint32_t transfer = asked == 1 ? 8 : asked == 3 ? 1 : asked == 6 ? 16 : asked == 7 ? 18 : 2;
    const size_t box = out.begin("colr");
    out.name("nclx");
    out.u16(primaries);
    out.u16(transfer);
    out.u16(coefficients);
    out.u8(format.color_range == 1 ? 0x80 : 0);
    out.end(box);
}

void video_entry(Boxes &out, const Track &track) {
    const bool hevc = track.format.kind == WriterTrack::kHevc;
    const size_t entry = out.begin(hevc ? "hvc1" : "avc1");
    out.zeros(6);
    out.u16(1);  // the data reference
    out.zeros(16);
    out.u16(static_cast<uint32_t>(track.format.width));
    out.u16(static_cast<uint32_t>(track.format.height));
    out.u32(0x480000);  // 72 dots an inch, both ways
    out.u32(0x480000);
    out.zeros(4);
    out.u16(1);  // a frame a sample
    out.zeros(32);
    out.u16(24);  // the depth
    out.u16(0xffff);
    const size_t config = out.begin(hevc ? "hvcC" : "avcC");
    out.put(track.config.items, track.config.count);
    out.end(config);
    if (track.format.sar_width > 0 && track.format.sar_height > 0) {
        const size_t aspect = out.begin("pasp");
        out.u32(static_cast<uint32_t>(track.format.sar_width));
        out.u32(static_cast<uint32_t>(track.format.sar_height));
        out.end(aspect);
    }
    colors(out, track.format);
    out.end(entry);
}

}  // namespace

void Writer::sample_tables(Boxes &out, const Track &track) {
    const size_t box = out.begin("stbl");
    const bool empty = track.sizes.count == 0 || track.malformed;
    if (!empty) {
        size_t table = out.begin_full("stsd", 0);
        out.u32(1);
        if (track.video()) video_entry(out, track);
        else audio_entry(out, track);
        out.end(table);

        // The last sample takes the time to the end of the stream where the app gave it, else its predecessor's.
        const uint32_t last = track.end_time >= 0 ? clamp32(ticks_of(track.end_time, track.timescale))
                              : track.durations.count > 0 ? track.durations.items[track.durations.count - 1].value
                                                          : 0;
        const bool joins = track.durations.count > 0 && track.durations.items[track.durations.count - 1].value == last;
        table = out.begin_full("stts", 0);
        out.u32(static_cast<uint32_t>(track.durations.count + (joins ? 0 : 1)));
        for (size_t at = 0; at < track.durations.count; at++) {
            out.u32(track.durations.items[at].count + (joins && at + 1 == track.durations.count ? 1 : 0));
            out.u32(track.durations.items[at].value);
        }
        if (!joins) out.u32(1), out.u32(last);
        out.end(table);

        if (track.video() && track.reordered()) {
            table = out.begin_full("ctts", 0);
            // The first sample has an entry of its own, as Android's.
            const bool more = track.shifts.items[0].count > 1;
            out.u32(static_cast<uint32_t>(track.shifts.count + (more ? 1 : 0)));
            for (size_t at = 0; at < track.shifts.count; at++) {
                const uint32_t shift =
                    clamp32(static_cast<int32_t>(track.shifts.items[at].value) - track.least_shift_ticks);
                const bool split = at == 0 && more;
                if (split) out.u32(1), out.u32(shift);
                out.u32(track.shifts.items[at].count - (split ? 1 : 0));
                out.u32(shift);
            }
            out.end(table);
        }
        if (track.video()) {
            table = out.begin_full("stss", 0);
            out.u32(static_cast<uint32_t>(track.keys.count));
            for (size_t at = 0; at < track.keys.count; at++) out.u32(track.keys.items[at]);
            out.end(table);
        }

        table = out.begin_full("stsz", 0);
        out.u32(0);  // a size for each sample
        out.u32(static_cast<uint32_t>(track.sizes.count));
        for (size_t at = 0; at < track.sizes.count; at++) out.u32(track.sizes.items[at]);
        out.end(table);

        table = out.begin_full("stsc", 0);
        const size_t count_at = out.bytes.count;
        uint32_t runs = 0;
        out.u32(0);
        for (size_t at = 0; at < track.chunks.count; at++) {
            if (at > 0 && track.chunks.items[at].samples == track.chunks.items[at - 1].samples) continue;
            out.u32(static_cast<uint32_t>(at + 1));
            out.u32(track.chunks.items[at].samples);
            out.u32(1);
            runs++;
        }
        for (size_t byte = 0; byte < 4 && !out.failed; byte++) {
            out.bytes.items[count_at + byte] = static_cast<uint8_t>(runs >> (24 - 8 * byte));
        }
        out.end(table);

        const bool wide = track.chunks.items[track.chunks.count - 1].offset > UINT32_MAX;
        table = out.begin_full(wide ? "co64" : "stco", 0);
        out.u32(static_cast<uint32_t>(track.chunks.count));
        for (size_t at = 0; at < track.chunks.count; at++) {
            if (wide) out.u64(track.chunks.items[at].offset);
            else out.u32(static_cast<uint32_t>(track.chunks.items[at].offset));
        }
        out.end(table);
    }
    out.end(box);
}

/// The edit list of a track that starts `late` after the movie, as MPEG4Writer's writeEdtsBox: the frames' order moved
/// the media of a track by its own shift, and that of the movie by `ahead`, the largest of them.
void Writer::edit_list(Boxes &out, const Track &track, int64_t late, int64_t ahead) {
    struct Edit {
        int64_t length, media;
    } entries[2];
    size_t count = 0;
    const bool reordered = track.video() && track.reordered();
    const int64_t length = ticks_of(track.duration, kWriterMovieTimescale);
    if (late > 0) {
        const int64_t wait = late + (reordered ? track.least_shift : 0);
        const int64_t ticks = wait < 0 ? -ticks_of(-wait, kWriterMovieTimescale)
                                       : ticks_of(wait, kWriterMovieTimescale);
        if (ticks > 0 || ahead == 0) {
            entries[count++] = {ticks, -1};  // nothing
            entries[count++] = {length, 0};
        } else if (ticks < 0) {
            entries[count++] = {length, -ticks};  // in the movie's ticks, as Android writes it
        }
    } else if (reordered) {
        entries[count++] = {length, ticks_of(ahead, track.timescale)};
    } else if (track.lead > 0) {  // what plays before 0 is left out
        entries[count++] = {length - ticks_of(track.lead, kWriterMovieTimescale),
                            ticks_of(track.lead, track.timescale)};
    }
    if (count == 0) return;
    const size_t edits = out.begin("edts"), list = out.begin_full("elst", 0);
    out.u32(static_cast<uint32_t>(count));
    for (size_t at = 0; at < count; at++) {
        out.u32(clamp32(entries[at].length));
        out.u32(entries[at].media < 0 ? UINT32_MAX : clamp32(entries[at].media));
        out.u32(0x10000);
    }
    out.end(list);
    out.end(edits);
}

void Writer::track_box(Boxes &out, const Track &track, uint32_t id, int64_t movie_start, int64_t ahead, uint32_t now) {
    const bool empty = track.sizes.count == 0;
    const int64_t late = empty ? 0 : track.start - movie_start;
    const int64_t duration = track.duration + late;  // Android counts the wait in, also in the media's
    const size_t box = out.begin("trak");
    const size_t header = out.begin_full("tkhd", 7);  // enabled, in the movie, in the preview
    out.u32(now);
    out.u32(now);
    out.u32(id);
    out.u32(0);
    out.u32(clamp32(ticks_of(duration, kWriterMovieTimescale)));
    out.zeros(12);
    out.u16(track.video() ? 0 : 0x100);  // the volume
    out.u16(0);
    matrix(out, track.video() ? rotation : 0);
    const bool display = track.format.display_width > 0 && track.format.display_height > 0;
    out.u32(track.video() ? static_cast<uint32_t>(display ? track.format.display_width : track.format.width) << 16 : 0);
    out.u32(track.video() ? static_cast<uint32_t>(display ? track.format.display_height : track.format.height) << 16
                          : 0);
    out.end(header);

    if (!empty) edit_list(out, track, late, ahead);

    const size_t media = out.begin("mdia");
    const int64_t length = ticks_of(duration, track.timescale);
    const bool wide = length > UINT32_MAX;
    const size_t media_header = out.begin_full("mdhd", wide ? 1u << 24 : 0);
    if (wide) out.u64(now), out.u64(now);
    else out.u32(now), out.u32(now);
    out.u32(track.timescale);
    if (wide) out.u64(static_cast<uint64_t>(length));
    else out.u32(static_cast<uint32_t>(length));
    const char *language = track.format.language;
    out.u16(strnlen(language, 4) == 3 ? static_cast<uint32_t>((language[0] & 0x1f) << 10 | (language[1] & 0x1f) << 5 |
                                                              (language[2] & 0x1f))
                                      : 0);
    out.u16(0);
    out.end(media_header);
    const size_t handler = out.begin_full("hdlr", 0);
    out.u32(0);
    out.name(track.video() ? "vide" : "soun");
    out.zeros(12);
    const char *name = track.video() ? "VideoHandle" : "SoundHandle";
    out.put(name, strlen(name) + 1);
    out.end(handler);
    const size_t information = out.begin("minf");
    const size_t kind = out.begin_full(track.video() ? "vmhd" : "smhd", track.video() ? 1 : 0);
    out.zeros(track.video() ? 8 : 4);
    out.end(kind);
    const size_t data = out.begin("dinf"), references = out.begin_full("dref", 0);
    out.u32(1);
    out.end(out.begin_full("url ", 1));  // in this file
    out.end(references);
    out.end(data);
    sample_tables(out, track);
    out.end(information);
    out.end(media);
    out.end(box);
}

void Writer::movie(Boxes &out) {
    // Seconds since 1904.
    const time_t clock = time(nullptr);
    const uint32_t now = clock < 0 ? 0 : clamp32(static_cast<int64_t>(clock) + 2082844800);
    int64_t start = INT64_MAX, duration = 0, ahead = 0;
    for (size_t at = 0; at < track_count; at++) {
        if (tracks[at].sizes.count > 0 && tracks[at].start < start) start = tracks[at].start;
        if (tracks[at].video() && tracks[at].reordered() && -tracks[at].least_shift > ahead) {
            ahead = -tracks[at].least_shift;
        }
    }
    for (size_t at = 0; at < track_count; at++) {
        const int64_t late = tracks[at].sizes.count > 0 ? tracks[at].start - start : 0;
        if (tracks[at].duration + late > duration) duration = tracks[at].duration + late;
    }
    const size_t box = out.begin("moov");
    const size_t header = out.begin_full("mvhd", 0);
    out.u32(now);
    out.u32(now);
    out.u32(kWriterMovieTimescale);
    out.u32(clamp32(ticks_of(duration, kWriterMovieTimescale)));
    out.u32(0x10000);  // the rate
    out.u16(0x100);    // the volume
    out.zeros(10);
    matrix(out, 0);
    out.zeros(24);
    out.u32(static_cast<uint32_t>(track_count + 1));  // the next track's ID
    out.end(header);
    if (has_location) {
        const size_t user = out.begin("udta"), place = out.begin("\xa9xyz");
        char text[24];
        const int size = snprintf(text, sizeof text, "%c%02d.%04d%c%03d.%04d/", latitude < 0 ? '-' : '+',
                                  abs(latitude) / 10000, abs(latitude) % 10000, longitude < 0 ? '-' : '+',
                                  abs(longitude) / 10000, abs(longitude) % 10000);
        out.u16(static_cast<uint32_t>(size));
        out.u16(0x15c7);  // English
        out.put(text, static_cast<size_t>(size));
        out.end(place);
        out.end(user);
    }
    for (size_t at = 0; at < track_count; at++) {
        track_box(out, tracks[at], static_cast<uint32_t>(at + 1), start, ahead, now);
    }
    out.end(box);
}

/// The end of the file with the lock held: 0, or the first error.
int Writer::finish() {
    if (error != 0) return error;
    int result = 0;
    for (size_t at = 0; at < track_count; at++) {
        Track &track = tracks[at];
        if (track.sizes.count > 0) {
            track.duration += track.end_time >= 0 ? track.end_time : track.last_duration;
            if (track.config.count == 0) track.malformed = true;  // no decoder could read it
        }
        if (track.malformed) result = kWriterMalformed;
    }
    const uint64_t size = offset - mdat;
    uint8_t wide[8];
    for (int byte = 0; byte < 8; byte++) wide[byte] = static_cast<uint8_t>(size >> (56 - 8 * byte));
    if (put(mdat + 8, wide, sizeof wide) != 0) return error;
    Boxes out;
    movie(out);
    const int written = out.failed ? kWriterNoMemory : append(out.bytes.items, out.bytes.count);
    out.bytes.clear();
    if (written != 0) return written;
    // What a longer file had behind it goes.
    if (ftruncate(fd, static_cast<off_t>(offset)) != 0 && errno != EINVAL) return kWriterIo;
    return result;
}

Writer *writer_make(int fd, bool three_gpp, int *error) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) {
        *error = kWriterInvalid;
        return nullptr;
    }
    auto *writer = static_cast<Writer *>(calloc(1, sizeof(Writer)));
    const int own = writer == nullptr ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (own < 0) {
        free(writer);
        *error = kWriterNoMemory;
        return nullptr;
    }
    pthread_mutex_init(&writer->mutex, nullptr);
    writer->fd = own;
    writer->three_gpp = three_gpp;
    writer->state = Writer::kMade;
    writer->chunk_track = SIZE_MAX;
    *error = 0;
    return writer;
}

void writer_free(Writer *writer) {
    if (writer == nullptr) return;
    if (writer->state == Writer::kStarted) writer_stop(writer);
    if (writer->fd >= 0) close(writer->fd);
    for (size_t at = 0; at < writer->track_count; at++) writer->tracks[at].clear();
    pthread_mutex_destroy(&writer->mutex);
    free(writer);
}

int writer_add_track(Writer *writer, const WriterTrack &asked) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kMade) return kWriterState;
    if (writer->track_count == kWriterMaxTracks) return kWriterUnsupported;
    const bool video = asked.kind != WriterTrack::kAac;
    const auto within = [](int32_t value, int32_t most) { return value >= 1 && value <= most; };
    if (video ? !within(asked.width, UINT16_MAX) || !within(asked.height, UINT16_MAX) ||
                    asked.display_width > UINT16_MAX || asked.display_height > UINT16_MAX
              : !within(asked.sample_rate, kMaxScale) || !within(asked.channels, UINT16_MAX)) {
        return kWriterInvalid;
    }
    Track &track = writer->tracks[writer->track_count];
    track = Track{};
    track.format = asked;
    track.format.language[3] = 0;
    track.timescale = video ? 90000 : static_cast<uint32_t>(asked.sample_rate);
    track.last_decoding = track.end_time = -1;
    if (asked.config_size[0] > 0) {
        const int result = read_config(track, asked.config, asked.config_size);
        if (result == kWriterNoMemory) return result;
    }
    track.format.config[0] = track.format.config[1] = nullptr;  // the caller's
    return static_cast<int>(writer->track_count++);
}

int writer_set_orientation(Writer *writer, int degrees) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kMade) return kWriterState;
    if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) return kWriterInvalid;
    writer->rotation = degrees;
    return 0;
}

int writer_set_location(Writer *writer, int latitude, int longitude) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kMade) return kWriterState;
    if (latitude < -900000 || latitude > 900000 || longitude < -1800000 || longitude > 1800000) return kWriterInvalid;
    writer->latitude = latitude;
    writer->longitude = longitude;
    writer->has_location = true;
    return 0;
}

int writer_start(Writer *writer) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kMade) return kWriterState;
    writer->state = Writer::kStopped;  // where one that cannot start ends
    if (writer->track_count == 0) return kWriterState;
    if (lseek(writer->fd, 0, SEEK_SET) != 0) return kWriterIo;  // a pipe
    writer->state = Writer::kStarted;
    Boxes out;
    const size_t type = out.begin("ftyp");
    if (writer->three_gpp) {
        out.name("3gp4");
        out.u32(0);
        out.name("isom");
        out.name("3gp4");
    } else {
        out.name("mp42");
        out.u32(0);
        out.name("isom");
        out.name("mp42");
    }
    out.end(type);
    writer->mdat = out.bytes.count;
    out.u32(1);  // the size is the 64-bit one behind the name
    out.name("mdat");
    out.u64(0);
    if (out.failed) writer->error = kWriterNoMemory;
    const int result = out.failed ? kWriterNoMemory : writer->append(out.bytes.items, out.bytes.count);
    out.bytes.clear();
    return result;
}

int writer_write(Writer *writer, size_t index, const void *data, size_t size, int64_t time_us, uint32_t flags) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kStarted) return kWriterState;
    if (index >= writer->track_count || (data == nullptr && size > 0) || size > 1u << 30 || time_us > kMaxTime ||
        time_us < -kMaxTime) {
        return kWriterInvalid;
    }
    if (writer->error != 0) return writer->error;
    Track &track = writer->tracks[index];
    if (track.malformed || track.ended) return kWriterState;  // Android's track no longer takes any
    const auto *bytes = static_cast<const uint8_t *>(data);
    if (size == 0) {
        if ((flags & kUnitEnd) != 0) {
            track.ended = true;
            const int64_t rest = time_us + track.lead - track.start - track.last_asked;
            if (time_us > 0 && track.sizes.count > 0 && rest >= 0) track.end_time = rest;
        }
        return 0;
    }
    if ((flags & kUnitConfig) != 0) {
        if (track.config.count > 0 && track.sizes.count > 0) return 0;  // the first one stays
        const uint8_t *const parts[2] = {bytes, nullptr};
        const size_t sizes[2] = {size, 0};
        const int result = read_config(track, parts, sizes);
        if (result != 0) track.malformed = true;
        return result == kWriterMalformed ? 0 : result;
    }
    if ((flags & kUnitMuxerData) != 0) return 0;  // Exif, which only a picture's file has
    const bool key = (flags & kUnitKey) != 0;
    if (track.video() && track.keys.count == 0 && !key) return 0;  // nothing could decode it
    return writer->sample(index, bytes, size, time_us, key);
}

int writer_stop(Writer *writer) {
    const Lock hold(&writer->mutex);
    if (writer->state != Writer::kStarted) return kWriterState;
    writer->state = Writer::kStopped;
    const int result = writer->finish();
    const int closed = close(writer->fd);
    writer->fd = -1;
    return result != 0 ? result : closed != 0 ? kWriterIo : 0;
}

}  // namespace minato::mp4_writer
