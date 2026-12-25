// The NDK's camera metadata, requests, targets and outputs, and the way into Java (camera_ndk.h). The answers are
// AOSP's libcamera2ndk's [read: frameworks/av camera/ndk at android-15.0.0_r1]; the code is ours. Each function is
// named minato_<the NDK's name> and is what libcamera2ndk's function of that name calls.
#define LOG_TAG "NdkCamera"

#include "camera_ndk.h"

#include <android_runtime/AndroidRuntime.h>
#include <log/log.h>
#include <media/NdkImage.h>
#include <pthread.h>

#include <algorithm>
#include <condition_variable>
#include <deque>

#include "camera_metadata_native.h"

namespace {

using minato::camera::JavaCall;

constexpr int32_t kHalBlob = 0x21;  // HAL_PIXEL_FORMAT_BLOB, JPEG's in the HAL's lists

/// Tags that AOSP's library never names in getAllTags (ACameraMetadata.cpp's sSystemTags).
constexpr uint32_t kSystemTags[] = {
        ANDROID_CONTROL_SCENE_MODE_OVERRIDES, ANDROID_CONTROL_AE_PRECAPTURE_ID, ANDROID_CONTROL_AF_TRIGGER_ID,
        ANDROID_CONTROL_SETTINGS_OVERRIDING_FRAME_NUMBER, ANDROID_DEMOSAIC_MODE, ANDROID_EDGE_STRENGTH,
        ANDROID_FLASH_FIRING_POWER, ANDROID_FLASH_FIRING_TIME, ANDROID_FLASH_COLOR_TEMPERATURE,
        ANDROID_FLASH_MAX_ENERGY, ANDROID_FLASH_INFO_CHARGE_DURATION, ANDROID_JPEG_MAX_SIZE, ANDROID_JPEG_SIZE,
        ANDROID_NOISE_REDUCTION_STRENGTH, ANDROID_QUIRKS_METERING_CROP_REGION, ANDROID_QUIRKS_TRIGGER_AF_WITH_AUTO,
        ANDROID_QUIRKS_USE_ZSL_FORMAT, ANDROID_REQUEST_INPUT_STREAMS, ANDROID_REQUEST_METADATA_MODE,
        ANDROID_REQUEST_OUTPUT_STREAMS, ANDROID_REQUEST_TYPE, ANDROID_REQUEST_MAX_NUM_REPROCESS_STREAMS,
        ANDROID_SCALER_AVAILABLE_RAW_MIN_DURATIONS, ANDROID_SCALER_AVAILABLE_RAW_SIZES,
        ANDROID_SENSOR_BASE_GAIN_FACTOR, ANDROID_SENSOR_PROFILE_HUE_SAT_MAP_DIMENSIONS, ANDROID_SENSOR_TEMPERATURE,
        ANDROID_SENSOR_PROFILE_HUE_SAT_MAP, ANDROID_SENSOR_PROFILE_TONE_CURVE, ANDROID_SENSOR_OPAQUE_RAW_SIZE,
        ANDROID_SENSOR_OPAQUE_RAW_SIZE_MAXIMUM_RESOLUTION, ANDROID_SHADING_STRENGTH,
        ANDROID_STATISTICS_HISTOGRAM_MODE, ANDROID_STATISTICS_SHARPNESS_MAP_MODE, ANDROID_STATISTICS_HISTOGRAM,
        ANDROID_STATISTICS_SHARPNESS_MAP, ANDROID_STATISTICS_INFO_HISTOGRAM_BUCKET_COUNT,
        ANDROID_STATISTICS_INFO_MAX_HISTOGRAM_COUNT, ANDROID_STATISTICS_INFO_MAX_SHARPNESS_MAP_VALUE,
        ANDROID_STATISTICS_INFO_SHARPNESS_MAP_SIZE, ANDROID_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION,
        ANDROID_DEPTH_MAX_DEPTH_SAMPLES, ANDROID_HEIC_INFO_SUPPORTED, ANDROID_HEIC_INFO_MAX_JPEG_APP_SEGMENTS_COUNT,
};

/// The tags a request takes (ACameraMetadata.cpp's isCaptureRequestTag).
constexpr uint32_t kRequestTags[] = {
        ANDROID_COLOR_CORRECTION_MODE, ANDROID_COLOR_CORRECTION_TRANSFORM, ANDROID_COLOR_CORRECTION_GAINS,
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
        ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_REGIONS, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_REGIONS, ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_MODE, ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, ANDROID_CONTROL_POST_RAW_SENSITIVITY_BOOST,
        ANDROID_CONTROL_ENABLE_ZSL, ANDROID_CONTROL_EXTENDED_SCENE_MODE, ANDROID_CONTROL_ZOOM_RATIO,
        ANDROID_CONTROL_SETTINGS_OVERRIDE, ANDROID_CONTROL_AUTOFRAMING, ANDROID_EDGE_MODE, ANDROID_FLASH_MODE,
        ANDROID_FLASH_STRENGTH_LEVEL, ANDROID_HOT_PIXEL_MODE, ANDROID_JPEG_GPS_COORDINATES,
        ANDROID_JPEG_GPS_PROCESSING_METHOD, ANDROID_JPEG_GPS_TIMESTAMP, ANDROID_JPEG_ORIENTATION, ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY, ANDROID_JPEG_THUMBNAIL_SIZE, ANDROID_LENS_APERTURE,
        ANDROID_LENS_FILTER_DENSITY, ANDROID_LENS_FOCAL_LENGTH, ANDROID_LENS_FOCUS_DISTANCE,
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE, ANDROID_NOISE_REDUCTION_MODE, ANDROID_SCALER_CROP_REGION,
        ANDROID_SCALER_ROTATE_AND_CROP, ANDROID_SENSOR_EXPOSURE_TIME, ANDROID_SENSOR_FRAME_DURATION,
        ANDROID_SENSOR_SENSITIVITY, ANDROID_SENSOR_TEST_PATTERN_DATA, ANDROID_SENSOR_TEST_PATTERN_MODE,
        ANDROID_SENSOR_PIXEL_MODE, ANDROID_SHADING_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE,
        ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
        ANDROID_STATISTICS_OIS_DATA_MODE, ANDROID_TONEMAP_CURVE_BLUE, ANDROID_TONEMAP_CURVE_GREEN,
        ANDROID_TONEMAP_CURVE_RED, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_GAMMA, ANDROID_TONEMAP_PRESET_CURVE,
        ANDROID_BLACK_LEVEL_LOCK, ANDROID_DISTORTION_CORRECTION_MODE,
};

template <size_t size>
bool has(const uint32_t (&tags)[size], uint32_t tag) {
    return std::find(std::begin(tags), std::end(tags), tag) != std::end(tags);
}

pthread_key_t detach_key;
pthread_once_t detach_key_made = PTHREAD_ONCE_INIT;

void detach(void *vm) {
    static_cast<JavaVM *>(vm)->DetachCurrentThread();
}

void make_detach_key() {
    pthread_key_create(&detach_key, detach);
}

}  // namespace

