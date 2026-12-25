// The natives of Minato's local camera service (android.hardware.LocalCameraService, ADR-0073 decision 5): the host's
// cameras through the camera call (guest_interface.h), a camera's camera2 characteristics built from its facts
// (camera_characteristics.h) as one compact camera_metadata buffer, the bytes CameraMetadataNative's parcel form
// holds, and the torch of a camera no device holds (TORCH).
#define LOG_TAG "LocalCameraService"

#include <errno.h>
#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <vector>

#include <APKRuntime/apkrt.h>
#include <APKRuntime/guest_interface.h>

#include "camera_characteristics.h"
#include "camera_parameters.h"
#include "core_jni_helpers.h"

namespace android {
namespace {

long camera_call(uint64_t op, apkrt_camera *call) {
    long result;
    do {
        result = syscall(APKRT_NR_CAMERA, op, call);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -errno : result;
}

jint LocalCameraService_count(JNIEnv *, jclass) {
    apkrt_camera call{};
    return camera_call(APKRT_CAMERA_COUNT, &call) == 0 ? static_cast<jint>(call.count) : 0;
}

jbyteArray LocalCameraService_characteristics(JNIEnv *env, jclass, jint index, jboolean granted) {
    if (index < 0) return nullptr;
    std::vector<unsigned char> bytes(APKRT_CAMERA_MAX_FACTS);
    apkrt_camera call{};
    call.camera = static_cast<uint32_t>(index);
    call.data = reinterpret_cast<uintptr_t>(bytes.data());
    call.size = bytes.size();
    minato::camera::Facts facts;
    if (camera_call(APKRT_CAMERA_FACTS, &call) != 0 ||
        !minato::camera::read_facts(bytes.data(), static_cast<size_t>(call.size), &facts)) {
        ALOGE("camera %d: its facts do not hold", index);
        return nullptr;
    }
    camera_metadata_t *metadata = minato::camera::characteristics(facts, granted);
    if (metadata == nullptr) {
        jniThrowException(env, "java/lang/OutOfMemoryError", "camera characteristics");
        return nullptr;
    }
    const size_t size = get_camera_metadata_compact_size(metadata);
    jbyteArray array = env->NewByteArray(static_cast<jsize>(size));
    if (array != nullptr) {
        std::vector<unsigned char> compact(size);
        copy_camera_metadata(compact.data(), size, metadata);
        env->SetByteArrayRegion(array, 0, static_cast<jsize>(size), reinterpret_cast<const jbyte *>(compact.data()));
    }
    free_camera_metadata(metadata);
    return array;
}

// The camera call's TORCH: camera index's torch on or off while no device holds it; 0 or the call's -errno.
jint LocalCameraService_torch(JNIEnv *, jclass, jint index, jboolean on) {
    if (index < 0) return -EINVAL;
    apkrt_camera call{};
    call.camera = static_cast<uint32_t>(index);
    call.count = on ? 1u : 0u;
    return static_cast<jint>(camera_call(APKRT_CAMERA_TORCH, &call));
}

const JNINativeMethod gMethods[] = {
        {"nativeCount", "()I", (void *)LocalCameraService_count},
        {"nativeCharacteristics", "(IZ)[B", (void *)LocalCameraService_characteristics},
        {"nativeTorch", "(IZ)I", (void *)LocalCameraService_torch},
};

}  // namespace

int register_android_hardware_LocalCameraService(JNIEnv *env) {
    return RegisterMethodsOrDie(env, "android/hardware/LocalCameraService", gMethods, NELEM(gMethods));
}

}  // namespace android
