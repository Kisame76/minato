// MediaRecorder's audio path to libmediandk's encoder and muxer (media_recorder_bridge.h).
#include "media_recorder_bridge.h"

#include <dlfcn.h>
#include <errno.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "APKRuntime/media_codec.h"

namespace android::media_recorder {
namespace {

constexpr std::int64_t kWait = 10'000;                  // µs: one wait for the encoder
constexpr std::int64_t kStuck = 5'000'000'000;          // ns: an encoder that does nothing for so long has failed
constexpr std::uint32_t kConfig = AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
constexpr std::uint32_t kEnd = AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;

std::int64_t now() {
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1'000'000'000LL + time.tv_nsec;
}

/// libmediandk's private AMediaMuxer_new for a 3GP file, looked up once: the NDK's library, which this one links with,
/// does not name it.
AMediaMuxer *new_three_gpp(int fd) {
    static const auto make = [] {
        void *library = dlopen("libmediandk.so", RTLD_NOW);
        return reinterpret_cast<decltype(&minato_AMediaMuxer_newThreeGpp)>(
            library != nullptr ? dlsym(library, "minato_AMediaMuxer_newThreeGpp") : nullptr);
    }();
    return make != nullptr ? make(fd) : nullptr;
}

struct Recording {
    Ports ports{};
    Format format;
    AMediaCodec *encoder = nullptr;
    AMediaMuxer *file = nullptr;
    std::uint64_t fed = 0;                     // frames in the encoder
    std::uint64_t units = 0;                   // in the file
    std::uint64_t size = 1024;                 // the file's, as MPEG4Writer estimates it: its boxes, then its units
    bool full = false;                         // a unit would have reached the file's limit
    bool approaching = false;                  // kMaxFileSizeApproaching was told
    pthread_t thread{};  // libandroid_runtime builds without exceptions: a pthread, whose failure is an answer
    bool started = false;
    std::atomic<bool> stopping{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> counting{false};  // max_amplitude was asked for once
    std::atomic<int> peak{0};           // the largest absolute sample since the last answer
    long error = 0;       // the first error, written by the thread before it ends or by stop
    bool broken = false;  // it is the encoder's or the file's, which take no more

    Recording(const Ports &its_ports, const Format &its_format) : ports(its_ports), format(its_format) {}
    Recording(const Recording &) = delete;
    Recording &operator=(const Recording &) = delete;

    /// Ends the thread, the encoder and the microphone; a file without its stop gets its end here. The context goes
    /// last, when nothing calls a port any more.
    ~Recording() {
        join();
        if (encoder != nullptr) AMediaCodec_delete(encoder);
        if (file != nullptr) AMediaMuxer_delete(file);
        ports.close_input(ports.context);
        ports.done(ports.context);
    }

    void join() {
        stopping.store(true, std::memory_order_release);
        if (started) ::pthread_join(thread, nullptr);
        started = false;
    }

    /// The encoder and the file, started: 0, or -EINVAL for what one of them refuses.
    long begin(int out_fd) {
        AMediaFormat *track = AMediaFormat_new();
        if (track == nullptr) return -ENOMEM;
        AMediaFormat_setString(track, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
        AMediaFormat_setInt32(track, AMEDIAFORMAT_KEY_SAMPLE_RATE, static_cast<std::int32_t>(format.rate));
        AMediaFormat_setInt32(track, AMEDIAFORMAT_KEY_CHANNEL_COUNT, static_cast<std::int32_t>(format.channels));
        if (format.bitrate != 0) {
            AMediaFormat_setInt32(track, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<std::int32_t>(format.bitrate));
        }
        encoder = AMediaCodec_createEncoderByType("audio/mp4a-latm");
        file = format.three_gpp ? new_three_gpp(out_fd)
                                : AMediaMuxer_new(out_fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        // The encoder's configuration comes as its first unit, which the file takes for the track's.
        constexpr std::uint32_t encode = AMEDIACODEC_CONFIGURE_FLAG_ENCODE;
        const bool ready = encoder != nullptr && file != nullptr &&
                           AMediaCodec_configure(encoder, track, nullptr, nullptr, encode) == AMEDIA_OK &&
                           AMediaCodec_start(encoder) == AMEDIA_OK && AMediaMuxer_addTrack(file, track) == 0 &&
                           AMediaMuxer_start(file) == AMEDIA_OK;
        AMediaFormat_delete(track);
        return ready ? 0 : -EINVAL;
    }

    /// Whether the file has room for the unit, whose bytes and four of the sample table count from here on, as
    /// MPEG4Writer's do before it writes: the unit that would reach the limit is left out, and none goes in after it.
    bool fits(const AMediaCodecBufferInfo &info) {
        if (full || (info.flags & kConfig) != 0) return !full;
        size += static_cast<std::uint64_t>(info.size) + 4;
        full = format.max_bytes != 0 && size >= format.max_bytes;
        return !full;
    }

    static constexpr long kEnded = 2;
    /// The encoder's next unit into the file, waiting at most `wait` µs: 1, kEnded for the last one, 0 for none yet,
    /// or -errno.
    long unit(std::int64_t wait) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(encoder, &info, wait);
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return 0;
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) return 1;
        if (index < 0) return -EIO;
        std::size_t capacity = 0;
        const std::uint8_t *data = AMediaCodec_getOutputBuffer(encoder, static_cast<std::size_t>(index), &capacity);
        media_status_t answer = AMEDIA_OK;
        if (info.size > 0 && fits(info)) {
            answer = data == nullptr ? AMEDIA_ERROR_UNKNOWN : AMediaMuxer_writeSampleData(file, 0, data, &info);
            if ((info.flags & kConfig) == 0) units++;
        }
        AMediaCodec_releaseOutputBuffer(encoder, static_cast<std::size_t>(index), false);
        if (answer != AMEDIA_OK) return -EIO;
        return (info.flags & kEnd) != 0 ? kEnded : 1;
    }

    /// `frames` of PCM into the encoder (none with `flags` kEnd), and the units it has ready into the file; 0 or
    /// -errno.
    long feed(const std::int16_t *pcm, std::uint64_t frames, std::uint32_t flags) {
        const std::uint64_t frame = format.channels * sizeof(std::int16_t);
        std::int64_t since = now();
        do {
            long answer = 0;
            while ((answer = unit(0)) == 1) {}
            if (answer < 0) return answer;
            const ssize_t index = AMediaCodec_dequeueInputBuffer(encoder, kWait);
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (now() - since > kStuck) return -ETIMEDOUT;
                continue;
            }
            if (index < 0) return -EIO;
            std::size_t capacity = 0;
            std::uint8_t *input = AMediaCodec_getInputBuffer(encoder, static_cast<std::size_t>(index), &capacity);
            const std::uint64_t count = std::min<std::uint64_t>(frames, capacity / frame);
            if (input == nullptr || (frames > 0 && count == 0)) return -EIO;
            if (count > 0) std::memcpy(input, pcm, static_cast<std::size_t>(count * frame));
            const std::uint64_t time = fed * 1'000'000 / format.rate;
            if (AMediaCodec_queueInputBuffer(encoder, static_cast<std::size_t>(index), 0,
                                             static_cast<std::size_t>(count * frame), time, flags) != AMEDIA_OK) {
                return -EIO;
            }
            since = now();
            fed += count;
            frames -= count;
            if (count > 0) pcm += count * format.channels;
            if (frames == 0) return 0;
        } while (true);
    }

