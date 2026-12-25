// MediaRecorder's audio path between its natives (android_media_MediaRecorder.cpp) and libmediandk: a recording reads
// the microphone on a thread of its own, one chunk of 16-bit PCM at a time, encodes it with AMediaCodec's AAC encoder
// and writes the units with AMediaMuxer. The microphone and the listener come in as ports.
#pragma once

#include <cstdint>

namespace android::media_recorder {

struct Ports {
    /// Opens the microphone for `rate` and `channels`; 0 or -errno (-EACCES without the RECORD_AUDIO grant).
    int (*open_input)(void *context, std::uint32_t rate, std::uint32_t channels);
    /// Up to `frames` interleaved 16-bit frames into `pcm`, waiting at most about 20 ms: the frames read, 0 for none
    /// yet, or -errno, which ends the recording's input.
    long (*read_input)(void *context, std::int16_t *pcm, std::uint32_t frames);
    /// Closes what open_input opened.
    void (*close_input)(void *context);
    /// What the recording tells, once each, from its thread: MEDIA_RECORDER_INFO_MAX_FILESIZE_APPROACHING, a limit that
    /// ends the input (_MAX_DURATION_REACHED, _MAX_FILESIZE_REACHED), after which the file still wants its stop, and
    /// kTrackComplete, when the input has ended: `extra` 0 by a limit, kEndOfStream by a stop, a reset or a release.
    void (*info)(void *context, int what, int extra);
    /// Nothing uses `context` any more: called once, last, on the thread that ends the recording or whose open failed.
    /// Of a stop and a release at the same time the first one ends it, and the other finds no recording.
    void (*done)(void *context);
    void *context;
};

/// MediaRecorder's info codes for the limits.
inline constexpr int kMaxDurationReached = 800, kMaxFileSizeReached = 801, kMaxFileSizeApproaching = 802;
/// MPEG4Writer's MEDIA_RECORDER_TRACK_INFO_COMPLETION_STATUS (1000) of track 1, the track's number from bit 28 on,
/// which reaches the app's listener as the others do [verified: media-recorder-test-granted].
inline constexpr int kTrackComplete = 1 << 28 | 1000;
inline constexpr int kEndOfStream = -1011;  // ERROR_END_OF_STREAM, the end of the track's source

/// What to record: AAC-LC at `rate` and `channels` (1 or 2) and `bitrate` (0: the encoder's) in an MPEG-4 or 3GPP file,
/// up to `max_ms` of audio or a file of about `max_bytes` (0: no such limit).
struct Format {
    std::uint32_t rate = 0, channels = 0, bitrate = 0;
    bool three_gpp = false;
    std::uint64_t max_ms = 0, max_bytes = 0;
};

/// Starts a recording to `out_fd` (the file has a duplicate of it: the caller may close its own): an encoder and a file
/// for `format`, the microphone, and the thread that moves PCM into the encoder and its units into the file. A handle,
/// 1 or more, or -errno: -EINVAL for a rate or channels the encoder refuses or a descriptor that cannot be written, or
/// the microphone's; nothing stays open after a failure. The ports' context is the recording's from here on, whatever
/// the answer.
std::int64_t open(const Ports &ports, int out_fd, const Format &format);

/// Leaves out what the microphone hears from here on, or takes it again: a pause's time is not in the file, as
/// MediaRecorder's. 0, or -EBADF for a handle that is not open.
int pause(std::int64_t handle, bool paused);

/// The largest absolute sample since the call before, 0 at the first one, which begins the count, as Android's audio
/// source counts it, a pause's sound included. -EBADF for a handle that is not open.
int max_amplitude(std::int64_t handle);

/// Stops a recording: its thread ends after its current chunk, the encoder gives its last units, the file gets its end;
/// the microphone closes and the handle is gone. 0, or the first error the recording met, behind which the file has its
/// end all the same: -ENODATA when the microphone gave nothing, which Android's stop refuses too, and -EBADF for a
/// handle that is not open, as after a stop.
int stop(std::int64_t handle);

/// Ends a recording that was not stopped, as a reset or a release does: its thread, the encoder and the microphone; the
/// file gets its end with the units written so far. A handle that is not open: nothing.
void release(std::int64_t handle);

}  // namespace android::media_recorder
