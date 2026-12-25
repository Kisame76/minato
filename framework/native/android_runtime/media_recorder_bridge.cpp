// MediaRecorder's path to libmediandk's encoders and muxer (media_recorder_bridge.h).
#include "media_recorder_bridge.h"

#include <android/native_window.h>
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

constexpr std::int64_t kWait = 10'000;          // µs: one wait for an encoder
constexpr std::int64_t kStuck = 5'000'000;      // µs: an encoder that does nothing for so long has failed
constexpr std::int64_t kResumeGap = 30'000;     // µs: what Android leaves of a pause in the video's times
constexpr std::int32_t kFromSurface = 0x7f000789;  // COLOR_FormatSurface
constexpr std::uint32_t kConfig = AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
constexpr std::uint32_t kEnd = AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
constexpr long kEnded = 2;
constexpr std::uint32_t kMostRate = 192'000;  // Hz: StagefrightRecorder's for the microphone

/// µs of CLOCK_MONOTONIC, which the surface's pictures have their times of.
std::int64_t now() {
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec * 1'000'000LL + time.tv_nsec / 1000;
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

struct Recording;

/// A track of the file: its encoder, its thread and what it has written.
struct Track {
    Recording *recording = nullptr;
    AMediaCodec *encoder = nullptr;
    std::size_t index = 0;  // the muxer's
    std::uint64_t units = 0;
    std::int64_t first = 0, last = 0;  // the units' times
    bool full = false;  // the file has no room for its next unit: what the encoder still gives is left out
    pthread_t thread{};  // libandroid_runtime builds without exceptions: a pthread, whose failure is an answer
    bool started = false;
    long error = 0;       // the first error, written by the thread before it ends or by stop
    bool broken = false;  // it is the encoder's or the file's, which take no more

    bool made() const { return encoder != nullptr; }
};

struct Recording {
    Ports ports{};
    Format format;
    AMediaMuxer *file = nullptr;
    Track audio, video;
    ANativeWindow *window = nullptr;  // the video encoder's own input surface
    std::atomic<std::uint64_t> size{0};     // the file's, as MPEG4Writer estimates it; begins with the boxes' own
    std::atomic<bool> approaching{false};   // kMaxFileSizeApproaching was told
    std::atomic<bool> too_long{false};      // a track is as long as the file may be
    std::atomic<bool> stopping{false};
    std::atomic<bool> paused{false};
    std::mutex pause_lock;             // of what follows, and of the pictures' ends and starts that it means
    bool resumed = false;              // the audio's thread has to let the pictures in again
    std::int64_t paused_at = 0;
    std::atomic<bool> counting{false};  // max_amplitude was asked for once
    std::atomic<int> peak{0};           // the largest absolute sample since the last answer
    std::uint32_t input_rate = 0;        // the microphone's
    double audio_scale = 1;              // of the audio's times against the clock's
    std::uint64_t fed = 0, dropped = 0;  // the audio's frames in the encoder, and those of pauses
    std::int64_t heard = 0;              // the first audio frame's time in the file
    std::int64_t paused_for = 0;         // without audio: all pauses, under pause_lock

    Recording(const Ports &its_ports, const Format &its_format) : ports(its_ports), format(its_format) {}
    Recording(const Recording &) = delete;
    Recording &operator=(const Recording &) = delete;

    /// Ends the threads, the encoders and the microphone; a file without its stop gets its end here. The context goes
    /// last, when nothing calls a port any more.
    ~Recording() {
        join();
        for (Track *track : {&audio, &video}) {
            if (track->made()) AMediaCodec_delete(track->encoder);
        }
        if (window != nullptr) ANativeWindow_release(window);
        if (file != nullptr) AMediaMuxer_delete(file);
        ports.close_input(ports.context);
        ports.done(ports.context);
    }

    // MARK: - The encoders

    long make_track(Track &track, AMediaFormat *asked, const char *mime) {
        AMediaFormat_setString(asked, AMEDIAFORMAT_KEY_MIME, mime);
        track.recording = this;
        track.encoder = AMediaCodec_createEncoderByType(mime);
        constexpr std::uint32_t encode = AMEDIACODEC_CONFIGURE_FLAG_ENCODE;
        if (!track.made() || AMediaCodec_configure(track.encoder, asked, nullptr, nullptr, encode) != AMEDIA_OK) {
            return -EINVAL;
        }
        // The encoder's configuration comes as its first unit, which the file takes for the track's.
        const ssize_t index = AMediaMuxer_addTrack(file, asked);
        track.index = static_cast<std::size_t>(index);
        return index < 0 ? -EINVAL : 0;
    }

    long make_video() {
        const Video &video_format = format.video;
        AMediaFormat *asked = AMediaFormat_new();
        if (asked == nullptr) return -ENOMEM;
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_WIDTH, video_format.width);
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_HEIGHT, video_format.height);
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_COLOR_FORMAT, kFromSurface);
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_BIT_RATE, video_format.bitrate);
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_FRAME_RATE, video_format.frame_rate);
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
        AMediaFormat_setInt32(asked, "create-input-buffers-suspended", 1);  // until the start
        if (video_format.capture_rate > 0) {
            AMediaFormat_setFloat(asked, AMEDIAFORMAT_KEY_CAPTURE_RATE, static_cast<float>(video_format.capture_rate));
        }
        if (video_format.profile >= 0) AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_PROFILE, video_format.profile);
        if (video_format.level >= 0) AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_LEVEL, video_format.level);
        const long answer = make_track(video, asked, "video/avc");
        AMediaFormat_delete(asked);
        if (answer != 0) return answer;
        const media_status_t given = video_format.persistent != nullptr
                                         ? AMediaCodec_setInputSurface(video.encoder, video_format.persistent)
                                         : AMediaCodec_createInputSurface(video.encoder, &window);
        return given == AMEDIA_OK && AMediaCodec_start(video.encoder) == AMEDIA_OK ? 0 : -EINVAL;
    }

    /// The sound of slow motion is read as much faster as it plays slower.
    long make_audio() {
        input_rate = format.audio.rate;
        if (video.made() && format.video.capture_rate >= format.video.frame_rate) {
            const double slower = format.video.capture_rate / format.video.frame_rate;
            if (!(slower * format.audio.rate < kMostRate + 1)) return -EINVAL;
            input_rate = static_cast<std::uint32_t>(slower * format.audio.rate + 0.5);
            if (slower > 2) audio_scale = slower;  // as the video encoder scales its pictures' times
        }
        AMediaFormat *asked = AMediaFormat_new();
        if (asked == nullptr) return -ENOMEM;
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_SAMPLE_RATE, static_cast<std::int32_t>(format.audio.rate));
        AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_CHANNEL_COUNT, static_cast<std::int32_t>(format.audio.channels));
        if (format.audio.bitrate != 0) {
            AMediaFormat_setInt32(asked, AMEDIAFORMAT_KEY_BIT_RATE, static_cast<std::int32_t>(format.audio.bitrate));
        }
        const long answer = make_track(audio, asked, "audio/mp4a-latm");
        AMediaFormat_delete(asked);
        if (answer != 0) return answer;
        return AMediaCodec_start(audio.encoder) == AMEDIA_OK ? 0 : -EINVAL;
    }

    /// The encoders and the file: 0, or -errno for what one of them refuses.
    long make(int out_fd) {
        file = format.three_gpp ? new_three_gpp(out_fd)
                                : AMediaMuxer_new(out_fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        if (file == nullptr || (format.video.width == 0 && format.audio.rate == 0)) return -EINVAL;
        if (AMediaMuxer_setOrientationHint(file, format.orientation) != AMEDIA_OK) return -EINVAL;
        if (format.has_location &&
            AMediaMuxer_setLocation(file, format.latitude, format.longitude) != AMEDIA_OK) {
            return -EINVAL;
        }
        long answer = format.video.width != 0 ? make_video() : 0;
        if (answer == 0 && format.audio.rate != 0) answer = make_audio();
        return answer;
    }

    /// The video's input surface takes pictures from `from` µs on, `later` µs off their times, or drops them.
    void take_pictures(bool take, std::int64_t from, std::int64_t later) {
        if (!video.made()) return;
        AMediaFormat *asked = AMediaFormat_new();
        if (asked == nullptr) return;
        if (take) AMediaFormat_setInt64(asked, "time-offset-us", later);
        AMediaFormat_setInt64(asked, "drop-start-time-us", from);
        AMediaFormat_setInt32(asked, "drop-input-frames", take ? 0 : 1);
        if (take && later != 0) AMediaFormat_setInt32(asked, "request-sync", 0);
        AMediaCodec_setParameters(video.encoder, asked);
        AMediaFormat_delete(asked);
    }

    // MARK: - A track's units

    /// Whether the file has room for the unit, whose bytes and entries in the track's tables count from here on, as
    /// MPEG4Writer's do before it writes: the unit that would reach the limit is left out, and no track goes on.
    bool fits(Track &track, const AMediaCodecBufferInfo &info) {
        if (track.full || (info.flags & kConfig) != 0) return !track.full;
        const std::uint64_t entries = &track == &audio ? 4 : 28;  // a size; the pictures' time, order and chunk too
        const std::uint64_t bytes = static_cast<std::uint64_t>(info.size) + entries;
        const std::uint64_t written = size.fetch_add(bytes, std::memory_order_acq_rel) + bytes;
        track.full = format.max_bytes != 0 && written >= format.max_bytes;
        return !track.full;
    }

    /// The encoder's next unit into the file, waiting at most `wait` µs: 1, kEnded for the last one, 0 for none yet,
    /// or -errno.
    long unit(Track &track, std::int64_t wait) {
        AMediaCodecBufferInfo info{};
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(track.encoder, &info, wait);
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return 0;
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) return 1;
        if (index < 0) return -EIO;
        const auto buffer = static_cast<std::size_t>(index);
        std::size_t capacity = 0;
        const std::uint8_t *data = AMediaCodec_getOutputBuffer(track.encoder, buffer, &capacity);
        const bool ended = (info.flags & kEnd) != 0;
        media_status_t answer = AMEDIA_OK;
        if (info.size > 0 && fits(track, info)) {
            info.flags &= ~kEnd;  // with a unit the file does not want it
            answer = data == nullptr ? AMEDIA_ERROR_UNKNOWN
                                     : AMediaMuxer_writeSampleData(file, track.index, data, &info);
            if ((info.flags & kConfig) == 0) {
                if (track.units++ == 0) track.first = info.presentationTimeUs;
                track.last = std::max(track.last, info.presentationTimeUs);
            }
        }
        AMediaCodec_releaseOutputBuffer(track.encoder, buffer, false);
        if (answer != AMEDIA_OK) return -EIO;
        return ended ? kEnded : 1;
    }

    /// Whether the track met a limit of the file, which it tells.
    bool at_limit(const Track &track) {
        if (track.full) {
            ports.info(ports.context, kMaxFileSizeReached, 0);
            return true;
        }
        if (format.max_bytes != 0 && size.load(std::memory_order_acquire) >= format.max_bytes / 10 * 9 &&
            !approaching.exchange(true, std::memory_order_acq_rel)) {
            ports.info(ports.context, kMaxFileSizeApproaching, 0);
        }
        if (format.max_ms == 0) return false;
        const std::uint64_t length = &track == &audio ? fed * 1000 / format.audio.rate
                                     : track.units > 0 ? static_cast<std::uint64_t>(track.last - track.first) / 1000
                                                       : 0;
        if (length >= format.max_ms) too_long.store(true, std::memory_order_release);
        if (!too_long.load(std::memory_order_acquire)) return false;
        ports.info(ports.context, kMaxDurationReached, 0);
        return true;
    }

    int number(const Track &track) const { return &track == &audio && video.made() ? 2 : 1; }

    // MARK: - The audio's thread

    /// `frames` of PCM into the encoder (none with `flags` kEnd), and the units it has ready into the file; 0 or
    /// -errno.
    long feed(const std::int16_t *pcm, std::uint64_t frames, std::uint32_t flags) {
        const std::uint64_t frame = format.audio.channels * sizeof(std::int16_t);
        std::int64_t since = now();
        do {
            long answer = 0;
            while ((answer = unit(audio, 0)) == 1) {}
            if (answer < 0) return answer;
            const ssize_t index = AMediaCodec_dequeueInputBuffer(audio.encoder, kWait);
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (now() - since > kStuck) return -ETIMEDOUT;
                continue;
            }
            if (index < 0) return -EIO;
            const auto buffer = static_cast<std::size_t>(index);
            std::size_t capacity = 0;
            std::uint8_t *input = AMediaCodec_getInputBuffer(audio.encoder, buffer, &capacity);
            const std::uint64_t count = std::min<std::uint64_t>(frames, capacity / frame);
            if (input == nullptr || (frames > 0 && count == 0)) return -EIO;
            const auto bytes = static_cast<std::size_t>(count * frame);
            if (count > 0) std::memcpy(input, pcm, bytes);
            const std::uint64_t time = static_cast<std::uint64_t>(heard) + fed * 1'000'000 / format.audio.rate;
            if (AMediaCodec_queueInputBuffer(audio.encoder, buffer, 0, bytes, time, flags) != AMEDIA_OK) return -EIO;
            since = now();
            fed += count;
            frames -= count;
            if (count > 0) pcm += count * format.audio.channels;
            if (frames == 0) return 0;
        } while (true);
    }

    void count_peak(const std::int16_t *pcm, std::size_t samples) {
        int most = 0;
        for (std::size_t i = 0; i < samples; ++i) most = std::max(most, std::abs(static_cast<int>(pcm[i])));
        int before = peak.load(std::memory_order_relaxed);
        while (most > before && !peak.compare_exchange_weak(before, most, std::memory_order_acq_rel)) {}
    }

    /// About 20 ms of the microphone at a time into the encoder, until stop or release, a limit or an error. After a
    /// pause it lets the pictures in again, with the time off that it left out itself, so that both tracks lose the
    /// same.
    void listen() {
        const std::uint32_t channels = format.audio.channels;
        const std::uint32_t frames = std::max<std::uint32_t>(64, input_rate / 50);
        std::vector<std::int16_t> pcm(static_cast<std::size_t>(frames) * channels);
        while (!stopping.load(std::memory_order_acquire)) {
            const long got = ports.read_input(ports.context, pcm.data(), frames);
            if (got < 0) {
                audio.error = got;
                return;
            }
            if (got == 0) continue;
            if (counting.load(std::memory_order_acquire)) {
                count_peak(pcm.data(), static_cast<std::size_t>(got) * channels);
            }
            const auto count = static_cast<std::uint64_t>(got);
            if (paused.load(std::memory_order_acquire)) {
                dropped += count;
                continue;
            }
            const auto time_of = [this](std::uint64_t many) {
                return static_cast<std::int64_t>(many * 1'000'000 / input_rate);
            };
            if (const std::lock_guard hold(pause_lock); resumed) {
                // Not from before the pause, however short it was.
                take_pictures(true, std::max(now() - time_of(count), paused_at), -time_of(dropped));
                resumed = false;
            }
            if (fed == 0) {
                const std::int64_t time = std::max<std::int64_t>(0, now() - time_of(count) - time_of(dropped));
                heard = static_cast<std::int64_t>(static_cast<double>(time) * audio_scale);
            }
            if (const long answer = feed(pcm.data(), count, 0); answer != 0) {
                audio.error = answer;
                audio.broken = true;
                return;
            }
            if (at_limit(audio)) {  // the encoder waits for the stop
                ports.info(ports.context, track_complete(number(audio)), 0);
                return;
            }
        }
        ports.info(ports.context, track_complete(number(audio)), kEndOfStream);
    }

    // MARK: - The video's thread

    /// The encoder's units into the file until its last one, which stop asks for, a limit or an error.
    void watch() {
        std::int64_t stopped = 0;
        while (true) {
            const long answer = unit(video, kWait);
            if (answer < 0) {
                video.error = answer;
                video.broken = true;
                return;
            }
            if (answer == kEnded) break;
            if (answer == 1 && at_limit(video)) {
                take_pictures(false, -1, 0);
                ports.info(ports.context, track_complete(number(video)), 0);
                return;
            }
            if (!stopping.load(std::memory_order_acquire)) continue;
            if (stopped == 0 || answer == 1) stopped = now();
            if (now() - stopped > kStuck) {
                video.error = -ETIMEDOUT;
                return;
            }
        }
        ports.info(ports.context, track_complete(number(video)), kEndOfStream);
    }

    // MARK: - Start and end

    template <void (Recording::*Body)()>
    long run(Track &track) {
        const auto body = [](void *argument) -> void * {
            (static_cast<Recording *>(argument)->*Body)();
            return nullptr;
        };
        const int failed = ::pthread_create(&track.thread, nullptr, body, this);
        track.started = failed == 0;
        return -failed;
    }

    long begin() {
        if (audio.made()) {
            const long answer = ports.open_input(ports.context, input_rate, format.audio.channels);
            if (answer != 0) return answer;
        }
        if (AMediaMuxer_start(file) != AMEDIA_OK) return -EIO;
        size.store(audio.made() && video.made() ? 2048 : 1024, std::memory_order_release);
        take_pictures(true, now(), 0);
        long answer = video.made() ? run<&Recording::watch>(video) : 0;
        if (answer == 0 && audio.made()) answer = run<&Recording::listen>(audio);
        return answer;
    }

    /// With audio, its thread lets the pictures in again, when it has left out the pause's sound.
    void set_paused(bool pause) {
        const std::lock_guard hold(pause_lock);
        if (paused.exchange(pause, std::memory_order_acq_rel) == pause) return;
        const std::int64_t time = now();
        if (pause) {
            paused_at = time;
            resumed = false;
            take_pictures(false, time, 0);
        } else if (audio.made()) {
            resumed = true;
        } else {
            paused_for += time - paused_at - kResumeGap;
            take_pictures(true, time, -paused_for);
        }
    }

    /// The threads' end: no more microphone, no more pictures, and the video encoder's last units in the file.
    void join() {
        if (!stopping.exchange(true, std::memory_order_acq_rel) && video.started) {
            AMediaCodec_signalEndOfInputStream(video.encoder);
        }
        for (Track *track : {&audio, &video}) {
            if (track->started) ::pthread_join(track->thread, nullptr);
            track->started = false;
        }
    }

    /// The audio stream's end and its encoder's last units; 0 or -errno.
    long drain() {
        if (const long answer = feed(nullptr, 0, kEnd); answer != 0) return answer;
        for (std::int64_t since = now();;) {
            const long answer = unit(audio, kWait);
            if (answer < 0) return answer;
            if (answer == kEnded) return 0;
            if (answer == 1) since = now();
            if (now() - since > kStuck) return -ETIMEDOUT;
        }
    }

    /// The file's end, behind an error too: what was recorded before it plays. 0 or the first error; -ENODATA when the
    /// microphone gave nothing, as for a tap too short, or no picture came, which Android's stop refuses.
    long finish() {
        if (audio.made() && fed > 0 && !audio.broken) {
            if (const long answer = drain(); audio.error == 0) audio.error = answer;
        }
        for (Track *track : {&audio, &video}) {
            const bool empty = track->units == 0 || (track == &audio && fed == 0);
            if (track->made() && empty && track->error == 0) track->error = -ENODATA;
        }
        const long error = audio.error != 0 ? audio.error : video.error;
        const bool ended = AMediaMuxer_stop(file) == AMEDIA_OK;
        return error == 0 && !ended ? -EIO : error;
    }
};

