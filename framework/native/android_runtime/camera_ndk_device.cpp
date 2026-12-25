// The NDK's open cameras, their sessions and captures (camera_ndk.h). The order of the callbacks and the answers are
// those of AOSP's libcamera2ndk [read: impl/ACameraDevice.cpp and impl/ACameraCaptureSession.cpp at
// android-15.0.0_r1]:
// - A session lives as long as something needs it: the app until it closes it, a call that waits to be made, a
//   submission that is not complete, the camera that works for it. Its end calls onClosed, on the thread that let it go
//   last, and leaves the camera without streams when no other session has replaced it.
// - A submission's end (onCaptureSequenceCompleted) comes after its last frame's result, once a later frame starts or
//   the camera is idle; a repeating request that never gave a frame is aborted.
// - A closed session's calls answer SESSION_CLOSED, a closed or lost camera's CAMERA_DISCONNECTED, and after a serious
//   error every call answers that error.
// The camera's lock is held during the service's calls, which never wait for the camera's callbacks.
#define LOG_TAG "NdkCamera"

#include <atomic>
#include <algorithm>
#include <limits>

#include <camera/NdkCameraCaptureSession.h>
#include <log/log.h>

#include "camera_metadata_native.h"
#include "camera_ndk.h"

extern "C" jobject minato_ANativeWindow_toSurface(JNIEnv *env, ANativeWindow *window);

namespace minato::camera {
class Device;
}

struct ACameraDevice {
    std::shared_ptr<minato::camera::Device> device;
};

/// A session; `app` is the app's own hold on it, until it closes the session.
struct ACameraCaptureSession {
    std::weak_ptr<minato::camera::Device> device;
    ACameraCaptureSession_stateCallbacks callbacks;
    std::atomic<bool> closed{false};
    std::atomic<bool> closed_by_app{false};
    std::shared_ptr<ACameraCaptureSession> app;
    void *prepared_context = nullptr;  // with `prepared`, under the camera's lock
    ACameraCaptureSession_prepareCallback prepared = nullptr;

    ACameraCaptureSession(std::weak_ptr<minato::camera::Device> of, const ACameraCaptureSession_stateCallbacks &calls)
        : device(std::move(of)), callbacks(calls) {}
    ~ACameraCaptureSession();
};

namespace minato::camera {

using Session = std::shared_ptr<ACameraCaptureSession>;
using Request = std::shared_ptr<const ACaptureRequest>;

namespace {

constexpr int kNoSequence = -1;
constexpr int64_t kNoFrames = -1;  // ICameraDeviceUser.NO_IN_FLIGHT_REPEATING_FRAMES

/// ICameraDeviceCallbacks's error codes.
enum : int { kDisconnected = 0, kDeviceError = 1, kServiceError = 2, kRequestError = 3, kResultError = 4,
             kBufferError = 5 };

/// The functions of any of the four structs of capture callbacks; those a struct lacks stay NULL.
struct CaptureCalls {
    void *context = nullptr;
    ACameraCaptureSession_captureCallback_start started = nullptr;
    ACameraCaptureSession_captureCallback_startV2 started_v2 = nullptr;
    ACameraCaptureSession_captureCallback_result completed = nullptr;
    ACameraCaptureSession_captureCallback_failed failed = nullptr;
    ACameraCaptureSession_logicalCamera_captureCallback_result logical_completed = nullptr;
    ACameraCaptureSession_logicalCamera_captureCallback_failed logical_failed = nullptr;
    ACameraCaptureSession_captureCallback_sequenceEnd sequence_ended = nullptr;
    ACameraCaptureSession_captureCallback_sequenceAbort sequence_aborted = nullptr;
    ACameraCaptureSession_captureCallback_bufferLost buffer_lost = nullptr;
};

template <class Callbacks>
CaptureCalls common_calls(const Callbacks &from) {
    CaptureCalls calls;
    calls.context = from.context;
    calls.sequence_ended = from.onCaptureSequenceCompleted;
    calls.sequence_aborted = from.onCaptureSequenceAborted;
    calls.buffer_lost = from.onCaptureBufferLost;
    return calls;
}

CaptureCalls calls_of(const ACameraCaptureSession_captureCallbacks &from) {
    CaptureCalls calls = common_calls(from);
    calls.started = from.onCaptureStarted;
    calls.completed = from.onCaptureCompleted;
    calls.failed = from.onCaptureFailed;
    return calls;
}

CaptureCalls calls_of(const ACameraCaptureSession_captureCallbacksV2 &from) {
    CaptureCalls calls = common_calls(from);
    calls.started_v2 = from.onCaptureStarted;
    calls.completed = from.onCaptureCompleted;
    calls.failed = from.onCaptureFailed;
    return calls;
}

CaptureCalls calls_of(const ACameraCaptureSession_logicalCamera_captureCallbacks &from) {
    CaptureCalls calls = common_calls(from);
    calls.started = from.onCaptureStarted;
    calls.logical_completed = from.onLogicalCameraCaptureCompleted;
    calls.logical_failed = from.onLogicalCameraCaptureFailed;
    return calls;
}

CaptureCalls calls_of(const ACameraCaptureSession_logicalCamera_captureCallbacksV2 &from) {
    CaptureCalls calls = common_calls(from);
    calls.started_v2 = from.onCaptureStarted;
    calls.logical_completed = from.onLogicalCameraCaptureCompleted;
    calls.logical_failed = from.onLogicalCameraCaptureFailed;
    return calls;
}

}  // namespace

class Device : public std::enable_shared_from_this<Device> {
  public:
    Device(const char *id, const ACameraDevice_StateCallbacks &callbacks, ACameraDevice *app)
        : id_(id), callbacks_(callbacks), app_(app) {}

