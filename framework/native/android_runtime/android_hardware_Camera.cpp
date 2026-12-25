// Ours in place of AOSP's core/jni/android_hardware_Camera.cpp (ADR-0073 step e): the legacy android.hardware.Camera
// on the host's cameras (guest_interface.h's camera, 4137), answering as AOSP's natives do over libcamera_client and
// cameraservice's Camera2Client [verified: android_hardware_Camera.cpp and Parameters.cpp at android-15.0.0_r1,
// camera-legacy-test on apk-runner-35]:
// - _getNumberOfCameras is the host's count (0 without host cameras, as on a device without them). _getCameraInfo
//   gives a camera's legacy facing (camera2's back is CAMERA_FACING_BACK 0) and orientation from the host's facts,
//   and canDisableShutterSound true (ro.camera.sound.forced is 0); an ID past the cameras throws
//   RuntimeException("Unknown camera ID") with AOSP's log line, facts that do not hold "Fail to get camera info".
// - native_setup opens the host's camera; without the guest's camera grant (ADR-0073 decision 8) or for an ID past the
//   cameras it answers -EACCES, as Camera::connect's failure, so that open throws RuntimeException("Fail to connect to
//   camera service"). A second open of a camera that is open takes it from the first Camera, as cameraservice evicts
//   the older client of the same app: the first one's calls then fail as a disconnected camera's
//   (getParameters "getParameters failed (empty parameters)", setParameters "setParameters failed", lock "lock
//   failed", unlock "unlock failed", reconnect IOException "reconnect failed"), and its release only lets it go
//   [verified: camera-legacy-test]. Its parameters are Parameters::initialize's (camera_parameters.h) from the
//   camera's facts, with Minato's video sizes up to 1920 x 1080 (a named limit: no encoders yet); native_release
//   closes it, also when the finalizer comes after release.
// - native_getParameters gives the parameters; native_setParameters takes what Parameters::set takes (the lists'
//   values) and keeps the app's string, as CameraParameters2 does, else throws RuntimeException("setParameters
//   failed"). Each throws RuntimeException("Camera is being used after Camera.release() was called") after a release,
//   as get_native_camera does.
// - unlock gives the camera up for a MediaRecorder: until lock, reconnect or the recorder's start every call but the
//   release fails as for a camera of another process, and a second unlock ("unlock failed"), as one while it records.
// - A MediaRecorder's recording (camera_recording.h, Camera2Client's RECORD state) is a third stream, PRIVATE at the
//   video size, into the encoder's window at the frame's CLOCK_MONOTONIC time, beside the preview, whose callbacks
//   end with its start. While it runs the preview window cannot change, and takePicture is Android's video snapshot: a
//   fourth stream, the JPEG at the picture size, beside the others; stopPreview ends the recording's frames. Its end
//   starts the preview again without it.
// - The preview (part 2): setPreviewTexture and setPreviewSurface claim the surface's window as its producer, as the
//   codec does; startPreview configures the host's camera with the preview size's PRIVATE stream (and, with a preview
//   callback, a YUV one of the same size) and a repeating request from the parameters, and a thread of the Camera's
//   takes each frame: into a queue window's free slot (a frame without one is dropped, as a camera's when its
//   consumer lags) at the frame's CLOCK_BOOTTIME time, or into a host window; with a preview callback, the YUV frame
//   drawn into a buffer of the thread's own and given to Java as NV21 (CAMERA_MSG_PREVIEW_FRAME), in the app's
//   buffers when it added them (setPreviewCallbackWithBuffer: none left, no frame), else one frame for each
//   setHasPreviewCallback, which Camera calls again as it handles a frame: a busy app has one waiting, not every one
//   it missed. No event is posted once release has begun, as after JNICameraContext::release. stopPreview stops the
//   request and drops what waits; previewEnabled says whether it runs. While it runs, setParameters refuses another
//   preview size or format, as Parameters::set does. As Camera2Client's states: a startPreview without a window waits
//   for one (WAITING_FOR_PREVIEW_WINDOW: no stream, previewEnabled false), and a window set while the preview runs
//   stops its stream, takes the window and starts again, or waits for a window when it is none, so that the preview's
//   thread never draws into a window that went.
// - takePicture's capture (STILL_CAPTURE) runs on a thread of the Camera's until its JPEG or 10 s: meanwhile
//   startPreview ("startPreview failed"), another takePicture ("takePicture failed") and a preview window (IOException)
//   are refused, as Camera2Client answers INVALID_OPERATION; a release ends the capture, posts nothing after it and
//   joins the thread before the Camera's references go.
// - setDisplayOrientation turns the preview's picture as Camera2Client does, by the transform its frames carry
//   (Parameters::degToTransform: mirrored first for a front camera, which is mirrored without a call too): a queue
//   window's consumer reads it from the buffer (SurfaceTexture.getTransformMatrix), a host window is drawn with it. It
//   holds from the next frame on; degrees that are no quarter turn throw RuntimeException("set display orientation
//   failed"). The preview's callbacks and the pictures stay as the sensor gives them.
// - _enableShutterSound answers true, and takePicture asks the host for a picture without the sound after a false.
// - enableFocusMoveCallback posts the starts and ends of the lens' movements in the continuous focus modes. No host
//   camera reports faces (max-num-detected-faces-hw 0), so _startFaceDetection fails as on a camera without them;
//   startSmoothZoom and stopSmoothZoom do nothing, as in Camera2Client (smooth-zoom-supported is false); and the audio
//   restriction, which cameraservice refuses for this API, throws. setPreviewCallbackSurface (hidden) takes only null.
// autoFocus, cancelAutoFocus and takePicture are below.
#define LOG_TAG "CameraSource"

#include <errno.h>
#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

#include <APKRuntime/apkrt.h>
#include <APKRuntime/buffer_queue.h>
#include <APKRuntime/guest_interface.h>

#include "camera_parameters.h"
#include "camera_recording.h"
#include "core_jni_helpers.h"
#include "minato_gles.h"

