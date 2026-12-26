// An app's android.media.MediaDataSource as an AMediaExtractor's source, for the natives of MediaExtractor and
// MediaMetadataRetriever, following the tag's JMediaDataSource (android_media_MediaDataSource.cpp): reads of at most
// 64 KiB through one byte array, -1 the end; an exception, another negative answer or more bytes than asked an error
// from then on; getSize below 0 unknown. Both natives put the source behind CreateDataSourceFromIDataSource, and so
// are its reads here: CallbackDataSource's readAt reads until the size asked, the end or an error, and in front of it
// TinyCacheSource answers a read under kCacheSize (2 KiB) from a cache it fills with 2 KiB from the read's offset, so
// such a read fails when the source fails anywhere in those 2 KiB [verified at android-15.0.0_r1:
// CallbackDataSource.cpp and include/CallbackDataSource.h, InterfaceUtils.cpp, MetadataRetrieverClient.cpp,
// android_media_MediaExtractor.cpp].
#pragma once

#include <jni.h>
#include <media/NdkMediaExtractor.h>
#include <stdint.h>
#include <sys/types.h>

#include <mutex>

namespace android {

class JavaDataSource {
public:
    /// The app's source, its three methods found: `source` is not null.
    JavaDataSource(JNIEnv *env, jobject source);

    /// Gives it to the extractor, which closes it when it goes. When the extractor does not take it, the source is
    /// closed twice at once, as Android 15's is (the extractor service's side and the app's bridge each close it).
    media_status_t open(AMediaExtractor *extractor);

    /// Frees the source, after the extractor that read it.
    static void destroy(JNIEnv *env, JavaDataSource *source);

private:
    ~JavaDataSource() = default;
    static ssize_t read(void *userdata, off64_t offset, void *buffer, size_t size);
    // TinyCacheSource's readAt, then CallbackDataSource's, then JMediaDataSource's: lock_ is held.
    ssize_t read_cached(off64_t offset, uint8_t *buffer, size_t size);
    ssize_t read_all(off64_t offset, uint8_t *buffer, size_t size);
    ssize_t read_java(off64_t offset, uint8_t *buffer, size_t size);
    static ssize_t size(void *userdata);
    static void close(void *userdata);
    JNIEnv *env() const;

    JavaVM *vm_ = nullptr;
    jobject source_ = nullptr;  // global
    jbyteArray bytes_ = nullptr;  // global
    jmethodID read_at_ = nullptr, get_size_ = nullptr, close_ = nullptr;
    std::mutex lock_;
    bool failed_ = false;  // an exception, a bad answer or close: every read fails from then on
    bool sized_ = false;
    jlong size_ = 0;
    static constexpr size_t kCacheSize = 2048;  // TinyCacheSource's
    uint8_t cache_[kCacheSize];
    off64_t cached_offset_ = 0;
    size_t cached_size_ = 0;
};

/// The descriptor of the file a media path names, as DataSourceFactory::CreateFromURI opens it without an http
/// service: "file://" and any path but an http, https or data URL. The caller closes it; -1 for none.
int open_media_path(const char *path);

}  // namespace android
