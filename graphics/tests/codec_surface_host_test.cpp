// codec-surface-host-test: libmediandk's codec core (runtime/android/media_codec.cpp) with a video encoder's input
// surface on libnativewindow's buffer queue (native_window.cpp), both built for the Mac with a counted fake
// AHardwareBuffer and a fake host encoder, so that the sanitizers see the thread that feeds the encoder, which
// media-codec-input-surface-test runs as guest code they do not reach:
// - each frame once, in order and at its time, 0 too, with a host that has no room for most of them at first; the end
//   after the frames queued before it; what comes after the end dropped, the producer never waiting;
// - the times: the offset, a frame not later than the one before it dropped, the suspension at once and from a time;
// - a frame repeated ten times and no more; a newer frame in place of the repeats;
// - frames queued before the start; the calls out of order;
// - a persistent surface of two encoders after each other, and its end with its window;
// - a stop and a delete while a producer draws, whose dequeue then answers -ENODEV;
// - the colors by the picture's size, where the format names none.
// At the end no buffer is left. Each failure prints its check and exits 1; the last line is "done".
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <errno.h>
#include <media/NdkMediaCodec.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "APKRuntime/buffer_queue.h"
#include "APKRuntime/guest_interface.h"
#include "vorbis_codec.h"

#define CHECK(condition)                                            \
    do {                                                            \
        if (!(condition)) {                                         \
            printf("failed: %s (line %d)\n", #condition, __LINE__); \
            exit(1);                                                \
        }                                                           \
    } while (0)

struct AHardwareBuffer {
    std::atomic<int32_t> references;
    AHardwareBuffer_Desc description;
    uint64_t id;
};

namespace {

std::atomic<int32_t> live_buffers{0};
std::atomic<uint64_t> next_id{100};

/// The host's encoder: each frame a unit of one byte at its time. `room` frames at once wait for their dequeue.
struct Host {
    struct Unit {
        int64_t time_us;
        uint32_t flags;
    };
    std::mutex mutex;
    std::vector<Unit> frames;  // every ENCODE_BUFFER and the end, taken
    size_t given = 0, room = 4;
    int alive = 0, refused = 0;
    apkrt_video_encoder made{};  // the last CREATE
} host;

int64_t now_ns() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
}

long encoder(uint64_t op, apkrt_video_encoder *call) {
    const std::lock_guard hold(host.mutex);
    switch (op) {
        case APKRT_VIDEO_ENCODER_CREATE:
            host.frames.clear();
            host.given = 0, host.refused = 0;
            host.alive++;
            host.made = *call;
            call->id = 7;
            return 0;
        case APKRT_VIDEO_ENCODER_ENCODE:
        case APKRT_VIDEO_ENCODER_ENCODE_BUFFER: {
            const bool end = op == APKRT_VIDEO_ENCODER_ENCODE;
            CHECK(host.alive > 0 && (end ? call->flags == APKRT_VIDEO_ENCODER_END_OF_STREAM : call->data >= 100));
            if (!end && host.frames.size() - host.given >= host.room) {
                host.refused++;
                return -EAGAIN;
            }
            host.frames.push_back({call->time_us, call->flags});
            return 0;
        }
        case APKRT_VIDEO_ENCODER_DEQUEUE:
            if (host.given == host.frames.size()) return -EAGAIN;
            if (call->size < 1) {
                call->size = 1;
                return -ENOSPC;
            }
            call->size = 1;
            call->time_us = host.frames[host.given].time_us;
            call->flags = host.frames[host.given].flags;
            host.given++;
            return 0;
        case APKRT_VIDEO_ENCODER_SET:
        case APKRT_VIDEO_ENCODER_FLUSH: return 0;
        default: return -EINVAL;
    }
}

}  // namespace

