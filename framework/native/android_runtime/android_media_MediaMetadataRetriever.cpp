// Ours in place of AOSP's media/jni/android_media_MediaMetadataRetriever.cpp and the media server's
// StagefrightMetadataRetriever.cpp and MetadataRetrieverClient.cpp: MediaMetadataRetriever's natives on libmediandk's
// AMediaExtractor and AMediaCodec, following the tag's [verified at android-15.0.0_r1; the answers checked against the
// emulator by media-retriever-test]:
// - Sources: a descriptor's range, cut at the file's end (an offset at or past it, or a negative value, is refused), a
//   path, and a MediaDataSource. One that does not open is a RuntimeException with the status, and the retriever goes
//   on with the source it had. http, https and data URLs do not open (a named limit, as MediaExtractor's).
// - Metadata: the file's tags (runtime/android/media_tags.h) and what StagefrightMetadataRetriever::parseMetaData takes
//   from the tracks, read when the first key is asked for.
// - Not here: frames (getFrameAtTime answers null and getFrameAtIndex has none, until the frame reader lands) and HEIF
//   and AVIF images (the image calls answer null): named limits.
// Every call on a released retriever is an IllegalStateException.
#define LOG_TAG "MediaMetadataRetrieverJNI"

#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <nativehelper/JNIHelp.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>

#include <log/log.h>

#include <APKRuntime/media_extractor.h>

#include "core_jni_helpers.h"
#include "java_data_source.h"

