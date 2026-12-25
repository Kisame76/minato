// The writer of libmediandk's AMediaMuxer (runtime/android/mp4_writer.cpp) on the host: its files read back with
// libmediandk's parser (mp4_extractor.h), a stream with frames out of order among them, MPEG4Writer's rules for what
// becomes a sample and when, offsets past 4 GiB, a file that takes no more bytes, and units of random bytes. The
// writer's source is included, for a file that is long without its bytes. With --write <path> it leaves the first
// test's file there, for another reader.
#include "mp4_writer.cpp"

#include "mp4_extractor.h"

#include "check.h"

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {

using namespace minato::mp4_writer;
using namespace minato::mp4;
using Data = std::vector<uint8_t>;

const std::string kAssets = std::string(APKRT_SOURCE_DIR) + "/fixtures/apps/media-codec-test/assets/";
const Data kSps{0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x1e, 0xd9}, kPps{0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80};
const Data kAacConfig{0x11, 0x90};  // AAC LC, 48 kHz, stereo
// An encoder's parameter sets for 320x180: Main profile, level 2, 8 bits of 4:2:0.
const Data kHevcVps{0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00,
                    0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x3c, 0x15, 0xc0, 0x90};
const Data kHevcSps{0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00,
                    0x03, 0x00, 0x3c, 0xa0, 0x0a, 0x08, 0x0c, 0x1f, 0x3e, 0x20, 0x57, 0xb9, 0x16, 0x54, 0x40};
const Data kHevcPps{0x44, 0x01, 0xc0, 0x2c, 0xbd, 0x14, 0xd9};

Data file_bytes(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return Data(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A temporary file without a name.
struct File {
    int fd = -1;
    File() {
        std::string path = std::string(getenv("TMPDIR") != nullptr ? getenv("TMPDIR") : "/tmp") + "/mp4-writer-XXXXXX";
        fd = mkstemp(path.data());
        CHECK(fd >= 0);
        unlink(path.c_str());
    }
    ~File() { close(fd); }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    uint64_t size() const {
        struct stat status {};
        fstat(fd, &status);
        return static_cast<uint64_t>(status.st_size);
    }
};

ssize_t read_fd(void *context, uint64_t offset, void *data, size_t size) {
    return pread(static_cast<const File *>(context)->fd, data, size, static_cast<off_t>(offset));
}

Source source_of(File &file) { return Source{&file, read_fd, file.size()}; }

WriterTrack video_track(const Data &sps = kSps, const Data &pps = kPps) {
    WriterTrack track{};
    track.kind = WriterTrack::kAvc;
    track.width = 320, track.height = 180;
    track.config[0] = sps.data(), track.config_size[0] = sps.size();
    track.config[1] = pps.data(), track.config_size[1] = pps.size();
    return track;
}

WriterTrack audio_track() {
    WriterTrack track{};
    track.kind = WriterTrack::kAac;
    track.sample_rate = 48000, track.channels = 2, track.bitrate = 128000;
    track.config[0] = kAacConfig.data(), track.config_size[0] = kAacConfig.size();
    return track;
}

Writer *make(File &file, bool three_gpp = false) {
    int error = 1;
    Writer *writer = writer_make(file.fd, three_gpp, &error);
    CHECK(writer != nullptr && error == 0);
    return writer;
}

int put(Writer *writer, size_t track, const Data &unit, int64_t time, uint32_t flags = 0) {
    return writer_write(writer, track, unit.data(), unit.size(), time, flags);
}

Data nal(uint8_t type, uint8_t fill, size_t size) {
    Data out{0, 0, 0, 1, type};
    out.insert(out.end(), size, fill);
    return out;
}
const Data kKey = nal(0x65, 7, 50), kOther = nal(0x41, 9, 20);

Data read_unit(File &file, const minato::mp4::Track &track, size_t index) {
    const long size = output_size(track, index);
    Data out(size > 0 ? static_cast<size_t>(size) : 0);
    CHECK(read_sample(source_of(file), track, index, out.data(), out.size()) == size);
    return out;
}

Data all_bytes(File &file) {
    Data bytes(file.size());
    CHECK(pread(file.fd, bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size()));
    return bytes;
}

// The file's edit lists, a track's entries as "duration@media time", in the movie's and the track's ticks.
std::string edits(File &file) {
    const Data all = all_bytes(file);
    const std::string name = "elst";
    const auto word = [&](size_t at) {
        return static_cast<uint32_t>(all[at]) << 24 | static_cast<uint32_t>(all[at + 1]) << 16 |
               static_cast<uint32_t>(all[at + 2]) << 8 | all[at + 3];
    };
    std::string out;
    for (auto found = all.begin(); (found = std::search(found, all.end(), name.begin(), name.end())) != all.end();) {
        const auto at = static_cast<size_t>(found - all.begin());
        out += out.empty() ? "" : " | ";
        for (size_t entry = 0; entry < word(at + 8); entry++) {
            out += (entry > 0 ? " " : "") + std::to_string(word(at + 12 + 12 * entry)) + "@" +
                   std::to_string(static_cast<int32_t>(word(at + 16 + 12 * entry)));
        }
        found += 4;
    }
    return out;
}

// The samples' times in µs, with a * after a sync sample's.
std::string times(const minato::mp4::Track &track) {
    std::string out;
    for (size_t index = 0; index < track.samples.count(); index++) {
        Sample sample{};
        CHECK(track.samples.at(index, &sample) == 0);
        out += (index > 0 ? " " : "") + std::to_string(sample_time_us(track, sample)) +
               (track.samples.is_sync(index) ? "*" : "");
    }
    return out;
}

// The real stream: H.264 with B-frames, its units as an app has them (offset, size, time in µs, key).
struct Unit {
    Data bytes;
    int64_t time;
    bool key;
};
std::vector<Unit> stream() {
    const Data all = file_bytes(kAssets + "main.h264");
    std::ifstream index(kAssets + "main.idx");
    std::vector<Unit> units;
    long offset, size, time;
    int key;
    while (index >> offset >> size >> time >> key) {
        units.push_back({Data(all.begin() + offset, all.begin() + offset + size), time, key != 0});
    }
    return units;
}

Data without_start_codes(const Data &unit) {
    Data out;
    const uint8_t *bytes = nullptr;
    size_t size = 0;
    for (size_t at = 0; next_nal(unit.data(), unit.size(), &at, &bytes, &size);) {
        out.insert(out.end(), bytes, bytes + size);
    }
    return out;
}

// The stream and 100 ms later 48 kHz audio, given in turns by time; the audio's units have their number in them.
void write_stream(File &file, const std::vector<Unit> &units) {
    Writer *writer = make(file);
    WriterTrack video = video_track(units[0].bytes, {});  // the first unit has the parameter sets
    video.color_standard = 1, video.color_range = 2, video.color_transfer = 3;
    video.sar_width = 4, video.sar_height = 3;
    CHECK(writer_add_track(writer, video) == 0);
    CHECK(writer_add_track(writer, audio_track()) == 1);
    CHECK(writer_set_orientation(writer, 90) == 0 && writer_set_location(writer, 525200, -134050) == 0);
    CHECK(writer_start(writer) == 0);
    size_t sound = 0;
    for (size_t index = 0; index < units.size(); index++) {
        CHECK(put(writer, 0, units[index].bytes, units[index].time, units[index].key ? kUnitKey : 0) == 0);
        for (; static_cast<int64_t>(sound) * 1024 * 1000000 / 48000 < static_cast<int64_t>(index) * 33333; sound++) {
            const auto time = 100000 + static_cast<int64_t>(sound) * 1024 * 1000000 / 48000;
            CHECK(put(writer, 1, Data(20 + sound % 7, static_cast<uint8_t>(sound)), time, kUnitKey) == 0);
        }
    }
    CHECK(writer_stop(writer) == 0 && writer_stop(writer) == kWriterState);
    writer_free(writer);
}

TEST(a_stream_with_frames_out_of_order_and_audio_reads_back) {
    const std::vector<Unit> units = stream();
    CHECK(units.size() > 10);
    if (units.size() <= 10) return;
    File file;
    write_stream(file, units);
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 2);
    if (tracks.size() != 2) return;
    const minato::mp4::Track &video = tracks[0], &audio = tracks[1];
    CHECK(std::string(video.mime) == "video/avc" && video.width == 320 && video.height == 180);
    CHECK(video.rotation == 90 && audio.rotation == 0 && video.nal_length_size == 4);
    const ColorKeys colors = color_keys(video);
    CHECK(colors.standard == 1 && colors.range == 2 && colors.transfer == 3);
    CHECK(video.has_sar && video.sar_width == 4 && video.sar_height == 3);
    CHECK(video.samples.count() == units.size());
    bool reordered = false;
    for (size_t index = 0; index < std::min(units.size(), video.samples.count()); index++) {
        Sample sample{};
        CHECK(video.samples.at(index, &sample) == 0);
        CHECK(std::abs(sample_time_us(video, sample) - units[index].time) < 100);
        CHECK(video.samples.is_sync(index) == units[index].key);
        reordered |= index > 0 && units[index].time < units[index - 1].time;
        // The units' start codes have four bytes or three, the reader's four: compare without them.
        CHECK(without_start_codes(read_unit(file, video, index)) == without_start_codes(units[index].bytes));
    }
    CHECK(reordered);
    CHECK(std::string(audio.mime) == "audio/mp4a-latm" && audio.sample_rate == 48000 && audio.channels == 2);
    CHECK(Data(audio.csd0.data, audio.csd0.data + audio.csd0.size) == kAacConfig && audio.avg_bitrate == 128000);
    CHECK(audio.samples.count() > 10);
    for (size_t index = 0; index < audio.samples.count(); index++) {
        Sample sample{};
        CHECK(audio.samples.at(index, &sample) == 0 && sample.duration == 1024);
        const auto time = 100000 + static_cast<int64_t>(index) * 1024 * 1000000 / 48000;
        CHECK(std::abs(sample_time_us(audio, sample) - time) < 100);
        CHECK(read_unit(file, audio, index) == Data(20 + index % 7, static_cast<uint8_t>(index)));
    }
    // The audio's edits: 0.1 s of nothing, then its 46 units of 1024, without the wait.
    CHECK(edits(file).ends_with("| 1000@-1 9813@0"));
    const Data all = all_bytes(file);
    const std::string place = "+52.5200-013.4050/";
    CHECK(std::search(all.begin(), all.end(), place.begin(), place.end()) != all.end());
    CHECK(std::string(all.begin() + 4, all.begin() + 12) == "ftypmp42");
}

TEST(samples_follow_androids_rules) {
    File file;
    CHECK(ftruncate(file.fd, 1 << 20) == 0);  // a longer file before
    Writer *writer = make(file, true);
    CHECK(writer_start(writer) == kWriterState);  // no track, and the writer is done
    writer_free(writer);
    writer = make(file, true);
    WriterTrack late = video_track();
    late.config_size[0] = late.config_size[1] = 0;  // its parameter sets come as a unit
    CHECK(writer_add_track(writer, late) == 0 && writer_add_track(writer, audio_track()) == 1);
    CHECK(writer_add_track(writer, audio_track()) == 2);  // never gets a unit
    CHECK(put(writer, 0, kKey, 0, kUnitKey) == kWriterState);
    CHECK(writer_start(writer) == 0 && writer_start(writer) == kWriterState);
    CHECK(writer_add_track(writer, late) == kWriterState && writer_set_orientation(writer, 90) == kWriterState);
    Data sets = kSps;
    sets.insert(sets.end(), kPps.begin(), kPps.end());
    CHECK(put(writer, 0, sets, 0, kUnitConfig) == 0);
    CHECK(put(writer, 0, kOther, 0) == 0);  // before the first key frame: left out
    CHECK(put(writer, 0, kKey, 1000000, kUnitKey) == 0);
    CHECK(put(writer, 0, kOther, 1040000) == 0 && put(writer, 0, Data{}, 1050000) == 0);
    CHECK(put(writer, 0, kKey, 1080000, kUnitKey) == 0 && put(writer, 0, kOther, 1080000) == 0);  // one time twice
    CHECK(put(writer, 0, Data{}, 1180000, kUnitEnd) == 0 && put(writer, 0, kOther, 1200000) == kWriterState);
    CHECK(put(writer, 1, Data(9, 1), -20000) == 0 && put(writer, 1, Data(9, 2), 0) == 0);
    CHECK(put(writer, 1, Data(9, 3), 20000) == 0);
    CHECK(put(writer, 3, kKey, 0) == kWriterInvalid);
    CHECK(writer_stop(writer) == 0);
    writer_free(writer);
    CHECK(file.size() < 4096);
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 2);
    if (tracks.size() != 2) return;
    CHECK(times(tracks[0]) == "1000000* 1040000 1080000* 1080000");
    CHECK(tracks[0].duration_us == 1180000);
    // The time below 0 plays before the start of the movie.
    CHECK(times(tracks[1]) == "-20000* 0* 20000*");
    // The video waits 1 s for the audio's start, less the 0.1 ms that its two frames of one time decode apart, as in
    // Android's file.
    CHECK(edits(file) == "9999@-1 1800@0 | 400@960");
}

TEST(a_bad_track_is_told_at_stop_and_the_others_stay) {
    File file;
    Writer *writer = make(file);
    WriterTrack bare = audio_track();
    bare.config_size[0] = 0;
    CHECK(writer_add_track(writer, video_track()) == 0 && writer_add_track(writer, audio_track()) == 1);
    CHECK(writer_add_track(writer, bare) == 2);
    CHECK(writer_start(writer) == 0);
    CHECK(put(writer, 0, kKey, 0, kUnitKey) == 0);
    CHECK(put(writer, 1, Data(9, 1), 40000) == 0 && put(writer, 1, Data(9, 1), 20000) == 0);
    CHECK(put(writer, 1, Data(9, 1), 60000) == kWriterState);
    CHECK(put(writer, 2, Data(9, 1), 0) == 0);  // no configuration ever comes
    CHECK(writer_stop(writer) == kWriterMalformed);
    writer_free(writer);
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 1 && times(tracks[0]) == "0*");
}