namespace minato::camera {

JNIEnv *java_env(const char *name) {
    JavaVM *vm = android::AndroidRuntime::getJavaVM();
    if (vm == nullptr) return nullptr;
    void *found = nullptr;
    if (vm->GetEnv(&found, JNI_VERSION_1_6) == JNI_OK) return static_cast<JNIEnv *>(found);
    JavaVMAttachArgs arguments{JNI_VERSION_1_6, name, nullptr};
    JNIEnv *attached = nullptr;
    if (vm->AttachCurrentThread(&attached, &arguments) != JNI_OK) return nullptr;
    pthread_once(&detach_key_made, make_detach_key);
    pthread_setspecific(detach_key, vm);
    return attached;
}

JavaCall::JavaCall() : env_(java_env()) {
    if (env_ == nullptr) return;
    pending_ = env_->ExceptionOccurred();
    if (pending_ != nullptr) env_->ExceptionClear();
    framed_ = env_->PushLocalFrame(16) == JNI_OK;
    if (!framed_) env_->ExceptionClear();
}

JavaCall::~JavaCall() {
    if (env_ == nullptr) return;
    env_->ExceptionClear();
    if (framed_) env_->PopLocalFrame(nullptr);
    if (pending_ != nullptr) {
        env_->Throw(pending_);
        env_->DeleteLocalRef(pending_);
    }
}

int JavaCall::error() const {
    jthrowable thrown = env_->ExceptionOccurred();
    if (thrown == nullptr) return 0;
    env_->ExceptionClear();
    int code = -1;
    if (jclass specific = env_->FindClass("android/os/ServiceSpecificException");
        specific != nullptr && env_->IsInstanceOf(thrown, specific)) {
        if (const jfieldID field = env_->GetFieldID(specific, "errorCode", "I"); field != nullptr) {
            code = env_->GetIntField(thrown, field);
        }
    } else if (jclass security = env_->FindClass("java/lang/SecurityException");
               security != nullptr && env_->IsInstanceOf(thrown, security)) {
        code = ERROR_PERMISSION_DENIED;
    }
    env_->ExceptionClear();
    const jmethodID to_string = env_->GetMethodID(env_->GetObjectClass(thrown), "toString", "()Ljava/lang/String;");
    auto text = static_cast<jstring>(to_string == nullptr ? nullptr : env_->CallObjectMethod(thrown, to_string));
    if (text != nullptr && !env_->ExceptionCheck()) {
        if (const char *characters = env_->GetStringUTFChars(text, nullptr); characters != nullptr) {
            ALOGE("the camera service: %s", characters);
            env_->ReleaseStringUTFChars(text, characters);
        }
    }
    env_->ExceptionClear();
    return code;
}

struct CallbackThread::Queue {
    std::mutex lock;
    std::condition_variable changed;
    std::deque<std::function<void()>> calls;
    bool ending = false;
};

CallbackThread::CallbackThread(const char *name)
    : queue_(std::make_shared<Queue>()), thread_([queue = queue_, name] {
          pthread_setname_np(pthread_self(), name);
          java_env(name);
          for (;;) {
              std::function<void()> call;
              {
                  std::unique_lock<std::mutex> hold(queue->lock);
                  queue->changed.wait(hold, [&] { return queue->ending || !queue->calls.empty(); });
                  if (queue->ending) return;
                  call = std::move(queue->calls.front());
                  queue->calls.pop_front();
              }
              call();
          }
      }) {}

void CallbackThread::post(std::function<void()> call) {
    {
        const std::lock_guard<std::mutex> hold(queue_->lock);
        if (queue_->ending) return;
        queue_->calls.push_back(std::move(call));
    }
    queue_->changed.notify_one();
}

void CallbackThread::stop() {
    std::deque<std::function<void()>> dropped;  // ends here, without the lock: a session may end with its last call
    {
        const std::lock_guard<std::mutex> hold(queue_->lock);
        queue_->ending = true;
        dropped.swap(queue_->calls);
    }
    queue_->changed.notify_one();
    if (!thread_.joinable()) return;
    if (thread_.get_id() == std::this_thread::get_id()) {
        thread_.detach();
    } else {
        thread_.join();
    }
}

}  // namespace minato::camera

