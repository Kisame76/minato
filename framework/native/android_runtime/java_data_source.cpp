// See java_data_source.h.
#define LOG_TAG "JMediaDataSource-JNI"

#include "java_data_source.h"

#include <fcntl.h>
#include <media/NdkMediaDataSource.h>
#include <string.h>
#include <strings.h>

#include <algorithm>

#include <log/log.h>

namespace android {

namespace {

constexpr jint kBufferSize = 64 * 1024;  // JMediaDataSource's kBufferSize

}  // namespace

JavaDataSource::JavaDataSource(JNIEnv *env, jobject source) {
    env->GetJavaVM(&vm_);
    source_ = env->NewGlobalRef(source);
    jclass type = env->GetObjectClass(source);
    read_at_ = env->GetMethodID(type, "readAt", "(J[BII)I");
    get_size_ = env->GetMethodID(type, "getSize", "()J");
    close_ = env->GetMethodID(type, "close", "()V");
    env->DeleteLocalRef(type);
    jbyteArray bytes = env->NewByteArray(kBufferSize);
    bytes_ = static_cast<jbyteArray>(env->NewGlobalRef(bytes));
    env->DeleteLocalRef(bytes);
}

JNIEnv *JavaDataSource::env() const {
    JNIEnv *env = nullptr;
    vm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    return env;
}

ssize_t JavaDataSource::read(void *userdata, off64_t offset, void *buffer, size_t size) {
    auto *source = static_cast<JavaDataSource *>(userdata);
    std::lock_guard<std::mutex> guard(source->lock_);
    return source->read_cached(offset, static_cast<uint8_t *>(buffer), size);
}

ssize_t JavaDataSource::read_cached(off64_t offset, uint8_t *buffer, size_t size) {
    // A hit first, whatever the size; the cache never starts below 0, so the difference cannot overflow.
    if (offset >= cached_offset_ && static_cast<uint64_t>(offset - cached_offset_) < cached_size_) {
        const size_t at = static_cast<size_t>(offset - cached_offset_);
        const size_t have = cached_size_ - at;
        if (size <= have) {
            memcpy(buffer, cache_ + at, size);
            return static_cast<ssize_t>(size);
        }
        memcpy(buffer, cache_ + at, have);
        const ssize_t more = read_cached(offset + static_cast<off64_t>(have), buffer + have, size - have);
        return more < 0 ? more : static_cast<ssize_t>(have) + more;
    }
    if (size >= kCacheSize) {
        return read_all(offset, buffer, size);  // the cache stays as it is
    }
    const ssize_t got = read_all(offset, cache_, kCacheSize);
    if (got <= 0 || offset < 0) {  // TinyCacheSource CHECKs an offset of at least 0; one below is not kept here
        cached_offset_ = 0;
        cached_size_ = 0;
        if (got <= 0) return got;
        const size_t count = std::min(size, static_cast<size_t>(got));
        memcpy(buffer, cache_, count);
        return static_cast<ssize_t>(count);
    }
    cached_offset_ = offset;
    cached_size_ = static_cast<size_t>(got);
    const size_t count = std::min(size, cached_size_);
    memcpy(buffer, cache_, count);
    return static_cast<ssize_t>(count);
}

ssize_t JavaDataSource::read_all(off64_t offset, uint8_t *buffer, size_t size) {
    size_t total = 0;
    while (total < size) {
        const off64_t at = static_cast<off64_t>(static_cast<uint64_t>(offset) + total);  // wraps as AOSP's sum does
        const ssize_t got = read_java(at, buffer + total, size - total);
        if (got < 0) return got;  // -1, never ERROR_END_OF_STREAM, which alone keeps the bytes read before it
        if (got == 0) break;      // the end: the bytes so far
        total += static_cast<size_t>(got);
    }
    return static_cast<ssize_t>(total);
}

ssize_t JavaDataSource::read_java(off64_t offset, uint8_t *buffer, size_t size) {
    if (failed_) return -1;
    if (size > static_cast<size_t>(kBufferSize)) size = kBufferSize;
    JNIEnv *env = this->env();
    const jint read = env->CallIntMethod(source_, read_at_, static_cast<jlong>(offset), bytes_, 0,
                                         static_cast<jint>(size));
    if (env->ExceptionCheck()) {
        ALOGW("An exception occurred in readAt()");
        env->ExceptionClear();
        failed_ = true;
        return -1;
    }
    if (read == -1) return 0;  // the end
    if (read < 0 || static_cast<size_t>(read) > size) {
        failed_ = true;
        return -1;
    }
    env->GetByteArrayRegion(bytes_, 0, read, reinterpret_cast<jbyte *>(buffer));
    return read;
}

ssize_t JavaDataSource::size(void *userdata) {
    auto *source = static_cast<JavaDataSource *>(userdata);
    std::lock_guard<std::mutex> guard(source->lock_);
    if (source->failed_) return -1;
    if (!source->sized_) {
        JNIEnv *env = source->env();
        const jlong size = env->CallLongMethod(source->source_, source->get_size_);
        if (env->ExceptionCheck()) {
            ALOGW("An exception occurred in getSize()");
            env->ExceptionClear();
            source->failed_ = true;
            return -1;
        }
        source->size_ = size < 0 ? -1 : size;
        source->sized_ = true;
    }
    return static_cast<ssize_t>(source->size_);
}

void JavaDataSource::close(void *userdata) {
    auto *source = static_cast<JavaDataSource *>(userdata);
    std::lock_guard<std::mutex> guard(source->lock_);
    JNIEnv *env = source->env();
    env->CallVoidMethod(source->source_, source->close_);
    source->failed_ = true;  // closed is as failed
}

media_status_t JavaDataSource::open(AMediaExtractor *extractor) {
    AMediaDataSource *functions = AMediaDataSource_new();
    AMediaDataSource_setUserdata(functions, this);
    AMediaDataSource_setReadAt(functions, read);
    AMediaDataSource_setGetSize(functions, size);
    AMediaDataSource_setClose(functions, close);
    const media_status_t status = AMediaExtractor_setDataSourceCustom(extractor, functions);
    AMediaDataSource_delete(functions);  // the extractor keeps its functions
    if (status != AMEDIA_OK) {
        for (int time = 0; time < 2; time++) {
            close(this);
            if (env()->ExceptionCheck()) env()->ExceptionClear();  // the caller throws its own
        }
    }
    return status;
}

void JavaDataSource::destroy(JNIEnv *env, JavaDataSource *source) {
    if (source == nullptr) return;
    env->DeleteGlobalRef(source->source_);
    env->DeleteGlobalRef(source->bytes_);
    delete source;
}

int open_media_path(const char *path) {
    if (strncasecmp(path, "http://", 7) == 0 || strncasecmp(path, "https://", 8) == 0 ||
        strncasecmp(path, "data:", 5) == 0) {
        return -1;
    }
    return ::open(strncasecmp(path, "file://", 7) == 0 ? path + 7 : path, O_RDONLY | O_LARGEFILE | O_CLOEXEC);
}

}  // namespace android