    /// The stream's end and the encoder's last units; 0 or -errno.
    long drain() {
        if (const long answer = feed(nullptr, 0, kEnd); answer != 0) return answer;
        for (std::int64_t since = now();;) {
            const long answer = unit(kWait);
            if (answer < 0) return answer;
            if (answer == kEnded) return 0;
            if (answer == 1) since = now();
            if (now() - since > kStuck) return -ETIMEDOUT;
        }
    }

    /// The file's end, behind an error too: what was recorded before it plays. 0 or the first error; -ENODATA when the
    /// microphone gave nothing, as for a tap too short, which Android's stop refuses.
    long finish() {
        if (fed == 0) return error != 0 ? error : -ENODATA;
        if (const long answer = broken ? 0 : drain(); error == 0) error = answer;
        if (error == 0 && units == 0) error = -ENODATA;
        const bool ended = AMediaMuxer_stop(file) == AMEDIA_OK;
        return error == 0 && !ended ? -EIO : error;
    }

    void count_peak(const std::int16_t *pcm, std::size_t samples) {
        int most = 0;
        for (std::size_t i = 0; i < samples; ++i) most = std::max(most, std::abs(static_cast<int>(pcm[i])));
        int before = peak.load(std::memory_order_relaxed);
        while (most > before && !peak.compare_exchange_weak(before, most, std::memory_order_acq_rel)) {}
    }