namespace android {
namespace {

constexpr jint kFacingBack = 0, kFacingFront = 1;  // Camera.CameraInfo's

constexpr jint kMessageShutter = 0x002, kMessageFocus = 0x004, kMessagePreviewFrame = 0x010;  // CAMERA_MSG_*
constexpr jint kMessageRawImage = 0x080, kMessageCompressedImage = 0x100, kMessageFocusMove = 0x800;

struct {
    jfieldID context;  // Camera.mNativeContext
    jfieldID facing, orientation, can_disable_shutter_sound;
    jclass camera;  // global
    jmethodID post;  // Camera.postEventFromNative
} gFields;

/// libnativewindow's private functions for a surface, looked up once, as MediaPlayer's natives do.
struct WindowFunctions {
    decltype(&minato_ANativeWindow_isQueue) isQueue = nullptr;
    decltype(&minato_ANativeWindow_tryDequeue) dequeue = nullptr;
    decltype(&minato_ANativeWindow_queueWith) queue = nullptr;
    decltype(&minato_ANativeWindow_cancel) cancel = nullptr;
    decltype(&minato_ANativeWindow_claim) claim = nullptr;
    decltype(&minato_ANativeWindow_unclaim) unclaim = nullptr;
    decltype(&minato_ANativeWindow_getInfo) info = nullptr;
};

const WindowFunctions *window_functions() {
    static const WindowFunctions functions = [] {
        WindowFunctions found;
        if (void *library = dlopen("libnativewindow.so", RTLD_NOW)) {
#define FIND(field, name) found.field = reinterpret_cast<decltype(found.field)>(dlsym(library, #name))
            FIND(isQueue, minato_ANativeWindow_isQueue);
            FIND(dequeue, minato_ANativeWindow_tryDequeue);
            FIND(queue, minato_ANativeWindow_queueWith);
            FIND(cancel, minato_ANativeWindow_cancel);
            FIND(claim, minato_ANativeWindow_claim);
            FIND(unclaim, minato_ANativeWindow_unclaim);
            FIND(info, minato_ANativeWindow_getInfo);
#undef FIND
        }
        return found;
    }();
    return functions.isQueue != nullptr && functions.dequeue != nullptr && functions.queue != nullptr &&
                   functions.cancel != nullptr && functions.claim != nullptr && functions.unclaim != nullptr &&
                   functions.info != nullptr
               ? &functions
               : nullptr;
}

std::mutex gLock;  // around the contexts, as AOSP's sLock
// Around every call that starts or stops a camera's streams, and a release: stop_preview joins the thread without
// gLock, and no other call may meanwhile let its window go or make a new thread. Taken before gLock; the cameras' own
// threads never take it.
std::mutex gStreamLock;

long camera_call(uint64_t op, apkrt_camera *call) {
    long result;
    do {
        result = syscall(APKRT_NR_CAMERA, op, call);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -errno : result;
}

uint32_t camera_count() {
    apkrt_camera call{};
    return camera_call(APKRT_CAMERA_COUNT, &call) == 0 ? call.count : 0;
}

/// The host's facts of camera `index` read as a camera's; false where it has none that hold.
bool camera_facts(uint32_t index, minato::camera::Facts *facts) {
    std::vector<unsigned char> bytes(APKRT_CAMERA_MAX_FACTS);
    apkrt_camera call{};
    call.camera = index;
    call.data = reinterpret_cast<uintptr_t>(bytes.data());
    call.size = bytes.size();
    if (camera_call(APKRT_CAMERA_FACTS, &call) != 0) return false;
    return minato::camera::read_facts(bytes.data(), static_cast<size_t>(call.size), facts);
}

/// An open camera of a Java Camera.
struct Context {
    uint64_t id = 0;
    uint32_t index = 0;
    bool evicted = false;  // a second open took the camera: the host's camera is closed
    minato::camera::Facts facts;
    std::string initial, parameters;  // Parameters::initialize's; the ones in force
    JavaVM *vm = nullptr;
    jobject weak = nullptr;  // the Java Camera's weak reference, a global one, for its events
    // The preview.
    ANativeWindow *window = nullptr;  // claimed, with a reference of ours; NULL for none
    uint64_t host_window = 0;         // the window's ID when it is a host window
    bool previewing = false, stopping = false, callback = false, manual = false;
    std::vector<jobject> buffers;     // the app's callback buffers (global references), oldest first
    pthread_t thread{};
    bool thread_made = false;
    int32_t width = 0, height = 0;    // the preview's size
    std::atomic<int32_t> transform{0};  // the preview frames' ANativeWindow transform, from the next frame on
    bool shutter_sound = true;        // enableShutterSound's
    std::atomic<bool> focus_moves{false};  // enableFocusMoveCallback's
    apkrt_camera_controls controls{};  // the repeating request's, while the preview runs
    bool focusing = false, focus_seen = false;  // an autoFocus waits; its frames have shown FOCUSING
    uint64_t focus_number = 0;        // its request's number
    bool waiting = false;             // a preview asked for without a window (WAITING_FOR_PREVIEW_WINDOW)
    // takePicture's capture (STILL_CAPTURE): its thread, joined by the next takePicture or the release; `capturing`
    // until it ends; `releasing` from the release on, after which the thread posts nothing.
    pthread_t picture{};
    bool picture_made = false, capturing = false, releasing = false;
    bool unlocked = false;               // by unlock, until lock, reconnect or a recording's start
    // A MediaRecorder's recording: its number, 0 for none, its window as `window`, and the frame rate asked.
    int64_t recording = 0;
    ANativeWindow *video = nullptr;
    int32_t video_width = 0, video_height = 0, video_rate = 0;
    // Its video snapshot: whether the camera has the JPEG stream, and a takePicture whose picture is still to come.
    bool photos = false, photo = false;
    jint photo_messages = 0;
};

/// Camera.postEventFromNative, unless the Camera's release has begun: with gLock held as JNICameraContext::notify and
/// postData hold their lock, so that a release waits for a post that began. `sent` runs with the lock when it posts.
template <typename Sent>
void post_event(JNIEnv *env, Context *context, jint message, jint argument, jobject data, const Sent &sent) {
    const std::lock_guard<std::mutex> hold(gLock);
    if (context->releasing) return;
    sent();
    env->CallStaticVoidMethod(gFields.camera, gFields.post, context->weak, message, argument, 0, data);
    if (env->ExceptionCheck()) env->ExceptionClear();
}

void post_event(JNIEnv *env, Context *context, jint message, jint argument, jobject data) {
    post_event(env, context, message, argument, data, [] {});
}

constexpr uint64_t kFocusRequest = 2;  // the request numbers of an autoFocus' trigger
constexpr uint64_t kPictureRequest = 3;  // and of a takePicture

std::vector<Context *> gOpen;  // the contexts that hold their camera, with gLock held
std::vector<Context *> gRecordings;  // the contexts of a recording, with gStreamLock held
int64_t gRecordingCount = 0;

/// Whether the app is the camera's client: neither unlocked nor taken by a second open.
bool held(const Context &context) { return !context.evicted && !context.unlocked; }

void close_camera(Context *context) {
    apkrt_camera call{};
    call.id = context->id;
    camera_call(APKRT_CAMERA_CLOSE, &call);
}

/// The value of `key` in flattened parameters, empty for none.
std::string value_of(const std::string &params, const char *key) {
    const std::string needle = std::string(key) + "=";
    for (size_t at = params.find(needle); at != std::string::npos; at = params.find(needle, at + 1)) {
        if (at != 0 && params[at - 1] != ';') continue;
        const size_t start = at + needle.size(), end = params.find(';', start);
        return params.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
    return "";
}

/// A request's controls from the parameters in force, within the host's facts.
apkrt_camera_controls controls_of(const Context &context) {
    const minato::camera::Controls asked = minato::camera::request_controls(context.facts.info, context.parameters);
    apkrt_camera_controls controls{};
    controls.af_mode = static_cast<uint8_t>(asked.af_mode), controls.ae_mode = static_cast<uint8_t>(asked.ae_mode);
    controls.awb_mode = static_cast<uint8_t>(asked.awb_mode);
    controls.flash_mode = static_cast<uint8_t>(asked.flash_mode);
    controls.ae_lock = asked.ae_lock ? 1 : 0, controls.awb_lock = asked.awb_lock ? 1 : 0;
    controls.ae_compensation = asked.ae_compensation, controls.zoom_ratio = asked.zoom_ratio;
    std::copy(asked.af_region.begin(), asked.af_region.end(), controls.af_region);
    std::copy(asked.ae_region.begin(), asked.ae_region.end(), controls.ae_region);
    controls.jpeg_quality = 90;
    int low = 0, high = 0;
    std::sscanf(value_of(context.parameters, "preview-fps-range").c_str(), "%d,%d", &low, &high);
    controls.fps_min = low / 1000, controls.fps_max = high / 1000;
    const std::vector<int32_t> &ranges = context.facts.info.fps_ranges;
    bool listed = false;
    for (size_t n = 0; n + 1 < ranges.size(); n += 2) {
        listed |= ranges[n] == controls.fps_min && ranges[n + 1] == controls.fps_max;
    }
    if (!listed && ranges.size() >= 2) controls.fps_min = ranges[0], controls.fps_max = ranges[1];
    return controls;
}

/// A frame's token drawn into `window`, the preview's or the recording's; dropped without one or without a free slot.
void show(const Context &context, ANativeWindow *window, uint64_t token, int64_t timestamp_ns) {
    apkrt_camera call{};
    call.id = context.id;
    call.data = token;
    const WindowFunctions *functions = window_functions();
    if (window != nullptr && window == context.window && context.host_window != 0) {
        call.size = context.host_window;
        call.flags = APKRT_CAMERA_TRANSFORM(context.transform.load());
        if (camera_call(APKRT_CAMERA_RENDER_WINDOW, &call) == 0) return;
        return;  // the token ended either way
    }
    AHardwareBuffer *buffer = nullptr;
    int32_t slot = -1;
    uint64_t buffer_id = 0;
    if (window == nullptr || functions == nullptr || functions->dequeue(window, &buffer, &slot) != 0 ||
        AHardwareBuffer_getId(buffer, &buffer_id) != 0) {
        if (buffer != nullptr) functions->cancel(window, slot);
        camera_call(APKRT_CAMERA_DISCARD, &call);
        return;
    }
    call.size = buffer_id;
    if (camera_call(APKRT_CAMERA_RENDER, &call) == 0) {
        minato_BufferQueue_settings settings{};
        settings.timestamp = timestamp_ns;
        settings.exact_time = 1;
        if (window == context.window) settings.transform = context.transform;  // a recording stays as the sensor's
        functions->queue(window, slot, &settings);
    } else {
        functions->cancel(window, slot);
    }
}

int64_t clock_ns(clockid_t clock) {
    timespec now{};
    clock_gettime(clock, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

/// The YUV frame of `token` drawn into `target` and copied as NV21 into `out` (width x height x 3 / 2 bytes).
bool nv21(const Context &context, uint64_t token, AHardwareBuffer *target, std::vector<uint8_t> &out) {
    uint64_t buffer_id = 0;
    apkrt_camera call{};
    call.id = context.id;
    call.data = token;
    if (target == nullptr || AHardwareBuffer_getId(target, &buffer_id) != 0) {
        camera_call(APKRT_CAMERA_DISCARD, &call);
        return false;
    }
    call.size = buffer_id;
    if (camera_call(APKRT_CAMERA_RENDER, &call) != 0) return false;
    AHardwareBuffer_Planes planes{};
    if (AHardwareBuffer_lockPlanes(target, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &planes) != 0 ||
        planes.planeCount < 3) {
        return false;
    }
    const auto width = static_cast<size_t>(context.width), height = static_cast<size_t>(context.height);
    out.resize(width * height * 3 / 2);
    for (size_t y = 0; y < height; y++) {
        const auto *row = static_cast<uint8_t *>(planes.planes[0].data) + y * planes.planes[0].rowStride;
        std::memcpy(out.data() + y * width, row, width);
    }
    uint8_t *vu = out.data() + width * height;
    for (size_t y = 0; y < height / 2; y++) {
        const auto *u = static_cast<uint8_t *>(planes.planes[1].data) + y * planes.planes[1].rowStride;
        const auto *v = static_cast<uint8_t *>(planes.planes[2].data) + y * planes.planes[2].rowStride;
        for (size_t x = 0; x < width / 2; x++) {
            vu[(y * width / 2 + x) * 2] = v[x * planes.planes[2].pixelStride];
            vu[(y * width / 2 + x) * 2 + 1] = u[x * planes.planes[1].pixelStride];
        }
    }
    AHardwareBuffer_unlock(target, nullptr);
    return true;
}

/// A video snapshot's callbacks, in Android's order: the shutter, raw (no data) and the JPEG.
void post_photo(JNIEnv *env, Context *context, const std::vector<uint8_t> &jpeg, size_t size) {
    jint messages;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        if (!context->photo || context->releasing) return;
        context->photo = false;
        messages = context->photo_messages;
    }
    const auto post = [&](jint message, jobject data) {
        if ((messages & message) != 0) post_event(env, context, message, 0, data);
    };
    post(kMessageShutter, nullptr);
    post(kMessageRawImage, nullptr);
    jbyteArray bytes = env->NewByteArray(static_cast<jsize>(size));
    if (bytes == nullptr) {
        env->ExceptionClear();
        return;
    }
    env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(size), reinterpret_cast<const jbyte *>(jpeg.data()));
    post(kMessageCompressedImage, bytes);
    env->DeleteLocalRef(bytes);
}

/// The preview's thread: each captured frame into the window, and with a preview callback its YUV copy to Java.
void *preview_thread(void *argument) {
    auto *context = static_cast<Context *>(argument);
    JNIEnv *env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "CameraPreview", nullptr};
    if (context->vm->AttachCurrentThread(&env, &attach) != JNI_OK) return nullptr;
    AHardwareBuffer_Desc description{};
    description.width = static_cast<uint32_t>(context->width);
    description.height = static_cast<uint32_t>(context->height);
    description.layers = 1;
    description.format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
    description.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
    AHardwareBuffer *target = nullptr;
    if (AHardwareBuffer_allocate(&description, &target) != 0) target = nullptr;
    std::vector<uint8_t> bytes, jpeg;
    int moving = -1;  // whether the last frame's lens moved; -1 before the first
    for (;;) {
        bool stopping, continuous;
        {
            const std::lock_guard<std::mutex> hold(gLock);
            stopping = context->stopping;
            continuous = context->controls.af_mode == 3 || context->controls.af_mode == 4;  // CONTINUOUS_*
        }
        apkrt_camera_frame frame{};
        frame.jpeg = reinterpret_cast<uintptr_t>(jpeg.data());
        frame.jpeg_capacity = jpeg.size();
        apkrt_camera call{};
        call.id = context->id;
        call.data = reinterpret_cast<uintptr_t>(&frame);
        const long got = camera_call(APKRT_CAMERA_FRAME, &call);
        if (got == -ENOSPC) {
            jpeg.resize(static_cast<size_t>(frame.jpeg_size));
            continue;
        }
        if (got == -EAGAIN) {
            if (stopping) break;
            const timespec wait{0, 2000000};
            nanosleep(&wait, nullptr);
            continue;
        }
        if (got != 0) break;
        if (frame.tokens[0] != 0) show(*context, context->window, frame.tokens[0], frame.timestamp_ns);
        if (frame.tokens[2] != 0) {
            // An encoder's times are CLOCK_MONOTONIC's, as Camera3OutputStream gives a video stream.
            show(*context, context->video, frame.tokens[2],
                 frame.timestamp_ns - (clock_ns(CLOCK_BOOTTIME) - clock_ns(CLOCK_MONOTONIC)));
        }
        if (frame.jpeg_size != 0 && !stopping) post_photo(env, context, jpeg, static_cast<size_t>(frame.jpeg_size));
        if (const int moves = (frame.states & APKRT_CAMERA_STATE_FOCUSING) != 0; continuous && moves != moving) {
            moving = moves;
            if (context->focus_moves) post_event(env, context, kMessageFocusMove, moves, nullptr);
        }
        {
            // autoFocus: done at the first frame that no longer focuses, after one that did (or the trigger's).
            bool done = false, success = false;
            {
                const std::lock_guard<std::mutex> hold(gLock);
                if (context->focusing) {
                    const bool now = (frame.states & APKRT_CAMERA_STATE_FOCUSING) != 0;
                    context->focus_seen |= now || frame.number == context->focus_number;
                    if (context->focus_seen && !now) {
                        done = true;
                        success = (frame.states & APKRT_CAMERA_STATE_FOCUSED) != 0;
                        context->focusing = false;
                    }
                }
            }
            if (done) post_event(env, context, kMessageFocus, success ? 1 : 0, nullptr);
        }
        if (frame.tokens[1] == 0) continue;
        jobject array = nullptr;
        bool manual = false, wanted = false;
        {
            const std::lock_guard<std::mutex> hold(gLock);
            if (context->callback && !stopping) {
                manual = context->manual;
                wanted = !manual || !context->buffers.empty();
                if (manual && wanted) {
                    array = context->buffers.front();  // a global reference, ours now
                    context->buffers.erase(context->buffers.begin());
                }
            }
        }
        if (!wanted) {
            apkrt_camera discard{};
            discard.id = context->id;
            discard.data = frame.tokens[1];
            camera_call(APKRT_CAMERA_DISCARD, &discard);
            continue;
        }
        if (!nv21(*context, frame.tokens[1], target, bytes)) {
            if (array != nullptr) env->DeleteGlobalRef(array);
            continue;
        }
        const auto size = static_cast<jsize>(bytes.size());
        if (array == nullptr) array = env->NewByteArray(size);
        else if (env->GetArrayLength(static_cast<jbyteArray>(array)) < size) {
            env->DeleteGlobalRef(array);
            continue;  // a buffer too small: the frame is lost, as Android's
        }
        if (array == nullptr) {
            env->ExceptionClear();  // no memory for it: the frame is lost, as Android's
            continue;
        }
        env->SetByteArrayRegion(static_cast<jbyteArray>(array), 0, size, reinterpret_cast<const jbyte *>(bytes.data()));
        post_event(env, context, kMessagePreviewFrame, 0, array, [&] {
            if (!manual) context->callback = false;  // once, as CAMERA_FRAME_CALLBACK_FLAG_BARCODE_SCANNER
        });
        if (manual) env->DeleteGlobalRef(array);
        else env->DeleteLocalRef(array);
    }
    if (target != nullptr) AHardwareBuffer_release(target);
    context->vm->DetachCurrentThread();
    return nullptr;
}

/// The preview stopped, its thread joined; gLock must not be held.
void stop_preview(Context *context) {
    {
        const std::lock_guard<std::mutex> hold(gLock);
        if (!context->previewing) return;
        context->stopping = true;
        context->previewing = false;
    }
    apkrt_camera call{};
    call.id = context->id;
    camera_call(APKRT_CAMERA_STOP_REPEATING, &call);
    if (context->thread_made) pthread_join(context->thread, nullptr);
    context->thread_made = false;
    camera_call(APKRT_CAMERA_FLUSH, &call);
}

/// A host window's ID; 0 for a queue's window or none.
uint64_t host_window_of(ANativeWindow *window) {
    const WindowFunctions *functions = window_functions();
    minato_window_info info{};
    return window != nullptr && functions != nullptr && functions->isQueue(window) == 0 &&
                           functions->info(window, &info) == 0
                   ? info.id
                   : 0;
}

/// The preview's surface: `window` claimed as its producer in place of the one before (NULL: none).
bool set_window(Context *context, ANativeWindow *window) {
    const WindowFunctions *functions = window_functions();
    if (window != nullptr && (functions == nullptr || functions->claim(window) != 0)) {
        ANativeWindow_release(window);
        return false;
    }
    if (context->window != nullptr) {
        functions->unclaim(context->window);
        ANativeWindow_release(context->window);
    }
    context->window = window;
    context->host_window = 0;
    context->host_window = host_window_of(window);
    return true;
}

/// The recording's window let go, the preview's thread joined before.
void drop_video(Context *context) {
    if (context->video == nullptr) return;
    window_functions()->unclaim(context->video);
    ANativeWindow_release(context->video);
    context->video = nullptr;
}

/// The open camera of `thiz` with gLock held by the caller, or NULL with AOSP's RuntimeException after a release.
Context *live(JNIEnv *env, jobject thiz) {
    auto *context = reinterpret_cast<Context *>(env->GetLongField(thiz, gFields.context));
    if (context == nullptr) {
        jniThrowRuntimeException(env, "Camera is being used after Camera.release() was called");
    }
    return context;
}

/// Parameters::degToTransform: a quarter turn's transform, mirrored first for a front camera; -1 for other degrees.
int32_t transform_of(jint degrees, bool front) {
    switch (degrees) {
        case 0: return front ? ANATIVEWINDOW_TRANSFORM_MIRROR_HORIZONTAL : ANATIVEWINDOW_TRANSFORM_IDENTITY;
        case 90: return ANATIVEWINDOW_TRANSFORM_ROTATE_90 | (front ? ANATIVEWINDOW_TRANSFORM_MIRROR_HORIZONTAL : 0);
        case 180: return front ? ANATIVEWINDOW_TRANSFORM_MIRROR_VERTICAL : ANATIVEWINDOW_TRANSFORM_ROTATE_180;
        case 270:
            return front ? ANATIVEWINDOW_TRANSFORM_MIRROR_VERTICAL | ANATIVEWINDOW_TRANSFORM_ROTATE_90
                         : ANATIVEWINDOW_TRANSFORM_ROTATE_270;
        default: return -1;
    }
}

bool is_front(const Context &context) { return context.facts.facing != 1; }

jint GetNumberOfCameras(JNIEnv *, jclass, jint, jint) {
    return static_cast<jint>(camera_count());
}

void GetCameraInfo(JNIEnv *env, jclass, jint cameraId, jint, jint, jint, jobject info) {
    if (cameraId < 0 || static_cast<uint32_t>(cameraId) >= camera_count()) {
        __android_log_print(ANDROID_LOG_ERROR, "Camera-JNI", "%s: Unknown camera ID %d",
                            "android_hardware_Camera_getCameraInfo", cameraId);
        jniThrowRuntimeException(env, "Unknown camera ID");
        return;
    }
    minato::camera::Facts facts;
    if (!camera_facts(static_cast<uint32_t>(cameraId), &facts)) {
        jniThrowRuntimeException(env, "Fail to get camera info");
        return;
    }
    env->SetIntField(info, gFields.facing, facts.facing == 1 ? kFacingBack : kFacingFront);
    env->SetIntField(info, gFields.orientation, facts.orientation);
    env->SetBooleanField(info, gFields.can_disable_shutter_sound, JNI_TRUE);
}

/// Camera `index` opened, its events for the Java Camera of `weak_this` (null: none); null as Camera::connect fails.
Context *open_context(JNIEnv *env, uint32_t index, jobject weak_this) {
    if (index >= camera_count()) return nullptr;
    auto context = std::make_unique<Context>();
    if (!camera_facts(index, &context->facts)) return nullptr;
    context->initial = minato::camera::legacy_parameters(context->facts.info, minato::camera::kVideoBounds);
    context->parameters = context->initial;
    context->index = index;
    context->transform = transform_of(0, is_front(*context));
    if (context->initial.empty()) return nullptr;
    const std::lock_guard<std::mutex> hold(gLock);
    // cameraservice evicts the older client of the same app.
    for (Context *older : gOpen) {
        if (older->index != context->index) continue;
        close_camera(older);
        older->evicted = true;
    }
    gOpen.erase(std::remove_if(gOpen.begin(), gOpen.end(), [](Context *each) { return each->evicted; }), gOpen.end());
    apkrt_camera call{};
    call.camera = context->index;
    if (camera_call(APKRT_CAMERA_OPEN, &call) != 0) return nullptr;
    context->id = call.id;
    env->GetJavaVM(&context->vm);
    if (weak_this != nullptr) context->weak = env->NewGlobalRef(weak_this);
    gOpen.push_back(context.get());
    return context.release();
}

/// The camera closed and its context gone, which no Java Camera names any more; gStreamLock held.
void close_context(JNIEnv *env, Context *context) {
    {
        const std::lock_guard<std::mutex> hold(gLock);
        gOpen.erase(std::remove(gOpen.begin(), gOpen.end(), context), gOpen.end());
        context->releasing = true;
        context->waiting = false;
    }
    gRecordings.erase(std::remove(gRecordings.begin(), gRecordings.end(), context), gRecordings.end());
    stop_preview(context);
    // A capture's thread ends at its next turn once it sees `releasing`; its references go only after it.
    if (context->picture_made) pthread_join(context->picture, nullptr);
    context->picture_made = false;
    const std::lock_guard<std::mutex> hold(gLock);
    if (!context->evicted) close_camera(context);
    drop_video(context);
    set_window(context, nullptr);
    for (jobject buffer : context->buffers) env->DeleteGlobalRef(buffer);
    if (context->weak != nullptr) env->DeleteGlobalRef(context->weak);
    delete context;
}

jint Setup(JNIEnv *env, jobject thiz, jobject weak_this, jint cameraId, jstring, jint, jboolean, jint, jint) {
    Context *context = cameraId < 0 ? nullptr : open_context(env, static_cast<uint32_t>(cameraId), weak_this);
    if (context == nullptr) return -EACCES;  // Camera::connect's failure
    const std::lock_guard<std::mutex> hold(gLock);
    env->SetLongField(thiz, gFields.context, reinterpret_cast<jlong>(context));
    return 0;
}

void Release(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        context = reinterpret_cast<Context *>(env->GetLongField(thiz, gFields.context));
        env->SetLongField(thiz, gFields.context, 0);
    }
    if (context != nullptr) close_context(env, context);  // else released before, or never opened
}

jstring GetParameters(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return nullptr;
    if (!held(*context)) {
        jniThrowRuntimeException(env, "getParameters failed (empty parameters)");
        return nullptr;
    }
    return env->NewStringUTF(context->parameters.c_str());
}

/// The controls' frame rate range for a recording at `rate`, as Parameters::set takes a single rate: of the ranges
/// around it the one with the lowest least rate, or with the recording hint the highest, and of two the smaller one.
void set_rate(const Context &context, int32_t rate, apkrt_camera_controls *controls) {
    const bool hint = value_of(context.parameters, "recording-hint") == "true";
    const std::vector<int32_t> &ranges = context.facts.info.fps_ranges;
    bool found = false;
    for (size_t n = 0; n + 1 < ranges.size(); n += 2) {
        const int32_t low = ranges[n], high = ranges[n + 1];
        if (rate < low || rate > high) continue;
        const bool better = !found || (hint ? low > controls->fps_min : low < controls->fps_min) ||
                            (low == controls->fps_min && high < controls->fps_max);
        if (better) controls->fps_min = low, controls->fps_max = high;
        found = true;
    }
}

/// The preview's controls: the parameters' in force, at the recording's rate while one runs.
apkrt_camera_controls preview_controls(const Context &context) {
    apkrt_camera_controls controls = controls_of(context);
    if (context.video != nullptr) set_rate(context, context.video_rate, &controls);
    return controls;
}

/// The preview's repeating request with the controls of the parameters in force, gLock held; false when the camera
/// refuses it.
bool repeat_preview(Context *context) {
    const apkrt_camera_controls controls = preview_controls(*context);
    apkrt_camera request{};
    request.id = context->id;
    request.data = reinterpret_cast<uintptr_t>(&controls);
    request.targets = context->video != nullptr ? 5 : 3;  // a recording's preview has no callbacks
    request.flags = APKRT_CAMERA_REPEATING;
    if (camera_call(APKRT_CAMERA_REQUEST, &request) != 0) return false;
    context->controls = controls;
    return true;
}

/// `asked` in force, or false for what Parameters::set refuses; gLock held.
bool take_parameters(Context *context, const std::string &asked) {
    // While the preview runs, its size and format must stay the ones in force.
    const std::string &base = context->previewing ? context->parameters : context->initial;
    if (!minato::camera::accept_parameters(base, asked, context->previewing)) return false;
    context->parameters = asked;
    return true;
}

void SetParameters(JNIEnv *env, jobject thiz, jstring params) {
    std::string asked;
    if (params != nullptr) {
        const char *chars = env->GetStringUTFChars(params, nullptr);
        if (chars == nullptr) return;
        asked = chars;
        env->ReleaseStringUTFChars(params, chars);
    }
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    const std::string before = context->parameters;
    if (!held(*context) || !take_parameters(context, asked)) {
        jniThrowRuntimeException(env, "setParameters failed");
        return;
    }
    if (!context->previewing) return;
    // The running preview takes them at once, as Camera2Client's updateRequests; the same ones leave it alone.
    const apkrt_camera_controls controls = preview_controls(*context);
    if (std::memcmp(&controls, &context->controls, sizeof controls) == 0 || repeat_preview(context)) return;
    context->parameters = before;
    jniThrowRuntimeException(env, "setParameters failed");
}

/// lock and reconnect: the camera is the app's again after an unlock, or stays so.
void Hold(JNIEnv *env, jobject thiz, const char *exception, const char *message) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (context->evicted) {
        jniThrowException(env, exception, message);
        return;
    }
    context->unlocked = false;
}

void Lock(JNIEnv *env, jobject thiz) { Hold(env, thiz, "java/lang/RuntimeException", "lock failed"); }
void Reconnect(JNIEnv *env, jobject thiz) { Hold(env, thiz, "java/io/IOException", "reconnect failed"); }

/// unlock: the camera given up for a MediaRecorder; not twice, nor while it records.
void Unlock(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (!held(*context) || context->video != nullptr) {
        jniThrowRuntimeException(env, "unlock failed");
        return;
    }
    context->unlocked = true;
}

/// The preview's stream and thread from the parameters in force, gLock held; false when the camera refuses it.
bool start_preview(Context *context) {
    int32_t width = 0, height = 0;
    std::sscanf(value_of(context->parameters, "preview-size").c_str(), "%dx%d", &width, &height);
    int32_t photo_width = 0, photo_height = 0;
    std::sscanf(value_of(context->parameters, "picture-size").c_str(), "%dx%d", &photo_width, &photo_height);
    const apkrt_camera_stream streams[4] = {
            {APKRT_CAMERA_FORMAT_PRIVATE, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 0},
            {APKRT_CAMERA_FORMAT_YUV_420_888, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 0},
            {APKRT_CAMERA_FORMAT_PRIVATE, static_cast<uint32_t>(context->video_width),
             static_cast<uint32_t>(context->video_height), 0},
            {APKRT_CAMERA_FORMAT_JPEG, static_cast<uint32_t>(photo_width), static_cast<uint32_t>(photo_height), 0}};
    const bool recording = context->video != nullptr;
    apkrt_camera call{};
    call.id = context->id;
    call.count = recording ? 4 : 2;
    call.data = reinterpret_cast<uintptr_t>(streams);
    if (context->evicted) return false;
    context->photo = false;
    long configured = camera_call(APKRT_CAMERA_CONFIGURE, &call);
    context->photos = recording && configured == 0;
    if (recording && configured != 0) {  // not the sizes together: the recording without a snapshot
        call.count = 3;
        configured = camera_call(APKRT_CAMERA_CONFIGURE, &call);
    }
    if (configured != 0 || !repeat_preview(context)) return false;
    context->width = width, context->height = height;
    context->stopping = false;
    context->previewing = true;
    context->waiting = false;
    context->thread_made = pthread_create(&context->thread, nullptr, preview_thread, context) == 0;
    return true;
}

/// `window`, whose reference it takes, as the preview's, as Camera2Client's setPreviewWindowL: the one it has already
/// changes nothing; refused during a capture and a recording; while the preview runs its stream stops first (the
/// thread joined, so it never draws into the window that goes), then the window is taken and the preview starts again,
/// or waits for a window when it is none.
bool take_window(Context *context, ANativeWindow *window) {
    bool restart;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        const uint64_t host = host_window_of(window);
        const bool same = window == context->window || (host != 0 && host == context->host_window);
        if (same || context->capturing || context->video != nullptr) {
            if (window != nullptr) ANativeWindow_release(window);
            return same;
        }
        restart = context->previewing;
    }
    if (restart) stop_preview(context);
    const std::lock_guard<std::mutex> hold(gLock);
    if (!set_window(context, window)) return false;
    if (!restart && !context->waiting) return true;
    if (context->window == nullptr) {
        context->waiting = true;
        return true;
    }
    if (start_preview(context)) return true;
    context->waiting = false;
    return false;
}