extern "C" {

int AHardwareBuffer_allocate(const AHardwareBuffer_Desc *description, AHardwareBuffer **out) {
    // As graphics/host's hardware_buffer.m, which serves VIDEO_ENCODE for YUV buffers alone.
    if (description->format != AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 &&
        (description->usage & AHARDWAREBUFFER_USAGE_VIDEO_ENCODE) != 0) {
        return -EINVAL;
    }
    *out = new AHardwareBuffer{{1}, *description, next_id++};
    live_buffers++;
    return 0;
}

void AHardwareBuffer_acquire(AHardwareBuffer *buffer) {
    CHECK(buffer->references.fetch_add(1) > 0);
}

void AHardwareBuffer_release(AHardwareBuffer *buffer) {
    const int32_t before = buffer->references.fetch_sub(1);
    CHECK(before > 0);
    if (before != 1) return;
    delete buffer;
    live_buffers--;
}

void AHardwareBuffer_describe(const AHardwareBuffer *buffer, AHardwareBuffer_Desc *description) {
    *description = buffer->description;
}

int AHardwareBuffer_getId(const AHardwareBuffer *buffer, uint64_t *id) {
    *id = buffer->id;
    return 0;
}

int AHardwareBuffer_lock(AHardwareBuffer *, uint64_t, int32_t, const ARect *, void **) {
    return -EINVAL;
}

int AHardwareBuffer_unlock(AHardwareBuffer *, int32_t *) {
    return -EINVAL;
}

int minato_host_syscall(int number, ...) {
    va_list arguments;
    va_start(arguments, number);
    const uint64_t op = va_arg(arguments, uint64_t);
    const uintptr_t argument = va_arg(arguments, uintptr_t);
    va_end(arguments);
    long result = -ENOSYS;
    if (number == APKRT_NR_VIDEO_ENCODER && op == APKRT_VIDEO_ENCODER_DESTROY) {
        const std::lock_guard hold(host.mutex);
        host.alive--;
        result = 0;
    } else if (number == APKRT_NR_VIDEO_ENCODER) {
        result = encoder(op, reinterpret_cast<apkrt_video_encoder *>(argument));
    }
    if (result >= 0) return static_cast<int>(result);
    errno = static_cast<int>(-result);
    return -1;
}

/// The queue's functions are the test's own program's.
void *minato_host_library(void) {
    return RTLD_DEFAULT;
}

/// Darwin's condition variables know no monotonic clock: the wait by what is left until then.
int minato_host_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const timespec *until) {
    const int64_t left = until->tv_sec * INT64_C(1000000000) + until->tv_nsec - now_ns();
    if (left <= 0) return ETIMEDOUT;
    const timespec wait{static_cast<time_t>(left / 1000000000), static_cast<long>(left % 1000000000)};
    return pthread_cond_timedwait_relative_np(cond, mutex, &wait);
}

int __android_log_print(int, const char *, const char *, ...) {
    return 0;
}

// Vorbis, which no encoder has.
apk_vorbis *apk_vorbis_open(const uint8_t *, size_t, const uint8_t *, size_t) { return nullptr; }
void apk_vorbis_close(apk_vorbis *) {}
int apk_vorbis_channels(const apk_vorbis *) { return 0; }
int apk_vorbis_rate(const apk_vorbis *) { return 0; }
int apk_vorbis_block_size(const apk_vorbis *, const uint8_t *, size_t) { return -1; }
int apk_vorbis_decode(apk_vorbis *, const uint8_t *, size_t, int16_t *, size_t) { return -1; }
void apk_vorbis_reset(apk_vorbis *) {}

}  // extern "C"