ACameraMetadata::ACameraMetadata(camera_metadata_t *buffer, Kind kind) : buffer_(buffer), kind_(kind) {
    if (kind == Kind::characteristics && buffer != nullptr) to_ndk_view();
}

ACameraMetadata::ACameraMetadata(const ACameraMetadata &other) : buffer_(other.copy_buffer()), kind_(other.kind_) {}

ACameraMetadata::~ACameraMetadata() {
    if (buffer_ != nullptr) free_camera_metadata(buffer_);
}

camera_metadata_t *ACameraMetadata::copy_buffer() const {
    const std::lock_guard<std::mutex> hold(lock_);
    return buffer_ == nullptr ? nullptr : clone_camera_metadata(buffer_);
}

void ACameraMetadata::to_ndk_view() {
    camera_metadata_ro_entry_t found;
    if (find_camera_metadata_ro_entry(buffer_, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, &found) == 0) {
        std::vector<uint8_t> kept;
        for (size_t at = 0; at < found.count; at++) {
            const uint8_t capability = found.data.u8[at];
            if (capability != ANDROID_REQUEST_AVAILABLE_CAPABILITIES_YUV_REPROCESSING &&
                capability != ANDROID_REQUEST_AVAILABLE_CAPABILITIES_PRIVATE_REPROCESSING &&
                capability != ANDROID_REQUEST_AVAILABLE_CAPABILITIES_CONSTRAINED_HIGH_SPEED_VIDEO) {
                kept.push_back(capability);
            }
        }
        android::camera_metadata_set(&buffer_, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, kept.data(), kept.size());
    }
    // The outputs: a JPEG stream under the NDK's format.
    if (find_camera_metadata_ro_entry(buffer_, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &found) == 0) {
        std::vector<int32_t> kept;
        for (size_t at = 0; at + 3 < found.count; at += 4) {
            const int32_t *stream = found.data.i32 + at;
            if (stream[3] == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_INPUT) continue;
            const int32_t format = stream[0] == kHalBlob ? static_cast<int32_t>(AIMAGE_FORMAT_JPEG) : stream[0];
            kept.insert(kept.end(), {format, stream[1], stream[2], stream[3]});
        }
        if (!kept.empty()) {
            android::camera_metadata_set(&buffer_, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, kept.data(),
                                         kept.size());
        }
    }
    // Their durations: a JPEG's under both formats, as AOSP keeps the HAL's for apps that read it.
    for (const uint32_t tag : {static_cast<uint32_t>(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS),
                               static_cast<uint32_t>(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS)}) {
        if (find_camera_metadata_ro_entry(buffer_, tag, &found) != 0 || found.count == 0) continue;
        std::vector<int64_t> kept;
        for (size_t at = 0; at + 3 < found.count; at += 4) {
            const int64_t *duration = found.data.i64 + at;
            kept.insert(kept.end(), duration, duration + 4);
            if (duration[0] == kHalBlob) {
                kept.insert(kept.end(), {AIMAGE_FORMAT_JPEG, duration[1], duration[2], duration[3]});
            }
        }
        android::camera_metadata_set(&buffer_, tag, kept.data(), kept.size());
    }
}