/// setPreviewTexture and setPreviewDisplay.
void SetPreviewWindow(JNIEnv *env, jobject thiz, ANativeWindow *window, const char *what) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        context = live(env, thiz);
        if (context == nullptr || !held(*context)) {
            if (window != nullptr) ANativeWindow_release(window);
            if (context != nullptr) jniThrowException(env, "java/io/IOException", what);
            return;
        }
    }
    if (!take_window(context, window)) jniThrowException(env, "java/io/IOException", what);
}

void SetPreviewTexture(JNIEnv *env, jobject thiz, jobject texture) {
    ANativeWindow *window = texture != nullptr ? minato_surface_texture_window(env, texture) : nullptr;
    SetPreviewWindow(env, thiz, window, "setPreviewTexture failed");
}

void SetPreviewSurface(JNIEnv *env, jobject thiz, jobject surface) {
    ANativeWindow *window = surface != nullptr ? minato_surface_window(env, surface) : nullptr;
    SetPreviewWindow(env, thiz, window, "setPreviewDisplay failed");
}

/// startPreview: refused during a capture; without a window it waits for one, as Camera2Client's startPreviewL.
void StartPreview(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr || (context->previewing && held(*context))) return;
    if (context->capturing || context->unlocked) {
        jniThrowRuntimeException(env, "startPreview failed");
        return;
    }
    if (context->window == nullptr && !context->evicted) {
        context->waiting = true;
        return;
    }
    if (!start_preview(context)) jniThrowRuntimeException(env, "startPreview failed");
}

