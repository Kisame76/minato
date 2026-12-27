// Ours: the natives of MediaRecorder (framework/managers/android/media/MediaRecorder.java), which on Android stand on
// libmediaplayerservice's StagefrightRecorder and the audio server. A recording reads the microphone as AudioRecord's
// natives do, an AAudio input stream in float32 (runtime/android/aaudio.cpp, which reads the host's microphone and
// needs RECORD_AUDIO's grant); media_recorder_bridge.cpp moves it, and what the app draws into the recorder's surface,
// through libmediandk's encoders and muxer into the MPEG-4 or 3GPP file MediaRecorder.setOutputFile opened.
// A camera as the source draws into the same surface (camera_recording.h).
// nativePrepare answers a handle or 0 for what the encoders refuse; nativeStart 0 or a negative errno (no grant), the
// recording gone; nativeStop finishes the file; nativeRelease ends a recording that was not stopped.
#include <aaudio/AAudio.h>
#include <android/native_window.h>
#include <errno.h>
#include <jni.h>
#include <nativehelper/JNIHelp.h>
#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "camera_recording.h"
#include "core_jni_helpers.h"
#include "media_recorder_bridge.h"
#include "minato_gles.h"

/// Its new Java Surface of a window, with a reference of its own (libandroid's ANativeWindow_toSurface).
extern "C" jobject minato_ANativeWindow_toSurface(JNIEnv *env, ANativeWindow *window);