namespace android {

namespace {

constexpr const char *kClassPathName = "android/media/MediaMetadataRetriever";
constexpr int32_t kUnknownError = INT32_MIN, kBadValue = -EINVAL;  // status_t's, which the exceptions name

// MediaMetadataRetriever's METADATA_KEY_* that Minato's files give.
enum MetadataKey {
    kCdTrackNumber = 0, kAlbum = 1, kArtist = 2, kAuthor = 3, kComposer = 4, kDate = 5, kGenre = 6, kTitle = 7,
    kYear = 8, kDuration = 9, kNumTracks = 10, kWriter = 11, kMimeType = 12, kAlbumArtist = 13, kDiscNumber = 14,
    kCompilation = 15, kHasAudio = 16, kHasVideo = 17, kVideoWidth = 18, kVideoHeight = 19, kBitrate = 20,
    kLocation = 23, kVideoRotation = 24, kVideoFrameCount = 32, kColorStandard = 35, kColorTransfer = 36,
    kColorRange = 37, kSampleRate = 38, kBitsPerSample = 39, kVideoCodecMimeType = 40,
};

struct {
    jfieldID context;  // mNativeContext
} gFields;

// libmediandk's private functions (APKRT_PRIVATE), looked up once; the process ends without one, as the two are built
// together.
struct ExtractorCalls {
    decltype(&minato_AMediaExtractor_getTag) get_tag = nullptr;
    decltype(&minato_AMediaExtractor_getSourceSize) source_size = nullptr;
};

const ExtractorCalls &extractor_calls() {
    static const ExtractorCalls calls = [] {
        ExtractorCalls found;
        void *library = dlopen("libmediandk.so", RTLD_NOW);
        auto look_up = [library](auto &call, const char *name) {
            call = reinterpret_cast<std::remove_reference_t<decltype(call)>>(dlsym(library, name));
            LOG_ALWAYS_FATAL_IF(call == nullptr, "libmediandk.so lacks %s", name);
        };
        look_up(found.get_tag, "minato_AMediaExtractor_getTag");
        look_up(found.source_size, "minato_AMediaExtractor_getSourceSize");
        return found;
    }();
    return calls;
}

// One source: the extractor, what it reads through, and what was asked of it.
struct Media {
    AMediaExtractor *extractor = AMediaExtractor_new();
    JavaDataSource *source = nullptr;
    std::map<int, std::string> metadata;
    bool parsed = false;
};

// A Java retriever's native side. `lock` is held by each call on it, as the media server's client holds its own,
// but not while an app's MediaDataSource is closed (its close() may call the retriever).
struct Retriever {
    std::mutex lock;
    std::unique_ptr<Media> media;
    bool released = false;  // a source that arrives later is closed, not kept
};

std::mutex gLock;  // of every mNativeContext, which holds a std::shared_ptr<Retriever>

void close_media(JNIEnv *env, std::unique_ptr<Media> media) {
    if (media == nullptr) return;
    AMediaExtractor_delete(media->extractor);  // closes a source it took
    if (env->ExceptionCheck()) {
        // What the app's MediaDataSource.close() threw: Android's retriever closes it on a binder thread when the
        // media service lets go of it, so the app's own call never sees it.
        ALOGW("An exception occurred in close()");
        env->ExceptionClear();
    }
    JavaDataSource::destroy(env, media->source);
}

/// The retriever, or null with an IllegalStateException for a released one.
std::shared_ptr<Retriever> live(JNIEnv *env, jobject thiz) {
    std::lock_guard<std::mutex> guard(gLock);
    auto *holder = reinterpret_cast<std::shared_ptr<Retriever> *>(env->GetLongField(thiz, gFields.context));
    if (holder == nullptr) {
        jniThrowException(env, "java/lang/IllegalStateException", "No retriever available");
        return nullptr;
    }
    return *holder;
}

void throw_status(JNIEnv *env, const char *message, int32_t status) {
    char text[96];
    snprintf(text, sizeof text, "%s: status = 0x%X", message, static_cast<unsigned>(status));
    jniThrowException(env, "java/lang/RuntimeException", text);
}

// The new source in place of the one before, or that one kept and the exception. A retriever released while the
// source opened closes it.
void take(JNIEnv *env, Retriever &retriever, std::unique_ptr<Media> media, int32_t status, const char *message) {
    {
        std::lock_guard<std::mutex> guard(retriever.lock);
        if (status == 0 && !retriever.released) std::swap(retriever.media, media);
    }
    close_media(env, std::move(media));
    if (status != 0) throw_status(env, message, status);
}

// A path in an app's private storage, with or without "file://".
bool is_private_path(const std::string &path) {
    const size_t start = strncasecmp(path.c_str(), "file://", 7) == 0 ? 7 : 0;
    for (const char *folder : {"/data/user/", "/data/data/", "/data/user_de/"}) {
        if (path.compare(start, strlen(folder), folder) == 0) return true;
    }
    return false;
}

int32_t open_descriptor(Media &media, int fd, int64_t offset, int64_t length) {
    struct stat file;
    if (fstat(fd, &file) != 0 || offset >= file.st_size) return kBadValue;
    length = std::min<int64_t>(length, file.st_size - offset);
    return AMediaExtractor_setDataSourceFd(media.extractor, fd, offset, length) == AMEDIA_OK ? 0 : kUnknownError;
}

void Retriever_setDataSourceAndHeaders(JNIEnv *env, jobject thiz, jobject, jstring path_object, jobjectArray,
                                       jobjectArray) {
    const std::shared_ptr<Retriever> retriever = live(env, thiz);
    if (retriever == nullptr) return;
    if (path_object == nullptr) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "Null pointer");
        return;
    }
    const char *chars = env->GetStringUTFChars(path_object, nullptr);
    if (chars == nullptr) return;
    const std::string path = chars;
    env->ReleaseStringUTFChars(path_object, chars);
    if (path.rfind("mem://", 0) == 0) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid pathname");
        return;
    }
    // This form's path is opened by Android's media service, which cannot read an app's private files: 0xFFFFFFEA
    // on Android 15's AVD for a file of the app's cache (a plain path or a file Uri is opened by the app, as an fd).
    if (is_private_path(path)) {
        throw_status(env, "setDataSource failed", kBadValue);
        return;
    }
    auto media = std::make_unique<Media>();
    int32_t status = kUnknownError;
    if (const int fd = open_media_path(path.c_str()); fd >= 0) {
        status = open_descriptor(*media, fd, 0, INT64_MAX) == 0 ? 0 : kUnknownError;
        close(fd);  // the extractor keeps its own
    }
    take(env, *retriever, std::move(media), status, "setDataSource failed");
}

