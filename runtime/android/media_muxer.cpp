// libmediandk.so's AMediaMuxer: Android 15's MediaMuxer over Minato's MP4 writer (mp4_writer.h), answering as it does
// [verified at android-15.0.0_r1: NdkMediaMuxer.cpp, MediaMuxer.cpp and MPEG4Writer.cpp; the answers checked against
// the emulator by media-muxer-test]:
// - MP4 and 3GP files with H.264, H.265 and AAC tracks, on a duplicate of a descriptor that can be written. A track's
//   format needs its mime, and width and height or sample-rate and channel-count; csd-0 and csd-1 may also come as a
//   unit with the codec config flag. display-width, display-height, sar-width, sar-height, the color keys, language,
//   bitrate and max-bitrate are written when given.
// - Not here (named limits): WebM, HEIF and Ogg files and AMediaMuxer_append (null), and tracks of other types, which
//   addTrack refuses.
// Several threads may write, each its track. Bionic's C library alone, as the rest of runtime/android.
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "mp4_writer.h"

namespace mp4_writer = minato::mp4_writer;

struct AMediaMuxer {
    mp4_writer::Writer *writer;
    pthread_mutex_t mutex;  // of what follows
    enum { kInitialized, kStarted, kStopped } state;
    AMediaFormat *formats[mp4_writer::kWriterMaxTracks];
    size_t count;
};

namespace {

struct Lock {
    explicit Lock(AMediaMuxer *muxer) : mutex(&muxer->mutex) { pthread_mutex_lock(mutex); }
    ~Lock() { pthread_mutex_unlock(mutex); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    pthread_mutex_t *mutex;
};

// Android's status_t answers as NdkMediaError's translate_error gives them.
media_status_t translate(int status) {
    switch (status) {
        case 0: return AMEDIA_OK;
        case mp4_writer::kWriterIo: return AMEDIA_ERROR_IO;
        case mp4_writer::kWriterState: return AMEDIA_ERROR_INVALID_OPERATION;
        case mp4_writer::kWriterMalformed: return AMEDIA_ERROR_MALFORMED;
        default: return AMEDIA_ERROR_UNKNOWN;
    }
}

int32_t number(AMediaFormat *format, const char *key) {
    int32_t value = 0;
    return AMediaFormat_getInt32(format, key, &value) ? value : 0;
}

// The writer's track for a format, or false when it is none of the writer's or lacks a key it needs.
bool track_of(AMediaFormat *format, mp4_writer::WriterTrack *track) {
    const char *mime = nullptr, *language = nullptr;
    if (!AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mime)) return false;
    *track = {};
    if (strcasecmp(mime, "video/avc") == 0) track->kind = mp4_writer::WriterTrack::kAvc;
    else if (strcasecmp(mime, "video/hevc") == 0) track->kind = mp4_writer::WriterTrack::kHevc;
    else if (strcasecmp(mime, "audio/mp4a-latm") == 0) track->kind = mp4_writer::WriterTrack::kAac;
    else return false;
    track->width = number(format, AMEDIAFORMAT_KEY_WIDTH);
    track->height = number(format, AMEDIAFORMAT_KEY_HEIGHT);
    track->display_width = number(format, AMEDIAFORMAT_KEY_DISPLAY_WIDTH);
    track->display_height = number(format, AMEDIAFORMAT_KEY_DISPLAY_HEIGHT);
    track->sar_width = number(format, AMEDIAFORMAT_KEY_SAR_WIDTH);
    track->sar_height = number(format, AMEDIAFORMAT_KEY_SAR_HEIGHT);
    track->sample_rate = number(format, AMEDIAFORMAT_KEY_SAMPLE_RATE);
    track->channels = number(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT);
    const int32_t bitrate = number(format, AMEDIAFORMAT_KEY_BIT_RATE);
    const int32_t most = number(format, AMEDIAFORMAT_KEY_MAX_BIT_RATE);
    track->bitrate = bitrate > 0 ? bitrate : 0;
    track->max_bitrate = most > 0 && most >= bitrate ? most : 0;
    track->color_standard = number(format, AMEDIAFORMAT_KEY_COLOR_STANDARD);
    track->color_range = number(format, AMEDIAFORMAT_KEY_COLOR_RANGE);
    track->color_transfer = number(format, AMEDIAFORMAT_KEY_COLOR_TRANSFER);
    if (AMediaFormat_getString(format, AMEDIAFORMAT_KEY_LANGUAGE, &language) && strlen(language) == 3) {
        memcpy(track->language, language, 4);
    }
    const char *const keys[2] = {AMEDIAFORMAT_KEY_CSD_0, AMEDIAFORMAT_KEY_CSD_1};
    for (int part = 0; part < 2; part++) {
        void *data = nullptr;
        size_t size = 0;
        if (!AMediaFormat_getBuffer(format, keys[part], &data, &size)) continue;
        track->config[part] = static_cast<const uint8_t *>(data);
        track->config_size[part] = size;
    }
    return true;
}

AMediaMuxer *make(int fd, bool three_gpp) {
    auto *muxer = static_cast<AMediaMuxer *>(calloc(1, sizeof(AMediaMuxer)));
    if (muxer == nullptr) return nullptr;
    int error = 0;
    muxer->writer = mp4_writer::writer_make(fd, three_gpp, &error);
    if (muxer->writer == nullptr) {
        free(muxer);
        return nullptr;
    }
    pthread_mutex_init(&muxer->mutex, nullptr);
    return muxer;
}

}  // namespace