    camera_status_t open(const ACameraMetadata &characteristics);
    void close();

    const char *id() const { return id_.c_str(); }
    ACameraDevice *app() const { return app_; }
    bool closing() const { return closing_; }

    camera_status_t default_request(int templ, const ACameraIdList *physical, ACaptureRequest **out);
    camera_status_t supports(const ACaptureSessionOutputContainer &outputs);
    camera_status_t create_session(const ACaptureSessionOutputContainer &outputs, const ACaptureRequest *parameters,
                                   const ACameraCaptureSession_stateCallbacks &callbacks,
                                   ACameraCaptureSession **out);

    // A session's calls.
    void end_session(ACameraCaptureSession *session);
    void session_ended(const ACameraCaptureSession *session);
    camera_status_t submit(ACameraCaptureSession *session, const CaptureCalls &calls, int count,
                           ACaptureRequest **requests, bool repeating, int *sequence);
    camera_status_t stop_repeating();
    camera_status_t abort(ACameraCaptureSession *session);
    camera_status_t update_shared(const ACaptureSessionOutput *output);
    void set_prepared(ACameraCaptureSession *session, void *context, ACameraCaptureSession_prepareCallback call);
    camera_status_t prepare(ANativeWindow *window);

    // The service's calls.
    void on_error(int error, int request, int subsequence, int64_t frame, int stream);
    void on_idle();
    void on_started(int request, int subsequence, int64_t frame, int64_t last_completed, int64_t timestamp);
    void on_result(int request, int subsequence, int64_t frame, camera_metadata_t *result);
    void on_prepared(int stream);
    void on_repeating_error(int64_t last_frame, int request);

    static std::shared_ptr<Device> find(jlong key);

  private:
    /// The camera's lock. Sessions that are let go under it (let_go) end after it is released, as a session's end
    /// takes the lock itself and calls the app.
    class Hold {
      public:
        explicit Hold(Device &device) : device_(device) { device.lock_.lock(); }
        ~Hold() {
            std::vector<Session> gone;
            gone.swap(device_.gone_);
            device_.lock_.unlock();
        }
        Hold(const Hold &) = delete;
        Hold &operator=(const Hold &) = delete;

      private:
        Device &device_;
    };

    struct Submission {
        Session session;
        std::vector<Request> requests;
        CaptureCalls calls;
    };

    struct LastFrame {
        int64_t frame;
        bool completed = false;  // its result has arrived
        bool released = false;   // and the camera is done with it
    };

    struct Output {
        ANativeWindow *window;
        bool shared;
    };

    // Each with the lock held.
    camera_status_t usable() const;
    void fail(camera_status_t error);
    void let_go(Session session) { gone_.push_back(std::move(session)); }
    void post_state(Session session, ACameraCaptureSession_stateCallback call);
    camera_status_t configure(const ACaptureSessionOutputContainer *outputs, const ACaptureRequest *parameters);
    camera_status_t stop_repeating_locked();
    camera_status_t wait_until_idle();
    int stream_of(const ANativeWindow *window) const;
    void repeating_ended(int sequence, int64_t last_frame);
    void complete(int64_t frame, bool failed);
    void end_sequences();
    void release_sequences(int64_t last_completed);
    void end_sequence(int sequence, int64_t last_frame);
    const Submission *submission_of(int request, int subsequence);

    const std::string id_;
    const ACameraDevice_StateCallbacks callbacks_;
    ACameraDevice *const app_;
    jlong key_ = 0;
    int32_t shading_map_[2] = {0, 0};

    std::mutex lock_;
    std::vector<Session> gone_;
    jobject java_ = nullptr;  // the open NdkCamera, a global reference; NULL once closed
    std::atomic<bool> closing_{false};
    camera_status_t error_ = ACAMERA_OK;  // a serious one
    std::map<int, Output> streams_;
    std::weak_ptr<ACameraCaptureSession> current_;
    const ACameraCaptureSession *current_address_ = nullptr;  // current_'s, also while it ends
    Session busy_;                                            // the session the camera works for
    bool idle_ = true;
    bool flushing_ = false;
    int repeating_ = kNoSequence;
    std::map<int, Submission> submissions_;
    std::map<int, LastFrame> last_frames_;
    int64_t completed_ = -1;  // every frame up to it has its result
    std::set<int64_t> failed_ahead_;
    CallbackThread thread_{"C2N-dev-looper"};
};

namespace {

/// The open devices by the key that NdkCamera's callbacks carry; never destroyed, as they may outlive the statics.
struct Devices {
    std::mutex lock;
    std::map<jlong, std::weak_ptr<Device>> open;
    jlong next_key = 1;
};
Devices &devices = *new Devices;

template <class Call>
void with(jlong key, Call call) {
    if (const std::shared_ptr<Device> device = Device::find(key)) call(*device);
}

jlong address(const void *pointer) {
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(pointer));
}

}  // namespace

std::shared_ptr<Device> Device::find(jlong key) {
    const std::lock_guard<std::mutex> hold(devices.lock);
    const auto found = devices.open.find(key);
    return found == devices.open.end() ? nullptr : found->second.lock();
}

// Opening and closing.