namespace android {

/// android_media_MediaCodec.cpp's: a PersistentSurface's window with a reference, or null.
ANativeWindow *media_persistent_window(JNIEnv *env, jobject surface);

namespace {

constexpr int64_t kSlice = 20'000'000;  // ns: how long a read waits for the microphone before the thread looks again
constexpr int64_t kFirstSound = 2'000'000'000;  // ns: how long a start waits for the microphone's first samples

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
    // The stream counts as started once its first samples are there, which can take an iPhone more than half a second:
    // a start that came back before would leave a short recording empty and a longer one without its beginning. During
    // a phone call none come, and the start goes on without them.
    aaudio_stream_state_t state = AAUDIO_STREAM_STATE_STARTING;
    AAudioStream_waitForStateChange(microphone.stream, state, &state, kFirstSound);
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

/// `numbers` into `out`, which starts with what a null array leaves; false for another length.
bool take_numbers(JNIEnv *env, jintArray numbers, jint *out, jsize count) {
    if (numbers == nullptr) return true;
    if (env->GetArrayLength(numbers) != count) return false;
    env->GetIntArrayRegion(numbers, 0, count, out);
    return !env->ExceptionCheck();
}

jlong nativePrepare(JNIEnv *env, jobject thiz, jobject file_descriptor, jboolean threegpp, jint max_ms, jlong max_bytes,
                    jintArray audio_numbers, jintArray video_numbers, jdouble capture_rate, jobject persistent,
                    jfloatArray location) {
    const int fd = jniGetFDFromFileDescriptor(env, file_descriptor);
    jint audio[3] = {}, video[7] = {};
    if (fd < 0 || max_ms < 0 || max_bytes < 0 || !take_numbers(env, audio_numbers, audio, 3) ||
        !take_numbers(env, video_numbers, video, 7)) {
        return 0;
    }
    if (audio[0] < 0 || audio[1] < 0 || audio[2] < 0 || video[0] < 0 || video[1] < 0) return 0;
    auto microphone = std::make_unique<Microphone>();
    if (env->GetJavaVM(&microphone->vm) != JNI_OK) return 0;
    microphone->recorder = env->NewWeakGlobalRef(thiz);
    if (microphone->recorder == nullptr) return 0;
    media_recorder::Format format;
    format.audio.rate = static_cast<uint32_t>(audio[0]);
    format.audio.channels = static_cast<uint32_t>(audio[1]);
    format.audio.bitrate = static_cast<uint32_t>(audio[2]);
    format.video.width = video[0];
    format.video.height = video[1];
    format.video.frame_rate = video[2];
    format.video.bitrate = video[3];
    format.video.profile = video[4];
    format.video.level = video[5];
    format.orientation = video[6];
    format.video.capture_rate = capture_rate;
    format.video.persistent = media_persistent_window(env, persistent);
    format.three_gpp = threegpp != JNI_FALSE;
    format.max_ms = static_cast<uint64_t>(max_ms);
    format.max_bytes = static_cast<uint64_t>(max_bytes);
    if (location != nullptr && env->GetArrayLength(location) == 2) {
        jfloat place[2] = {};
        env->GetFloatArrayRegion(location, 0, 2, place);
        format.has_location = true;
        format.latitude = place[0];
        format.longitude = place[1];
    }
    if (persistent != nullptr && format.video.persistent == nullptr) {  // a released one
        env->DeleteWeakGlobalRef(microphone->recorder);
        return 0;
    }
    const media_recorder::Ports ports{open_microphone, read_microphone, close_microphone, tell_info, drop_microphone,
                                      microphone.release()};
    const int64_t handle = media_recorder::prepare(ports, fd, format);
    if (format.video.persistent != nullptr) ANativeWindow_release(format.video.persistent);
    return std::max<int64_t>(0, handle);
}

jobject nativeGetSurface(JNIEnv *env, jobject, jlong handle) {
    ANativeWindow *window = media_recorder::surface(handle);
    if (window == nullptr) return nullptr;
    jobject surface = minato_ANativeWindow_toSurface(env, window);
    ANativeWindow_release(window);
    return surface;
}

jint nativeStart(JNIEnv *, jobject, jlong handle) { return media_recorder::start(handle); }

jint nativeStop(JNIEnv *, jobject, jlong handle) { return media_recorder::stop(handle); }

void nativeRelease(JNIEnv *, jobject, jlong handle) { media_recorder::release(handle); }

jint nativePause(JNIEnv *, jobject, jlong handle, jboolean paused) {
    return media_recorder::pause(handle, paused != JNI_FALSE);
}

jint nativeMaxAmplitude(JNIEnv *, jobject, jlong handle) {
    return media_recorder::max_amplitude(handle);
}

void nativeCheckCamera(JNIEnv *env, jclass, jobject camera) { camera_recording::usable(env, camera); }

jlong nativeTakeCamera(JNIEnv *env, jclass, jobject camera, jint width, jint height, jint rate, jobject preview) {
    ANativeWindow *window = preview != nullptr ? minato_surface_window(env, preview) : nullptr;
    return camera_recording::prepare(env, camera, width, height, rate, window);
}

jboolean nativeStartCamera(JNIEnv *, jclass, jlong camera, jlong handle) {
    ANativeWindow *window = media_recorder::surface(handle);
    if (window == nullptr) return JNI_FALSE;
    const bool started = camera_recording::start(camera, window);
    ANativeWindow_release(window);
    return started ? JNI_TRUE : JNI_FALSE;
}

void nativeEndCamera(JNIEnv *env, jclass, jlong camera) { camera_recording::end(env, camera); }

const JNINativeMethod kMethods[] = {
    {"nativePrepare", "(Ljava/io/FileDescriptor;ZIJ[I[IDLandroid/view/Surface;[F)J",
     reinterpret_cast<void *>(nativePrepare)},
    {"nativeGetSurface", "(J)Landroid/view/Surface;", reinterpret_cast<void *>(nativeGetSurface)},
    {"nativeCheckCamera", "(Landroid/hardware/Camera;)V", reinterpret_cast<void *>(nativeCheckCamera)},
    {"nativeTakeCamera", "(Landroid/hardware/Camera;IIILandroid/view/Surface;)J",
     reinterpret_cast<void *>(nativeTakeCamera)},
    {"nativeStartCamera", "(JJ)Z", reinterpret_cast<void *>(nativeStartCamera)},
    {"nativeEndCamera", "(J)V", reinterpret_cast<void *>(nativeEndCamera)},
    {"nativeStart", "(J)I", reinterpret_cast<void *>(nativeStart)},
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
