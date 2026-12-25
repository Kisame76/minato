// Ours: the natives of MediaRecorder's audio recording (framework/managers/android/media/MediaRecorder.java), which on
// Android stand on libmediaplayerservice's StagefrightRecorder and the audio server. A recording reads the microphone
// as AudioRecord's natives do, an AAudio input stream in float32 (runtime/android/aaudio.cpp, which reads the host's
// microphone and needs RECORD_AUDIO's grant), and media_recorder_bridge.cpp moves it through libmediandk's AAC encoder
// and muxer into the MPEG-4 or 3GPP file MediaRecorder.setOutputFile opened. nativeStart answers a handle or 0 when the
// recording could not start (no grant, a rate or channels the encoder refuses, no encoder); nativeStop finishes the
// file; nativeRelease ends a recording that was not stopped.
#include <aaudio/AAudio.h>
#include <errno.h>
#include <jni.h>
#include <nativehelper/JNIHelp.h>
#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "core_jni_helpers.h"
#include "media_recorder_bridge.h"

namespace android {
namespace {

constexpr int64_t kSlice = 20'000'000;  // ns: how long a read waits for the microphone before the thread looks again

/// One recording's microphone and its MediaRecorder, which the recording has until its end (drop_microphone).
struct Microphone {
    JavaVM *vm = nullptr;
    jweak recorder = nullptr;
    AAudioStream *stream = nullptr;
    uint32_t channels = 0;
    std::vector<float> samples;
};

int open_microphone(void *context, uint32_t rate, uint32_t channels) {
    auto &microphone = *static_cast<Microphone *>(context);
    AAudioStreamBuilder *builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return -ENOMEM;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(rate));
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(channels));
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    const aaudio_result_t opened = AAudioStreamBuilder_openStream(builder, &microphone.stream);
    AAudioStreamBuilder_delete(builder);
    if (opened != AAUDIO_OK) {
        microphone.stream = nullptr;
        return -EACCES;  // the runtime's input refuses without RECORD_AUDIO's grant (ADR-0064)
    }
    if (AAudioStream_requestStart(microphone.stream) != AAUDIO_OK) {
        AAudioStream_close(microphone.stream);
        microphone.stream = nullptr;
        return -EIO;
    }
    microphone.channels = channels;
    return 0;
}

long read_microphone(void *context, int16_t *pcm, uint32_t frames) {
    auto &microphone = *static_cast<Microphone *>(context);
    if (microphone.stream == nullptr) return -EIO;
    microphone.samples.resize(static_cast<size_t>(frames) * microphone.channels);
    const aaudio_result_t got =
        AAudioStream_read(microphone.stream, microphone.samples.data(), static_cast<int32_t>(frames), kSlice);
    if (got < 0) return -EIO;
    const size_t count = static_cast<size_t>(got) * microphone.channels;
    for (size_t index = 0; index < count; ++index) {
        const float sample = std::clamp(microphone.samples[index], -1.0f, 1.0f);
        pcm[index] = static_cast<int16_t>(std::lrintf(sample * 32767.0f));
    }
    return got;
}

void close_microphone(void *context) {
    auto &microphone = *static_cast<Microphone *>(context);
    if (microphone.stream == nullptr) return;
    AAudioStream_requestStop(microphone.stream);
    AAudioStream_close(microphone.stream);
    microphone.stream = nullptr;
}

jmethodID gOnRecordingInfo;

/// A limit of the recording, from its thread: MediaRecorder's own method posts it to the app's listener.
void tell_info(void *context, int what, int extra) {
    auto &microphone = *static_cast<Microphone *>(context);
    JNIEnv *env = nullptr;
    if (microphone.vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
    if (jobject recorder = env->NewLocalRef(microphone.recorder); recorder != nullptr) {
        env->CallVoidMethod(recorder, gOnRecordingInfo, static_cast<jint>(what), static_cast<jint>(extra));
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        env->DeleteLocalRef(recorder);
    }
    microphone.vm->DetachCurrentThread();
}

/// The recording's end, on the Java thread that stopped or released it or whose start failed.
void drop_microphone(void *context) {
    const std::unique_ptr<Microphone> microphone(static_cast<Microphone *>(context));
    JNIEnv *env = nullptr;
    if (microphone->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) return;
    env->DeleteWeakGlobalRef(microphone->recorder);
}

jlong nativeStart(JNIEnv *env, jobject thiz, jobject file_descriptor, jint rate, jint channels, jint bitrate,
                  jboolean threegpp, jint max_ms, jlong max_bytes) {
    const int fd = jniGetFDFromFileDescriptor(env, file_descriptor);
    if (fd < 0 || rate <= 0 || channels <= 0 || bitrate < 0 || max_ms < 0 || max_bytes < 0) return 0;
    auto microphone = std::make_unique<Microphone>();
    if (env->GetJavaVM(&microphone->vm) != JNI_OK) return 0;
    microphone->recorder = env->NewWeakGlobalRef(thiz);
    if (microphone->recorder == nullptr) return 0;
    media_recorder::Format format;
    format.rate = static_cast<uint32_t>(rate);
    format.channels = static_cast<uint32_t>(channels);
    format.bitrate = static_cast<uint32_t>(bitrate);
    format.three_gpp = threegpp != JNI_FALSE;
    format.max_ms = static_cast<uint64_t>(max_ms);
    format.max_bytes = static_cast<uint64_t>(max_bytes);
    const media_recorder::Ports ports{open_microphone, read_microphone, close_microphone, tell_info, drop_microphone,
                                      microphone.release()};
    return std::max<int64_t>(0, media_recorder::open(ports, fd, format));
}

jint nativeStop(JNIEnv *, jobject, jlong handle) { return media_recorder::stop(handle); }

void nativeRelease(JNIEnv *, jobject, jlong handle) { media_recorder::release(handle); }

jint nativePause(JNIEnv *, jobject, jlong handle, jboolean paused) {
    return media_recorder::pause(handle, paused != JNI_FALSE);
}

jint nativeMaxAmplitude(JNIEnv *, jobject, jlong handle) {
    return media_recorder::max_amplitude(handle);
}

const JNINativeMethod kMethods[] = {
    {"nativeStart", "(Ljava/io/FileDescriptor;IIIZIJ)J", reinterpret_cast<void *>(nativeStart)},
    {"nativeStop", "(J)I", reinterpret_cast<void *>(nativeStop)},
    {"nativeRelease", "(J)V", reinterpret_cast<void *>(nativeRelease)},
    {"nativePause", "(JZ)I", reinterpret_cast<void *>(nativePause)},
    {"nativeMaxAmplitude", "(J)I", reinterpret_cast<void *>(nativeMaxAmplitude)},
};

}  // namespace

int register_android_media_MediaRecorder(JNIEnv *env) {
    jclass recorder = FindClassOrDie(env, "android/media/MediaRecorder");
    gOnRecordingInfo = GetMethodIDOrDie(env, recorder, "onRecordingInfo", "(II)V");
    return RegisterMethodsOrDie(env, "android/media/MediaRecorder", kMethods, NELEM(kMethods));
}

}  // namespace android
