// The NDK's camera manager (camera_ndk.h): the cameras' IDs, characteristics and availability, and the natives of
// android.hardware.NdkCamera. As in AOSP's libcamera2ndk [read: impl/ACameraManager.cpp at android-15.0.0_r1], all
// managers of a process share one view of the cameras, which goes with the last of them, its callbacks with it.
#define LOG_TAG "NdkCamera"

#include <log/log.h>
#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <tuple>

#include "camera_metadata_native.h"
#include "camera_ndk.h"
#include "core_jni_helpers.h"

namespace minato::camera {

JavaClass java_class;

namespace {

constexpr int32_t kNotPresent = 0, kPresent = 1, kEnumerating = 2;  // ICameraServiceListener's STATUS_*
constexpr std::chrono::milliseconds kDrainWait{5};                  // AOSP's wait for each pending callback

/// IDs by their number, as AOSP lists them: "2" before "10".
struct ByNumber {
    bool operator()(const std::string &one, const std::string &other) const {
        return std::make_tuple(one.size(), one) < std::make_tuple(other.size(), other);
    }
};

/// One registration; two with the same functions and context are the same.
struct Listener {
    void *context;
    ACameraManager_AvailabilityCallback available, unavailable;
    ACameraManager_AccessPrioritiesChangedCallback priorities;
    ACameraManager_PhysicalCameraAvailabilityCallback physical_available, physical_unavailable;

    auto key() const {
        return std::make_tuple(context, reinterpret_cast<uintptr_t>(available),
                               reinterpret_cast<uintptr_t>(unavailable), reinterpret_cast<uintptr_t>(priorities),
                               reinterpret_cast<uintptr_t>(physical_available),
                               reinterpret_cast<uintptr_t>(physical_unavailable));
    }
    bool operator<(const Listener &other) const { return key() < other.key(); }
};

/// The process's cameras, while a manager lives.
class Cameras : public std::enable_shared_from_this<Cameras> {
  public:
    static std::shared_ptr<Cameras> get();

    explicit Cameras(jlong key) : key_(key) {}
    ~Cameras();

    jlong key() const { return key_; }
    std::vector<std::string> ids();
    void status(const std::string &id, int32_t status);
    void add(const Listener &listener);
    void remove(const Listener &listener);

  private:
    void listen();
    void status_locked(const std::string &id, int32_t status);
    void tell(const Listener &listener, const std::string &id, int32_t status);

