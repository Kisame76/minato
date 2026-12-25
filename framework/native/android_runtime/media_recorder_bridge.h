// MediaRecorder's path between its natives (android_media_MediaRecorder.cpp) and libmediandk: a recording has an audio
// track, a video track or both, each with a thread of its own. The audio's reads the microphone, one chunk of 16-bit
// PCM at a time, and encodes it with AMediaCodec's AAC encoder; the video's takes the units of AMediaCodec's H.264
// encoder, whose pictures come from an input surface. AMediaMuxer writes both into one file. The microphone and the
// listener come in as ports.
#pragma once

#include <cstdint>

struct ANativeWindow;

namespace android::media_recorder {

struct Ports {
    /// Opens the microphone for `rate` and `channels`; 0 or -errno (-EACCES without the RECORD_AUDIO grant).
    int (*open_input)(void *context, std::uint32_t rate, std::uint32_t channels);
    /// Up to `frames` interleaved 16-bit frames into `pcm`, waiting at most about 20 ms: the frames read, 0 for none
    /// yet, or -errno, which ends the recording's input.
    long (*read_input)(void *context, std::int16_t *pcm, std::uint32_t frames);
    /// Closes what open_input opened.
    void (*close_input)(void *context);
    /// What the recording tells, from its threads, each track for itself, as Android's writer does:
    /// MEDIA_RECORDER_INFO_MAX_FILESIZE_APPROACHING (once), a limit that ends the track's input (_MAX_DURATION_REACHED,
    /// _MAX_FILESIZE_REACHED), after which the file still wants its stop, and track_complete, when the input has ended:
    /// `extra` 0 by a limit, kEndOfStream by a stop, a reset or a release.
    void (*info)(void *context, int what, int extra);
    /// Nothing uses `context` any more: called once, last, on the thread that ends the recording or whose prepare
    /// failed. Of a stop and a release at the same time the first one ends it, and the other finds no recording.
    void (*done)(void *context);
    void *context;
};

/// MediaRecorder's info codes for the limits.
inline constexpr int kMaxDurationReached = 800, kMaxFileSizeReached = 801, kMaxFileSizeApproaching = 802;
/// MPEG4Writer's MEDIA_RECORDER_TRACK_INFO_COMPLETION_STATUS (1000) of a track, its number from bit 28 on, which
/// reaches the app's listener as the others do [verified: media-recorder-test-granted]. The video track is the first.
constexpr int track_complete(int track) { return track << 28 | 1000; }
inline constexpr int kEndOfStream = -1011;  // ERROR_END_OF_STREAM, the end of the track's source

/// AAC-LC at `rate` and `channels` (1 or 2) and `bitrate` (0: the encoder's); no rate: no audio track.
struct Audio {
    std::uint32_t rate = 0, channels = 0, bitrate = 0;
};

/// H.264 from an input surface; no width: no video track.
struct Video {
    std::int32_t width = 0, height = 0, frame_rate = 0, bitrate = 0;
    std::int32_t profile = -1, level = -1;  // MediaCodecInfo's, -1 for the encoder's
    double capture_rate = 0;                // frames a second of the pictures' times, played at frame_rate; 0: the same
    ANativeWindow *persistent = nullptr;    // the app's persistent input surface; else the encoder makes one
};

/// What to record into an MPEG-4 or 3GPP file, up to `max_ms` or a file of about `max_bytes` (0: no such limit).
struct Format {
    Audio audio;
    Video video;
    bool three_gpp = false;
    std::uint64_t max_ms = 0, max_bytes = 0;
    int orientation = 0;  // the video's, 0, 90, 180 or 270 clockwise
    bool has_location = false;
    float latitude = 0, longitude = 0;
};

/// Makes a recording to `out_fd` (the file has a duplicate of it: the caller may close its own): the encoders and the
/// file for `format`. A handle, 1 or more, or -errno: -EINVAL for what an encoder refuses or a descriptor that cannot
/// be written; nothing stays open after a failure. The ports' context is the recording's from here on, whatever the
/// answer.
std::int64_t prepare(const Ports &ports, int out_fd, const Format &format);

/// The video's input surface with a reference for the caller; null without one, or for a persistent one.
ANativeWindow *surface(std::int64_t handle);

/// Starts a prepared recording: the microphone, the pictures from now on, and the threads. 0 or -errno, after which
/// the recording is as gone as after a release.
int start(std::int64_t handle);

/// Leaves out what the microphone hears and the surface gets from here on, or takes it again: a pause's time is in
/// neither track, as MediaRecorder's. 0, or -EBADF for a handle that is not open.
int pause(std::int64_t handle, bool paused);

/// The largest absolute sample since the call before, 0 at the first one, which begins the count, as Android's audio
/// source counts it, a pause's sound included. -EBADF for a handle that is not open.
int max_amplitude(std::int64_t handle);

/// Stops a recording: its threads end after their current chunk, the encoders give their last units, the file gets its
/// end; the microphone closes and the handle is gone. 0, or the first error the recording met, behind which the file
/// has its end all the same: -ENODATA for a track that got nothing, which Android's stop refuses too, and -EBADF for
/// a handle that is not open, as after a stop.
int stop(std::int64_t handle);

/// Ends a recording that was not stopped, as a reset or a release does: its threads, the encoders and the microphone;
/// the file of a started one gets its end with the units written so far. A handle that is not open: nothing.
void release(std::int64_t handle);

}  // namespace android::media_recorder