namespace {

AMediaCodec *configured(int64_t repeat_us = 0, bool suspended = false) {
    AMediaCodec *codec = AMediaCodec_createEncoderByType("video/avc");
    AMediaFormat *format = AMediaFormat_new();
    AMediaFormat_setString(format, "mime", "video/avc");
    AMediaFormat_setInt32(format, "width", 64);
    AMediaFormat_setInt32(format, "height", 48);
    AMediaFormat_setInt32(format, "bitrate", 100000);
    AMediaFormat_setInt32(format, "frame-rate", 30);
    AMediaFormat_setInt32(format, "i-frame-interval", 1);
    AMediaFormat_setInt32(format, "color-format", 0x7f000789);
    if (repeat_us > 0) AMediaFormat_setInt64(format, "repeat-previous-frame-after", repeat_us);
    if (suspended) AMediaFormat_setInt32(format, "create-input-buffers-suspended", 1);
    CHECK(codec != nullptr);
    CHECK(AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK);
    AMediaFormat_delete(format);
    return codec;
}

int draw(ANativeWindow *window, int64_t time_us) {
    AHardwareBuffer *buffer = nullptr;
    int32_t slot = -1;
    const int answer = minato_ANativeWindow_dequeue(window, &buffer, &slot);
    if (answer != 0) return answer;
    AHardwareBuffer_Desc description;
    AHardwareBuffer_describe(buffer, &description);
    CHECK(description.width == 64 && description.height == 48);
    return minato_ANativeWindow_queueAt(window, slot, time_us * 1000);
}

/// The outputs' times until the end or, without one, until none comes for 100 ms.
std::vector<int64_t> drain(AMediaCodec *codec, bool *ended) {
    std::vector<int64_t> times;
    AMediaCodecBufferInfo info;
    *ended = false;
    while (!*ended) {
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 100000);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) continue;
        if (index < 0) break;
        *ended = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        if (!*ended) times.push_back(info.presentationTimeUs);
        CHECK(AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false) == AMEDIA_OK);
    }
    return times;
}

void set(AMediaCodec *codec, const char *key, int32_t value, const char *time_key = nullptr, int64_t time_us = 0) {
    AMediaFormat *format = AMediaFormat_new();
    if (key != nullptr) AMediaFormat_setInt32(format, key, value);
    if (time_key != nullptr) AMediaFormat_setInt64(format, time_key, time_us);
    CHECK(AMediaCodec_setParameters(codec, format) == AMEDIA_OK);
    AMediaFormat_delete(format);
}

/// Waits until the feeder has taken `count` frames, the end among them.
void taken(size_t count) {
    for (int tries = 0; tries < 5000; tries++) {
        {
            const std::lock_guard hold(host.mutex);
            if (host.frames.size() >= count) return;
        }
        usleep(1000);
    }
    printf("failed: %zu frames never came\n", count);
    exit(1);
}

void frames_in_order() {
    AMediaCodec *codec = configured();
    ANativeWindow *window = nullptr;
    CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_OK && window != nullptr);
    CHECK(draw(window, 0) == 0 && draw(window, 1000) == 0);  // before the start
    CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
    std::thread producer([window] {
        for (int64_t frame = 2; frame < 60; frame++) CHECK(draw(window, frame * 1000) == 0);
    });
    usleep(50000);  // the host is full and frames wait
    std::vector<int64_t> all;
    bool ended = false;
    while (all.size() < 60) {
        const std::vector<int64_t> some = drain(codec, &ended);
        CHECK(!some.empty() && !ended);
        all.insert(all.end(), some.begin(), some.end());
    }
    producer.join();
    for (size_t frame = 0; frame < all.size(); frame++) CHECK(all[frame] == static_cast<int64_t>(frame) * 1000);
    CHECK(host.refused > 0);
    CHECK(draw(window, 60000) == 0 && draw(window, 61000) == 0);
    CHECK(AMediaCodec_signalEndOfInputStream(codec) == AMEDIA_OK);
    CHECK(AMediaCodec_signalEndOfInputStream(codec) == AMEDIA_ERROR_INVALID_OPERATION);
    CHECK(drain(codec, &ended) == std::vector<int64_t>({60000, 61000}) && ended);
    for (int64_t frame = 62; frame < 80; frame++) CHECK(draw(window, frame * 1000) == 0);  // never waits
    CHECK(AMediaCodec_stop(codec) == AMEDIA_OK);
    CHECK(draw(window, 90000) == -ENODEV);
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    ANativeWindow_release(window);
    printf("frames in order: fine\n");
}

