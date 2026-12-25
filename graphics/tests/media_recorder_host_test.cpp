// media-recorder-host-test: MediaRecorder's path between the microphone and libmediandk
// (framework/native/android_runtime/media_recorder_bridge.cpp) built for the Mac with a fake encoder, muxer and
// microphone, so that the sanitizers see its thread and who frees what, and so that the microphone fails when asked,
// which media-recorder-test, guest code on real ones, can do neither of:
// - a recording's units reach the file, the encoder's configuration first and its last unit too, and the file ends;
// - a stop before the microphone gave anything fails, as Android's for a tap too short;
// - a microphone that fails in the middle: the stop answers its error, and the file has what came before, ended;
// - a stop and a release at the same time, with other calls between them: one ends the recording, and the ports'
//   context goes once, after everything that uses it; a release behind a limit; a start that the microphone refuses;
// - a file of a limited size stays within it, the units that the encoder still has at the limit included.
// Each failure prints its check and exits 1; the last line is "done".
#include "media_recorder_bridge.h"

#include <errno.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "APKRuntime/media_codec.h"

#define CHECK(condition)                                            \
    do {                                                            \
        if (!(condition)) {                                         \
            printf("failed: %s (line %d)\n", #condition, __LINE__); \
            exit(1);                                                \
        }                                                           \
    } while (0)

namespace recorder = android::media_recorder;

struct AMediaFormat {};

/// An encoder that gives its configuration, then a unit for each input, and an empty one at the end.
struct AMediaCodec {
    struct Unit {
        std::vector<uint8_t> bytes;
        uint32_t flags;
    };
    std::mutex mutex;
    std::deque<Unit> units;
    Unit given;
    uint8_t input[4096];
};

struct AMediaMuxer {};

namespace {

std::atomic<int> codecs{0}, muxers{0}, contexts{0};

/// What reached the last file.
struct File {
    std::vector<uint32_t> flags;
    size_t bytes = 0;
    int ends = 0;  // AMediaMuxer_stop
} file;

std::atomic<bool> given_all{false};  // the last microphone's chunks are with the encoder

/// The ports' context: a microphone that gives `chunks` of `frames`, then `last` for ever.
struct Microphone {
    int chunks = 0;
    long last = 0;
    int refuse = 0;
    std::atomic<int> *limits = nullptr;
    std::vector<int16_t> room = std::vector<int16_t>(16, 7);  // memory that a call after the end would find freed
    bool opened = false;
    Microphone() { contexts++; }
    ~Microphone() { contexts--; }
};

int open_input(void *context, uint32_t, uint32_t) {
    auto &microphone = *static_cast<Microphone *>(context);
    microphone.opened = microphone.refuse == 0;
    return microphone.refuse;
}

long read_input(void *context, int16_t *pcm, uint32_t frames) {
    auto &microphone = *static_cast<Microphone *>(context);
    CHECK(microphone.opened);
    usleep(200);
    if (microphone.chunks == 0) {
        given_all = true;
        return microphone.last;
    }
    microphone.chunks--;
    for (uint32_t frame = 0; frame < frames; frame++) pcm[frame] = microphone.room[frame % microphone.room.size()];
    return frames;
}

void close_input(void *context) {
    auto &microphone = *static_cast<Microphone *>(context);
    microphone.opened = false;
    microphone.room.assign(16, 0);
}

void info(void *context, int what, int) {
    auto &microphone = *static_cast<Microphone *>(context);
    CHECK(microphone.room.size() == 16);
    const bool limit = what == recorder::kMaxDurationReached || what == recorder::kMaxFileSizeReached;
    if (limit && microphone.limits != nullptr) (*microphone.limits)++;
}

void done(void *context) {
    CHECK(!static_cast<Microphone *>(context)->opened);
    delete static_cast<Microphone *>(context);
}

int64_t record(Microphone *microphone, uint64_t max_ms = 0, uint64_t max_bytes = 0) {
    given_all = false;
    file = File{};
    recorder::Format format;
    format.rate = 44100;
    format.channels = 1;
    format.max_ms = max_ms;
    format.max_bytes = max_bytes;
    return recorder::open(recorder::Ports{open_input, read_input, close_input, info, done, microphone}, 1, format);
}

Microphone *microphone(int chunks, long last = 0) {
    auto *made = new Microphone;
    made->chunks = chunks;
    made->last = last;
    return made;
}

void wait_for_all() {
    for (int wait = 0; !given_all && wait < 50'000; wait++) usleep(100);
    CHECK(given_all);
}

void nothing_left() { CHECK(codecs == 0 && muxers == 0 && contexts == 0); }

void a_recording() {
    const int64_t handle = record(microphone(5));
    CHECK(handle > 0);
    CHECK(recorder::max_amplitude(handle) == 0);
    wait_for_all();
    CHECK(recorder::stop(handle) == 0);
    // 5 chunks of 20 ms: a configuration and a unit each; the empty unit of the end is none.
    CHECK(file.flags.size() == 6 && file.flags[0] == AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG && file.ends == 1);
    CHECK(file.bytes == 2 + 5 * 882 * sizeof(int16_t));
    CHECK(recorder::stop(handle) == -EBADF && recorder::pause(handle, true) == -EBADF);
    recorder::release(handle);
    nothing_left();
    printf("a recording: fine\n");
}

void no_sound() {
    const int64_t handle = record(microphone(0));
    CHECK(handle > 0);
    wait_for_all();
    CHECK(recorder::stop(handle) == -ENODATA);
    nothing_left();
    printf("no sound: fine\n");
}

void a_microphone_that_fails() {
    int64_t handle = record(microphone(5, -EIO));
    CHECK(handle > 0);
    wait_for_all();
    CHECK(recorder::stop(handle) == -EIO);
    CHECK(file.flags.size() == 6 && file.ends == 1);  // all that came before it, and the file's end
    handle = record(microphone(0, -EIO));
    wait_for_all();
    CHECK(recorder::stop(handle) == -EIO);
    auto *refused = microphone(5);
    refused->refuse = -EACCES;
    CHECK(record(refused) == -EACCES);
    nothing_left();
    printf("a microphone that fails: fine\n");
}

void ends_at_the_same_time() {
    int stopped = 0;
    for (int round = 0; round < 300; round++) {
        const int64_t handle = record(microphone(1'000'000));
        CHECK(handle > 0);
        std::atomic<int> ready{0};
        const auto together = [&ready] {
            for (ready++; ready < 3;) {}
        };
        int answer = 1;
        std::thread stop([&] {
            together();
            answer = recorder::stop(handle);
        });
        std::thread others([&] {
            together();
            for (int count = 0; count < 20; count++) {
                recorder::pause(handle, count % 2 == 0);
                recorder::max_amplitude(handle);
            }
        });
        together();
        if (round % 2 == 0) usleep(static_cast<useconds_t>(round));
        recorder::release(handle);
        stop.join();
        others.join();
        CHECK(answer == 0 || answer == -EBADF || answer == -ENODATA);
        if (answer != -EBADF) stopped++;
        nothing_left();
    }
    printf("a stop and a release at the same time: fine\n");
    fprintf(stderr, "the stop was first %d times of 300\n", stopped);
}

void a_release_behind_a_limit() {
    std::atomic<int> limits{0};
    auto *endless = microphone(1'000'000);
    endless->limits = &limits;
    const int64_t handle = record(endless, 100);
    for (int wait = 0; limits == 0 && wait < 5000; wait++) usleep(1000);
    CHECK(limits == 1);
    recorder::release(handle);
    nothing_left();
    printf("a release behind a limit: fine\n");
}

void a_file_of_a_limited_size() {
    std::atomic<int> limits{0};
    auto *endless = microphone(1'000'000);
    endless->limits = &limits;
    const int64_t handle = record(endless, 0, 20'000);
    for (int wait = 0; limits == 0 && wait < 5000; wait++) usleep(1000);
    CHECK(limits == 1);
    CHECK(recorder::stop(handle) == 0);
    const size_t with_boxes = file.bytes + 1024;
    CHECK(with_boxes < 20'000 && with_boxes > 20'000 - 2 * 882 * sizeof(int16_t));
    nothing_left();
    printf("a file of a limited size: fine\n");
}

}  // namespace

extern "C" {


AMediaFormat *AMediaFormat_new() { return new AMediaFormat; }
media_status_t AMediaFormat_delete(AMediaFormat *format) {
    delete format;
    return AMEDIA_OK;
}
void AMediaFormat_setInt32(AMediaFormat *, const char *, int32_t) {}
void AMediaFormat_setString(AMediaFormat *, const char *, const char *) {}
const char *AMEDIAFORMAT_KEY_MIME = "mime";
const char *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate";
const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char *AMEDIAFORMAT_KEY_BIT_RATE = "bitrate";

AMediaCodec *AMediaCodec_createEncoderByType(const char *) {
    codecs++;
    return new AMediaCodec;
}
media_status_t AMediaCodec_configure(AMediaCodec *, const AMediaFormat *, ANativeWindow *, AMediaCrypto *, uint32_t) {
    return AMEDIA_OK;
}
media_status_t AMediaCodec_start(AMediaCodec *codec) {
    codec->units.push_back({{0x12, 0x08}, AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG});
    return AMEDIA_OK;
}
media_status_t AMediaCodec_delete(AMediaCodec *codec) {
    codecs--;
    delete codec;
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueInputBuffer(AMediaCodec *, int64_t) { return 0; }
uint8_t *AMediaCodec_getInputBuffer(AMediaCodec *codec, size_t, size_t *size) {
    *size = sizeof codec->input;
    return codec->input;
}
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *codec, size_t, off_t, size_t size, uint64_t, uint32_t flags) {
    const std::lock_guard hold(codec->mutex);
    codec->units.push_back({std::vector<uint8_t>(codec->input, codec->input + size), flags});
    return AMEDIA_OK;
}
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *codec, AMediaCodecBufferInfo *buffer, int64_t) {
    const std::lock_guard hold(codec->mutex);
    if (codec->units.empty()) return AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    codec->given = std::move(codec->units.front());
    codec->units.pop_front();
    *buffer = {0, static_cast<int32_t>(codec->given.bytes.size()), 0, codec->given.flags};
    return 0;
}
uint8_t *AMediaCodec_getOutputBuffer(AMediaCodec *codec, size_t, size_t *size) {
    *size = codec->given.bytes.size();
    return codec->given.bytes.data();
}
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *, size_t, bool) { return AMEDIA_OK; }

AMediaMuxer *AMediaMuxer_new(int, OutputFormat) {
    muxers++;
    return new AMediaMuxer;
}
void *minato_host_library(void) { return RTLD_DEFAULT; }  // the bridge's dlopen: this program's functions
AMediaMuxer *minato_AMediaMuxer_newThreeGpp(int fd) { return AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_THREE_GPP); }
media_status_t AMediaMuxer_delete(AMediaMuxer *muxer) {
    muxers--;
    delete muxer;
    return AMEDIA_OK;
}
ssize_t AMediaMuxer_addTrack(AMediaMuxer *, const AMediaFormat *) { return 0; }
media_status_t AMediaMuxer_start(AMediaMuxer *) { return AMEDIA_OK; }
media_status_t AMediaMuxer_stop(AMediaMuxer *) {
    file.ends++;
    return AMEDIA_OK;
}
media_status_t AMediaMuxer_writeSampleData(AMediaMuxer *, size_t, const uint8_t *, const AMediaCodecBufferInfo *unit) {
    file.flags.push_back(unit->flags);
    file.bytes += static_cast<size_t>(unit->size);
    return AMEDIA_OK;
}

}  // extern "C"

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    a_recording();
    no_sound();
    a_microphone_that_fails();
    ends_at_the_same_time();
    a_release_behind_a_limit();
    a_file_of_a_limited_size();
    printf("done\n");
    return 0;
}