void Retriever_setDataSourceFd(JNIEnv *env, jobject thiz, jobject descriptor, jlong offset, jlong length) {
    const std::shared_ptr<Retriever> retriever = live(env, thiz);
    if (retriever == nullptr) return;
    const int fd = descriptor != nullptr ? jniGetFDFromFileDescriptor(env, descriptor) : -1;
    if (fd < 0 || offset < 0 || length < 0) {
        jniThrowException(env, "java/lang/IllegalArgumentException", nullptr);
        return;
    }
    auto media = std::make_unique<Media>();
    const int32_t status = open_descriptor(*media, fd, offset, length);
    take(env, *retriever, std::move(media), status, "setDataSource failed");
}

void Retriever_setDataSourceCallback(JNIEnv *env, jobject thiz, jobject callback) {
    const std::shared_ptr<Retriever> retriever = live(env, thiz);
    if (retriever == nullptr) return;
    if (callback == nullptr) {
        jniThrowException(env, "java/lang/IllegalArgumentException", nullptr);
        return;
    }
    auto media = std::make_unique<Media>();
    media->source = new JavaDataSource(env, callback);
    const int32_t status = media->source->open(media->extractor) == AMEDIA_OK ? 0 : kUnknownError;
    take(env, *retriever, std::move(media), status, "setDataSourceCallback failed");
}

struct Format {
    explicit Format(AMediaFormat *format) : format(format) {}
    ~Format() {
        if (format != nullptr) AMediaFormat_delete(format);
    }
    Format(const Format &) = delete;
    Format &operator=(const Format &) = delete;
    int32_t number(const char *key, int32_t missing) const {
        int32_t value = 0;
        return format != nullptr && AMediaFormat_getInt32(format, key, &value) ? value : missing;
    }
    std::string text(const char *key) const {
        const char *value = nullptr;
        return format != nullptr && AMediaFormat_getString(format, key, &value) ? value : "";
    }
    AMediaFormat *format;
};

void parse_tags(Media &media) {
    static const struct {
        minato_media_tag tag;
        MetadataKey key;
    } kMap[] = {
            {MINATO_MEDIA_TAG_TRACK_NUMBER, kCdTrackNumber},
            {MINATO_MEDIA_TAG_DISC_NUMBER, kDiscNumber},
            {MINATO_MEDIA_TAG_ALBUM, kAlbum},
            {MINATO_MEDIA_TAG_ARTIST, kArtist},
            {MINATO_MEDIA_TAG_ALBUM_ARTIST, kAlbumArtist},
            {MINATO_MEDIA_TAG_AUTHOR, kAuthor},
            {MINATO_MEDIA_TAG_COMPOSER, kComposer},
            {MINATO_MEDIA_TAG_DATE, kDate},
            {MINATO_MEDIA_TAG_GENRE, kGenre},
            {MINATO_MEDIA_TAG_TITLE, kTitle},
            {MINATO_MEDIA_TAG_YEAR, kYear},
            {MINATO_MEDIA_TAG_WRITER, kWriter},
            {MINATO_MEDIA_TAG_COMPILATION, kCompilation},
            {MINATO_MEDIA_TAG_LOCATION, kLocation},
    };
    for (const auto &entry : kMap) {
        const uint8_t *data = nullptr;
        size_t size = 0;
        if (extractor_calls().get_tag(media.extractor, entry.tag, &data, &size) != 0) {
            media.metadata[entry.key].assign(reinterpret_cast<const char *>(data), size);
        }
    }
}