// The body of the file's first box of a name; none for no such box.
Data box_body(File &file, const std::string &name) {
    const Data all = all_bytes(file);
    const auto at = std::search(all.begin(), all.end(), name.begin(), name.end());
    if (at == all.end() || at - all.begin() < 4) return {};
    const auto start = static_cast<size_t>(at - all.begin()) - 4;
    const size_t size = static_cast<size_t>(all[start]) << 24 | static_cast<size_t>(all[start + 1]) << 16 |
                        static_cast<size_t>(all[start + 2]) << 8 | all[start + 3];
    CHECK(size >= 8 && start + size <= all.size());
    return Data(all.begin() + static_cast<long>(start) + 8, all.begin() + static_cast<long>(start + size));
}

Data after_start_codes(const std::vector<Data> &units) {
    Data out;
    for (const Data &unit : units) {
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), unit.begin(), unit.end());
    }
    return out;
}

WriterTrack hevc_track(const Data &config) {
    WriterTrack track{};
    track.kind = WriterTrack::kHevc;
    track.width = 320, track.height = 180;
    track.config[0] = config.data(), track.config_size[0] = config.size();
    return track;
}

TEST(hevc_gets_an_hvcc_of_its_parameter_sets) {
    // The header as Android writes it: the VPS's profile and level, 4:2:0, 8 bits, sizes of four bytes, three arrays.
    Data expected{1, 0x01, 0x60, 0, 0, 0, 0xb0, 0, 0, 0, 0, 0, 0x3c, 0xf0, 0, 0xfc, 0xfd, 0xf8, 0xf8, 0, 0, 3, 3};
    for (const Data *set : {&kHevcVps, &kHevcSps, &kHevcPps}) {
        expected.insert(expected.end(), {static_cast<uint8_t>(0x80 | (*set)[0] >> 1), 0, 1, 0,
                                         static_cast<uint8_t>(set->size())});
        expected.insert(expected.end(), set->begin(), set->end());
    }
    const Data sets = after_start_codes({kHevcVps, kHevcSps, kHevcPps});
    const Data key = after_start_codes({{0x26, 1, 7, 7, 7}}), other = after_start_codes({{0x02, 1, 9, 9}});
    for (const bool late : {false, true}) {  // in the format, or as a unit in another order
        File file;
        Writer *writer = make(file);
        CHECK(writer_add_track(writer, hevc_track(late ? Data{} : sets)) == 0 && writer_start(writer) == 0);
        if (late) CHECK(put(writer, 0, after_start_codes({kHevcPps, kHevcSps, kHevcVps}), 0, kUnitConfig) == 0);
        CHECK(put(writer, 0, key, 0, kUnitKey) == 0 && put(writer, 0, other, 80000) == 0);
        CHECK(put(writer, 0, other, 40000) == 0 && writer_stop(writer) == 0);
        writer_free(writer);
        CHECK(box_body(file, "hvcC") == expected);
        Tracks tracks;
        CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 1);
        const minato::mp4::Track &track = tracks[0];
        CHECK(std::string(track.mime) == "video/hevc" && times(track) == "0* 80000 40000");
        CHECK(Data(track.csd0.data, track.csd0.data + track.csd0.size) == sets);
        CHECK(read_unit(file, track, 0) == key && read_unit(file, track, 2) == other);
    }
    // Each set is needed, whole, and nothing but sets and SEI may be there.
    const Data cut(kHevcVps.begin(), kHevcVps.begin() + 12), short_sps(kHevcSps.begin(), kHevcSps.begin() + 19);
    for (const std::vector<Data> &bad : std::vector<std::vector<Data>>{{kHevcSps, kHevcPps},
                                                                        {kHevcVps, kHevcPps},
                                                                        {kHevcVps, kHevcSps},
                                                                        {cut, kHevcSps, kHevcPps},
                                                                        {kHevcVps, short_sps, kHevcPps},
                                                                        {kHevcVps, kHevcSps, kHevcPps, {0x26, 1}},
                                                                        {kHevcVps, kHevcSps, kHevcPps, {}, {0x40}}}) {
        File file;
        Writer *writer = make(file);
        CHECK(writer_add_track(writer, hevc_track(after_start_codes(bad))) == 0 && writer_start(writer) == 0);
        CHECK(put(writer, 0, key, 0, kUnitKey) == 0 && writer_stop(writer) == kWriterMalformed);
        writer_free(writer);
    }
}