    const jlong key_;
    std::mutex lock_;
    std::condition_variable drained_;
    std::map<std::string, int32_t, ByNumber> statuses_;
    std::set<Listener> listeners_;
    int pending_ = 0;
    CallbackThread thread_{"C2N-mgr-looper"};
};

/// The process's current cameras; never destroyed, as a callback's thread may outlive the statics.
struct Current {
    std::mutex lock;
    std::weak_ptr<Cameras> cameras;
    jlong next_key = 1;
};
Current &current = *new Current;

std::shared_ptr<Cameras> Cameras::get() {
    const std::lock_guard<std::mutex> hold(current.lock);
    std::shared_ptr<Cameras> cameras = current.cameras.lock();
    if (cameras == nullptr) {
        cameras = std::make_shared<Cameras>(current.next_key++);
        current.cameras = cameras;
        cameras->listen();
    }
    return cameras;
}

Cameras::~Cameras() {
    if (const JavaCall call; call.env() != nullptr) {
        call.env()->CallStaticVoidMethod(java_class.clazz, java_class.stop_listening, key_);
        call.error();
    }
    thread_.stop();
}

void Cameras::listen() {
    const JavaCall call;
    JNIEnv *env = call.env();
    if (env == nullptr) return;
    // Under the lock, so that a change that comes meanwhile is told after the statuses it changes.
    const std::lock_guard<std::mutex> hold(lock_);
    auto statuses = static_cast<jobjectArray>(
            env->CallStaticObjectMethod(java_class.clazz, java_class.listen, key_));
    if (call.error() != 0 || statuses == nullptr) return;
    const jsize count = env->GetArrayLength(statuses);
    for (jsize at = 0; at < count; at++) {
        jobject status = env->GetObjectArrayElement(statuses, at);
        auto id = static_cast<jstring>(env->GetObjectField(status, java_class.status_id));
        const char *characters = env->GetStringUTFChars(id, nullptr);
        status_locked(characters, env->GetIntField(status, java_class.status));
        env->ReleaseStringUTFChars(id, characters);
        env->DeleteLocalRef(id);
        env->DeleteLocalRef(status);
    }
}

std::vector<std::string> Cameras::ids() {
    const std::lock_guard<std::mutex> hold(lock_);
    std::vector<std::string> ids;
    for (const auto &[id, status] : statuses_) {
        if (status != kNotPresent && status != kEnumerating) ids.push_back(id);
    }
    return ids;
}

void Cameras::status(const std::string &id, int32_t status) {
    const std::lock_guard<std::mutex> hold(lock_);
    status_locked(id, status);
}

void Cameras::status_locked(const std::string &id, int32_t status) {
    const auto found = statuses_.find(id);
    if (found != statuses_.end() && (found->second == kPresent) == (status == kPresent)) return;
    statuses_[id] = status;
    for (const Listener &listener : listeners_) tell(listener, id, status);
}

void Cameras::tell(const Listener &listener, const std::string &id, int32_t status) {
    pending_++;
    thread_.post([weak = weak_from_this(), context = listener.context, id,
                  function = status == kPresent ? listener.available : listener.unavailable] {
        function(context, id.c_str());
        if (const std::shared_ptr<Cameras> cameras = weak.lock()) {
            const std::lock_guard<std::mutex> hold(cameras->lock_);
            cameras->pending_--;
            cameras->drained_.notify_all();
        }
    });
}

void Cameras::add(const Listener &listener) {
    const std::lock_guard<std::mutex> hold(lock_);
    if (!listeners_.insert(listener).second) return;
    for (const auto &[id, status] : statuses_) tell(listener, id, status);
}

void Cameras::remove(const Listener &listener) {
    std::unique_lock<std::mutex> hold(lock_);
    while (pending_ > 0 && drained_.wait_for(hold, kDrainWait) == std::cv_status::no_timeout) {
    }
    listeners_.erase(listener);
}

Listener listener_of(const ACameraManager_AvailabilityCallbacks &callbacks) {
    return {callbacks.context, callbacks.onCameraAvailable, callbacks.onCameraUnavailable, nullptr, nullptr, nullptr};
}

Listener listener_of(const ACameraManager_ExtendedAvailabilityCallbacks &callbacks) {
    return {callbacks.availabilityCallbacks.context,
            callbacks.availabilityCallbacks.onCameraAvailable,
            callbacks.availabilityCallbacks.onCameraUnavailable,
            callbacks.onCameraAccessPrioritiesChanged,
            callbacks.onPhysicalCameraAvailable,
            callbacks.onPhysicalCameraUnavailable};
}

bool complete(const ACameraManager_AvailabilityCallbacks *callbacks) {
    return callbacks != nullptr && callbacks->onCameraAvailable != nullptr &&
           callbacks->onCameraUnavailable != nullptr;
}

bool complete(const ACameraManager_ExtendedAvailabilityCallbacks *callbacks) {
    return callbacks != nullptr && complete(&callbacks->availabilityCallbacks) &&
           callbacks->onCameraAccessPrioritiesChanged != nullptr &&
           std::all_of(std::begin(callbacks->reserved), std::end(callbacks->reserved),
                       [](const void *reserved) { return reserved == nullptr; });
}

// NdkCamera's natives.

camera_metadata_t **slot_of(jlong slot) {
    return reinterpret_cast<camera_metadata_t **>(static_cast<uintptr_t>(slot));
}

void NdkCamera_status(JNIEnv *env, jclass, jlong manager, jstring id, jint status) {
    std::shared_ptr<Cameras> cameras;
    {
        const std::lock_guard<std::mutex> hold(current.lock);
        cameras = current.cameras.lock();
    }
    if (cameras == nullptr || cameras->key() != manager) return;
    const char *characters = env->GetStringUTFChars(id, nullptr);
    if (characters == nullptr) return;
    cameras->status(characters, status);
    env->ReleaseStringUTFChars(id, characters);
}

void NdkCamera_take(JNIEnv *, jclass, jlong metadata, jlong slot) {
    *slot_of(slot) = android::camera_metadata_copy_of(metadata);
}

void NdkCamera_give(JNIEnv *, jclass, jlong buffer, jlong metadata) {
    android::camera_metadata_give(metadata,
                                  reinterpret_cast<const camera_metadata_t *>(static_cast<uintptr_t>(buffer)));
}

void NdkCamera_error(JNIEnv *, jclass, jlong device, jint error, jint request, jint subsequence, jlong frame,
                     jint stream) {
    device_error(device, error, request, subsequence, frame, stream);
}

void NdkCamera_idle(JNIEnv *, jclass, jlong device) {
    device_idle(device);
}

void NdkCamera_started(JNIEnv *, jclass, jlong device, jint request, jint subsequence, jlong frame,
                       jlong last_completed, jlong timestamp) {
    device_started(device, request, subsequence, frame, last_completed, timestamp);
}

void NdkCamera_result(JNIEnv *, jclass, jlong device, jint request, jint subsequence, jlong frame, jlong metadata) {
    device_result(device, request, subsequence, frame, android::camera_metadata_copy_of(metadata));
}

void NdkCamera_prepared(JNIEnv *, jclass, jlong device, jint stream) {
    device_prepared(device, stream);
}

void NdkCamera_repeating_error(JNIEnv *, jclass, jlong device, jlong last_frame, jint request) {
    device_repeating_error(device, last_frame, request);
}

const JNINativeMethod kNatives[] = {
        {"nativeStatus", "(JLjava/lang/String;I)V", (void *)NdkCamera_status},
        {"nativeTake", "(JJ)V", (void *)NdkCamera_take},
        {"nativeGive", "(JJ)V", (void *)NdkCamera_give},
        {"nativeError", "(JIIIJI)V", (void *)NdkCamera_error},
        {"nativeIdle", "(J)V", (void *)NdkCamera_idle},
        {"nativeStarted", "(JIIJJJ)V", (void *)NdkCamera_started},
        {"nativeResult", "(JIIJJ)V", (void *)NdkCamera_result},
        {"nativePrepared", "(JI)V", (void *)NdkCamera_prepared},
        {"nativeRepeatingError", "(JJI)V", (void *)NdkCamera_repeating_error},
};

}  // namespace

camera_status_t characteristics_of(const char *id, ACameraMetadata **out) {
    const JavaCall call;
    JNIEnv *env = call.env();
    if (env == nullptr) return ACAMERA_ERROR_CAMERA_DISCONNECTED;
    camera_metadata_t *buffer = nullptr;
    env->CallStaticVoidMethod(java_class.clazz, java_class.characteristics, env->NewStringUTF(id),
                              static_cast<jlong>(reinterpret_cast<uintptr_t>(&buffer)));
    switch (call.error()) {
        case 0:
            *out = new ACameraMetadata(buffer, ACameraMetadata::Kind::characteristics);
            return ACAMERA_OK;
        case ERROR_DISCONNECTED:
            return ACAMERA_ERROR_CAMERA_DISCONNECTED;
        case ERROR_ILLEGAL_ARGUMENT:
            return ACAMERA_ERROR_INVALID_PARAMETER;
        default:
            return ACAMERA_ERROR_UNKNOWN;
    }
}

}  // namespace minato::camera