void StopPreview(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        context = live(env, thiz);
        if (context == nullptr || context->unlocked) return;
        context->waiting = false;
    }
    stop_preview(context);
    const std::lock_guard<std::mutex> hold(gLock);
    drop_video(context);  // Camera2Client's STOPPED: a recording gets no more frames
}

jboolean PreviewEnabled(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    return context != nullptr && context->previewing ? JNI_TRUE : JNI_FALSE;
}

/// A single request on the preview's stream with the autofocus trigger, gLock held.
bool trigger_focus(Context *context, uint8_t trigger, uint64_t number) {
    apkrt_camera_controls controls = controls_of(*context);
    controls.af_trigger = trigger;
    apkrt_camera request{};
    request.id = context->id;
    request.data = reinterpret_cast<uintptr_t>(&controls);
    request.targets = 1;
    request.number = number;
    return camera_call(APKRT_CAMERA_REQUEST, &request) == 0;
}

/// autoFocus: refused without a preview; a fixed lens reports success at once (as Camera2Client's FOCUS_MODE_FIXED);
/// else a trigger, whose end the preview's frames show.
void AutoFocus(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (context->unlocked || (!context->previewing && !context->capturing)) {
        jniThrowRuntimeException(env, "autoFocus failed");
        return;
    }
    const std::string focus = value_of(context->parameters, "focus-mode");
    if (focus == "fixed" || focus == "infinity" || !context->previewing) {
        env->CallStaticVoidMethod(gFields.camera, gFields.post, context->weak, kMessageFocus, 1, 0, nullptr);
        return;
    }
    if (!trigger_focus(context, 1, kFocusRequest)) {  // CONTROL_AF_TRIGGER_START
        jniThrowRuntimeException(env, "autoFocus failed");
        return;
    }
    context->focusing = true;
    context->focus_seen = false;
    context->focus_number = kFocusRequest;
}