TEST(what_is_no_track_or_descriptor_is_refused) {
    File file;
    int error = 0;
    CHECK(writer_make(-1, false, &error) == nullptr && error == kWriterInvalid);
    const int readable = open("/dev/null", O_RDONLY);
    CHECK(writer_make(readable, false, &error) == nullptr && error == kWriterInvalid);
    close(readable);
    int pipes[2];
    CHECK(pipe(pipes) == 0);
    Writer *writer = writer_make(pipes[1], false, &error);
    CHECK(writer != nullptr && writer_add_track(writer, audio_track()) == 0 && writer_start(writer) == kWriterIo);
    CHECK(writer_stop(writer) == kWriterState);
    writer_free(writer);
    close(pipes[0]);
    close(pipes[1]);
    writer = make(file);
    WriterTrack track = video_track();
    track.width = 0;
    CHECK(writer_add_track(writer, track) == kWriterInvalid);
    track = audio_track();
    track.sample_rate = INT32_MAX;
    CHECK(writer_add_track(writer, track) == kWriterInvalid);
    CHECK(writer_set_orientation(writer, 45) == kWriterInvalid);
    CHECK(writer_set_location(writer, 900001, 0) == kWriterInvalid);
    for (size_t index = 0; index < kWriterMaxTracks; index++) {
        CHECK(writer_add_track(writer, audio_track()) == static_cast<int>(index));
    }
    CHECK(writer_add_track(writer, audio_track()) == kWriterUnsupported);
    CHECK(writer_start(writer) == 0);
    CHECK(put(writer, 0, Data(9, 1), INT64_MAX) == kWriterInvalid);
    CHECK(put(writer, 0, Data(9, 1), INT64_MIN) == kWriterInvalid);
    writer_free(writer);  // stops it
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 0);
}