extern "C" {

AMediaMuxer *AMediaMuxer_new(int fd, OutputFormat format) {
    if (format != AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4 && format != AMEDIAMUXER_OUTPUT_FORMAT_THREE_GPP) return nullptr;
    return make(fd, false);  // a 3GP file has MP4's brand on Android too
}

AMediaMuxer *minato_AMediaMuxer_newThreeGpp(int fd) { return make(fd, true); }

media_status_t AMediaMuxer_delete(AMediaMuxer *muxer) {
    if (muxer == nullptr) return AMEDIA_OK;
    mp4_writer::writer_free(muxer->writer);  // writes the end of one that was not stopped, as Android's
    for (size_t at = 0; at < muxer->count; at++) AMediaFormat_delete(muxer->formats[at]);
    pthread_mutex_destroy(&muxer->mutex);
    free(muxer);
    return AMEDIA_OK;
}

media_status_t AMediaMuxer_setLocation(AMediaMuxer *muxer, float latitude, float longitude) {
    // Outside the globe before the conversion to int, which has no value for a float it cannot hold.
    if (!(latitude >= -91 && latitude <= 91 && longitude >= -181 && longitude <= 181)) return AMEDIA_ERROR_UNKNOWN;
    return translate(mp4_writer::writer_set_location(muxer->writer, static_cast<int>(latitude * 10000),
                                                     static_cast<int>(longitude * 10000)));
}

media_status_t AMediaMuxer_setOrientationHint(AMediaMuxer *muxer, int degrees) {
    return translate(mp4_writer::writer_set_orientation(muxer->writer, degrees));
}

ssize_t AMediaMuxer_addTrack(AMediaMuxer *muxer, const AMediaFormat *format) {
    if (format == nullptr) return AMEDIA_ERROR_UNKNOWN;
    const Lock hold(muxer);
    if (muxer->state != AMediaMuxer::kInitialized) return AMEDIA_ERROR_INVALID_OPERATION;
    AMediaFormat *own = AMediaFormat_new();
    mp4_writer::WriterTrack track;
    int index = mp4_writer::kWriterInvalid;
    if (own != nullptr && AMediaFormat_copy(own, const_cast<AMediaFormat *>(format)) == AMEDIA_OK &&
        track_of(own, &track)) {
        index = mp4_writer::writer_add_track(muxer->writer, track);
    }
    if (index < 0) {
        if (own != nullptr) AMediaFormat_delete(own);
        return translate(index);
    }
    muxer->formats[muxer->count++] = own;  // the writer has as many tracks at most
    return index;
}

media_status_t AMediaMuxer_start(AMediaMuxer *muxer) {
    const Lock hold(muxer);
    if (muxer->state != AMediaMuxer::kInitialized) return AMEDIA_ERROR_INVALID_OPERATION;
    muxer->state = AMediaMuxer::kStarted;
    return translate(mp4_writer::writer_start(muxer->writer));
}

media_status_t AMediaMuxer_stop(AMediaMuxer *muxer) {
    const Lock hold(muxer);
    if (muxer->state != AMediaMuxer::kStarted) return AMEDIA_ERROR_INVALID_OPERATION;
    muxer->state = AMediaMuxer::kStopped;
    return translate(mp4_writer::writer_stop(muxer->writer));
}

media_status_t AMediaMuxer_writeSampleData(AMediaMuxer *muxer, size_t trackIdx, const uint8_t *data,
                                           const AMediaCodecBufferInfo *info) {
    if (info->size < 0 || (data == nullptr && info->size > 0)) return AMEDIA_ERROR_UNKNOWN;
    return translate(mp4_writer::writer_write(muxer->writer, trackIdx, data == nullptr ? data : data + info->offset,
                                              static_cast<size_t>(info->size), info->presentationTimeUs, info->flags));
}

AMediaMuxer *AMediaMuxer_append(int, AppendMode) { return nullptr; }

ssize_t AMediaMuxer_getTrackCount(AMediaMuxer *muxer) {
    const Lock hold(muxer);
    return muxer->state == AMediaMuxer::kStopped ? -1 : static_cast<ssize_t>(muxer->count);
}

AMediaFormat *AMediaMuxer_getTrackFormat(AMediaMuxer *muxer, size_t idx) {
    const Lock hold(muxer);
    if (muxer->state == AMediaMuxer::kStopped || idx >= muxer->count) return nullptr;
    AMediaFormat *copy = AMediaFormat_new();
    if (copy != nullptr && AMediaFormat_copy(copy, muxer->formats[idx]) != AMEDIA_OK) {
        AMediaFormat_delete(copy);
        copy = nullptr;
    }
    return copy;
}

}  // extern "C"