camera_status_t Device::open(const ACameraMetadata &characteristics) {
    ACameraMetadata_const_entry map;
    if (characteristics.entry(ANDROID_LENS_INFO_SHADING_MAP_SIZE, &map) == ACAMERA_OK && map.count == 2) {
        std::copy_n(map.data.i32, 2, shading_map_);
    }
    // Held for the whole open, so that a callback that comes at once finds the camera open.
    const Hold hold(*this);
    const JavaCall call;
    JNIEnv *env = call.env();
    if (env == nullptr) return ACAMERA_ERROR_CAMERA_DISCONNECTED;
    {
        const std::lock_guard<std::mutex> hold_devices(devices.lock);
        key_ = devices.next_key++;
        devices.open[key_] = weak_from_this();
    }
    jobject camera = env->CallStaticObjectMethod(java_class.clazz, java_class.open, env->NewStringUTF(id_.c_str()),
                                                 key_);
    switch (call.error()) {
        case 0:
            break;
        case ERROR_DISCONNECTED:
            return ACAMERA_ERROR_CAMERA_DISCONNECTED;
        case ERROR_IN_USE:
            return ACAMERA_ERROR_CAMERA_IN_USE;
        case ERROR_MAX_IN_USE:
            return ACAMERA_ERROR_MAX_CAMERA_IN_USE;
        case ERROR_ILLEGAL_ARGUMENT:
        case ERROR_DEPRECATED_HAL:
            return ACAMERA_ERROR_INVALID_PARAMETER;
        case ERROR_DISABLED:
            return ACAMERA_ERROR_CAMERA_DISABLED;
        case ERROR_PERMISSION_DENIED:
            return ACAMERA_ERROR_PERMISSION_DENIED;
        default:
            return ACAMERA_ERROR_UNKNOWN;
    }
    java_ = env->NewGlobalRef(camera);
    return ACAMERA_OK;
}

void Device::close() {
    // What holds sessions; let go last, when no callback runs any more.
    std::map<int, Submission> submissions;
    Session busy, current;
    {
        const Hold hold(*this);
        closing_ = true;
        if (java_ != nullptr) {
            const JavaCall call;
            call.env()->CallVoidMethod(java_, java_class.disconnect);
            call.error();
            call.env()->DeleteGlobalRef(java_);
            java_ = nullptr;
        }
        current = current_.lock();
        if (current != nullptr) current->closed = true;
        current_.reset();
        current_address_ = nullptr;
        submissions.swap(submissions_);
        busy.swap(busy_);
    }
    thread_.stop();
    const std::lock_guard<std::mutex> hold(devices.lock);
    devices.open.erase(key_);
}

camera_status_t Device::usable() const {
    return java_ == nullptr ? ACAMERA_ERROR_CAMERA_DISCONNECTED : error_;
}

void Device::fail(camera_status_t error) {
    error_ = error;
}

// Requests and sessions.

camera_status_t Device::default_request(int templ, const ACameraIdList *physical, ACaptureRequest **out) {
    const Hold hold(*this);
    // No camera of Minato's has physical cameras.
    if (physical != nullptr && physical->numCameras > 0) return ACAMERA_ERROR_INVALID_PARAMETER;
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    const JavaCall call;
    camera_metadata_t *buffer = nullptr;
    call.env()->CallVoidMethod(java_, java_class.default_request, templ, address(&buffer));
    if (const int error = call.error(); error != 0) {
        return error == ERROR_ILLEGAL_ARGUMENT ? ACAMERA_ERROR_INVALID_PARAMETER : ACAMERA_ERROR_UNKNOWN;
    }
    *out = new ACaptureRequest{{buffer, ACameraMetadata::Kind::request}, {}, {}, nullptr};
    return ACAMERA_OK;
}

camera_status_t Device::supports(const ACaptureSessionOutputContainer &outputs) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    const JavaCall call;
    JNIEnv *env = call.env();
    jobjectArray surfaces = env->NewObjectArray(static_cast<jsize>(outputs.outputs.size()), java_class.surface,
                                                nullptr);
    jsize at = 0;
    for (const ACaptureSessionOutput &output : outputs.outputs) {
        jobject surface = minato_ANativeWindow_toSurface(env, output.window);
        if (surface == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
        env->SetObjectArrayElement(surfaces, at++, surface);
        env->DeleteLocalRef(surface);
    }
    const bool supported = env->CallBooleanMethod(java_, java_class.is_supported, surfaces);
    switch (call.error()) {
        case 0:
            return supported ? ACAMERA_OK : ACAMERA_ERROR_STREAM_CONFIGURE_FAIL;
        case ERROR_INVALID_OPERATION:
            return ACAMERA_ERROR_UNSUPPORTED_OPERATION;
        default:
            return ACAMERA_ERROR_UNKNOWN;
    }
}

void Device::post_state(Session session, ACameraCaptureSession_stateCallback call) {
    thread_.post([session = std::move(session), call] {
        if (call != nullptr) call(session->callbacks.context, session.get());
    });
}

camera_status_t Device::create_session(const ACaptureSessionOutputContainer &outputs,
                                       const ACaptureRequest *parameters,
                                       const ACameraCaptureSession_stateCallbacks &callbacks,
                                       ACameraCaptureSession **out) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    if (Session before = current_.lock()) {
        before->closed = true;
        let_go(std::move(before));
        stop_repeating_locked();
    }
    if (const camera_status_t status = configure(&outputs, parameters); status != ACAMERA_OK) return status;
    auto session = std::make_shared<ACameraCaptureSession>(weak_from_this(), callbacks);
    session->app = session;
    current_ = session;
    current_address_ = session.get();
    flushing_ = false;
    *out = session.get();
    return ACAMERA_OK;
}