/// cancelAutoFocus: the trigger's end without its callback, and the lens goes back to its mode (a continuous one
/// scans again); nothing for a fixed lens.
void CancelAutoFocus(JNIEnv *env, jobject thiz) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    context->focusing = false;
    const std::string focus = value_of(context->parameters, "focus-mode");
    if (!context->previewing || focus == "fixed" || focus == "infinity") return;
    trigger_focus(context, 2, 0);  // CONTROL_AF_TRIGGER_CANCEL
}

/// A picture's capture: its callbacks posted in Android's order, shutter, raw (no data) and the JPEG.
struct Picture {
    Context *context;
    jint messages;
};

void *picture_thread(void *argument) {
    auto *picture = static_cast<Picture *>(argument);
    Context *context = picture->context;
    JNIEnv *env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "CameraPicture", nullptr};
    const auto ended = [&] {
        const std::lock_guard<std::mutex> hold(gLock);
        context->capturing = false;
    };
    if (context->vm->AttachCurrentThread(&env, &attach) != JNI_OK) {
        delete picture;
        ended();
        return nullptr;
    }
    const auto released = [&] {
        const std::lock_guard<std::mutex> hold(gLock);
        return context->releasing;
    };
    const auto post = [&](jint message, jobject data) {
        if ((picture->messages & message) != 0) post_event(env, context, message, 0, data);
    };
    post(kMessageShutter, nullptr);
    std::vector<uint8_t> jpeg;
    for (int tries = 0; tries < 5000 && !released(); tries++) {  // at most 10 s
        apkrt_camera_frame frame{};
        frame.jpeg = reinterpret_cast<uintptr_t>(jpeg.data());
        frame.jpeg_capacity = jpeg.size();
        apkrt_camera call{};
        call.id = context->id;
        call.data = reinterpret_cast<uintptr_t>(&frame);
        const long got = camera_call(APKRT_CAMERA_FRAME, &call);
        if (got == -ENOSPC) {
            jpeg.resize(static_cast<size_t>(frame.jpeg_size));
            continue;
        }
        if (got == -EAGAIN) {
            const timespec wait{0, 2000000};
            nanosleep(&wait, nullptr);
            continue;
        }
        if (got != 0) break;
        for (const uint64_t token : frame.tokens) {
            if (token == 0) continue;
            apkrt_camera discard{};
            discard.id = context->id;
            discard.data = token;
            camera_call(APKRT_CAMERA_DISCARD, &discard);
        }
        if (frame.jpeg_size == 0) continue;
        post(kMessageRawImage, nullptr);  // no raw image: its callback gets null, as Camera2Client's
        jbyteArray bytes = env->NewByteArray(static_cast<jsize>(frame.jpeg_size));
        if (bytes != nullptr) {
            env->SetByteArrayRegion(bytes, 0, static_cast<jsize>(frame.jpeg_size),
                                    reinterpret_cast<const jbyte *>(jpeg.data()));
            post(kMessageCompressedImage, bytes);
            env->DeleteLocalRef(bytes);
        }
        break;
    }
    delete picture;
    context->vm->DetachCurrentThread();
    ended();
    return nullptr;
}

