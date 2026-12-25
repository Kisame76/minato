// The objects of the NDK's camera functions (ADR-0073 decision 7, step f). libcamera2ndk's functions forward here
// (runtime/android/camera2ndk.cpp); the camera is the local ICameraService that camera2's Java uses, called through
// android.hardware.NdkCamera, as AOSP's libcamera2ndk is a client of cameraserver's.
#pragma once

#include <android/native_window.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <jni.h>
#include <system/camera_metadata.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

/// A camera's characteristics, a request's settings or a result, as a camera_metadata buffer. An entry's pointers
/// hold until the object is freed or that request is changed.
struct ACameraMetadata {
    enum class Kind { characteristics, request, result };

    /// Takes `buffer` over. Characteristics get the NDK's view of them: its formats in place of the HAL's, without
    /// input streams and without the capabilities the NDK has no functions for.
    ACameraMetadata(camera_metadata_t *buffer, Kind kind);
    ACameraMetadata(const ACameraMetadata &other);
    ACameraMetadata &operator=(const ACameraMetadata &) = delete;
    ~ACameraMetadata();

    camera_status_t entry(uint32_t tag, ACameraMetadata_const_entry *out) const;
    camera_status_t all_tags(int32_t *count, const uint32_t **out) const;
    /// A request's entry set, or erased with `count` 0 and no data; `type` is the caller's type (TYPE_*).
    camera_status_t set(uint32_t tag, int type, uint32_t count, const void *data);
    /// A copy of the buffer, which the caller frees.
    camera_metadata_t *copy_buffer() const;
    Kind kind() const { return kind_; }

  private:
    void to_ndk_view();

    mutable std::mutex lock_;
    camera_metadata_t *buffer_;
    const Kind kind_;
    mutable std::vector<uint32_t> tags_;
};

struct ACameraOutputTarget {
    ANativeWindow *window;
};

struct ACaptureRequest {
    ACameraMetadata settings;
    std::map<std::string, ACameraMetadata> physical;  // createCaptureRequest_withPhysicalIds' cameras
    std::set<ANativeWindow *> targets;
    void *context = nullptr;
};

/// One output of a session. Two are the same when their first windows are, as AOSP compares them.
struct ACaptureSessionOutput {
    ANativeWindow *window;
    bool shared = false;
    std::string physical_id;
    std::set<ANativeWindow *> shared_windows;

    bool operator<(const ACaptureSessionOutput &other) const { return window < other.window; }
};

struct ACaptureSessionOutputContainer {
    std::set<ACaptureSessionOutput> outputs;
};

namespace minato::camera {

/// The current thread's JNIEnv, attached first when ART does not know the thread (as `name`, or without one); NULL
/// without a Java runtime. A thread attached here is detached when it ends (a pthread key's destructor), as ART ends
/// a process whose thread ends attached.
JNIEnv *java_env(const char *name = nullptr);

/// One NDK call's way into Java. An exception that the app had pending before the call is pending again after it, and
/// none of ours ever is: AOSP's library throws none, as it talks binder.
class JavaCall {
  public:
    JavaCall();
    ~JavaCall();
    JavaCall(const JavaCall &) = delete;
    JavaCall &operator=(const JavaCall &) = delete;

    /// NULL without a Java runtime.
    JNIEnv *env() const { return env_; }

    /// What the last call threw, cleared and logged: 0 for nothing, a ServiceSpecificException's code (ICameraService's
    /// ERROR_*), ERROR_PERMISSION_DENIED for a SecurityException, -1 for any other.
    int error() const;

  private:
    JNIEnv *env_;
    jthrowable pending_ = nullptr;
    bool framed_ = false;
};

/// ICameraService's error codes that the NDK's status depends on.
enum ServiceError {
    ERROR_PERMISSION_DENIED = 1,
    ERROR_ILLEGAL_ARGUMENT = 3,
    ERROR_DISCONNECTED = 4,
    ERROR_DISABLED = 6,
    ERROR_IN_USE = 7,
    ERROR_MAX_IN_USE = 8,
    ERROR_DEPRECATED_HAL = 9,
    ERROR_INVALID_OPERATION = 10,
};

/// android.hardware.NdkCamera and the fields and methods the NDK's side uses, set as its natives are registered.
struct JavaClass {
    jclass clazz, surface;
    jfieldID status_id, status;  // CameraStatus's
    jmethodID listen, stop_listening, characteristics, open;
    jmethodID default_request, begin_configure, create_stream, delete_stream, end_configure, is_supported, submit,
            cancel, flush, wait_until_idle, prepare, disconnect;
};
extern JavaClass java_class;

/// A thread that makes an app's callbacks in the order they are posted. It is a Java thread, as those of AOSP's
/// library are, so that a callback finds its JNIEnv.
class CallbackThread {
  public:
    explicit CallbackThread(const char *name);
    ~CallbackThread() { stop(); }

    void post(std::function<void()> call);

    /// Drops what waits and lets the thread end; waits for the call it is making, unless this is that call.
    void stop();

  private:
    struct Queue;
    std::shared_ptr<Queue> queue_;
    std::thread thread_;
};

/// The characteristics of camera `id` through the service: ACAMERA_OK and an object of the caller's, or AOSP's status
/// for the service's refusal.
camera_status_t characteristics_of(const char *id, ACameraMetadata **out);

/// The service's calls into an open device (NdkCamera's callbacks), by the key it was opened with.
void device_error(jlong device, int error, int request, int subsequence, int64_t frame, int stream);
void device_idle(jlong device);
void device_started(jlong device, int request, int subsequence, int64_t frame, int64_t last_completed,
                    int64_t timestamp);
void device_result(jlong device, int request, int subsequence, int64_t frame, camera_metadata_t *result);
void device_prepared(jlong device, int stream);
void device_repeating_error(jlong device, int64_t last_frame, int request);

}  // namespace minato::camera