// Never destroyed: a recording's threads may still run while the process's statics are destroyed at its exit.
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

std::int64_t prepare(const Ports &ports, int out_fd, const Format &format) {
    auto recording = std::make_unique<Recording>(ports, format);
    if (out_fd < 0) return -EBADF;
    if (const long answer = recording->make(out_fd); answer != 0) return answer;
    const std::lock_guard hold(table_lock);
    const std::int64_t handle = next_handle++;
    table.emplace(handle, std::move(recording));
    return handle;
}

ANativeWindow *surface(std::int64_t handle) {
    const std::lock_guard hold(table_lock);
    const auto found = table.find(handle);
    if (found == table.end() || found->second->window == nullptr) return nullptr;
    ANativeWindow_acquire(found->second->window);
    return found->second->window;
}

int start(std::int64_t handle) {
    long answer = -EBADF;
    {
        const std::lock_guard hold(table_lock);
        const auto found = table.find(handle);
        if (found == table.end()) return -EBADF;
        answer = found->second->begin();
    }
    if (answer != 0) release(handle);
    return static_cast<int>(answer);
}

int pause(std::int64_t handle, bool paused) {
    const std::lock_guard hold(table_lock);
    const auto found = table.find(handle);
    if (found == table.end()) return -EBADF;
    found->second->set_paused(paused);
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