camera_status_t Device::configure(const ACaptureSessionOutputContainer *outputs, const ACaptureRequest *parameters) {
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    static const std::set<ACaptureSessionOutput> &none = *new std::set<ACaptureSessionOutput>;
    const std::set<ACaptureSessionOutput> &wanted = outputs == nullptr ? none : outputs->outputs;
    std::vector<int> unwanted;
    for (const auto &[stream, output] : streams_) {
        const bool kept = std::any_of(wanted.begin(), wanted.end(), [&output = output](const auto &each) {
            return each.window == output.window && each.shared == output.shared && each.physical_id.empty();
        });
        if (!kept) unwanted.push_back(stream);
    }
    if (const camera_status_t status = stop_repeating_locked(); status != ACAMERA_OK) return status;
    if (const camera_status_t status = wait_until_idle(); status != ACAMERA_OK) return status;
    if (!idle_ && current_address_ != nullptr) {
        if (busy_.get() != current_address_) {
            fail(ACAMERA_ERROR_CAMERA_DEVICE);
            return ACAMERA_ERROR_CAMERA_DEVICE;
        }
        const ACameraCaptureSession_stateCallback ready = busy_->callbacks.onReady;
        post_state(std::move(busy_), ready);
    }
    idle_ = true;

    const JavaCall call;
    JNIEnv *env = call.env();
    env->CallVoidMethod(java_, java_class.begin_configure);
    if (call.error() != 0) return ACAMERA_ERROR_UNKNOWN;
    for (const int stream : unwanted) {
        env->CallVoidMethod(java_, java_class.delete_stream, stream);
        if (call.error() != 0) return ACAMERA_ERROR_UNKNOWN;
        streams_.erase(stream);
    }
    for (const ACaptureSessionOutput &output : wanted) {
        if (stream_of(output.window) >= 0) continue;
        // A physical camera's output: no camera of Minato's has one, which the service answers with an error.
        if (!output.physical_id.empty()) return ACAMERA_ERROR_UNKNOWN;
        jobject surface = minato_ANativeWindow_toSurface(env, output.window);
        if (surface == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
        const int stream = env->CallIntMethod(java_, java_class.create_stream, surface);
        if (call.error() != 0) return ACAMERA_ERROR_UNKNOWN;
        env->DeleteLocalRef(surface);
        streams_[stream] = {output.window, output.shared};
    }
    camera_metadata_t *settings = parameters == nullptr ? nullptr : parameters->settings.copy_buffer();
    env->CallVoidMethod(java_, java_class.end_configure, address(settings));
    const int error = call.error();
    if (settings != nullptr) free_camera_metadata(settings);
    if (error == ERROR_ILLEGAL_ARGUMENT) return ACAMERA_ERROR_STREAM_CONFIGURE_FAIL;
    return error == 0 ? ACAMERA_OK : ACAMERA_ERROR_UNKNOWN;
}

int Device::stream_of(const ANativeWindow *window) const {
    for (const auto &[stream, output] : streams_) {
        if (output.window == window) return stream;
    }
    return -1;
}

void Device::end_session(ACameraCaptureSession *session) {
    const Hold hold(*this);
    if (!session->closed) stop_repeating_locked();
    session->closed = true;
}

void Device::session_ended(const ACameraCaptureSession *session) {
    const Hold hold(*this);
    if (closing_ || current_address_ != session) return;
    current_.reset();
    current_address_ = nullptr;
    configure(nullptr, nullptr);
}

// Captures.

camera_status_t Device::submit(ACameraCaptureSession *session, const CaptureCalls &calls, int count,
                               ACaptureRequest **requests, bool repeating, int *sequence) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    const JavaCall call;
    JNIEnv *env = call.env();
    if (session->closed) return ACAMERA_ERROR_SESSION_CLOSED;  // closed meanwhile by another thread
    Submission submission{session->app, {}, calls};
    std::vector<camera_metadata_t *> buffers;
    jclass int_array = env->FindClass("[I");
    jobjectArray streams = env->NewObjectArray(count, int_array, nullptr);
    camera_status_t status = ACAMERA_OK;
    for (int at = 0; at < count && status == ACAMERA_OK; at++) {
        std::vector<jint> targets;
        for (const ANativeWindow *window : requests[at]->targets) targets.push_back(stream_of(window));
        // AOSP's library stops the app at a target that is not in the session; this one refuses it.
        if (targets.empty() || std::find(targets.begin(), targets.end(), -1) != targets.end()) {
            status = ACAMERA_ERROR_INVALID_PARAMETER;
            break;
        }
        jintArray ids = env->NewIntArray(static_cast<jsize>(targets.size()));
        env->SetIntArrayRegion(ids, 0, static_cast<jsize>(targets.size()), targets.data());
        env->SetObjectArrayElement(streams, at, ids);
        env->DeleteLocalRef(ids);
        submission.requests.push_back(std::make_shared<const ACaptureRequest>(*requests[at]));
        buffers.push_back(submission.requests.back()->settings.copy_buffer());
    }
    jlong answer[2] = {kNoSequence, kNoFrames};
    if (status == ACAMERA_OK && repeating) status = stop_repeating_locked();
    if (status == ACAMERA_OK) {
        std::vector<jlong> addresses(buffers.size());
        std::transform(buffers.begin(), buffers.end(), addresses.begin(), address);
        jlongArray settings = env->NewLongArray(count);
        env->SetLongArrayRegion(settings, 0, count, addresses.data());
        auto info = static_cast<jlongArray>(
                env->CallObjectMethod(java_, java_class.submit, settings, streams, static_cast<jboolean>(repeating)));
        if (call.error() != 0 || info == nullptr) {
            status = ACAMERA_ERROR_UNKNOWN;
        } else {
            env->GetLongArrayRegion(info, 0, 2, answer);
        }
    }
    for (camera_metadata_t *buffer : buffers) {
        if (buffer != nullptr) free_camera_metadata(buffer);
    }
    if (status != ACAMERA_OK) {
        let_go(std::move(submission.session));
        return status;
    }
    const int id = static_cast<int>(answer[0]);
    if (idle_) post_state(submission.session, submission.session->callbacks.onActive);
    idle_ = false;
    if (busy_ != nullptr) let_go(std::move(busy_));
    busy_ = submission.session;
    if (repeating) {
        repeating_ = id;
    } else {
        last_frames_.insert({id, {answer[1]}});
    }
    submissions_.insert({id, std::move(submission)});
    if (sequence != nullptr) *sequence = id;
    return ACAMERA_OK;
}