// A long recording: its tables have no room of their own kept in the file, as the moov is written behind the samples.
TEST(ten_minutes_of_sound_keep_every_unit) {
    File file;
    Writer *writer = make(file);
    WriterTrack track = audio_track();
    track.sample_rate = 44100, track.channels = 1;
    CHECK(writer_add_track(writer, track) == 0 && writer_start(writer) == 0);
    constexpr size_t kUnits = 600 * 44100 / 1024;
    const auto unit = [](size_t index) { return Data(180 + index % 40, static_cast<uint8_t>(index)); };
    for (size_t index = 0; index < kUnits; index++) {
        CHECK(put(writer, 0, unit(index), static_cast<int64_t>(index) * 1024 * 1000000 / 44100, kUnitKey) == 0);
    }
    CHECK(writer_stop(writer) == 0);
    writer_free(writer);
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 1);
    if (tracks.size() != 1) return;
    CHECK(tracks[0].samples.count() == kUnits && std::llabs(tracks[0].duration_us - 600000000) < 30000);
    size_t wrong = 0;
    for (size_t index = 0; index < kUnits; index++) wrong += read_unit(file, tracks[0], index) != unit(index);
    CHECK(wrong == 0);
}

TEST(offsets_pass_4_gib) {
    File file;
    Writer *writer = make(file);
    CHECK(writer_add_track(writer, audio_track()) == 0 && writer_add_track(writer, video_track()) == 1);
    CHECK(writer_start(writer) == 0);
    CHECK(put(writer, 0, Data(9, 1), 0) == 0 && put(writer, 1, kKey, 0, kUnitKey) == 0);
    writer->offset = (5ull << 30) + 3;  // a hole in the file
    writer->chunk_track = SIZE_MAX;
    CHECK(put(writer, 0, Data(9, 2), 21333) == 0);
    CHECK(writer_stop(writer) == 0);
    writer_free(writer);
    CHECK(file.size() > 5ull << 30);
    Tracks tracks;
    CHECK(parse(source_of(file), &tracks) == 0 && tracks.size() == 2);
    if (tracks.size() != 2) return;
    CHECK(tracks[0].samples.chunk_bytes == 8 && tracks[1].samples.chunk_bytes == 4);
    CHECK(read_unit(file, tracks[0], 0) == Data(9, 1) && read_unit(file, tracks[0], 1) == Data(9, 2));
}