    /// Whether the recording met a limit, which it tells.
    bool at_limit() {
        if (format.max_bytes != 0) {
            if (full) {
                ports.info(ports.context, kMaxFileSizeReached, 0);
                return true;
            }
            if (!approaching && size >= format.max_bytes / 10 * 9) {
                approaching = true;
                ports.info(ports.context, kMaxFileSizeApproaching, 0);
            }
        }
        if (format.max_ms != 0 && fed * 1000 >= format.max_ms * format.rate) {
            ports.info(ports.context, kMaxDurationReached, 0);
            return true;
        }
        return false;
    }

    /// The thread: about 20 ms of the microphone at a time into the encoder, until stop or release or an error.
    void run() {
        const std::uint32_t channels = format.channels, frames = std::max<std::uint32_t>(64, format.rate / 50);
        std::vector<std::int16_t> pcm(static_cast<std::size_t>(frames) * channels);
        while (!stopping.load(std::memory_order_acquire)) {
            const long got = ports.read_input(ports.context, pcm.data(), frames);
            if (got < 0) {
                error = got;
                return;
            }
            if (got > 0 && counting.load(std::memory_order_acquire)) {
                count_peak(pcm.data(), static_cast<std::size_t>(got) * channels);
            }
            if (got == 0 || paused.load(std::memory_order_acquire)) continue;
            if (const long answer = feed(pcm.data(), static_cast<std::uint64_t>(got), 0); answer != 0) {
                error = answer;
                broken = true;
                return;
            }
            if (at_limit()) {  // the encoder waits for the stop
                ports.info(ports.context, kTrackComplete, 0);
                return;
            }
        }
        ports.info(ports.context, kTrackComplete, kEndOfStream);
    }
};

// Never destroyed: a recording's thread may still run while the process's statics are destroyed at its exit.
std::mutex &table_lock = *new std::mutex;
std::map<std::int64_t, std::unique_ptr<Recording>> &table = *new std::map<std::int64_t, std::unique_ptr<Recording>>;
std::int64_t next_handle = 1;  // guarded by table_lock

std::unique_ptr<Recording> take(std::int64_t handle) {
    const std::lock_guard hold(table_lock);
    const auto found = table.find(handle);
    if (found == table.end()) return nullptr;
    auto recording = std::move(found->second);
    table.erase(found);
    return recording;
}

}  // namespace

std::int64_t open(const Ports &ports, int out_fd, const Format &format) {
    auto recording = std::make_unique<Recording>(ports, format);
    if (out_fd < 0) return -EBADF;
    long answer = recording->begin(out_fd);
    if (answer == 0) answer = ports.open_input(ports.context, format.rate, format.channels);
    if (answer != 0) return answer;
    const auto body = [](void *argument) -> void * {
        static_cast<Recording *>(argument)->run();
        return nullptr;
    };
    const int failed = ::pthread_create(&recording->thread, nullptr, body, recording.get());
    if (failed != 0) return -failed;
    recording->started = true;
    const std::lock_guard hold(table_lock);
    const std::int64_t handle = next_handle++;
    table.emplace(handle, std::move(recording));
    return handle;
}

int pause(std::int64_t handle, bool paused) {
    const std::lock_guard hold(table_lock);
    const auto found = table.find(handle);
    if (found == table.end()) return -EBADF;
    found->second->paused.store(paused, std::memory_order_release);
    return 0;
}

int max_amplitude(std::int64_t handle) {
    const std::lock_guard hold(table_lock);
    const auto found = table.find(handle);
    if (found == table.end()) return -EBADF;
    Recording &recording = *found->second;
    if (!recording.counting.exchange(true, std::memory_order_acq_rel)) return 0;
    return recording.peak.exchange(0, std::memory_order_acq_rel);
}

int stop(std::int64_t handle) {
    const auto recording = take(handle);
    if (recording == nullptr) return -EBADF;
    recording->join();
    return static_cast<int>(recording->finish());
}

void release(std::int64_t handle) { take(handle); }

}  // namespace android::media_recorder