// StagefrightMetadataRetriever::parseMetaData.
void parse(Media &media) {
    if (media.parsed) return;
    media.parsed = true;
    std::map<int, std::string> &out = media.metadata;
    const Format file(AMediaExtractor_getFileFormat(media.extractor));
    std::string mime = file.text(AMEDIAFORMAT_KEY_MIME);
    // parseMetaData returns when the extractor has no file metadata: a file that sniffs as a container but cannot be
    // read (a movie cut off) has no keys at all, its source taken all the same.
    if (mime.empty()) return;
    out[kMimeType] = std::move(mime);
    parse_tags(media);
    const size_t tracks = AMediaExtractor_getTrackCount(media.extractor);
    out[kNumTracks] = std::to_string(tracks);
    bool audio = false, video = false;
    int32_t audio_bitrate = -1;
    int64_t longest_us = 0;
    for (size_t index = 0; index < tracks; index++) {
        const Format track(AMediaExtractor_getTrackFormat(media.extractor, index));
        if (track.format == nullptr) continue;
        int64_t duration_us = 0;
        if (AMediaFormat_getInt64(track.format, AMEDIAFORMAT_KEY_DURATION, &duration_us)) {
            longest_us = std::max(longest_us, duration_us);
        }
        const std::string mime = track.text(AMEDIAFORMAT_KEY_MIME);
        if (!audio && mime.rfind("audio/", 0) == 0) {
            audio = true;
            audio_bitrate = track.number(AMEDIAFORMAT_KEY_BIT_RATE, -1);
            const int32_t bits = track.number("bits-per-sample", -1);
            const int32_t rate = track.number(AMEDIAFORMAT_KEY_SAMPLE_RATE, -1);
            if (bits >= 0) out[kBitsPerSample] = std::to_string(bits);
            if (rate >= 0) out[kSampleRate] = std::to_string(rate);
        } else if (!video && mime.rfind("video/", 0) == 0) {
            const int32_t width = track.number(AMEDIAFORMAT_KEY_WIDTH, -1);
            const int32_t height = track.number(AMEDIAFORMAT_KEY_HEIGHT, -1);
            if (width < 0 || height < 0) continue;
            video = true;
            out[kHasVideo] = "yes";
            out[kVideoWidth] = std::to_string(width);
            out[kVideoHeight] = std::to_string(height);
            out[kVideoRotation] = std::to_string(track.number("rotation-degrees", 0));
            out[kVideoCodecMimeType] = mime;
            if (const int32_t frames = track.number("frame-count", 0); frames > 0) {
                out[kVideoFrameCount] = std::to_string(frames);
            }
            const int32_t standard = track.number("color-standard", -1), range = track.number("color-range", -1);
            const int32_t transfer = track.number("color-transfer", -1);
            if (standard >= 0 && range >= 0 && transfer >= 0) {
                out[kColorStandard] = std::to_string(standard);
                out[kColorTransfer] = std::to_string(transfer);
                out[kColorRange] = std::to_string(range);
            }
        }
    }
    out[kDuration] = std::to_string((longest_us > INT64_MAX - 500 ? INT64_MAX : longest_us + 500) / 1000);
    if (audio) out[kHasAudio] = "yes";
    if (tracks == 1 && audio && audio_bitrate >= 0) {
        out[kBitrate] = std::to_string(audio_bitrate);
    } else if (const int64_t size = extractor_calls().source_size(media.extractor); size >= 0) {
        // Android divides in double precision and converts, so that no duration gives int64_t's end.
        const double rate = static_cast<double>(size) * 8e6 / static_cast<double>(longest_us);
        out[kBitrate] = std::to_string(std::isnan(rate)              ? 0
                                       : rate >= 9223372036854775807.0 ? INT64_MAX
                                                                       : static_cast<int64_t>(rate));
    }
}

jstring Retriever_extractMetadata(JNIEnv *env, jobject thiz, jint key) {
    const std::shared_ptr<Retriever> retriever = live(env, thiz);
    if (retriever == nullptr) return nullptr;
    std::lock_guard<std::mutex> guard(retriever->lock);
    if (retriever->media == nullptr) return nullptr;
    parse(*retriever->media);
    const auto found = retriever->media->metadata.find(key);
    // Every text is valid UTF-8: the tags' (media_tags.h), the formats' names and numbers.
    return found == retriever->media->metadata.end() ? nullptr : env->NewStringUTF(found->second.c_str());
}

jbyteArray Retriever_getEmbeddedPicture(JNIEnv *env, jobject thiz, jint) {
    const std::shared_ptr<Retriever> retriever = live(env, thiz);
    if (retriever == nullptr) return nullptr;
    std::lock_guard<std::mutex> guard(retriever->lock);
    const uint8_t *data = nullptr;
    size_t size = 0;  // at most media_tags.h's kMaxPicture
    if (retriever->media == nullptr ||
        extractor_calls().get_tag(retriever->media->extractor, MINATO_MEDIA_TAG_PICTURE, &data, &size) == 0) {
        return nullptr;
    }
    jbyteArray picture = env->NewByteArray(static_cast<jsize>(size));
    if (picture == nullptr) return nullptr;  // OutOfMemoryError is thrown
    env->SetByteArrayRegion(picture, 0, static_cast<jsize>(size), reinterpret_cast<const jbyte *>(data));
    return picture;
}