struct ACameraManager {
    std::shared_ptr<minato::camera::Cameras> cameras;
};

namespace android {

int register_android_hardware_NdkCamera(JNIEnv *env) {
    auto &java = minato::camera::java_class;
    java.clazz = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/hardware/NdkCamera"));
    java.surface = MakeGlobalRefOrDie(env, FindClassOrDie(env, "android/view/Surface"));
    jclass status = FindClassOrDie(env, "android/hardware/CameraStatus");
    java.status_id = GetFieldIDOrDie(env, status, "cameraId", "Ljava/lang/String;");
    java.status = GetFieldIDOrDie(env, status, "status", "I");
    java.listen = GetStaticMethodIDOrDie(env, java.clazz, "listen", "(J)[Landroid/hardware/CameraStatus;");
    java.stop_listening = GetStaticMethodIDOrDie(env, java.clazz, "stopListening", "(J)V");
    java.characteristics = GetStaticMethodIDOrDie(env, java.clazz, "characteristics", "(Ljava/lang/String;J)V");
    java.open = GetStaticMethodIDOrDie(env, java.clazz, "open",
                                       "(Ljava/lang/String;J)Landroid/hardware/NdkCamera;");
    java.default_request = GetMethodIDOrDie(env, java.clazz, "defaultRequest", "(IJ)V");
    java.begin_configure = GetMethodIDOrDie(env, java.clazz, "beginConfigure", "()V");
    java.create_stream = GetMethodIDOrDie(env, java.clazz, "createStream", "(Landroid/view/Surface;)I");
    java.delete_stream = GetMethodIDOrDie(env, java.clazz, "deleteStream", "(I)V");
    java.end_configure = GetMethodIDOrDie(env, java.clazz, "endConfigure", "(J)V");
    java.is_supported = GetMethodIDOrDie(env, java.clazz, "isSupported", "([Landroid/view/Surface;)Z");
    java.submit = GetMethodIDOrDie(env, java.clazz, "submit", "([J[[IZ)[J");
    java.cancel = GetMethodIDOrDie(env, java.clazz, "cancel", "(I)J");
    java.flush = GetMethodIDOrDie(env, java.clazz, "flush", "()J");
    java.wait_until_idle = GetMethodIDOrDie(env, java.clazz, "waitUntilIdle", "()V");
    java.prepare = GetMethodIDOrDie(env, java.clazz, "prepare", "(I)V");
    java.disconnect = GetMethodIDOrDie(env, java.clazz, "disconnect", "()V");
    return RegisterMethodsOrDie(env, "android/hardware/NdkCamera", minato::camera::kNatives,
                                NELEM(minato::camera::kNatives));
}

}  // namespace android