camera_status_t Device::stop_repeating() {
    const Hold hold(*this);
    return stop_repeating_locked();
}

camera_status_t Device::stop_repeating_locked() {
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    if (repeating_ == kNoSequence) return ACAMERA_OK;
    const int sequence = repeating_;
    repeating_ = kNoSequence;
    const JavaCall call;
    const int64_t last_frame = call.env()->CallLongMethod(java_, java_class.cancel, sequence);
    const int error = call.error();
    if (error == ERROR_ILLEGAL_ARGUMENT) return ACAMERA_OK;  // it has stopped already
    if (error != 0) return ACAMERA_ERROR_UNKNOWN;
    repeating_ended(sequence, last_frame);
    return ACAMERA_OK;
}

camera_status_t Device::wait_until_idle() {
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    const JavaCall call;
    call.env()->CallVoidMethod(java_, java_class.wait_until_idle);
    return call.error() == 0 ? ACAMERA_OK : ACAMERA_ERROR_UNKNOWN;
}

camera_status_t Device::abort(ACameraCaptureSession *session) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    if (current_address_ != session) return ACAMERA_ERROR_INVALID_OPERATION;
    if (flushing_) return ACAMERA_OK;
    flushing_ = true;
    Session held = current_.lock();
    if (held == nullptr) return ACAMERA_ERROR_SESSION_CLOSED;
    // onActive first, so that the app always sees active, then ready.
    post_state(held, held->callbacks.onActive);
    if (idle_) {
        post_state(held, held->callbacks.onReady);
        let_go(std::move(held));
        flushing_ = false;
        return ACAMERA_OK;
    }
    let_go(std::move(held));
    const JavaCall call;
    const int64_t last_frame = call.env()->CallLongMethod(java_, java_class.flush);
    if (call.error() != 0) return ACAMERA_ERROR_UNKNOWN;
    if (repeating_ != kNoSequence) {
        // The flush ended it as well: the service gives its last frame.
        repeating_ended(std::exchange(repeating_, kNoSequence), last_frame);
    }
    return ACAMERA_OK;
}

camera_status_t Device::update_shared(const ACaptureSessionOutput *output) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    if (output == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    if (!output->shared) return ACAMERA_ERROR_INVALID_OPERATION;
    if (stream_of(output->window) < 0) return ACAMERA_ERROR_INVALID_PARAMETER;
    // The local service has one surface per stream (ADR-0073, a named limit).
    return output->shared_windows.empty() ? ACAMERA_OK : ACAMERA_ERROR_UNKNOWN;
}

void Device::set_prepared(ACameraCaptureSession *session, void *context, ACameraCaptureSession_prepareCallback call) {
    const Hold hold(*this);
    session->prepared_context = context;
    session->prepared = call;
}

camera_status_t Device::prepare(ANativeWindow *window) {
    const Hold hold(*this);
    if (const camera_status_t status = usable(); status != ACAMERA_OK) return status;
    const int stream = stream_of(window);
    if (stream < 0) return ACAMERA_ERROR_INVALID_PARAMETER;
    const JavaCall call;
    call.env()->CallVoidMethod(java_, java_class.prepare, stream);
    switch (call.error()) {
        case 0:
            return ACAMERA_OK;
        case ERROR_INVALID_OPERATION:
            return ACAMERA_ERROR_INVALID_OPERATION;
        case ERROR_ILLEGAL_ARGUMENT:
            return ACAMERA_ERROR_INVALID_PARAMETER;
        default:
            return ACAMERA_ERROR_UNKNOWN;
    }
}

// The ends of submissions.

void Device::repeating_ended(int sequence, int64_t last_frame) {
    if (last_frame != kNoFrames) {
        last_frames_.insert({sequence, {last_frame}});
        end_sequences();
        return;
    }
    const auto found = submissions_.find(sequence);
    if (found == submissions_.end()) return;
    thread_.post([session = std::move(found->second.session), calls = found->second.calls, sequence] {
        if (calls.sequence_aborted != nullptr) calls.sequence_aborted(calls.context, session.get(), sequence);
    });
    submissions_.erase(found);
}

/// A frame's result or failure has arrived. Results come in the frames' order; a failure may be ahead of them.
void Device::complete(int64_t frame, bool failed) {
    if (failed) {
        failed_ahead_.insert(frame);
    } else if (frame > completed_) {
        completed_ = frame;
    }
    while (!failed_ahead_.empty() && *failed_ahead_.begin() <= completed_ + 1) {
        completed_ = std::max(completed_, *failed_ahead_.begin());
        failed_ahead_.erase(failed_ahead_.begin());
    }
    end_sequences();
}

void Device::end_sequences() {
    for (auto at = last_frames_.begin(); at != last_frames_.end();) {
        LastFrame &last = at->second;
        last.completed |= last.frame <= completed_;
        if (last.completed && last.released) {
            end_sequence(at->first, last.frame);
            at = last_frames_.erase(at);
        } else {
            ++at;
        }
    }
}