jobject Retriever_getFrameAtTime(JNIEnv *env, jobject thiz, jlong, jint, jint, jint, jobject) {
    live(env, thiz);
    return nullptr;
}

// As the tag's answer for a file whose frames do not decode.
jobject Retriever_getFrameAtIndex(JNIEnv *env, jobject thiz, jint, jint, jobject) {
    if (live(env, thiz) != nullptr) {
        jniThrowException(env, "java/lang/IllegalStateException", "No frames from retriever");
    }
    return nullptr;
}

jobject Retriever_getImageAtIndex(JNIEnv *env, jobject thiz, jint, jobject) {
    live(env, thiz);
    return nullptr;
}

jobject Retriever_getThumbnailImageAtIndex(JNIEnv *env, jobject thiz, jint, jobject, jint, jint) {
    live(env, thiz);
    return nullptr;
}

void Retriever_release(JNIEnv *env, jobject thiz) {
    std::unique_ptr<std::shared_ptr<Retriever>> holder;
    {
        std::lock_guard<std::mutex> guard(gLock);
        holder.reset(reinterpret_cast<std::shared_ptr<Retriever> *>(env->GetLongField(thiz, gFields.context)));
        env->SetLongField(thiz, gFields.context, 0);
    }
    if (holder == nullptr) return;
    std::unique_ptr<Media> media;
    {
        // After a call that runs on another thread, which holds the retriever itself.
        std::lock_guard<std::mutex> guard((*holder)->lock);
        (*holder)->released = true;
        media = std::move((*holder)->media);
    }
    close_media(env, std::move(media));
}

void Retriever_init(JNIEnv *env, jclass clazz) {
    gFields.context = GetFieldIDOrDie(env, clazz, "mNativeContext", "J");
}

void Retriever_setup(JNIEnv *env, jobject thiz) {
    auto *holder = new std::shared_ptr<Retriever>(std::make_shared<Retriever>());
    env->SetLongField(thiz, gFields.context, reinterpret_cast<jlong>(holder));
}

const JNINativeMethod gMethods[] = {
        {"_setDataSource", "(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V",
         (void *)Retriever_setDataSourceAndHeaders},
        {"_setDataSource", "(Ljava/io/FileDescriptor;JJ)V", (void *)Retriever_setDataSourceFd},
        {"_setDataSource", "(Landroid/media/MediaDataSource;)V", (void *)Retriever_setDataSourceCallback},
        {"_getFrameAtTime",
         "(JIIILandroid/media/MediaMetadataRetriever$BitmapParams;)Landroid/graphics/Bitmap;",
         (void *)Retriever_getFrameAtTime},
        {"_getImageAtIndex", "(ILandroid/media/MediaMetadataRetriever$BitmapParams;)Landroid/graphics/Bitmap;",
         (void *)Retriever_getImageAtIndex},
        {"getThumbnailImageAtIndex",
         "(ILandroid/media/MediaMetadataRetriever$BitmapParams;II)Landroid/graphics/Bitmap;",
         (void *)Retriever_getThumbnailImageAtIndex},
        {"_getFrameAtIndex", "(IILandroid/media/MediaMetadataRetriever$BitmapParams;)Ljava/util/List;",
         (void *)Retriever_getFrameAtIndex},
        {"nativeExtractMetadata", "(I)Ljava/lang/String;", (void *)Retriever_extractMetadata},
        {"getEmbeddedPicture", "(I)[B", (void *)Retriever_getEmbeddedPicture},
        {"release", "()V", (void *)Retriever_release},
        {"native_finalize", "()V", (void *)Retriever_release},
        {"native_setup", "()V", (void *)Retriever_setup},
        {"native_init", "()V", (void *)Retriever_init},
};

}  // namespace

int register_android_media_MediaMetadataRetriever(JNIEnv *env) {
    return RegisterMethodsOrDie(env, kClassPathName, gMethods, NELEM(gMethods));
}

}  // namespace android