/// The controls of a picture, the preview's with the parameters' JPEG quality and rotation.
apkrt_camera_controls picture_controls(const Context &context) {
    apkrt_camera_controls controls = controls_of(context);
    int quality = 90, rotation = 0;
    std::sscanf(value_of(context.parameters, "jpeg-quality").c_str(), "%d", &quality);
    std::sscanf(value_of(context.parameters, "rotation").c_str(), "%d", &rotation);
    controls.jpeg_quality = static_cast<uint8_t>(quality);
    controls.jpeg_orientation = rotation;
    controls.quiet = context.shutter_sound ? 0 : 1;
    return controls;
}

/// takePicture while a MediaRecorder records: one JPEG from the running streams, which go on; gLock held. False
/// without the JPEG stream or while one is still to come (Camera2Client's VIDEO_SNAPSHOT).
bool take_photo(Context *context, jint messages) {
    if (!context->photos || context->photo) return false;
    apkrt_camera_controls controls = picture_controls(*context);
    set_rate(*context, context->video_rate, &controls);
    apkrt_camera request{};
    request.id = context->id;
    request.data = reinterpret_cast<uintptr_t>(&controls);
    request.targets = 8;
    request.number = kPictureRequest;
    if (camera_call(APKRT_CAMERA_REQUEST, &request) != 0) return false;
    context->photo = true;
    context->photo_messages = messages;
    return true;
}