void times() {
    AMediaCodec *codec = configured(0, true);
    ANativeWindow *window = nullptr;
    bool ended = false;
    CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_OK);
    CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
    CHECK(draw(window, 5000) == 0);
    CHECK(drain(codec, &ended).empty());  // created suspended
    set(codec, "drop-input-frames", 0);
    CHECK(draw(window, 1000) == 0 && draw(window, 3000) == 0 && draw(window, 3000) == 0 && draw(window, 2000) == 0);
    CHECK(drain(codec, &ended) == std::vector<int64_t>({1000, 3000}));
    // An offset is a negative one: any other changes nothing.
    set(codec, nullptr, 0, "time-offset-us", 1000000);
    CHECK(draw(window, 3500) == 0);
    CHECK(drain(codec, &ended) == std::vector<int64_t>({3500}));
    set(codec, nullptr, 0, "time-offset-us", -1000);
    set(codec, nullptr, 0, "time-offset-us", 0);
    // From frame times on: off from 6000, on again from 8000; one in the future is refused.
    set(codec, "drop-input-frames", 1, "drop-start-time-us", 6000);
    set(codec, "drop-input-frames", 0, "drop-start-time-us", 8000);
    set(codec, "drop-input-frames", 1, "drop-start-time-us", INT64_MAX);
    for (int64_t time = 5000; time < 10000; time += 1000) CHECK(draw(window, time) == 0);
    CHECK(drain(codec, &ended) == std::vector<int64_t>({4000, 7000, 8000}));
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    ANativeWindow_release(window);
    printf("times: fine\n");
}

void repeats() {
    AMediaCodec *codec = configured(5000);
    ANativeWindow *window = nullptr;
    bool ended = false;
    CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_OK);
    CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
    host.room = 100;
    CHECK(draw(window, 1000) == 0);
    std::vector<int64_t> expected;
    for (int64_t time = 1000; time <= 51000; time += 5000) expected.push_back(time);
    CHECK(drain(codec, &ended) == expected);
    CHECK(draw(window, 100000) == 0);
    taken(12);
    CHECK(draw(window, 200000) == 0);
    CHECK(AMediaCodec_signalEndOfInputStream(codec) == AMEDIA_OK);
    const std::vector<int64_t> later = drain(codec, &ended);
    CHECK(ended && later.front() == 100000);
    int newer = 0;
    for (const int64_t time : later) newer += time == 200000 ? 1 : 0;
    CHECK(newer == 1);
    host.room = 4;
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    ANativeWindow_release(window);
    printf("repeats: fine\n");
}

void persistent() {
    ANativeWindow *window = nullptr;
    bool ended = false;
    CHECK(AMediaCodec_createPersistentInputSurface(&window) == AMEDIA_OK && window != nullptr);
    for (int round = 0; round < 2; round++) {
        AMediaCodec *codec = configured(), *other = configured();
        CHECK(AMediaCodec_setInputSurface(codec, window) == AMEDIA_OK);
        CHECK(AMediaCodec_setInputSurface(other, window) == AMEDIA_ERROR_INVALID_OPERATION);  // the first one's
        CHECK(AMediaCodec_delete(other) == AMEDIA_OK);
        CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
        CHECK(draw(window, 1000) == 0);
        CHECK(drain(codec, &ended) == std::vector<int64_t>({1000}));
        CHECK(AMediaCodec_stop(codec) == AMEDIA_OK);
        CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    }
    CHECK(live_buffers > 0);
    // The window gone while an encoder has the surface; the surface goes with the encoder.
    AMediaCodec *codec = configured();
    CHECK(AMediaCodec_setInputSurface(codec, window) == AMEDIA_OK);
    ANativeWindow_release(window);
    CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
    CHECK(live_buffers > 0);
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    CHECK(live_buffers == 0);
    printf("persistent: fine\n");
}

