// libcamera2ndk.so: every function forwards to its namesake in libandroid_runtime, minato_<name> (camera_ndk.h,
// ADR-0073 decision 7), which is a client of the camera service that camera2's Java asks. The library is there where
// a Java runtime is and is looked up at the first call, as native_activity.cpp does. Without a Java runtime, on M3's
// path, there is no camera service: the manager is made and has no camera, as Android's on a device that has none,
// and every other function answers its error.
#include <android/log.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <pthread.h>

namespace {

void* library;
pthread_once_t looked_up = PTHREAD_ONCE_INIT;

void look_up() {
    library = dlopen("libandroid_runtime.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) {
        __android_log_write(ANDROID_LOG_WARN, "libcamera2ndk", "no camera: this process has no Java runtime");
    }
}

// The function's namesake, kept in `slot`; NULL without a Java runtime.
void* find(void** slot, const char* name) {
    void* found = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (found == nullptr) {
        pthread_once(&looked_up, look_up);
        if (library != nullptr) {
            found = dlsym(library, name);
            __atomic_store_n(slot, found, __ATOMIC_RELEASE);
        }
    }
    return found;
}

// The manager and the list of a process without cameras.
char no_manager;
ACameraIdList no_cameras;

}  // namespace

// A function that forwards: its result, name, parameters and arguments, and its result without a Java runtime.
#define FORWARD(result, name, parameters, arguments, otherwise)                                                  \
    extern "C" result name parameters {                                                                          \
        static void* slot;                                                                                       \
        if (auto* forward = reinterpret_cast<__typeof__(&name)>(find(&slot, "minato_" #name))) {                 \
            return forward arguments;                                                                            \
        }                                                                                                        \
        return otherwise;                                                                                        \
    }
#define STATUS(name, parameters, arguments) \
    FORWARD(camera_status_t, name, parameters, arguments, ACAMERA_ERROR_INVALID_PARAMETER)
#define VALUE(result, name, parameters, arguments) FORWARD(result, name, parameters, arguments, {})
#define NOTHING(name, parameters, arguments) FORWARD(void, name, parameters, arguments, void())

// The manager.
FORWARD(ACameraManager*, ACameraManager_create, (), (), reinterpret_cast<ACameraManager*>(&no_manager))
NOTHING(ACameraManager_delete, (ACameraManager* manager), (manager))
FORWARD(camera_status_t, ACameraManager_getCameraIdList, (ACameraManager* manager, ACameraIdList** list),
        (manager, list),
        manager == nullptr || list == nullptr ? ACAMERA_ERROR_INVALID_PARAMETER : (*list = &no_cameras, ACAMERA_OK))
NOTHING(ACameraManager_deleteCameraIdList, (ACameraIdList* list), (list))
STATUS(ACameraManager_getCameraCharacteristics, (ACameraManager* manager, const char* camera_id,
        ACameraMetadata** characteristics), (manager, camera_id, characteristics))
STATUS(ACameraManager_openCamera, (ACameraManager* manager, const char* camera_id,
        ACameraDevice_StateCallbacks* callback, ACameraDevice** device), (manager, camera_id, callback, device))
STATUS(ACameraManager_registerAvailabilityCallback, (ACameraManager* manager,
        const ACameraManager_AvailabilityCallbacks* callback), (manager, callback))
STATUS(ACameraManager_registerExtendedAvailabilityCallback, (ACameraManager* manager,
        const ACameraManager_ExtendedAvailabilityCallbacks* callback), (manager, callback))
STATUS(ACameraManager_unregisterAvailabilityCallback, (ACameraManager* manager,
        const ACameraManager_AvailabilityCallbacks* callback), (manager, callback))
STATUS(ACameraManager_unregisterExtendedAvailabilityCallback, (ACameraManager* manager,
        const ACameraManager_ExtendedAvailabilityCallbacks* callback), (manager, callback))

// Metadata.
VALUE(ACameraMetadata*, ACameraMetadata_copy, (const ACameraMetadata* src), (src))
NOTHING(ACameraMetadata_free, (ACameraMetadata* metadata), (metadata))
VALUE(ACameraMetadata*, ACameraMetadata_fromCameraMetadata, (JNIEnv* env, jobject camera_metadata),
        (env, camera_metadata))
STATUS(ACameraMetadata_getAllTags, (const ACameraMetadata* metadata, int32_t* num_entries, const uint32_t** tags),
        (metadata, num_entries, tags))
STATUS(ACameraMetadata_getConstEntry, (const ACameraMetadata* metadata, uint32_t tag,
        ACameraMetadata_const_entry* entry), (metadata, tag, entry))
STATUS(ACameraMetadata_getTagFromName, (const ACameraMetadata* metadata, const char* name, uint32_t* tag),
        (metadata, name, tag))
VALUE(bool, ACameraMetadata_isLogicalMultiCamera, (const ACameraMetadata* static_metadata, size_t* num_physical_cameras,
        const char*const** physical_camera_ids), (static_metadata, num_physical_cameras, physical_camera_ids))

// Requests.
STATUS(ACaptureRequest_addTarget, (ACaptureRequest* request, const ACameraOutputTarget* output), (request, output))
VALUE(ACaptureRequest*, ACaptureRequest_copy, (const ACaptureRequest* src), (src))
NOTHING(ACaptureRequest_free, (ACaptureRequest* request), (request))
STATUS(ACaptureRequest_getAllTags, (const ACaptureRequest* request, int32_t* num_tags, const uint32_t** tags),
        (request, num_tags, tags))
STATUS(ACaptureRequest_getConstEntry, (const ACaptureRequest* request, uint32_t tag,
        ACameraMetadata_const_entry* entry), (request, tag, entry))
STATUS(ACaptureRequest_getConstEntry_physicalCamera, (const ACaptureRequest* request, const char* physical_id,
        uint32_t tag, ACameraMetadata_const_entry* entry), (request, physical_id, tag, entry))
STATUS(ACaptureRequest_getUserContext, (const ACaptureRequest* request, void** context), (request, context))
STATUS(ACaptureRequest_removeTarget, (ACaptureRequest* request, const ACameraOutputTarget* output), (request, output))
STATUS(ACaptureRequest_setEntry_double, (ACaptureRequest* request, uint32_t tag, uint32_t count, const double* data),
        (request, tag, count, data))
STATUS(ACaptureRequest_setEntry_float, (ACaptureRequest* request, uint32_t tag, uint32_t count, const float* data),
        (request, tag, count, data))
STATUS(ACaptureRequest_setEntry_i32, (ACaptureRequest* request, uint32_t tag, uint32_t count, const int32_t* data),
        (request, tag, count, data))
STATUS(ACaptureRequest_setEntry_i64, (ACaptureRequest* request, uint32_t tag, uint32_t count, const int64_t* data),
        (request, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_double, (ACaptureRequest* request, const char* physical_id, uint32_t tag,
        uint32_t count, const double* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_float, (ACaptureRequest* request, const char* physical_id, uint32_t tag,
        uint32_t count, const float* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_i32, (ACaptureRequest* request, const char* physical_id, uint32_t tag,
        uint32_t count, const int32_t* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_i64, (ACaptureRequest* request, const char* physical_id, uint32_t tag,
        uint32_t count, const int64_t* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_rational, (ACaptureRequest* request, const char* physical_id,
        uint32_t tag, uint32_t count, const ACameraMetadata_rational* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_physicalCamera_u8, (ACaptureRequest* request, const char* physical_id, uint32_t tag,
        uint32_t count, const uint8_t* data), (request, physical_id, tag, count, data))
STATUS(ACaptureRequest_setEntry_rational, (ACaptureRequest* request, uint32_t tag, uint32_t count,
        const ACameraMetadata_rational* data), (request, tag, count, data))
STATUS(ACaptureRequest_setEntry_u8, (ACaptureRequest* request, uint32_t tag, uint32_t count, const uint8_t* data),
        (request, tag, count, data))
STATUS(ACaptureRequest_setUserContext, (ACaptureRequest* request, void* context), (request, context))

// Requests' targets.
STATUS(ACameraOutputTarget_create, (ANativeWindow* window, ACameraOutputTarget** output), (window, output))
NOTHING(ACameraOutputTarget_free, (ACameraOutputTarget* output), (output))

// A session's outputs.
STATUS(ACaptureSessionOutputContainer_add, (ACaptureSessionOutputContainer* container,
        const ACaptureSessionOutput* output), (container, output))
STATUS(ACaptureSessionOutputContainer_create, (ACaptureSessionOutputContainer** container), (container))
NOTHING(ACaptureSessionOutputContainer_free, (ACaptureSessionOutputContainer* container), (container))
STATUS(ACaptureSessionOutputContainer_remove, (ACaptureSessionOutputContainer* container,
        const ACaptureSessionOutput* output), (container, output))
STATUS(ACaptureSessionOutput_create, (ANativeWindow* anw, ACaptureSessionOutput** output), (anw, output))
NOTHING(ACaptureSessionOutput_free, (ACaptureSessionOutput* output), (output))
STATUS(ACaptureSessionPhysicalOutput_create, (ANativeWindow* anw, const char* physical_id,
        ACaptureSessionOutput** output), (anw, physical_id, output))
STATUS(ACaptureSessionSharedOutput_add, (ACaptureSessionOutput* output, ANativeWindow* anw), (output, anw))
STATUS(ACaptureSessionSharedOutput_create, (ANativeWindow* anw, ACaptureSessionOutput** output), (anw, output))
STATUS(ACaptureSessionSharedOutput_remove, (ACaptureSessionOutput* output, ANativeWindow* anw), (output, anw))

// A camera.
STATUS(ACameraDevice_close, (ACameraDevice* device), (device))
STATUS(ACameraDevice_createCaptureRequest, (const ACameraDevice* device, ACameraDevice_request_template templ,
        ACaptureRequest** request), (device, templ, request))
STATUS(ACameraDevice_createCaptureRequest_withPhysicalIds, (const ACameraDevice* device,
        ACameraDevice_request_template templ, const ACameraIdList* physical_id_list, ACaptureRequest** request),
        (device, templ, physical_id_list, request))
STATUS(ACameraDevice_createCaptureSession, (ACameraDevice* device, const ACaptureSessionOutputContainer* outputs,
        const ACameraCaptureSession_stateCallbacks* callbacks, ACameraCaptureSession** session),
        (device, outputs, callbacks, session))
STATUS(ACameraDevice_createCaptureSessionWithSessionParameters, (ACameraDevice* device,
        const ACaptureSessionOutputContainer* outputs, const ACaptureRequest* session_parameters,
        const ACameraCaptureSession_stateCallbacks* callbacks, ACameraCaptureSession** session),
        (device, outputs, session_parameters, callbacks, session))
VALUE(const char*, ACameraDevice_getId, (const ACameraDevice* device), (device))
STATUS(ACameraDevice_isSessionConfigurationSupported, (const ACameraDevice* device,
        const ACaptureSessionOutputContainer* session_output_container), (device, session_output_container))

// A session.
STATUS(ACameraCaptureSession_abortCaptures, (ACameraCaptureSession* session), (session))
STATUS(ACameraCaptureSession_capture, (ACameraCaptureSession* session,
        ACameraCaptureSession_captureCallbacks* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_captureV2, (ACameraCaptureSession* session,
        ACameraCaptureSession_captureCallbacksV2* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
NOTHING(ACameraCaptureSession_close, (ACameraCaptureSession* session), (session))
STATUS(ACameraCaptureSession_getDevice, (ACameraCaptureSession* session, ACameraDevice** device), (session, device))
STATUS(ACameraCaptureSession_logicalCamera_capture, (ACameraCaptureSession* session,
        ACameraCaptureSession_logicalCamera_captureCallbacks* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_logicalCamera_captureV2, (ACameraCaptureSession* session,
        ACameraCaptureSession_logicalCamera_captureCallbacksV2* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_logicalCamera_setRepeatingRequest, (ACameraCaptureSession* session,
        ACameraCaptureSession_logicalCamera_captureCallbacks* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_logicalCamera_setRepeatingRequestV2, (ACameraCaptureSession* session,
        ACameraCaptureSession_logicalCamera_captureCallbacksV2* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_prepareWindow, (ACameraCaptureSession* session, ANativeWindow* window), (session, window))
STATUS(ACameraCaptureSession_setRepeatingRequest, (ACameraCaptureSession* session,
        ACameraCaptureSession_captureCallbacks* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_setRepeatingRequestV2, (ACameraCaptureSession* session,
        ACameraCaptureSession_captureCallbacksV2* callbacks, int num_requests, ACaptureRequest** requests,
        int* capture_sequence_id), (session, callbacks, num_requests, requests, capture_sequence_id))
STATUS(ACameraCaptureSession_setWindowPreparedCallback, (ACameraCaptureSession* session, void* context,
        ACameraCaptureSession_prepareCallback callback), (session, context, callback))
STATUS(ACameraCaptureSession_stopRepeating, (ACameraCaptureSession* session), (session))
STATUS(ACameraCaptureSession_updateSharedOutput, (ACameraCaptureSession* session, ACaptureSessionOutput* output),
        (session, output))