/// takePicture: only while the preview runs, which stops for the picture but in a recording, and not during another
/// capture, as Camera2Client's.
void TakePicture(JNIEnv *env, jobject thiz, jint messages) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        context = live(env, thiz);
        if (context == nullptr) return;
        const bool recording = context->video != nullptr;
        if (!context->previewing || !held(*context) || context->capturing ||
            (recording && !take_photo(context, messages))) {
            jniThrowRuntimeException(env, "takePicture failed");
            return;
        }
        if (recording) return;
        context->capturing = true;  // from here on, as Camera2Client's STILL_CAPTURE
    }
    stop_preview(context);
    if (context->picture_made) pthread_join(context->picture, nullptr);  // the capture before, ended
    context->picture_made = false;
    const std::lock_guard<std::mutex> hold(gLock);
    int32_t width = 0, height = 0;
    std::sscanf(value_of(context->parameters, "picture-size").c_str(), "%dx%d", &width, &height);
    const apkrt_camera_stream streams[1] = {
            {APKRT_CAMERA_FORMAT_JPEG, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 0}};
    apkrt_camera call{};
    call.id = context->id;
    call.count = 1;
    call.data = reinterpret_cast<uintptr_t>(streams);
    apkrt_camera_controls controls = picture_controls(*context);
    apkrt_camera request{};
    request.id = context->id;
    request.data = reinterpret_cast<uintptr_t>(&controls);
    request.targets = 1;
    request.number = kPictureRequest;
    auto *picture = new Picture{context, messages};
    if (camera_call(APKRT_CAMERA_CONFIGURE, &call) != 0 || camera_call(APKRT_CAMERA_REQUEST, &request) != 0 ||
        pthread_create(&context->picture, nullptr, picture_thread, picture) != 0) {
        delete picture;
        context->capturing = false;
        jniThrowRuntimeException(env, "takePicture failed");
        return;
    }
    context->picture_made = true;
}

void SetHasPreviewCallback(JNIEnv *env, jobject thiz, jboolean installed, jboolean manual) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (held(*context)) context->callback = installed && context->video == nullptr;  // none while it records
    context->manual = manual;
    if (!installed) {  // JNICameraContext::setCallbackMode clears the buffers
        for (jobject buffer : context->buffers) env->DeleteGlobalRef(buffer);
        context->buffers.clear();
    }
}

void AddCallbackBuffer(JNIEnv *env, jobject thiz, jbyteArray bytes, jint message) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr || bytes == nullptr || message != kMessagePreviewFrame) return;
    context->buffers.push_back(env->NewGlobalRef(bytes));
}

void SetDisplayOrientation(JNIEnv *env, jobject thiz, jint degrees) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    const int32_t transform = transform_of(degrees, is_front(*context));
    if (context->evicted || transform < 0) {
        jniThrowRuntimeException(env, "set display orientation failed");
        return;
    }
    context->transform = transform;
}

jboolean EnableShutterSound(JNIEnv *env, jobject thiz, jboolean enabled) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return JNI_FALSE;
    if (context->evicted) {
        jniThrowRuntimeException(env, "enable shutter sound failed");
        return JNI_FALSE;
    }
    context->shutter_sound = enabled;
    return JNI_TRUE;
}

void EnableFocusMoveCallback(JNIEnv *env, jobject thiz, jint enable) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (context->evicted) {
        jniThrowRuntimeException(env, "enable focus move callback failed");
        return;
    }
    context->focus_moves = enable == 1;
}

/// commandStartFaceDetectionL: the preview's state first, then whether the camera finds faces, which none of ours does.
void StartFaceDetection(JNIEnv *env, jobject thiz, jint type) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context == nullptr) return;
    if (context->evicted || !context->previewing) {
        jniThrowRuntimeException(env, "start face detection failed");
        return;
    }
    char message[64];
    std::snprintf(message, sizeof message, "invalid face detection type=%d", type);
    jniThrowException(env, "java/lang/IllegalArgumentException", message);
}

/// stopFaceDetection and stopSmoothZoom: nothing runs that they would stop.
void StopNothing(JNIEnv *env, jobject thiz, const char *message) {
    const std::lock_guard<std::mutex> hold(gLock);
    Context *context = live(env, thiz);
    if (context != nullptr && context->evicted) jniThrowRuntimeException(env, message);
}

void StopFaceDetection(JNIEnv *env, jobject thiz) { StopNothing(env, thiz, "stop face detection failed"); }
void StartSmoothZoom(JNIEnv *env, jobject thiz, jint) { StopNothing(env, thiz, "start smooth zoom failed"); }
void StopSmoothZoom(JNIEnv *env, jobject thiz) { StopNothing(env, thiz, "stop smooth zoom failed"); }

void SetPreviewCallbackSurface(JNIEnv *env, jobject thiz, jobject surface) {
    SetHasPreviewCallback(env, thiz, JNI_FALSE, JNI_FALSE);
    if (surface != nullptr && !env->ExceptionCheck()) {
        jniThrowException(env, "java/io/IOException", "setPreviewCallbackTarget failed");
    }
}

void SetAudioRestriction(JNIEnv *env, jobject thiz, jint) {
    const std::lock_guard<std::mutex> hold(gLock);
    if (live(env, thiz) != nullptr) jniThrowRuntimeException(env, "Illegal argument or low-level eror");
}

jint GetAudioRestriction(JNIEnv *env, jobject thiz) {
    SetAudioRestriction(env, thiz, 0);
    return -1;
}

const JNINativeMethod gCameraMethods[] = {
        {"_getNumberOfCameras", "(II)I", reinterpret_cast<void *>(GetNumberOfCameras)},
        {"_getCameraInfo", "(IIIILandroid/hardware/Camera$CameraInfo;)V", reinterpret_cast<void *>(GetCameraInfo)},
        {"native_setup", "(Ljava/lang/Object;ILjava/lang/String;IZII)I", reinterpret_cast<void *>(Setup)},
        {"native_release", "()V", reinterpret_cast<void *>(Release)},
        {"native_getParameters", "()Ljava/lang/String;", reinterpret_cast<void *>(GetParameters)},
        {"native_setParameters", "(Ljava/lang/String;)V", reinterpret_cast<void *>(SetParameters)},
        {"setPreviewSurface", "(Landroid/view/Surface;)V", reinterpret_cast<void *>(SetPreviewSurface)},
        {"setPreviewTexture", "(Landroid/graphics/SurfaceTexture;)V", reinterpret_cast<void *>(SetPreviewTexture)},
        {"startPreview", "()V", reinterpret_cast<void *>(StartPreview)},
        {"_stopPreview", "()V", reinterpret_cast<void *>(StopPreview)},
        {"previewEnabled", "()Z", reinterpret_cast<void *>(PreviewEnabled)},
        {"setHasPreviewCallback", "(ZZ)V", reinterpret_cast<void *>(SetHasPreviewCallback)},
        {"_addCallbackBuffer", "([BI)V", reinterpret_cast<void *>(AddCallbackBuffer)},
        {"native_autoFocus", "()V", reinterpret_cast<void *>(AutoFocus)},
        {"native_cancelAutoFocus", "()V", reinterpret_cast<void *>(CancelAutoFocus)},
        {"native_takePicture", "(I)V", reinterpret_cast<void *>(TakePicture)},
        {"lock", "()V", reinterpret_cast<void *>(Lock)},
        {"unlock", "()V", reinterpret_cast<void *>(Unlock)},
        {"reconnect", "()V", reinterpret_cast<void *>(Reconnect)},
        {"setDisplayOrientation", "(I)V", reinterpret_cast<void *>(SetDisplayOrientation)},
        {"_enableShutterSound", "(Z)Z", reinterpret_cast<void *>(EnableShutterSound)},
        {"enableFocusMoveCallback", "(I)V", reinterpret_cast<void *>(EnableFocusMoveCallback)},
        {"_startFaceDetection", "(I)V", reinterpret_cast<void *>(StartFaceDetection)},
        {"_stopFaceDetection", "()V", reinterpret_cast<void *>(StopFaceDetection)},
        {"startSmoothZoom", "(I)V", reinterpret_cast<void *>(StartSmoothZoom)},
        {"stopSmoothZoom", "()V", reinterpret_cast<void *>(StopSmoothZoom)},
        {"setPreviewCallbackSurface", "(Landroid/view/Surface;)V", reinterpret_cast<void *>(SetPreviewCallbackSurface)},
        {"setAudioRestriction", "(I)V", reinterpret_cast<void *>(SetAudioRestriction)},
        {"getAudioRestriction", "()I", reinterpret_cast<void *>(GetAudioRestriction)},
};