extern "C" {

ACameraManager *minato_ACameraManager_create() {
    return new ACameraManager{minato::camera::Cameras::get()};
}

void minato_ACameraManager_delete(ACameraManager *manager) {
    delete manager;
}

camera_status_t minato_ACameraManager_getCameraIdList(ACameraManager *manager, ACameraIdList **out) {
    if (manager == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const std::vector<std::string> ids = manager->cameras->ids();
    auto **names = new const char *[ids.size()];
    for (size_t at = 0; at < ids.size(); at++) {
        auto *name = new char[ids[at].size() + 1];
        std::memcpy(name, ids[at].c_str(), ids[at].size() + 1);
        names[at] = name;
    }
    *out = new ACameraIdList{static_cast<int>(ids.size()), names};
    return ACAMERA_OK;
}

void minato_ACameraManager_deleteCameraIdList(ACameraIdList *list) {
    if (list == nullptr) return;
    for (int at = 0; at < list->numCameras; at++) delete[] list->cameraIds[at];
    delete[] list->cameraIds;
    delete list;
}

camera_status_t minato_ACameraManager_registerAvailabilityCallback(
        ACameraManager *manager, const ACameraManager_AvailabilityCallbacks *callbacks) {
    if (manager == nullptr || !minato::camera::complete(callbacks)) return ACAMERA_ERROR_INVALID_PARAMETER;
    manager->cameras->add(minato::camera::listener_of(*callbacks));
    return ACAMERA_OK;
}

camera_status_t minato_ACameraManager_unregisterAvailabilityCallback(
        ACameraManager *manager, const ACameraManager_AvailabilityCallbacks *callbacks) {
    if (manager == nullptr || !minato::camera::complete(callbacks)) return ACAMERA_ERROR_INVALID_PARAMETER;
    manager->cameras->remove(minato::camera::listener_of(*callbacks));
    return ACAMERA_OK;
}

camera_status_t minato_ACameraManager_registerExtendedAvailabilityCallback(
        ACameraManager *manager, const ACameraManager_ExtendedAvailabilityCallbacks *callbacks) {
    if (manager == nullptr || !minato::camera::complete(callbacks)) return ACAMERA_ERROR_INVALID_PARAMETER;
    manager->cameras->add(minato::camera::listener_of(*callbacks));
    return ACAMERA_OK;
}

camera_status_t minato_ACameraManager_unregisterExtendedAvailabilityCallback(
        ACameraManager *manager, const ACameraManager_ExtendedAvailabilityCallbacks *callbacks) {
    if (manager == nullptr || !minato::camera::complete(callbacks)) return ACAMERA_ERROR_INVALID_PARAMETER;
    manager->cameras->remove(minato::camera::listener_of(*callbacks));
    return ACAMERA_OK;
}

camera_status_t minato_ACameraManager_getCameraCharacteristics(ACameraManager *manager, const char *id,
                                                               ACameraMetadata **out) {
    if (manager == nullptr || id == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return minato::camera::characteristics_of(id, out);
}

}  // extern "C"
