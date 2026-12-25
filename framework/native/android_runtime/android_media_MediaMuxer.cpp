// Ours in place of AOSP's media/jni/android_media_MediaMuxer.cpp: MediaMuxer's natives on libmediandk's AMediaMuxer
// (runtime/android/media_muxer.cpp), which answers as Android's MediaMuxer, following the tag's JNI: each failure is
// the tag's exception with its message. A descriptor that is none is an IllegalArgumentException, one that cannot be
// written an IOException. The app keeps its descriptor; the muxer writes to a duplicate. A muxer released without its
// stop still writes the file's end.
#define LOG_TAG "MediaMuxer-JNI"

#include <fcntl.h>
#include <jni.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaMuxer.h>
#include <nativehelper/JNIHelp.h>

#include <memory>
#include <new>

#include "core_jni_helpers.h"

namespace android {

// android_media_MediaCodec.cpp's: a format of the keys and values its Java side takes; null with an exception thrown.
AMediaFormat *media_format_of(JNIEnv *env, jobjectArray keys, jobjectArray values);

namespace {

jmethodID gBufferArray;  // ByteBuffer.array

/// The muxer behind the handle; null with an IllegalStateException thrown for one that is released.
AMediaMuxer *live(JNIEnv *env, jlong handle) {
    if (handle == 0) jniThrowException(env, "java/lang/IllegalStateException", "Muxer was not set up correctly");
    return reinterpret_cast<AMediaMuxer *>(handle);
}

void check(JNIEnv *env, media_status_t status, const char *message) {
    if (status != AMEDIA_OK) jniThrowException(env, "java/lang/IllegalStateException", message);
}

jlong MediaMuxer_setup(JNIEnv *env, jclass, jobject descriptor, jint format) {
    const int fd = jniGetFDFromFileDescriptor(env, descriptor);
    const int flags = fcntl(fd, F_GETFL);
    if (flags == -1) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "Invalid file descriptor");
        return 0;
    }
    if ((flags & (O_RDWR | O_WRONLY)) == 0) {
        jniThrowException(env, "java/io/IOException",
                          "File descriptor is not in read-write mode or write-only mode");
        return 0;
    }
    AMediaMuxer *muxer = AMediaMuxer_new(fd, static_cast<OutputFormat>(format));
    if (muxer == nullptr) jniThrowException(env, "java/lang/IllegalArgumentException", "Muxer creation failed");
    return reinterpret_cast<jlong>(muxer);
}

void MediaMuxer_release(JNIEnv *, jclass, jlong handle) {
    AMediaMuxer_delete(reinterpret_cast<AMediaMuxer *>(handle));
}

jint MediaMuxer_addTrack(JNIEnv *env, jclass, jlong handle, jobjectArray keys, jobjectArray values) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer == nullptr) return -1;
    AMediaFormat *format = media_format_of(env, keys, values);
    if (format == nullptr) return -1;
    const ssize_t track = AMediaMuxer_addTrack(muxer, format);
    AMediaFormat_delete(format);
    if (track >= 0) return static_cast<jint>(track);
    jniThrowException(env, "java/lang/IllegalStateException", "Failed to add the track to the muxer");
    return -1;
}

void MediaMuxer_setOrientationHint(JNIEnv *env, jclass, jlong handle, jint degrees) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer != nullptr) check(env, AMediaMuxer_setOrientationHint(muxer, degrees), "Failed to set orientation hint");
}

void MediaMuxer_setLocation(JNIEnv *env, jclass, jlong handle, jint latitude, jint longitude) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer == nullptr) return;
    // In 1/10000 degrees, which the NDK's function multiplies again: half a unit more keeps the product's int.
    const auto degrees = [](jint value) { return (static_cast<float>(value) + (value < 0 ? -0.25f : 0.25f)) / 10000; };
    check(env, AMediaMuxer_setLocation(muxer, degrees(latitude), degrees(longitude)), "Failed to set location");
}

void MediaMuxer_start(JNIEnv *env, jclass, jlong handle) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer != nullptr) check(env, AMediaMuxer_start(muxer), "Failed to start the muxer");
}

void MediaMuxer_stop(JNIEnv *env, jclass, jlong handle) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer != nullptr) {
        check(env, AMediaMuxer_stop(muxer), "Error during stop(), muxer would have stopped already");
    }
}

void MediaMuxer_writeSampleData(JNIEnv *env, jclass, jlong handle, jint track, jobject buffer, jint offset, jint size,
                                jlong time, jint flags) {
    AMediaMuxer *muxer = live(env, handle);
    if (muxer == nullptr) return;
    // The tag's: a direct buffer's memory, else the whole backing array; the sample at `offset`.
    auto *data = static_cast<uint8_t *>(env->GetDirectBufferAddress(buffer));
    jbyteArray array = nullptr;
    jlong capacity = 0;
    if (data != nullptr) {
        capacity = env->GetDirectBufferCapacity(buffer);
    } else {
        array = static_cast<jbyteArray>(env->CallObjectMethod(buffer, gBufferArray));
        if (env->ExceptionCheck() || array == nullptr) {
            env->ExceptionClear();
            jniThrowException(env, "java/lang/IllegalArgumentException", "byteArray is null");
            return;
        }
        capacity = env->GetArrayLength(array);
    }
    if (offset < 0 || size < 0 || static_cast<jlong>(offset) + size > capacity) {
        jniThrowException(env, "java/lang/IllegalArgumentException", "sample has a wrong size");
        return;
    }
    std::unique_ptr<uint8_t[]> copy;
    if (array != nullptr) {
        copy.reset(new (std::nothrow) uint8_t[static_cast<size_t>(size) + 1]);
        if (copy == nullptr) {
            jniThrowException(env, "java/lang/OutOfMemoryError", nullptr);
            return;
        }
        env->GetByteArrayRegion(array, offset, size, reinterpret_cast<jbyte *>(copy.get()));
        env->DeleteLocalRef(array);
        data = copy.get();
        offset = 0;
    }
    const AMediaCodecBufferInfo info = {offset, size, time, static_cast<uint32_t>(flags)};
    check(env, AMediaMuxer_writeSampleData(muxer, static_cast<size_t>(track), data, &info),
          "writeSampleData returned an error");
}

const JNINativeMethod gMethods[] = {
        {"nativeSetup", "(Ljava/io/FileDescriptor;I)J", (void *)MediaMuxer_setup},
        {"nativeRelease", "(J)V", (void *)MediaMuxer_release},
        {"nativeAddTrack", "(J[Ljava/lang/String;[Ljava/lang/Object;)I", (void *)MediaMuxer_addTrack},
        {"nativeSetOrientationHint", "(JI)V", (void *)MediaMuxer_setOrientationHint},
        {"nativeSetLocation", "(JII)V", (void *)MediaMuxer_setLocation},
        {"nativeStart", "(J)V", (void *)MediaMuxer_start},
        {"nativeWriteSampleData", "(JILjava/nio/ByteBuffer;IIJI)V", (void *)MediaMuxer_writeSampleData},
        {"nativeStop", "(J)V", (void *)MediaMuxer_stop},
};

}  // namespace

int register_android_media_MediaMuxer(JNIEnv *env) {
    gBufferArray = GetMethodIDOrDie(env, FindClassOrDie(env, "java/nio/ByteBuffer"), "array", "()[B");
    return RegisterMethodsOrDie(env, "android/media/MediaMuxer", gMethods, NELEM(gMethods));
}

}  // namespace android
