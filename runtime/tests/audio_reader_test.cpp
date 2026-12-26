// The FLAC, WAV and MPEG audio readers of libmediandk's AMediaExtractor (runtime/android/audio_reader.cpp), on the
// host. What Android answers for whole and broken files is media-extractor-audio-test's part; here are the parts of the
// FLAC format its file has not, from frames this test writes by RFC 9639, seeks to every place, and each file with
// every byte changed and cut at every length: never a crash, a read past a buffer (ASan) or a sample without end.
#include "audio_reader.h"

#include "check.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace audio = minato::audio;
using Bytes = std::vector<uint8_t>;
using Sound = std::vector<int64_t>;  // one channel

Bytes file_bytes(const std::string& name) {
    std::ifstream in(std::string(AUDIO_DIR) + "/" + name, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

ssize_t read_memory(void* context, uint64_t offset, void* data, size_t size) {
    const auto* bytes = static_cast<const Bytes*>(context);
    if (offset >= bytes->size()) return -1;  // as a MediaDataSource answers past its end
    const size_t got = std::min<uint64_t>(size, bytes->size() - offset);
    std::memcpy(data, bytes->data() + offset, got);
    return static_cast<ssize_t>(got);
}

struct Opened {
    Bytes bytes;
    audio::Reader* reader = nullptr;
    int answer = 0;

    explicit Opened(Bytes file, bool sized = true) : bytes(std::move(file)) {
        const uint64_t length = sized ? bytes.size() : static_cast<uint64_t>(INT64_MAX);
        answer = audio::open(minato::mp4::Source{&bytes, read_memory, length}, sized, &reader);
    }
    ~Opened() { audio::close(reader); }
    Opened(const Opened&) = delete;
    Opened& operator=(const Opened&) = delete;
};

struct Read {
    int64_t time_us;
    Bytes data;
};

std::vector<Read> samples(audio::Reader* reader, size_t most = 100000) {
    std::vector<Read> out;
    audio::Sample sample{};
    while (out.size() < most && audio::next(reader, &sample) == 0) {
        out.push_back(Read{sample.time_us, Bytes(sample.data, sample.data + sample.size)});
    }
    return out;
}

Bytes joined(const std::vector<Read>& reads) {
    Bytes out;
    for (const Read& read : reads) out.insert(out.end(), read.data.begin(), read.data.end());
    return out;
}

// Bits, the high one first.
struct Writer {
    Bytes out;
    unsigned used = 0;  // of the last byte

    void put(uint64_t value, unsigned bits) {
        while (bits-- > 0) {
            if (used == 0) out.push_back(0);
            const uint64_t bit = bits < 64 ? value >> bits & 1 : 0;
            out.back() = static_cast<uint8_t>(out.back() | bit << (7 - used));
            used = (used + 1) % 8;
        }
    }
};

unsigned checksum(const Bytes& bytes, unsigned width, unsigned polynomial) {
    unsigned sum = 0;
    for (const uint8_t byte : bytes) {
        for (int bit = 7; bit >= 0; bit--) {
            const bool top = (sum >> (width - 1) & 1) != (byte >> bit & 1u);
            sum = (sum << 1 & ((1u << width) - 1)) ^ (top ? polynomial : 0);
        }
    }
    return sum;
}

// How a channel is written.
struct Coding {
    unsigned type = 1;              // the subframe's: 0 constant, 1 verbatim, 8 to 12 fixed, 32 and up linear
    std::vector<int> weights = {};  // of a linear one, of 1 more than its order
    unsigned precision = 15, shift = 0;
    unsigned wasted = 0;
    unsigned method = 0, parts = 0;     // the residual's: 0 with 4-bit parameters, 1 with 5-bit ones; partition order
    unsigned parameter = 3, plain = 0;  // or, with `plain`, bits as they are
};

void put_channel(Writer* to, const Sound& whole, unsigned width, const Coding& coding) {
    Sound sound = whole;
    for (int64_t& sample : sound) sample >>= coding.wasted;
    width -= coding.wasted;
    to->put(coding.type << 1 | (coding.wasted != 0 ? 1 : 0), 8);
    if (coding.wasted != 0) to->put(1, coding.wasted);
    if (coding.type == 0) return to->put(static_cast<uint64_t>(sound[0]), width);
    std::vector<int> weights = coding.weights;
    static const std::vector<int> kFixed[] = {{}, {1}, {2, -1}, {3, -3, 1}, {4, -6, 4, -1}};
    if (coding.type >= 8 && coding.type <= 12) weights = kFixed[coding.type - 8];
    const size_t order = coding.type == 1 ? sound.size() : weights.size();
    for (size_t i = 0; i < order; i++) to->put(static_cast<uint64_t>(sound[i]), width);
    if (coding.type == 1) return;
    if (coding.type >= 32) {
        to->put(coding.precision - 1, 4);
        to->put(coding.shift, 5);
        for (const int weight : weights) to->put(static_cast<uint64_t>(weight), coding.precision);
    }
    to->put(coding.method, 2);
    to->put(coding.parts, 4);
    const size_t each = sound.size() >> coding.parts;
    const unsigned head = coding.method == 0 ? 4 : 5;
    for (size_t i = order; i < sound.size(); i++) {
        if (i == order || i % each == 0) {
            to->put(coding.plain != 0 ? 31 : coding.parameter, head);
            if (coding.plain != 0) to->put(coding.plain, 5);
        }
        int64_t sum = 0;
        for (size_t k = 0; k < order; k++) sum += weights[k] * sound[i - 1 - k];
        const int64_t rest = sound[i] - (sum >> coding.shift);
        if (coding.plain != 0) {
            to->put(static_cast<uint64_t>(rest), coding.plain);
            continue;
        }
        const uint64_t code = rest < 0 ? static_cast<uint64_t>(-rest) * 2 - 1 : static_cast<uint64_t>(rest) * 2;
        to->put(0, static_cast<unsigned>(code >> coding.parameter));
        to->put(1, 1);
        to->put(code, coding.parameter);
    }
}

unsigned bits_code(unsigned bits) { return bits == 8 ? 1 : bits == 16 ? 4 : bits == 24 ? 6 : 7; }

// The frame `number` of `sounds`, a channel each, under 256 samples. `assignment` 8 to 10: the two as Android's
// encoders pair them.
Bytes frame(unsigned number, const std::vector<Sound>& sounds, unsigned bits, unsigned assignment,
            const Coding& coding) {
    Writer to;
    to.put(0xfff8, 16);
    to.put(6, 4);  // the block's size in 8 bits after the number
    to.put(0, 4);  // the stream's rate
    to.put(assignment, 4);
    to.put(bits_code(bits) << 1, 4);
    to.put(number, 8);  // below 128
    to.put(sounds[0].size() - 1, 8);
    to.put(checksum(to.out, 8, 0x07), 8);
    std::vector<Sound> written = sounds;
    for (size_t i = 0; assignment >= 8 && i < sounds[0].size(); i++) {
        const int64_t left = sounds[0][i], right = sounds[1][i];
        written[0][i] = assignment == 8 ? left : assignment == 9 ? left - right : (left + right) >> 1;
        written[1][i] = assignment == 9 ? right : left - right;
    }
    for (size_t channel = 0; channel < written.size(); channel++) {
        const bool side = assignment >= 8 && channel == (assignment == 9 ? 0u : 1u);
        put_channel(&to, written[channel], bits + (side ? 1 : 0), coding);
    }
    to.used = 0;
    to.put(checksum(to.out, 16, 0x8005), 16);
    return to.out;
}

Bytes stream(unsigned block, unsigned rate, unsigned channels, unsigned bits, uint64_t total,
             const std::vector<Bytes>& frames) {
    Writer to;
    for (const char c : {'f', 'L', 'a', 'C'}) to.put(static_cast<uint8_t>(c), 8);
    to.put(0x80000022, 32);
    to.put(block, 16);
    to.put(block, 16);
    to.put(0, 48);
    to.put(rate, 20);
    to.put(channels - 1, 3);
    to.put(bits - 1, 5);
    to.put(total, 36);
    for (int i = 0; i < 16; i++) to.put(0, 8);
    for (const Bytes& bytes : frames) to.out.insert(to.out.end(), bytes.begin(), bytes.end());
    return to.out;
}

// A quiet sound of `bits`, its first samples the loudest there are where `loud`.
Sound sound(size_t size, unsigned bits, unsigned seed, bool loud) {
    Sound out(size);
    int64_t value = 0;
    uint32_t random = seed * 2654435761u + 1;
    for (int64_t& sample : out) {
        random = random * 1664525 + 1013904223;
        value += static_cast<int64_t>(random >> 28) - 7;
        value = std::clamp<int64_t>(value, -100, 100);
        sample = value * 4;
        if (bits == 8) sample /= 4;
    }
    const int64_t top = static_cast<int64_t>(1) << (bits - 1);
    if (loud) {
        out[0] = -top;
        out[1] = top - 1;
    }
    return out;
}

Bytes pcm(const std::vector<Sound>& sounds, unsigned bits, size_t from = 0) {
    Bytes out;
    for (size_t i = from; i < sounds[0].size(); i++) {
        for (const Sound& channel : sounds) {
            const int64_t value = bits == 8 ? channel[i] * 256 : channel[i] >> (bits - 16);
            out.push_back(static_cast<uint8_t>(value));
            out.push_back(static_cast<uint8_t>(value >> 8));
        }
    }
    return out;
}

// Three seconds of 8000 Hz in blocks of 200 samples, 120 frames.
constexpr unsigned kBlock = 200, kRate = 8000;

struct Tone {
    Sound all;
    std::vector<Bytes> frames;

    Tone() {
        all = sound(kBlock * 120u, 16, 5, false);
        for (unsigned i = 0; i < 120; i++) {
            const Sound part(all.begin() + i * kBlock, all.begin() + (i + 1) * kBlock);
            frames.push_back(frame(i, {part}, 16, 0, Coding{.type = 9}));
        }
    }
    Bytes file(uint64_t total = kBlock * 120u) const { return stream(kBlock, kRate, 1, 16, total, frames); }
};

}  // namespace

TEST(a_flac_frame_of_every_kind_gives_its_sound) {
    const Coding codings[] = {
        {.type = 1},
        {.type = 8},
        {.type = 9, .method = 1, .parameter = 9},
        {.type = 10, .parts = 2, .parameter = 0},
        {.type = 11, .parts = 3},
        {.type = 12, .plain = 14},
        {.type = 12, .method = 1, .parts = 1, .plain = 20},
        {.type = 8, .wasted = 2},
        {.type = 1, .wasted = 1},
        {.type = 32, .weights = {63}, .precision = 7, .shift = 6},
        {.type = 35, .weights = {1500, -900, 200, -64}, .precision = 12, .shift = 10, .parts = 2},
        {.type = 63, .weights = std::vector<int>(32, 1), .precision = 2, .shift = 5, .parameter = 6},
    };
    int compared = 0;
    for (const unsigned bits : {8u, 16u, 24u, 32u}) {
        for (const unsigned assignment : {0u, 1u, 7u, 8u, 9u, 10u}) {
            for (const Coding& coding : codings) {
                // The loudest samples only where nothing predicts from them and no code would be long.
                const bool loud = coding.type == 1;
                const unsigned channels = assignment < 8 ? assignment + 1 : 2;
                std::vector<Sound> sounds;
                for (unsigned c = 0; c < channels; c++) sounds.push_back(sound(kBlock, bits, c + 1, loud));
                if (coding.wasted != 0) {
                    for (Sound& channel : sounds) {
                        for (int64_t& sample : channel) sample = sample / 8 * 8;
                    }
                }
                if (bits == 8 && coding.plain == 20) continue;
                const Bytes only = frame(0, sounds, bits, assignment, coding);
                Opened file(stream(kBlock, kRate, channels, bits, kBlock, {only}));
                CHECK(file.reader != nullptr && audio::has_track(file.reader));
                const std::vector<Read> reads = samples(file.reader);
                CHECK(reads.size() == size_t{1});
                CHECK(joined(reads) == pcm(sounds, bits));
                compared++;
            }
        }
    }
    CHECK(compared == 4 * 6 * 12 - 6);
    const Sound constant(kBlock, -3);
    Opened file(stream(kBlock, kRate, 1, 16, kBlock, {frame(0, {constant}, 16, 0, Coding{.type = 0})}));
    CHECK(joined(samples(file.reader)) == pcm({constant}, 16));
}

TEST(a_flac_seek_goes_to_the_very_sample) {
    const Tone tone;
    Opened file(tone.file());
    audio::Sample sample{};
    for (uint64_t number = 0; number < tone.all.size(); number += 37) {
        // The least time of the sample.
        const auto time = static_cast<int64_t>((number * 1000000 + kRate - 1) / kRate);
        CHECK(audio::seek(file.reader, time) == 0);
        CHECK(audio::next(file.reader, &sample) == 0);
        CHECK(sample.time_us == static_cast<int64_t>(number * 1000000 / kRate));
        const size_t end = (number / kBlock + 1) * kBlock;
        const Sound rest(tone.all.begin() + static_cast<ptrdiff_t>(number),
                         tone.all.begin() + static_cast<ptrdiff_t>(end));
        CHECK(Bytes(sample.data, sample.data + sample.size) == pcm({rest}, 16));
        if (end < tone.all.size()) {
            CHECK(audio::next(file.reader, &sample) == 0);
            CHECK(sample.time_us == static_cast<int64_t>(end * 1000000 / kRate));
        }
    }
    CHECK(audio::seek(file.reader, 3000000) != 0);  // the end, past which there is no sample
    CHECK(audio::seek(file.reader, INT64_MAX) != 0);
    CHECK(audio::seek(file.reader, 0) == 0);  // which ends nothing
    CHECK(joined(samples(file.reader)) == pcm({tone.all}, 16));

    Opened uncounted(tone.file(0));
    CHECK(audio::seek(uncounted.reader, 2000000) == 0);
    CHECK(audio::next(uncounted.reader, &sample) == 0);
    CHECK(sample.time_us == int64_t{0});

    Opened unsized(tone.file(), false);
    CHECK(audio::seek(unsized.reader, 1000000) != 0);
    CHECK(samples(unsized.reader).size() == size_t{120});
}

TEST(a_flac_frame_with_a_wrong_checksum_ends_the_reading_for_good) {
    Tone tone;
    tone.frames[60][20] ^= 1;
    Opened file(tone.file());
    CHECK(samples(file.reader).size() == size_t{60});
    CHECK(audio::seek(file.reader, 0) != 0);
    CHECK(samples(file.reader).empty());

    // The last one's leaves the seeks.
    Tone last;
    last.frames[119].back() ^= 1;
    Opened other(last.file());
    CHECK(samples(other.reader).size() == size_t{119});
    CHECK(audio::seek(other.reader, 1000000) == 0);
    CHECK(samples(other.reader).size() == size_t{79});
}

TEST(a_rewound_reader_gives_every_sample_again) {
    const Tone tone;
    Tone broken;
    broken.frames[60][20] ^= 1;  // ends the reading for good
    Opened flac(tone.file()), dead(broken.file()), unsized(tone.file(), false), mp3(file_bytes("tone.mp3"));
    for (const Opened* file : {&flac, &dead, &unsized, &mp3}) {
        const std::vector<Read> whole = samples(file->reader);
        CHECK(whole.size() > size_t{10});
        for (const size_t before : {size_t{0}, size_t{2}, whole.size()}) {
            audio::rewind(file->reader);
            CHECK(samples(file->reader, before).size() == before);
            audio::rewind(file->reader);
            const std::vector<Read> again = samples(file->reader);
            CHECK(joined(again) == joined(whole) && again.size() == whole.size());
            CHECK(!again.empty() && again.back().time_us == whole.back().time_us);
        }
    }
}

// A source that gives at most 1001 bytes a read.
ssize_t read_little(void* context, uint64_t offset, void* data, size_t size) {
    const auto read = [context](uint64_t at, void* to, size_t most) {
        return read_memory(context, at, to, std::min<size_t>(most, 1001));
    };
    return minato::mp4::read_on(read, offset, data, size);
}

TEST(a_source_of_short_reads_gives_the_same_samples) {
    Bytes wav = {'R',  'I', 'F', 'F', 0x64, 0x9c, 0, 0, 'W',  'A',  'V', 'E', 'f', 'm', 't', ' ',
                 16,   0,   0,   0,   1,    0,    1, 0, 0x40, 0x1f, 0,   0,   0x80, 0x3e, 0,  0,
                 2,    0,   16,  0,   'd',  'a',  't', 'a', 0x40, 0x9c, 0,   0};
    for (int i = 0; i < 40000; i++) wav.push_back(static_cast<uint8_t>(i % 251));
    for (Bytes whole : {file_bytes("tone.mp3"), file_bytes("tone.flac"), wav}) {
        const Opened file(whole);
        audio::Reader* reader = nullptr;
        CHECK(audio::open(minato::mp4::Source{&whole, read_little, whole.size()}, true, &reader) == 0);
        CHECK(reader != nullptr);
        const Bytes sound = joined(samples(file.reader));
        CHECK(!sound.empty() && joined(samples(reader)) == sound);
        audio::close(reader);
    }
}

TEST(an_mp3_files_id3_tags_give_its_metadata) {
    using namespace minato::tags;
    const Bytes tone = file_bytes("tone-mono.mp3");
    const auto text = [](const char* bytes, size_t size) { return std::string(bytes, size); };
    // A tag of `version` with `flags`, a size of seven bits a byte and `body`.
    const auto tag = [](char version, char flags, const std::string& body) {
        const auto size = body.size();
        return std::string("ID3") + version + '\0' + flags + '\0' + '\0' + static_cast<char>(size >> 7) +
               static_cast<char>(size & 127) + body;
    };
    const auto check = [&](const std::string& before, const std::string& after, Key key, const std::string& value) {
        Bytes file(before.begin(), before.end());
        file.insert(file.end(), tone.begin(), tone.end());
        file.insert(file.end(), after.begin(), after.end());
        Opened opened(std::move(file));
        CHECK(opened.reader != nullptr && audio::has_track(opened.reader));
        Tags tags;
        audio::read_tags(opened.reader, &tags);
        CHECK(tags.has(key));
        CHECK(std::string(reinterpret_cast<const char*>(tags.values[key].data), tags.values[key].size) == value);
    };
    // Version 2.2, 2.3 in UTF-16 and 2.4 in UTF-8.
    check(tag(2, 0, text("TT2\0\0\3\0Hi", 9)), "", kTitle, "Hi");
    check(tag(3, 0, text("TPE1\0\0\0\7\0\0\1\xff\xfe\xfc\0i\0", 17)), "", kArtist, "\xc3\xbci");
    check(tag(4, 0, text("TALB\0\0\0\4\0\0\3\xc3\xbc!", 14)), "", kAlbum, "\xc3\xbc!");
    // Version 2.3 unsynchronized: the 0 after 0xff goes, and the frame has its size without it.
    check(tag(3, '\x80', text("TIT2\0\0\0\3\0\0\0\xff\0A", 14)), "", kTitle, "\xc3\xbf" "A");
    // A picture, of whatever type.
    check(tag(3, 0, text("APIC\0\0\0\20\0\0\0image/png\0\4\0PIC", 26)), "", kPicture, "PIC");
    // Version 1 at the end, where the start has none.
    std::string last = "TAGOld title";
    last.resize(128);
    check("", last, kTitle, "Old title");
}

// A source made by a rule, which counts its reads and ends after 200000 of them.
struct Counted {
    uint8_t (*byte)(uint64_t offset);
    int reads = 0;
};

ssize_t read_counted(void* context, uint64_t offset, void* data, size_t size) {
    auto* counted = static_cast<Counted*>(context);
    if (++counted->reads > 200000) return 0;
    for (size_t i = 0; i < size; i++) static_cast<uint8_t*>(data)[i] = counted->byte(offset + i);
    return static_cast<ssize_t>(size);
}

TEST(a_file_of_chunks_or_tags_without_end_is_given_up) {
    // A WAV file whose chunks are all empty, then ID3 tags without a frame, one after the other.
    Counted chunks{[](uint64_t offset) -> uint8_t {
        static const uint8_t kHead[12] = {'R', 'I', 'F', 'F', 0xff, 0xff, 0xff, 0xff, 'W', 'A', 'V', 'E'};
        return offset < sizeof kHead ? kHead[offset] : 0;
    }};
    Counted tags{[](uint64_t offset) -> uint8_t {
        static const uint8_t kTag[10] = {'I', 'D', '3', 4};
        return kTag[offset % sizeof kTag];
    }};
    const std::pair<Counted*, int> cases[] = {{&chunks, 66000}, {&tags, 3000}};
    for (const auto& [counted, most] : cases) {
        audio::Reader* reader = nullptr;
        CHECK(audio::open(minato::mp4::Source{counted, read_counted, uint64_t{1} << 32}, true, &reader) == 0);
        CHECK(reader == nullptr);
        CHECK(counted->reads < most);
    }
}

// A frame header of 65535 samples of 8 channels with its right checksum, then 7 channels of one value each and a
// channel of no kind there is: 16 bytes that a decoder makes 458745 samples of before it finds them wrong.
Bytes wrong_frame() {
    Writer to;
    to.put(0xfff8, 16);
    to.put(0x70, 8);  // the block's size in 16 bits after the number, the stream's rate
    to.put(0x78, 8);  // 8 channels of 16 bits
    to.put(1, 8);
    to.put(65534, 16);
    to.put(checksum(to.out, 8, 0x07), 8);
    for (int channel = 0; channel < 7; channel++) to.put(0, 24);
    to.put(0x04, 8);
    return to.out;
}

TEST(a_flac_reader_gives_up_after_many_wrong_frames) {
    const Sound constant(kBlock, 1);
    const std::vector<Sound> sounds(8, constant);
    const Coding same{.type = 0};
    const auto file = [&](int wrong) {
        std::vector<Bytes> frames = {frame(0, sounds, 16, 7, same)};
        frames.insert(frames.end(), static_cast<size_t>(wrong), wrong_frame());
        frames.push_back(frame(1, sounds, 16, 7, same));
        return stream(kBlock, kRate, 8, 16, kBlock * 2, frames);
    };
    Opened few(file(10));
    CHECK(samples(few.reader).size() == size_t{2});
    Opened many(file(100));
    CHECK(samples(many.reader).size() == size_t{1});
    CHECK(audio::seek(many.reader, 0) != 0);  // for good
    Opened sought(file(100));
    CHECK(audio::seek(sought.reader, 30000) != 0);
}

TEST(an_mp3_seek_past_every_time_does_not_overflow) {
    // tone.mp3's first frame with a Xing header of 20 frames in 1 byte: every place is near the start.
    Bytes tone = file_bytes("tone.mp3");
    const uint8_t header[] = {'X', 'i', 'n', 'g', 0, 0, 0, 3, 0, 0, 0, 20, 0, 0, 0, 1};
    std::copy(std::begin(header), std::end(header), tone.begin() + 36);
    Opened file(std::move(tone));
    CHECK(audio::seek(file.reader, INT64_MAX) == 0);
    const std::vector<Read> reads = samples(file.reader);
    CHECK(reads.size() > size_t{2});
    for (const Read& read : reads) CHECK(read.time_us == INT64_MAX);
}

TEST(a_changed_or_cut_file_never_breaks_the_readers) {
    const Tone tone;
    Bytes flac = stream(kBlock, kRate, 1, 16, kBlock * 6, {tone.frames.begin(), tone.frames.begin() + 6});
    Bytes mp3 = file_bytes("tone-mono.mp3");
    CHECK(mp3.size() > 2000);
    mp3.resize(2000);
    const Bytes tag = {'I', 'D', '3', 3, 0, 0x80, 0, 0, 0, 24,   'T', 'I', 'T', '2', 0, 0, 0, 7,
                       0,   0,   0,   'T', 0xff, 0, 0xe0, 'n', 'e', 0,   0,   0,   0,   0, 0, 0};
    mp3.insert(mp3.begin(), tag.begin(), tag.end());
    Bytes wav = {'R',  'I',  'F', 'F', 0x64, 0,    0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
                 16,   0,    0,   0,   1,    0,    2, 0, 0x40, 0x1f, 0, 0,   0,   0x7d, 0,  0,
                 4,    0,    16,  0,   'd',  'a',  't', 'a', 0x40, 0, 0, 0};
    wav.resize(wav.size() + 64, 0x55);
    const auto read_all_of = [](Bytes file, bool sized) {
        Opened opened(std::move(file), sized);
        CHECK(opened.answer == 0);
        if (opened.reader == nullptr) return;
        minato::tags::Tags tags;
        audio::read_tags(opened.reader, &tags);
        if (!audio::has_track(opened.reader)) return;
        for (const int64_t time : {int64_t{-1}, int64_t{0}, int64_t{70000}, INT64_MAX}) {
            if (time >= 0) audio::seek(opened.reader, time);
            CHECK(samples(opened.reader, 5000).size() < 5000);
        }
    };
    for (const Bytes& whole : {flac, mp3, wav}) {
        for (size_t i = 0; i < whole.size(); i++) {
            for (const int change : {0xff, 0x80, 0x01}) {
                Bytes file = whole;
                file[i] = static_cast<uint8_t>(file[i] ^ change);
                read_all_of(std::move(file), i % 2 == 0);
            }
            read_all_of(Bytes(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(i)), i % 2 == 0);
        }
    }
}

int main() { return apk::testing::run_all(); }