/// The recording's context, with gStreamLock held; null for none.
Context *recording_context(int64_t recording) {
    for (Context *context : gRecordings) {
        if (context->recording == recording) return context;
    }
    return nullptr;
}

/// CameraSource's configureCamera: the video size, one of the camera's, and the frame rate in the parameters, which are
/// written as CameraParameters' flatten does, each key once and in the keys' order; gLock held.
bool set_video(Context *context, int32_t width, int32_t height, int32_t rate) {
    const std::string size = std::to_string(width) + "x" + std::to_string(height), fps = std::to_string(rate);
    std::string sizes = value_of(context->parameters, "video-size-values");
    const char *key = "video-size";
    if (sizes.empty()) sizes = value_of(context->parameters, "preview-size-values"), key = "preview-size";
    if (("," + sizes + ",").find("," + size + ",") == std::string::npos) {
        ALOGE("Video dimension (%dx%d) is unsupported", width, height);
        return false;
    }
    // Anywhere in the list's text, as its strstr; and, other than there, a rate within one of the camera's ranges: ours
    // lists only 30, where the phones an app was tried on list 15 and 24 too, and it runs at those as well.
    const std::string rates = value_of(context->parameters, "preview-frame-rate-values");
    const std::vector<int32_t> &ranges = context->facts.info.fps_ranges;
    bool taken = rates.find(fps) != std::string::npos;
    for (size_t n = 0; n + 1 < ranges.size(); n += 2) taken |= rate >= ranges[n] && rate <= ranges[n + 1];
    if (rate < 1 || !taken) {
        ALOGE("Requested frame rate (%d) is not supported: %s", rate, rates.c_str());
        return false;
    }
    std::map<std::string, std::string> entries;
    for (size_t at = 0; at < context->parameters.size();) {
        const size_t end = std::min(context->parameters.find(';', at), context->parameters.size());
        const size_t equals = context->parameters.find('=', at);
        if (equals < end) {
            entries[context->parameters.substr(at, equals - at)] =
                    context->parameters.substr(equals + 1, end - equals - 1);
        }
        at = end + 1;
    }
    entries[key] = size;
    entries["preview-frame-rate"] = fps;
    std::string flattened;
    for (const auto &[name, value] : entries) flattened += (flattened.empty() ? "" : ";") + name + "=" + value;
    if (!take_parameters(context, flattened)) return false;
    context->video_width = width, context->video_height = height, context->video_rate = rate;
    return true;
}

}  // namespace

int register_android_hardware_Camera(JNIEnv *env) {
    jclass camera = FindClassOrDie(env, "android/hardware/Camera");
    gFields.context = GetFieldIDOrDie(env, camera, "mNativeContext", "J");
    gFields.camera = MakeGlobalRefOrDie(env, camera);
    gFields.post = GetStaticMethodIDOrDie(env, camera, "postEventFromNative",
                                          "(Ljava/lang/Object;IIILjava/lang/Object;)V");
    jclass info = FindClassOrDie(env, "android/hardware/Camera$CameraInfo");
    gFields.facing = GetFieldIDOrDie(env, info, "facing", "I");
    gFields.orientation = GetFieldIDOrDie(env, info, "orientation", "I");
    gFields.can_disable_shutter_sound = GetFieldIDOrDie(env, info, "canDisableShutterSound", "Z");
    return RegisterMethodsOrDie(env, "android/hardware/Camera", gCameraMethods, NELEM(gCameraMethods));
}

// MARK: - A MediaRecorder's recording

bool camera_recording::usable(JNIEnv *env, jobject camera) {
    const std::lock_guard<std::mutex> hold(gLock);
    return live(env, camera) != nullptr;
}

int64_t camera_recording::prepare(JNIEnv *env, jobject camera, int32_t width, int32_t height, int32_t rate,
                                  ANativeWindow *preview) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context = nullptr;
    if (camera == nullptr) {
        context = open_context(env, 0, nullptr);
    } else {
        const std::lock_guard<std::mutex> hold(gLock);
        context = reinterpret_cast<Context *>(env->GetLongField(camera, gFields.context));
        if (context != nullptr && (!context->unlocked || context->evicted || context->recording != 0)) {
            ALOGE("the camera is not unlocked for the MediaRecorder");
            context = nullptr;
        }
    }
    bool set = context != nullptr;
    if (set) {
        const std::lock_guard<std::mutex> hold(gLock);
        set = set_video(context, width, height, rate);
    }
    if (!set) {
        if (preview != nullptr) ANativeWindow_release(preview);
    } else if (preview != nullptr) {
        set = take_window(context, preview);
    }
    if (!set) {
        if (context != nullptr && camera == nullptr) close_context(env, context);
        return 0;
    }
    context->recording = ++gRecordingCount;
    gRecordings.push_back(context);
    return context->recording;
}

bool camera_recording::start(int64_t recording, ANativeWindow *video) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context = recording_context(recording);
    const WindowFunctions *functions = window_functions();
    if (context == nullptr || functions == nullptr) return false;
    bool running;
    {
        const std::lock_guard<std::mutex> hold(gLock);
        if (context->evicted || context->capturing || context->window == nullptr) return false;
        running = context->previewing;
    }
    if (functions->claim(video) != 0) return false;
    ANativeWindow_acquire(video);
    stop_preview(context);
    const std::lock_guard<std::mutex> hold(gLock);
    context->video = video;
    context->callback = false;
    if (start_preview(context)) {
        context->unlocked = false;  // Camera::RecordingProxy's reconnect: the app's again
        return true;
    }
    drop_video(context);
    if (running) start_preview(context);
    return false;
}

void camera_recording::end(JNIEnv *env, int64_t recording) {
    const std::lock_guard<std::mutex> change(gStreamLock);
    Context *context = recording_context(recording);
    if (context == nullptr) return;
    gRecordings.erase(std::remove(gRecordings.begin(), gRecordings.end(), context), gRecordings.end());
    context->recording = 0;
    if (context->weak == nullptr) {
        close_context(env, context);
        return;
    }
    {
        const std::lock_guard<std::mutex> hold(gLock);
        if (context->video == nullptr) return;  // never started, or the app stopped the preview
    }
    stop_preview(context);
    const std::lock_guard<std::mutex> hold(gLock);
    drop_video(context);
    if (!context->evicted && !start_preview(context)) ALOGE("the preview did not go on after the recording");
}

}  // namespace android
