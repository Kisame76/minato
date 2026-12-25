// The writer of MP4 and 3GP files of libmediandk (AMediaMuxer, and MediaMuxer on it): tracks of H.264, H.265 and
// AAC units, as MediaCodec's encoders give them, into an ISO BMFF file (ISO/IEC 14496-12, -14 and -15) on a descriptor
// of the app's, with the rules of Android's MPEG4Writer for what becomes a sample and when it plays.
// - The file: ftyp, an mdat with a 64-bit size, whose samples are written as they come, one track's samples in a row
//   a chunk, and at stop the moov behind it. A file without its stop has no moov and does not play, as Android's.
// - Kept in memory are the sample tables alone: 4 bytes a sample, 12 a chunk, and runs of durations and offsets.
// - Times: the movie starts with its earliest first sample; a track that starts later has an empty edit before it. A
//   video track begins at its first key frame. Decoding times rise by at least 0.1 ms; where the app's times do not
//   (frames out of order), ctts has the difference and an edit the shift.
// The functions may be called from any thread (video and audio encoders often have one each). It is part of
// libmediandk, built as the rest of runtime/android: bionic's C library alone, without a C++ library or exceptions, so
// memory comes from malloc and a failed allocation is kNoMemory.
#ifndef MINATO_MP4_WRITER_H
#define MINATO_MP4_WRITER_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

namespace minato::mp4_writer {

// What the writer's functions answer, beside 0: Android's status_t values.
enum WriterError : int {
    kWriterInvalid = -22,      // BAD_VALUE: an argument
    kWriterState = -38,        // INVALID_OPERATION: not in this state
    kWriterNoMemory = -12,     // NO_MEMORY
    kWriterIo = -1004,         // ERROR_IO: the file does not take the bytes
    kWriterMalformed = -1007,  // ERROR_MALFORMED: a track that could not be written, and is without samples
    kWriterUnsupported = -1010,  // ERROR_UNSUPPORTED: a track of another type
};

// AMediaCodec's buffer flags, which the units come with.
enum : uint32_t { kUnitKey = 1, kUnitConfig = 2, kUnitEnd = 4, kUnitMuxerData = 16 };

constexpr size_t kWriterMaxTracks = 64;           // what mp4_extractor.h reads
constexpr size_t kWriterMaxConfig = 1u << 16;     // a track's configuration bytes
constexpr uint32_t kWriterMovieTimescale = 10000;  // Android's

struct WriterTrack {
    enum Kind { kAvc, kAac, kHevc } kind;
    int32_t width, height;                  // the video's
    int32_t display_width, display_height;  // 0 for the frame's own
    int32_t sar_width, sar_height;          // a pixel's shape, 0 for none given
    int32_t sample_rate, channels;          // kAac
    int32_t bitrate, max_bitrate;           // kAac's, 0 for none
    // MediaFormat's KEY_COLOR_STANDARD, KEY_COLOR_RANGE and KEY_COLOR_TRANSFER, each 0 for none.
    int32_t color_standard, color_range, color_transfer;
    char language[4];  // ISO 639-2/T, or empty
    // kAvc: SPS and PPS with start codes, in one or both; kHevc: VPS, SPS and PPS with start codes in the first; kAac:
    // the AudioSpecificConfig in the first. A config unit before the first sample takes their place.
    const uint8_t *config[2];
    size_t config_size[2];
};

class Writer;

/// A writer on a duplicate of `fd`, which has to be writable; null with `error` set. `three_gpp` is the brand 3gp4,
/// which the 3GP files of Android's MediaRecorder have and those of its MediaMuxer do not.
Writer *writer_make(int fd, bool three_gpp, int *error);
/// Ends the writer; one that is started is stopped first, as Android's.
void writer_free(Writer *writer);

/// The track's index, or an error. Before start alone, as the two below.
int writer_add_track(Writer *writer, const WriterTrack &track);
int writer_set_orientation(Writer *writer, int degrees);  // 0, 90, 180 or 270, clockwise, of the video tracks
int writer_set_location(Writer *writer, int latitude, int longitude);  // in 1/10000 degrees

int writer_start(Writer *writer);  // kWriterState without a track, kWriterIo for a descriptor that cannot seek
/// One unit of a track. A unit that cannot be written is taken, as Android's, but is its track's last: the next one is
/// kWriterState, and stop answers kWriterMalformed. An error of the file stays, and stop answers it too.
int writer_write(Writer *writer, size_t track, const void *data, size_t size, int64_t time_us, uint32_t flags);
/// Writes the moov and closes the file. kWriterMalformed when a track could not be written: the others are.
int writer_stop(Writer *writer);

}  // namespace minato::mp4_writer

#endif
