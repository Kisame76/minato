// media-recorder-host-test: MediaRecorder's path between the microphone and libmediandk
// (framework/native/android_runtime/media_recorder_bridge.cpp) built for the Mac with a fake encoder, muxer and
// microphone, so that the sanitizers see its thread and who frees what, and so that the microphone fails when asked,
// which media-recorder-test, guest code on real ones, can do neither of:
// - a recording's units reach the file, the encoder's configuration first and its last unit too, and the file ends;
// - a stop before the microphone gave anything or before a picture fails, as Android's for a tap too short;
// - a microphone that fails in the middle: the stop answers its error, and the file has what came before, ended, and
//   the pictures of the whole recording;
// - a stop and a release at the same time, with other calls between them: one ends the recording, and the ports'
//   context goes once, after everything that uses it; a release behind a limit; a start that the microphone refuses;
// - a file of a limited size stays within it, the units that the encoder still has at the limit included.
// Each failure prints its check and exits 1; the last line is "done".
#include "media_recorder_bridge.h"

#include <android/native_window.h>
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
struct ANativeWindow {};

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

struct AMediaMuxer {
    ssize_t tracks = 0;
};

namespace {

std::atomic<int> codecs{0}, muxers{0}, contexts{0}, windows{0};
AMediaCodec *video = nullptr;  // the last encoder with an input surface

/// What reached the last file.
struct File {
    std::mutex mutex;
    std::vector<uint32_t> flags;
    size_t bytes = 0, pictures = 0;  // units of the first track, with its configuration
    int ends = 0;                    // AMediaMuxer_stop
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

int64_t record(Microphone *microphone, uint64_t max_ms = 0, bool pictures = false, uint64_t max_bytes = 0) {
    given_all = false;
    file.flags.clear();
    file.bytes = file.pictures = 0;
    file.ends = 0;
    recorder::Format format;
    format.audio.rate = 44100;
    format.audio.channels = 1;
    format.max_ms = max_ms;
    format.max_bytes = max_bytes;
    if (pictures) {
        format.video.width = 320;
        format.video.height = 240;
        format.video.frame_rate = 30;
        format.video.bitrate = 192000;
    }
    const recorder::Ports ports{open_input, read_input, close_input, info, done, microphone};
    const int64_t handle = recorder::prepare(ports, 1, format);
    CHECK(handle > 0);
    const int answer = recorder::start(handle);
    return answer == 0 ? handle : answer;
}

/// A picture that the video encoder has turned into a unit.
void draw() {
    const std::lock_guard hold(video->mutex);
    video->units.push_back({{1, 2, 3}, AMEDIACODEC_BUFFER_FLAG_KEY_FRAME});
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

void nothing_left() { CHECK(codecs == 0 && muxers == 0 && contexts == 0 && windows == 0); }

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

void sound_and_pictures() {
    int64_t handle = record(microphone(5, -EIO), 0, true);
    CHECK(handle > 0);
    for (int picture = 0; picture < 10; picture++) {
        draw();
        usleep(500);
    }
    wait_for_all();
    CHECK(recorder::stop(handle) == -EIO);
    CHECK(file.flags.size() == 6 + 11 && file.pictures == 11 && file.ends == 1);
    handle = record(microphone(1'000'000), 0, true);
    usleep(5'000);
    CHECK(recorder::stop(handle) == -ENODATA && file.pictures == 1 && file.ends == 1);
    nothing_left();
    printf("sound and pictures: fine\n");
}

void ends_at_the_same_time() {
    int stopped = 0;
    for (int round = 0; round < 300; round++) {
        const int64_t handle = record(microphone(1'000'000), 0, round % 3 == 0);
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
    const int64_t handle = record(endless, 0, false, 20'000);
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
void AMediaFormat_setInt64(AMediaFormat *, const char *, int64_t) {}
void AMediaFormat_setFloat(AMediaFormat *, const char *, float) {}
void AMediaFormat_setString(AMediaFormat *, const char *, const char *) {}
const char *AMEDIAFORMAT_KEY_MIME = "mime";
const char *AMEDIAFORMAT_KEY_SAMPLE_RATE = "sample-rate";
const char *AMEDIAFORMAT_KEY_CHANNEL_COUNT = "channel-count";
const char *AMEDIAFORMAT_KEY_BIT_RATE = "bitrate";
const char *AMEDIAFORMAT_KEY_WIDTH = "width";
const char *AMEDIAFORMAT_KEY_HEIGHT = "height";
const char *AMEDIAFORMAT_KEY_COLOR_FORMAT = "color-format";
const char *AMEDIAFORMAT_KEY_FRAME_RATE = "frame-rate";
const char *AMEDIAFORMAT_KEY_I_FRAME_INTERVAL = "i-frame-interval";
const char *AMEDIAFORMAT_KEY_CAPTURE_RATE = "capture-rate";
const char *AMEDIAFORMAT_KEY_PROFILE = "profile";
const char *AMEDIAFORMAT_KEY_LEVEL = "level";

void ANativeWindow_acquire(ANativeWindow *) {}
void ANativeWindow_release(ANativeWindow *window) {
    windows--;
    delete window;
}
media_status_t AMediaCodec_createInputSurface(AMediaCodec *codec, ANativeWindow **window) {
    windows++;
    video = codec;
    *window = new ANativeWindow;
    return AMEDIA_OK;
}
media_status_t AMediaCodec_setInputSurface(AMediaCodec *, ANativeWindow *) { return AMEDIA_OK; }
media_status_t AMediaCodec_setParameters(AMediaCodec *, const AMediaFormat *) { return AMEDIA_OK; }
media_status_t AMediaCodec_signalEndOfInputStream(AMediaCodec *codec) {
    const std::lock_guard hold(codec->mutex);
    codec->units.push_back({{}, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM});
    return AMEDIA_OK;
}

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
ssize_t AMediaCodec_dequeueOutputBuffer(AMediaCodec *codec, AMediaCodecBufferInfo *buffer, int64_t wait) {
    if (wait != 0) usleep(100);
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
ssize_t AMediaMuxer_addTrack(AMediaMuxer *muxer, const AMediaFormat *) { return muxer->tracks++; }
media_status_t AMediaMuxer_setOrientationHint(AMediaMuxer *, int) { return AMEDIA_OK; }
media_status_t AMediaMuxer_setLocation(AMediaMuxer *, float, float) { return AMEDIA_OK; }
media_status_t AMediaMuxer_start(AMediaMuxer *) { return AMEDIA_OK; }
media_status_t AMediaMuxer_stop(AMediaMuxer *) {
    file.ends++;
    return AMEDIA_OK;
}
media_status_t AMediaMuxer_writeSampleData(AMediaMuxer *muxer, size_t track, const uint8_t *,
                                           const AMediaCodecBufferInfo *unit) {
    const std::lock_guard hold(file.mutex);
    if (muxer->tracks == 2 && track == 0) file.pictures++;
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
    sound_and_pictures();
    ends_at_the_same_time();
    a_release_behind_a_limit();
    a_file_of_a_limited_size();
    printf("done\n");
    return 0;
}