void order() {
    AMediaCodec *codec = AMediaCodec_createEncoderByType("video/avc");
    ANativeWindow *window = nullptr;
    CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_ERROR_INVALID_OPERATION && window == nullptr);
    CHECK(AMediaCodec_signalEndOfInputStream(codec) == AMEDIA_ERROR_INVALID_OPERATION);
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    codec = configured();
    ANativeWindow *first = nullptr;
    CHECK(AMediaCodec_createInputSurface(codec, &first) == AMEDIA_OK);
    CHECK(AMediaCodec_setInputSurface(codec, first) == AMEDIA_ERROR_INVALID_PARAMETER);  // not a persistent one
    CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_OK);
    CHECK(draw(first, 0) == -ENODEV);  // replaced
    CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
    CHECK(AMediaCodec_dequeueInputBuffer(codec, 0) == AMEDIA_ERROR_INVALID_OPERATION);
    ANativeWindow *third = nullptr;
    CHECK(AMediaCodec_createInputSurface(codec, &third) == AMEDIA_ERROR_INVALID_OPERATION);
    CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
    ANativeWindow_release(first);
    ANativeWindow_release(window);
    printf("order: fine\n");
}

void ends_while_drawing() {
    for (int round = 0; round < 100; round++) {
        AMediaCodec *codec = configured(round % 3 == 0 ? 1000 : 0);
        ANativeWindow *window = nullptr;
        CHECK(AMediaCodec_createInputSurface(codec, &window) == AMEDIA_OK);
        CHECK(AMediaCodec_start(codec) == AMEDIA_OK);
        std::thread producer([window] {
            int answer = 0;
            for (int64_t frame = 0; answer == 0; frame++) answer = draw(window, frame * 1000);
            CHECK(answer == -ENODEV);  // with a full host its dequeue waits, and wakes with it
        });
        usleep(static_cast<useconds_t>(round * 37));
        if (round % 2 == 0) CHECK(AMediaCodec_stop(codec) == AMEDIA_OK);
        CHECK(AMediaCodec_delete(codec) == AMEDIA_OK);
        producer.join();
        ANativeWindow_release(window);
    }
    printf("ends while drawing: fine\n");
}

/// An input surface's colors by the picture's size, as Android's (standard 1 BT.709, 2 and 4 BT.601, 6 BT.2020), and
/// the format's own where it names one.
void colors() {
    const struct {
        int32_t width, height, asked;
        uint8_t standard;
    } sizes[] = {{640, 360, 0, 4}, {360, 640, 0, 4},   {720, 576, 0, 2},   {300, 500, 0, 2},   {1280, 720, 0, 1},
                 {960, 540, 0, 1}, {1920, 1080, 0, 1}, {3840, 2160, 0, 6}, {1280, 720, 4, 4}};
    for (const auto &size : sizes) {
        AMediaCodec *codec = AMediaCodec_createEncoderByType("video/avc");
        AMediaFormat *format = AMediaFormat_new();
        AMediaFormat_setString(format, "mime", "video/avc");
        AMediaFormat_setInt32(format, "width", size.width);
        AMediaFormat_setInt32(format, "height", size.height);
        AMediaFormat_setInt32(format, "bitrate", 100000);
        AMediaFormat_setInt32(format, "frame-rate", 30);
        AMediaFormat_setInt32(format, "i-frame-interval", 1);
        AMediaFormat_setInt32(format, "color-format", 0x7f000789);
        if (size.asked != 0) AMediaFormat_setInt32(format, "color-standard", size.asked);
        CHECK(AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE) == AMEDIA_OK);
        AMediaFormat_delete(format);
        CHECK(host.made.color_standard == size.standard && host.made.color_range == 2 && host.made.color_transfer == 3);
        AMediaFormat *input = AMediaCodec_getInputFormat(codec);
        int32_t value = 0;
        CHECK(AMediaFormat_getInt32(input, "color-standard", &value) && value == size.standard);
        CHECK(!AMediaFormat_getInt32(input, "stride", &value));
        AMediaFormat_delete(input);
        AMediaCodec_delete(codec);
    }
    printf("colors: fine\n");
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    frames_in_order();
    times();
    repeats();
    persistent();
    order();
    ends_while_drawing();
    colors();
    CHECK(live_buffers == 0 && host.alive == 0);
    printf("done\n");
    return 0;
}