void Device::release_sequences(int64_t last_completed) {
    for (auto &[sequence, last] : last_frames_) last.released |= last.frame <= last_completed;
    end_sequences();
}

void Device::end_sequence(int sequence, int64_t last_frame) {
    const auto found = submissions_.find(sequence);
    if (found == submissions_.end()) return;
    thread_.post([session = std::move(found->second.session), calls = found->second.calls, sequence, last_frame] {
        if (calls.sequence_ended != nullptr) calls.sequence_ended(calls.context, session.get(), sequence, last_frame);
    });
    submissions_.erase(found);
}

/// The submission of a frame; NULL for one that has ended, and for a request it does not have, a serious error.
const Device::Submission *Device::submission_of(int request, int subsequence) {
    const auto found = submissions_.find(request);
    if (found == submissions_.end()) return nullptr;
    if (subsequence < 0 || static_cast<size_t>(subsequence) >= found->second.requests.size()) {
        fail(ACAMERA_ERROR_CAMERA_SERVICE);
        return nullptr;
    }
    return &found->second;
}

// The service's calls.

void Device::on_error(int error, int request, int subsequence, int64_t frame, int stream) {
    const Hold hold(*this);
    if (closing_ || java_ == nullptr) return;
    if (error == kDisconnected) {
        if (Session session = current_.lock()) {
            session->closed = true;
            let_go(std::move(session));
        }
        current_.reset();
        current_address_ = nullptr;
        thread_.post([calls = callbacks_, app = app_] {
            if (calls.onDisconnected != nullptr) calls.onDisconnected(calls.context, app);
        });
        return;
    }
    if (error != kRequestError && error != kResultError && error != kBufferError) {
        fail(error == kDeviceError    ? ACAMERA_ERROR_CAMERA_DEVICE
             : error == kServiceError ? ACAMERA_ERROR_CAMERA_SERVICE
                                      : ACAMERA_ERROR_UNKNOWN);
        const int told = error == kServiceError ? ERROR_CAMERA_SERVICE : ERROR_CAMERA_DEVICE;
        thread_.post([calls = callbacks_, app = app_, told] {
            if (calls.onError != nullptr) calls.onError(calls.context, app, told);
        });
        return;
    }
    const Submission *submission = submission_of(request, subsequence);
    if (submission == nullptr) {
        fail(ACAMERA_ERROR_CAMERA_SERVICE);
        return;
    }
    const Request &of = submission->requests[static_cast<size_t>(subsequence)];
    if (error == kBufferError) {
        const auto lost = streams_.find(stream);
        if (lost == streams_.end()) {
            fail(ACAMERA_ERROR_CAMERA_SERVICE);
            return;
        }
        ANativeWindow *window = lost->second.window;
        if (of->targets.count(window) == 0) return;
        thread_.post([session = submission->session, of, calls = submission->calls, window, frame] {
            if (calls.buffer_lost == nullptr) return;
            ACaptureRequest copy(*of);
            calls.buffer_lost(calls.context, session.get(), &copy, window, frame);
        });
        return;
    }
    const ACameraCaptureFailure failure{frame, CAPTURE_FAILURE_REASON_ERROR, request, error == kResultError};
    thread_.post([session = submission->session, of, calls = submission->calls, failure] {
        ACaptureRequest copy(*of);
        if (calls.failed != nullptr) {
            ACameraCaptureFailure told = failure;
            calls.failed(calls.context, session.get(), &copy, &told);
        } else if (calls.logical_failed != nullptr) {
            ALogicalCameraCaptureFailure told{failure, nullptr};
            calls.logical_failed(calls.context, session.get(), &copy, &told);
        }
    });
    complete(frame, true);
}

void Device::on_idle() {
    const Hold hold(*this);
    if (closing_ || java_ == nullptr) return;
    release_sequences(std::numeric_limits<int64_t>::max());
    if (idle_) return;
    if (current_address_ != nullptr) {
        if (busy_.get() != current_address_) {
            fail(ACAMERA_ERROR_CAMERA_DEVICE);
            return;
        }
        const ACameraCaptureSession_stateCallback ready = busy_->callbacks.onReady;
        post_state(std::move(busy_), ready);
    }
    idle_ = true;
    flushing_ = false;
}

void Device::on_started(int request, int subsequence, int64_t frame, int64_t last_completed, int64_t timestamp) {
    const Hold hold(*this);
    if (closing_ || java_ == nullptr) return;
    release_sequences(last_completed);
    const Submission *submission = submission_of(request, subsequence);
    if (submission == nullptr) return;
    thread_.post([session = submission->session, of = submission->requests[static_cast<size_t>(subsequence)],
                  calls = submission->calls, frame, timestamp] {
        ACaptureRequest copy(*of);
        if (calls.started != nullptr) {
            calls.started(calls.context, session.get(), &copy, timestamp);
        } else if (calls.started_v2 != nullptr) {
            calls.started_v2(calls.context, session.get(), &copy, timestamp, frame);
        }
    });
}

void Device::on_result(int request, int subsequence, int64_t frame, camera_metadata_t *result) {
    android::camera_metadata_set(&result, ANDROID_LENS_INFO_SHADING_MAP_SIZE, shading_map_, 2);
    android::camera_metadata_set(&result, ANDROID_SYNC_FRAME_NUMBER, &frame, 1);
    const auto metadata = std::make_shared<const ACameraMetadata>(result, ACameraMetadata::Kind::result);
    const Hold hold(*this);
    if (closing_ || java_ == nullptr) return;
    if (const Submission *submission = submission_of(request, subsequence)) {
        thread_.post([session = submission->session, of = submission->requests[static_cast<size_t>(subsequence)],
                      calls = submission->calls, metadata] {
            ACaptureRequest copy(*of);
            if (calls.completed != nullptr) {
                calls.completed(calls.context, session.get(), &copy, metadata.get());
            } else if (calls.logical_completed != nullptr) {
                calls.logical_completed(calls.context, session.get(), &copy, metadata.get(), 0, nullptr, nullptr);
            }
        });
    }
    complete(frame, false);
}