TEST(a_file_that_takes_no_more_answers_an_error_until_the_stop) {
    File file;
    Writer *writer = make(file);
    CHECK(writer_add_track(writer, audio_track()) == 0 && writer_start(writer) == 0);
    struct rlimit before {};
    getrlimit(RLIMIT_FSIZE, &before);
    const struct rlimit small { 4096, before.rlim_max };
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &small) == 0);
    int answer = 0, count = 0;
    while (answer == 0 && count < 100) answer = put(writer, 0, Data(100, 1), 21333 * count++);
    CHECK(answer == kWriterIo && count > 30);
    CHECK(put(writer, 0, Data(1, 1), 21333 * count) == kWriterIo);
    CHECK(writer_stop(writer) == kWriterIo);
    setrlimit(RLIMIT_FSIZE, &before);
    signal(SIGXFSZ, SIG_DFL);
    writer_free(writer);
}

TEST(random_units_never_leave_a_file_the_reader_refuses) {
    std::mt19937 random(15);
    const auto below = [&](uint32_t end) { return static_cast<uint32_t>(random() % end); };
    for (int round = 0; round < 300; round++) {
        File file;
        Writer *writer = make(file);
        Data sets = after_start_codes({kHevcVps, kHevcSps, kHevcPps});  // of every second file, some bytes changed
        for (uint32_t change = below(4); change > 0; change--) {
            sets[below(static_cast<uint32_t>(sets.size()))] = static_cast<uint8_t>(below(4) == 0 ? below(256) : 0);
        }
        CHECK(writer_add_track(writer, round % 2 == 0 ? video_track() : hevc_track(sets)) == 0);
        CHECK(writer_add_track(writer, audio_track()) == 1 && writer_start(writer) == 0);
        for (int unit = 0; unit < 40; unit++) {
            Data bytes(below(60));  // mostly zeros and ones: start codes everywhere
            for (uint8_t &byte : bytes) byte = static_cast<uint8_t>(below(8) == 0 ? below(256) : below(3) / 2);
            const int64_t time = below(10) == 0 ? static_cast<int64_t>(random()) * (below(2) == 0 ? 1 : -1000)
                                                : unit * 20000 + static_cast<int64_t>(below(50000));
            put(writer, below(2), bytes, time, below(20) == 0 ? below(32) : below(2));
        }
        const int stopped = writer_stop(writer);
        CHECK(stopped == 0 || stopped == kWriterMalformed);
        writer_free(writer);
        Tracks tracks;
        CHECK(parse(source_of(file), &tracks) == 0);
        for (const minato::mp4::Track &track : tracks) {
            for (size_t index = 0; index < track.samples.count(); index++) {
                Sample sample{};
                CHECK(track.samples.at(index, &sample) == 0 && sample.offset + sample.size <= file.size());
            }
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
    if (argc == 3 && std::strcmp(argv[1], "--write") == 0) {
        File file;
        write_stream(file, stream());
        std::ofstream out(argv[2], std::ios::binary);
        Data bytes(file.size());
        const bool read = pread(file.fd, bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size());
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return read && out.good() ? 0 : 1;
    }
    return apk::testing::run_all();
}