camera_status_t ACameraMetadata::entry(uint32_t tag, ACameraMetadata_const_entry *out) const {
    const std::lock_guard<std::mutex> hold(lock_);
    camera_metadata_ro_entry_t found;
    if (buffer_ == nullptr || find_camera_metadata_ro_entry(buffer_, tag, &found) != 0 || found.count == 0) {
        return ACAMERA_ERROR_METADATA_NOT_FOUND;
    }
    out->tag = tag;
    out->type = found.type;
    out->count = static_cast<uint32_t>(found.count);
    out->data.u8 = found.data.u8;
    return ACAMERA_OK;
}

camera_status_t ACameraMetadata::all_tags(int32_t *count, const uint32_t **out) const {
    const std::lock_guard<std::mutex> hold(lock_);
    if (tags_.empty() && buffer_ != nullptr) {
        const size_t entries = get_camera_metadata_entry_count(buffer_);
        for (size_t at = 0; at < entries; at++) {
            camera_metadata_ro_entry_t found;
            if (get_camera_metadata_ro_entry(buffer_, at, &found) != 0) return ACAMERA_ERROR_UNKNOWN;
            if (!has(kSystemTags, found.tag)) tags_.push_back(found.tag);
        }
    }
    *count = static_cast<int32_t>(tags_.size());
    *out = tags_.data();
    return ACAMERA_OK;
}

camera_status_t ACameraMetadata::set(uint32_t tag, int type, uint32_t count, const void *data) {
    if (kind_ != Kind::request || !has(kRequestTags, tag)) return ACAMERA_ERROR_INVALID_PARAMETER;
    const std::lock_guard<std::mutex> hold(lock_);
    if (count == 0 && data == nullptr) {
        camera_metadata_entry_t found;
        if (buffer_ != nullptr && find_camera_metadata_entry(buffer_, tag, &found) == 0 &&
            delete_camera_metadata_entry(buffer_, found.index) != 0) {
            return ACAMERA_ERROR_INVALID_PARAMETER;
        }
    } else if (get_camera_metadata_tag_type(tag) != type ||
               android::camera_metadata_set(&buffer_, tag, data, count) != 0) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    tags_.clear();
    return ACAMERA_OK;
}