void Device::on_prepared(int stream) {
    const Hold hold(*this);
    if (closing_ || java_ == nullptr) return;
    const auto found = streams_.find(stream);
    Session session = current_.lock();
    if (session == nullptr) return;
    if (found != streams_.end()) {
        thread_.post([session, window = found->second.window, context = session->prepared_context,
                      call = session->prepared] {
            if (call != nullptr) call(context, window, session.get());
        });
    }
    let_go(std::move(session));
}

void Device::on_repeating_error(int64_t last_frame, int request) {
    const Hold hold(*this);
    if (closing_ || java_ == nullptr || request != repeating_) return;
    repeating_ended(std::exchange(repeating_, kNoSequence), last_frame);
}

void device_error(jlong device, int error, int request, int subsequence, int64_t frame, int stream) {
    with(device, [&](Device &each) { each.on_error(error, request, subsequence, frame, stream); });
}

void device_idle(jlong device) {
    with(device, [](Device &each) { each.on_idle(); });
}

void device_started(jlong device, int request, int subsequence, int64_t frame, int64_t last_completed,
                    int64_t timestamp) {
    with(device, [&](Device &each) { each.on_started(request, subsequence, frame, last_completed, timestamp); });
}

void device_result(jlong device, int request, int subsequence, int64_t frame, camera_metadata_t *result) {
    if (const std::shared_ptr<Device> found = Device::find(device)) {
        found->on_result(request, subsequence, frame, result);
    } else if (result != nullptr) {
        free_camera_metadata(result);
    }
}

void device_prepared(jlong device, int stream) {
    with(device, [&](Device &each) { each.on_prepared(stream); });
}

void device_repeating_error(jlong device, int64_t last_frame, int request) {
    with(device, [&](Device &each) { each.on_repeating_error(last_frame, request); });
}

namespace {

/// A session's open camera; NULL once it is closed.
std::shared_ptr<Device> device_of(const ACameraCaptureSession *session) {
    std::shared_ptr<Device> device = session->device.lock();
    return device == nullptr || device->closing() ? nullptr : device;
}

template <class Callbacks>
camera_status_t submit(ACameraCaptureSession *session, const Callbacks *callbacks, int count,
                       ACaptureRequest **requests, bool repeating, int *sequence) {
    if (session == nullptr || requests == nullptr || count < 1) return ACAMERA_ERROR_INVALID_PARAMETER;
    if (session->closed) {
        if (sequence != nullptr) *sequence = CAPTURE_SEQUENCE_ID_NONE;
        return ACAMERA_ERROR_SESSION_CLOSED;
    }
    const std::shared_ptr<Device> device = device_of(session);
    if (device == nullptr) return ACAMERA_ERROR_SESSION_CLOSED;
    return device->submit(session, callbacks == nullptr ? CaptureCalls{} : calls_of(*callbacks), count, requests,
                          repeating, sequence);
}

bool is_template(int templ) {
    return templ >= TEMPLATE_PREVIEW && templ <= TEMPLATE_MANUAL;
}

}  // namespace
}  // namespace minato::camera

ACameraCaptureSession::~ACameraCaptureSession() {
    if (const auto open = minato::camera::device_of(this)) open->session_ended(this);
    if (callbacks.onClosed != nullptr) callbacks.onClosed(callbacks.context, this);
}

