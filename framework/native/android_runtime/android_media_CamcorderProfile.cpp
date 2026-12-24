// CamcorderProfile's natives, in place of libmedia_jni's android_media_MediaProfiles.cpp: Android reads the profiles
// from the device's media_profiles.xml, Minato makes them from the camera's facts (camera_parameters.h's
// recording_profile), so that a profile names only a size the camera streams. The answers and exceptions are Android
// 15's: no profile is hasProfile's false, get's RuntimeException and getAll's null.
#include <errno.h>
#include <jni.h>
#include <nativehelper/JNIHelp.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <optional>
#include <vector>

#include <APKRuntime/apkrt.h>
#include <APKRuntime/guest_interface.h>

#include "camera_parameters.h"
#include "core_jni_helpers.h"

namespace android {
namespace {

// MediaRecorder's OutputFormat.MPEG_4, VideoEncoder.H264 and AudioEncoder.AAC; the sound as MediaRecorder records it.
constexpr jint kMpeg4 = 2, kH264 = 2, kAac = 3;
constexpr jint kDurationSeconds = 30, kAudioBitRate = 96000, kAudioSampleRate = 48000, kAudioChannels = 1;
constexpr jint kNoCodecProfile = -1;  // "no profile defined" (EncoderProfiles)

jclass gProfile, gEncoderProfiles, gVideoProfile, gAudioProfile;
jmethodID gProfileInit, gEncoderProfilesInit, gVideoProfileInit, gAudioProfileInit;

std::optional<minato::camera::RecordingProfile> profile_of(jint camera, jint quality) {
    if (camera < 0) return std::nullopt;
    std::vector<unsigned char> bytes(APKRT_CAMERA_MAX_FACTS);
    apkrt_camera call{};
    call.camera = static_cast<uint32_t>(camera);
    call.data = reinterpret_cast<uintptr_t>(bytes.data());
    call.size = bytes.size();
    long result;
    do {
        result = syscall(APKRT_NR_CAMERA, APKRT_CAMERA_FACTS, &call);
    } while (result == -1 && errno == EINTR);
    minato::camera::Facts facts;
    if (result != 0 || !minato::camera::read_facts(bytes.data(), static_cast<size_t>(call.size), &facts)) {
        return std::nullopt;
    }
    return minato::camera::recording_profile(facts.info, quality, minato::camera::kVideoBounds);
}

void CamcorderProfile_init(JNIEnv *, jclass) {}  // MediaProfiles::getInstance: here the camera is asked each time

jobject CamcorderProfile_get(JNIEnv *env, jclass, jint camera, jint quality) {
    const auto profile = profile_of(camera, quality);
    if (!profile) {
        jniThrowException(env, "java/lang/RuntimeException", "Error retrieving camcorder profile params");
        return nullptr;
    }
    return env->NewObject(gProfile, gProfileInit, kDurationSeconds, quality, kMpeg4, kH264, profile->bit_rate,
                          profile->frame_rate, profile->width, profile->height, kAac, kAudioBitRate,
                          kAudioSampleRate, kAudioChannels);
}

jobject CamcorderProfile_getAll(JNIEnv *env, jclass, jint camera, jint quality, jboolean) {
    const auto profile = profile_of(camera, quality);
    if (!profile) return nullptr;
    ScopedLocalRef<jobject> video(env, env->NewObject(gVideoProfile, gVideoProfileInit, kH264, profile->width,
                                                      profile->height, profile->frame_rate, profile->bit_rate,
                                                      kNoCodecProfile));
    if (video.get() == nullptr) return nullptr;
    ScopedLocalRef<jobject> audio(env, env->NewObject(gAudioProfile, gAudioProfileInit, kAac, kAudioChannels,
                                                      kAudioSampleRate, kAudioBitRate, kNoCodecProfile));
    if (audio.get() == nullptr) return nullptr;
    ScopedLocalRef<jobjectArray> videos(env, env->NewObjectArray(1, gVideoProfile, video.get()));
    if (videos.get() == nullptr) return nullptr;
    ScopedLocalRef<jobjectArray> audios(env, env->NewObjectArray(1, gAudioProfile, audio.get()));
    if (audios.get() == nullptr) return nullptr;
    return env->NewObject(gEncoderProfiles, gEncoderProfilesInit, kDurationSeconds, kMpeg4, videos.get(),
                          audios.get());
}

jboolean CamcorderProfile_has(JNIEnv *, jclass, jint camera, jint quality) {
    return profile_of(camera, quality) ? JNI_TRUE : JNI_FALSE;
}

const JNINativeMethod gMethods[] = {
        {"native_init", "()V", (void *)CamcorderProfile_init},
        {"native_get_camcorder_profile", "(II)Landroid/media/CamcorderProfile;", (void *)CamcorderProfile_get},
        {"native_get_camcorder_profiles", "(IIZ)Landroid/media/EncoderProfiles;", (void *)CamcorderProfile_getAll},
        {"native_has_camcorder_profile", "(II)Z", (void *)CamcorderProfile_has},
};

}  // namespace

int register_android_media_CamcorderProfile(JNIEnv *env) {
    // First of all: the lookup of a constructor initializes its class, and CamcorderProfile's calls native_init.
    const int registered = RegisterMethodsOrDie(env, "android/media/CamcorderProfile", gMethods, NELEM(gMethods));
    gProfile = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/media/CamcorderProfile"));
    gProfileInit = GetMethodIDOrDie(env, gProfile, "<init>", "(IIIIIIIIIIII)V");
    gEncoderProfiles = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/media/EncoderProfiles"));
    gEncoderProfilesInit =
            GetMethodIDOrDie(env, gEncoderProfiles, "<init>",
                             "(II[Landroid/media/EncoderProfiles$VideoProfile;"
                             "[Landroid/media/EncoderProfiles$AudioProfile;)V");
    gVideoProfile = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/media/EncoderProfiles$VideoProfile"));
    gVideoProfileInit = GetMethodIDOrDie(env, gVideoProfile, "<init>", "(IIIIII)V");
    gAudioProfile = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/media/EncoderProfiles$AudioProfile"));
    gAudioProfileInit = GetMethodIDOrDie(env, gAudioProfile, "<init>", "(IIIII)V");
    return registered;
}

}  // namespace android