extern "C" {

// Metadata.

camera_status_t minato_ACameraMetadata_getConstEntry(const ACameraMetadata *metadata, uint32_t tag,
                                                     ACameraMetadata_const_entry *entry) {
    if (metadata == nullptr || entry == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return metadata->entry(tag, entry);
}

camera_status_t minato_ACameraMetadata_getAllTags(const ACameraMetadata *metadata, int32_t *count,
                                                  const uint32_t **tags) {
    if (metadata == nullptr || count == nullptr || tags == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return metadata->all_tags(count, tags);
}

camera_status_t minato_ACameraMetadata_getTagFromName(const ACameraMetadata *metadata, const char *name,
                                                      uint32_t *tag) {
    if (metadata == nullptr || name == nullptr || tag == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return android::camera_metadata_tag_from_name(name, tag) ? ACAMERA_OK : ACAMERA_ERROR_METADATA_NOT_FOUND;
}

ACameraMetadata *minato_ACameraMetadata_copy(const ACameraMetadata *metadata) {
    return metadata == nullptr ? nullptr : new ACameraMetadata(*metadata);
}

void minato_ACameraMetadata_free(ACameraMetadata *metadata) {
    delete metadata;
}

/// No camera of Minato's is a logical one (ADR-0073 decision 1).
bool minato_ACameraMetadata_isLogicalMultiCamera(const ACameraMetadata *, size_t *, const char *const **) {
    return false;
}

/// A CameraCharacteristics' or CaptureResult's metadata; NULL for another object.
ACameraMetadata *minato_ACameraMetadata_fromCameraMetadata(JNIEnv *env, jobject metadata) {
    if (metadata == nullptr) return nullptr;
    const JavaCall call;
    if (call.env() == nullptr) return nullptr;
    jclass characteristics = env->FindClass("android/hardware/camera2/CameraCharacteristics");
    jclass result = env->FindClass("android/hardware/camera2/CaptureResult");
    if (characteristics == nullptr || result == nullptr) return nullptr;
    const bool is_result = env->IsInstanceOf(metadata, result);
    if (!is_result && !env->IsInstanceOf(metadata, characteristics)) return nullptr;
    const jmethodID pointer = env->GetMethodID(env->GetObjectClass(metadata), "getNativeMetadataPtr", "()J");
    if (pointer == nullptr) return nullptr;
    const jlong native = env->CallLongMethod(metadata, pointer);
    if (call.error() != 0) return nullptr;
    return new ACameraMetadata(android::camera_metadata_copy_of(native),
                               is_result ? ACameraMetadata::Kind::result : ACameraMetadata::Kind::characteristics);
}

// Requests.

camera_status_t minato_ACameraOutputTarget_create(ANativeWindow *window, ACameraOutputTarget **out) {
    if (window == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = new ACameraOutputTarget{window};
    return ACAMERA_OK;
}

void minato_ACameraOutputTarget_free(ACameraOutputTarget *target) {
    delete target;
}

camera_status_t minato_ACaptureRequest_addTarget(ACaptureRequest *request, const ACameraOutputTarget *target) {
    if (request == nullptr || target == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    request->targets.insert(target->window);
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureRequest_removeTarget(ACaptureRequest *request, const ACameraOutputTarget *target) {
    if (request == nullptr || target == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    request->targets.erase(target->window);
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureRequest_getConstEntry(const ACaptureRequest *request, uint32_t tag,
                                                     ACameraMetadata_const_entry *entry) {
    if (request == nullptr || entry == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return request->settings.entry(tag, entry);
}

camera_status_t minato_ACaptureRequest_getConstEntry_physicalCamera(const ACaptureRequest *request, const char *id,
                                                                    uint32_t tag, ACameraMetadata_const_entry *entry) {
    if (request == nullptr || entry == nullptr || id == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    const auto found = request->physical.find(id);
    return found == request->physical.end() ? ACAMERA_ERROR_INVALID_PARAMETER : found->second.entry(tag, entry);
}

camera_status_t minato_ACaptureRequest_getAllTags(const ACaptureRequest *request, int32_t *count,
                                                  const uint32_t **tags) {
    if (request == nullptr || count == nullptr || tags == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    return request->settings.all_tags(count, tags);
}

#define SET_ENTRY(name, ndk_type, type)                                                                              \
    camera_status_t minato_ACaptureRequest_setEntry_##name(ACaptureRequest *request, uint32_t tag, uint32_t count,    \
                                                           const ndk_type *data) {                                    \
        if (request == nullptr || (count > 0 && data == nullptr)) return ACAMERA_ERROR_INVALID_PARAMETER;             \
        return request->settings.set(tag, type, count, data);                                                         \
    }                                                                                                                 \
    camera_status_t minato_ACaptureRequest_setEntry_physicalCamera_##name(                                            \
            ACaptureRequest *request, const char *id, uint32_t tag, uint32_t count, const ndk_type *data) {           \
        if (request == nullptr || id == nullptr || (count > 0 && data == nullptr)) {                                  \
            return ACAMERA_ERROR_INVALID_PARAMETER;                                                                   \
        }                                                                                                             \
        const auto found = request->physical.find(id);                                                                \
        if (found == request->physical.end()) return ACAMERA_ERROR_INVALID_PARAMETER;                                 \
        return found->second.set(tag, type, count, data);                                                             \
    }

SET_ENTRY(u8, uint8_t, TYPE_BYTE)
SET_ENTRY(i32, int32_t, TYPE_INT32)
SET_ENTRY(float, float, TYPE_FLOAT)
SET_ENTRY(i64, int64_t, TYPE_INT64)
SET_ENTRY(double, double, TYPE_DOUBLE)
SET_ENTRY(rational, ACameraMetadata_rational, TYPE_RATIONAL)
#undef SET_ENTRY

void minato_ACaptureRequest_free(ACaptureRequest *request) {
    delete request;
}

camera_status_t minato_ACaptureRequest_setUserContext(ACaptureRequest *request, void *context) {
    if (request == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    request->context = context;
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureRequest_getUserContext(const ACaptureRequest *request, void **context) {
    if (request == nullptr || context == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *context = request->context;
    return ACAMERA_OK;
}

ACaptureRequest *minato_ACaptureRequest_copy(const ACaptureRequest *request) {
    return request == nullptr ? nullptr : new ACaptureRequest(*request);
}

// A session's outputs.

camera_status_t minato_ACaptureSessionOutputContainer_create(ACaptureSessionOutputContainer **out) {
    if (out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = new ACaptureSessionOutputContainer;
    return ACAMERA_OK;
}

void minato_ACaptureSessionOutputContainer_free(ACaptureSessionOutputContainer *container) {
    delete container;
}

camera_status_t minato_ACaptureSessionOutputContainer_add(ACaptureSessionOutputContainer *container,
                                                          const ACaptureSessionOutput *output) {
    if (container == nullptr || output == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    container->outputs.insert(*output);
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureSessionOutputContainer_remove(ACaptureSessionOutputContainer *container,
                                                             const ACaptureSessionOutput *output) {
    if (container == nullptr || output == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    container->outputs.erase(*output);
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureSessionOutput_create(ANativeWindow *window, ACaptureSessionOutput **out) {
    if (window == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = new ACaptureSessionOutput{window, false, "", {}};
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureSessionSharedOutput_create(ANativeWindow *window, ACaptureSessionOutput **out) {
    if (window == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = new ACaptureSessionOutput{window, true, "", {}};
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureSessionPhysicalOutput_create(ANativeWindow *window, const char *id,
                                                            ACaptureSessionOutput **out) {
    if (window == nullptr || id == nullptr || out == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    *out = new ACaptureSessionOutput{window, false, id, {}};
    return ACAMERA_OK;
}

void minato_ACaptureSessionOutput_free(ACaptureSessionOutput *output) {
    delete output;
}

camera_status_t minato_ACaptureSessionSharedOutput_add(ACaptureSessionOutput *output, ANativeWindow *window) {
    if (output == nullptr || window == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    if (!output->shared) return ACAMERA_ERROR_INVALID_OPERATION;
    if (output->window == window || !output->shared_windows.insert(window).second) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    return ACAMERA_OK;
}

camera_status_t minato_ACaptureSessionSharedOutput_remove(ACaptureSessionOutput *output, ANativeWindow *window) {
    if (output == nullptr || window == nullptr) return ACAMERA_ERROR_INVALID_PARAMETER;
    if (!output->shared) return ACAMERA_ERROR_INVALID_OPERATION;
    if (output->window == window || output->shared_windows.erase(window) == 0) {
        return ACAMERA_ERROR_INVALID_PARAMETER;
    }
    return ACAMERA_OK;
}

}  // extern "C"