extern "C" {

// The camera.

camera_status_t minato_ACameraManager_openCamera(ACameraManager *manager, const char *id,
                                                 ACameraDevice_StateCallbacks *callbacks, ACameraDevice **out) {
    if (manager == nullptr || id == nullptr || callbacks == nullptr || out == nullptr) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    ACameraMetadata *characteristics = nullptr;
    if (minato::camera::characteristics_of(id, &characteristics) != ACAMERA_OK) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    const std::unique_ptr<ACameraMetadata> owned(characteristics);
    auto app = std::make_unique<ACameraDevice>();
    app->device = std::make_shared<minato::camera::Device>(id, *callbacks, app.get());
    const camera_status_t status = app->device->open(*owned);
    if (status != ACAMERA_OK) {
        app->device->close();
        return status;
    }
    *out = app.release();
    return ACAMERA_OK;
}

camera_status_t minato_ACameraDevice_close(ACameraDevice *device) {
    if (device == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    device->device->close();
    delete device;
    return ACAMERA_OK;
}

const char *minato_ACameraDevice_getId(const ACameraDevice *device) {
    return device == nullptr ? nullptr : device->device->id();
}

camera_status_t minato_ACameraDevice_createCaptureRequest(const ACameraDevice *device,
                                                          ACameraDevice_request_template templ,
                                                          ACaptureRequest **request) {
    if (device == nullptr || request == nullptr || !minato::camera::is_template(templ)) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    return device->device->default_request(templ, nullptr, request);
}

camera_status_t minato_ACameraDevice_createCaptureRequest_withPhysicalIds(const ACameraDevice *device,
                                                                          ACameraDevice_request_template templ,
                                                                          const ACameraIdList *physical,
                                                                          ACaptureRequest **request) {
    if (device == nullptr || request == nullptr || physical == nullptr || !minato::camera::is_template(templ)) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    return device->device->default_request(templ, physical, request);
}

camera_status_t minato_ACameraDevice_createCaptureSessionWithSessionParameters(
        ACameraDevice *device, const ACaptureSessionOutputContainer *outputs, const ACaptureRequest *parameters,
        const ACameraCaptureSession_stateCallbacks *callbacks, ACameraCaptureSession **session) {
    if (device == nullptr || outputs == nullptr || callbacks == nullptr || session == nullptr) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    return device->device->create_session(*outputs, parameters, *callbacks, session);
}

camera_status_t minato_ACameraDevice_createCaptureSession(ACameraDevice *device,
                                                          const ACaptureSessionOutputContainer *outputs,
                                                          const ACameraCaptureSession_stateCallbacks *callbacks,
                                                          ACameraCaptureSession **session) {
    return minato_ACameraDevice_createCaptureSessionWithSessionParameters(device, outputs, nullptr, callbacks,
                                                                          session);
}

camera_status_t minato_ACameraDevice_isSessionConfigurationSupported(const ACameraDevice *device,
                                                                     const ACaptureSessionOutputContainer *outputs) {
    if (device == nullptr || outputs == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return device->device->supports(*outputs);
}

// A session.

void minato_ACameraCaptureSession_close(ACameraCaptureSession *session) {
    if (session == nullptr || session->closed_by_app.exchange(true)) return;
    if (const auto device = minato::camera::device_of(session)) device->end_session(session);
    session->closed = true;
    const std::shared_ptr<ACameraCaptureSession> last = std::move(session->app);
}

camera_status_t minato_ACameraCaptureSession_getDevice(ACameraCaptureSession *session, ACameraDevice **out) {
    if (session == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = nullptr;
    if (session->closed) return ACAMERA_ERROR_SESSION_CLOSED;
    const auto device = minato::camera::device_of(session);
    if (device == nullptr) return ACAMERA_ERROR_UNKNOWN;
    *out = device->app();
    return ACAMERA_OK;
}

camera_status_t minato_ACameraCaptureSession_capture(ACameraCaptureSession *session,
                                                     ACameraCaptureSession_captureCallbacks *callbacks, int count,
                                                     ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, false, sequence);
}

camera_status_t minato_ACameraCaptureSession_captureV2(ACameraCaptureSession *session,
                                                       ACameraCaptureSession_captureCallbacksV2 *callbacks, int count,
                                                       ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, false, sequence);
}

camera_status_t minato_ACameraCaptureSession_logicalCamera_capture(
        ACameraCaptureSession *session, ACameraCaptureSession_logicalCamera_captureCallbacks *callbacks, int count,
        ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, false, sequence);
}

camera_status_t minato_ACameraCaptureSession_logicalCamera_captureV2(
        ACameraCaptureSession *session, ACameraCaptureSession_logicalCamera_captureCallbacksV2 *callbacks, int count,
        ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, false, sequence);
}

camera_status_t minato_ACameraCaptureSession_setRepeatingRequest(ACameraCaptureSession *session,
                                                                 ACameraCaptureSession_captureCallbacks *callbacks,
                                                                 int count, ACaptureRequest **requests,
                                                                 int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, true, sequence);
}

camera_status_t minato_ACameraCaptureSession_setRepeatingRequestV2(ACameraCaptureSession *session,
                                                                   ACameraCaptureSession_captureCallbacksV2 *callbacks,
                                                                   int count, ACaptureRequest **requests,
                                                                   int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, true, sequence);
}

camera_status_t minato_ACameraCaptureSession_logicalCamera_setRepeatingRequest(
        ACameraCaptureSession *session, ACameraCaptureSession_logicalCamera_captureCallbacks *callbacks, int count,
        ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, true, sequence);
}

camera_status_t minato_ACameraCaptureSession_logicalCamera_setRepeatingRequestV2(
        ACameraCaptureSession *session, ACameraCaptureSession_logicalCamera_captureCallbacksV2 *callbacks, int count,
        ACaptureRequest **requests, int *sequence) {
    return minato::camera::submit(session, callbacks, count, requests, true, sequence);
}

camera_status_t minato_ACameraCaptureSession_stopRepeating(ACameraCaptureSession *session) {
    if (session == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto device = minato::camera::device_of(session);
    return session->closed || device == nullptr ? ACAMERA_ERROR_SESSION_CLOSED : device->stop_repeating();
}

camera_status_t minato_ACameraCaptureSession_abortCaptures(ACameraCaptureSession *session) {
    if (session == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto device = minato::camera::device_of(session);
    return session->closed || device == nullptr ? ACAMERA_ERROR_SESSION_CLOSED : device->abort(session);
}

camera_status_t minato_ACameraCaptureSession_updateSharedOutput(ACameraCaptureSession *session,
                                                                ACaptureSessionOutput *output) {
    if (session == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto device = minato::camera::device_of(session);
    return session->closed || device == nullptr ? ACAMERA_ERROR_SESSION_CLOSED : device->update_shared(output);
}

camera_status_t minato_ACameraCaptureSession_setWindowPreparedCallback(ACameraCaptureSession *session, void *context,
                                                                       ACameraCaptureSession_prepareCallback call) {
    if (session == nullptr || call == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto device = minato::camera::device_of(session);
    if (session->closed || device == nullptr) return ACAMERA_ERROR_SESSION_CLOSED;
    device->set_prepared(session, context, call);
    return ACAMERA_OK;
}

camera_status_t minato_ACameraCaptureSession_prepareWindow(ACameraCaptureSession *session, ANativeWindow *window) {
    if (session == nullptr || window == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto device = minato::camera::device_of(session);
    return session->closed || device == nullptr ? ACAMERA_ERROR_SESSION_CLOSED : device->prepare(window);
}

}  // extern "C"
