// The natives of an open camera2 device of Minato's local camera service (android.hardware.LocalCameraDevice,
// ADR-0073 decisions 2 and 5): the host's camera through the camera call (guest_interface.h), its streams' surfaces
// claimed as their producer, as the legacy Camera's preview claims its window, and one thread of the device's that
// takes each captured frame:
// - it asks the Java device (onFrame) which of the frame's streams to fill, then draws a PRIVATE or YUV_420_888
//   stream's frame into a free slot of its surface's queue (RENDER) or into its host window (RENDER_WINDOW, a
//   SurfaceView), each with the stream's transform (StreamTransform.java), and copies a JPEG stream's bytes into a BLOB
//   slot with camera3's blob trailer at its end
//   ({0x00FF, size} as CameraBlob's two ints), as a camera HAL does; a stream without a free slot loses its buffer;
// - then it hands the Java device the streams that lost theirs (onDelivered), which makes the callbacks;
// - once the host has lost the camera (-ENODEV) it tells the Java device (onLost) and stops.
// The thread ends after the device's close, on its own, so that a close never waits for a callback; the device goes
// with the last of its two holders, the Java device's handle and the thread. A surface takes one producer: the close
// and a new configuration let the surfaces before go themselves, so that the app can use them again at once.
#define LOG_TAG "LocalCameraDevice"

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include <APKRuntime/apkrt.h>
#include <APKRuntime/buffer_queue.h>
#include <APKRuntime/guest_interface.h>

#include "camera_characteristics.h"
#include "camera_parameters.h"
#include "core_jni_helpers.h"
#include "minato_gles.h"

namespace android {
namespace {

constexpr const char *kClassName = "android/hardware/LocalCameraDevice";
constexpr int32_t kBlobId = 0x00FF;  // CameraBlobId::JPEG

struct {
    jmethodID onFrame, onDelivered, onLost;
} gMethods;

/// libnativewindow's private functions for a surface, as the legacy Camera's natives look them up.
struct WindowFunctions {
    decltype(&minato_ANativeWindow_isQueue) isQueue = nullptr;
    decltype(&minato_ANativeWindow_tryDequeue) dequeue = nullptr;
    decltype(&minato_ANativeWindow_queueWith) queue = nullptr;
    decltype(&minato_ANativeWindow_cancel) cancel = nullptr;
    decltype(&minato_ANativeWindow_claim) claim = nullptr;
    decltype(&minato_ANativeWindow_unclaim) unclaim = nullptr;
    decltype(&minato_ANativeWindow_getInfo) info = nullptr;
    decltype(&minato_ANativeWindow_isVideoStream) isVideoStream = nullptr;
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
            FIND(isVideoStream, minato_ANativeWindow_isVideoStream);
#undef FIND
        }
        return found;
    }();
    return functions.isQueue != nullptr && functions.dequeue != nullptr && functions.queue != nullptr &&
                   functions.cancel != nullptr && functions.claim != nullptr && functions.unclaim != nullptr &&
                   functions.info != nullptr && functions.isVideoStream != nullptr
               ? &functions
               : nullptr;
}

long camera_call(uint64_t op, apkrt_camera *call) {
    long result;
    do {
        result = syscall(APKRT_NR_CAMERA, op, call);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -errno : result;
}

struct Stream {
    int32_t format = 0, width = 0, height = 0;
    ANativeWindow *window = nullptr;  // claimed, with a reference of ours
    uint64_t host_window = 0;         // the window's ID when it is a host window
    int32_t transform = 0;            // ANativeWindow's transform of its buffers, or of its host window's frames
    bool video = false;               // into a video encoder, whose times are CLOCK_MONOTONIC's
};

struct Device {
    uint64_t id = 0;
    JavaVM *vm = nullptr;
    jobject self = nullptr;  // the Java device, a global reference
    std::mutex lock;         // around the streams, which a configuration changes while the thread draws
    std::vector<Stream> streams;
    std::vector<unsigned char> jpeg;  // the host's JPEG bytes of a frame, before they go into a BLOB slot
    std::atomic<bool> closing{false};
    std::atomic<int> holders{1};      // the Java device's handle, and the thread while it runs
    pthread_t thread{};
    bool thread_made = false;
};

Device *device_of(jlong handle) {
    return reinterpret_cast<Device *>(static_cast<uintptr_t>(handle));
}

void release_streams(std::vector<Stream> &streams) {
    const WindowFunctions *functions = window_functions();
    for (Stream &stream : streams) {
        if (stream.window == nullptr) continue;
        if (functions != nullptr) functions->unclaim(stream.window);
        ANativeWindow_release(stream.window);
    }
    streams.clear();
}

/// The streams' surfaces let go; waits for a frame that the thread is drawing into them, never for a callback.
void release_surfaces(Device &device) {
    const std::lock_guard<std::mutex> hold(device.lock);
    release_streams(device.streams);
}

/// One holder less: the last one frees the device.
void drop(JNIEnv *env, Device *device) {
    if (device->holders.fetch_sub(1) != 1) return;
    env->DeleteGlobalRef(device->self);
    delete device;
}

void discard(const Device &device, uint64_t token) {
    apkrt_camera call{};
    call.id = device.id;
    call.data = token;
    camera_call(APKRT_CAMERA_DISCARD, &call);
}

/// A PRIVATE or YUV frame's token into the stream's surface: false when it has no free slot (the token ends).
bool draw(const Device &device, const Stream &stream, uint64_t token, int64_t timestamp_ns) {
    apkrt_camera call{};
    call.id = device.id;
    call.data = token;
    if (stream.host_window != 0) {
        call.size = stream.host_window;
        call.flags = APKRT_CAMERA_TRANSFORM(stream.transform);
        return camera_call(APKRT_CAMERA_RENDER_WINDOW, &call) == 0;
    }
    const WindowFunctions *functions = window_functions();
    AHardwareBuffer *buffer = nullptr;
    int32_t slot = -1;
    uint64_t buffer_id = 0;
    if (functions == nullptr || functions->dequeue(stream.window, &buffer, &slot) != 0 ||
        AHardwareBuffer_getId(buffer, &buffer_id) != 0) {
        if (buffer != nullptr) functions->cancel(stream.window, slot);
        camera_call(APKRT_CAMERA_DISCARD, &call);
        return false;
    }
    call.size = buffer_id;
    if (camera_call(APKRT_CAMERA_RENDER, &call) != 0) {
        functions->cancel(stream.window, slot);
        return false;
    }
    minato_BufferQueue_settings settings{};
    settings.timestamp = timestamp_ns;
    settings.transform = stream.transform;
    settings.exact_time = 1;
    return functions->queue(stream.window, slot, &settings) == 0;
}

/// A JPEG's bytes into a BLOB slot of the stream's surface, the blob trailer at the buffer's end.
bool copy_jpeg(const Stream &stream, const unsigned char *bytes, size_t size, int64_t timestamp_ns) {
    const WindowFunctions *functions = window_functions();
    AHardwareBuffer *buffer = nullptr;
    int32_t slot = -1;
    if (functions == nullptr || functions->dequeue(stream.window, &buffer, &slot) != 0) return false;
    AHardwareBuffer_Desc description{};
    AHardwareBuffer_describe(buffer, &description);
    void *data = nullptr;
    const size_t capacity = description.width;
    if (capacity < size + 8 ||
        AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &data) != 0) {
        functions->cancel(stream.window, slot);
        return false;
    }
    auto *out = static_cast<unsigned char *>(data);
    std::memcpy(out, bytes, size);
    const int32_t blob[2] = {kBlobId, static_cast<int32_t>(size)};
    std::memcpy(out + capacity - sizeof blob, blob, sizeof blob);
    AHardwareBuffer_unlock(buffer, nullptr);
    minato_BufferQueue_settings settings{};
    settings.timestamp = timestamp_ns;
    settings.exact_time = 1;
    return functions->queue(stream.window, slot, &settings) == 0;
}

/// How far CLOCK_BOOTTIME, the frames' clock, is ahead of CLOCK_MONOTONIC: the time the device slept.
int64_t boot_minus_monotonic() {
    timespec boot{}, monotonic{};
    clock_gettime(CLOCK_BOOTTIME, &boot);
    clock_gettime(CLOCK_MONOTONIC, &monotonic);
    return (static_cast<int64_t>(boot.tv_sec) - monotonic.tv_sec) * 1000000000 + boot.tv_nsec - monotonic.tv_nsec;
}

void *frame_thread(void *argument) {
    auto *device = static_cast<Device *>(argument);
    JNIEnv *env = nullptr;
    JavaVMAttachArgs attach{JNI_VERSION_1_6, "CameraFrames", nullptr};
    if (device->vm->AttachCurrentThread(&env, &attach) != JNI_OK) return nullptr;
    while (!device->closing.load()) {
        apkrt_camera_frame frame{};
        {
            const std::lock_guard<std::mutex> hold(device->lock);
            frame.jpeg = reinterpret_cast<uintptr_t>(device->jpeg.data());
            frame.jpeg_capacity = device->jpeg.size();
        }
        apkrt_camera call{};
        call.id = device->id;
        call.data = reinterpret_cast<uintptr_t>(&frame);
        const long got = camera_call(APKRT_CAMERA_FRAME, &call);
        if (got == -EAGAIN) {
            const timespec wait{0, 2000000};
            nanosleep(&wait, nullptr);
            continue;
        }
        if (got != 0) {
            if (got == -ENODEV && !device->closing.load()) {
                env->CallVoidMethod(device->self, gMethods.onLost);
                if (env->ExceptionCheck()) env->ExceptionClear();
            }
            break;
        }
        const jint wanted = env->CallIntMethod(
                device->self, gMethods.onFrame, static_cast<jlong>(frame.number), static_cast<jlong>(frame.frame),
                static_cast<jlong>(frame.timestamp_ns), static_cast<jlong>(frame.exposure_ns),
                static_cast<jlong>(frame.frame_duration_ns), static_cast<jint>(frame.iso),
                static_cast<jint>(frame.states), static_cast<jfloat>(frame.zoom_ratio),
                static_cast<jfloat>(frame.focus_distance));
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        jint lost = 0;
        {
            const std::lock_guard<std::mutex> hold(device->lock);
            for (size_t index = 0; index < APKRT_CAMERA_MAX_STREAMS; index++) {
                const uint32_t bit = 1u << index;
                const bool has = (frame.streams & bit) != 0;
                const uint64_t token = frame.tokens[index];
                const bool asked = (static_cast<uint32_t>(wanted) & bit) != 0;
                // A stream that a close or a new configuration let go meanwhile takes no frame either.
                if (!asked || index >= device->streams.size()) {
                    if (has && token != 0) discard(*device, token);
                    if (asked) lost |= static_cast<jint>(bit);
                    continue;
                }
                const Stream &stream = device->streams[index];
                bool delivered = false;
                if (has && stream.format == APKRT_CAMERA_FORMAT_JPEG) {
                    delivered = frame.jpeg_size > 0 &&
                                copy_jpeg(stream, device->jpeg.data(), frame.jpeg_size, frame.timestamp_ns);
                } else if (has && token != 0) {
                    delivered = draw(*device, stream, token,
                                     stream.video ? frame.timestamp_ns - boot_minus_monotonic() : frame.timestamp_ns);
                }
                if (!delivered) lost |= static_cast<jint>(bit);
            }
        }
        if (wanted != 0) {
            env->CallVoidMethod(device->self, gMethods.onDelivered, static_cast<jlong>(frame.number), lost);
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
        }
    }
    release_surfaces(*device);
    JavaVM *vm = device->vm;
    drop(env, device);
    vm->DetachCurrentThread();
    return nullptr;
}

/// Opens camera `index` for the Java device `self`: a handle, or -errno (-EACCES without the grant, -EBUSY).
jlong LocalCameraDevice_open(JNIEnv *env, jobject self, jint index) {
    apkrt_camera call{};
    call.camera = static_cast<uint32_t>(index);
    const long opened = camera_call(APKRT_CAMERA_OPEN, &call);
    if (opened != 0) return opened;
    auto *device = new Device;
    device->id = call.id;
    env->GetJavaVM(&device->vm);
    device->self = env->NewGlobalRef(self);
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(device));
}

/// The streams of the session in place of those before, whose surfaces go first, as a new session often keeps one of
/// them: each surface claimed with its host format and size, its frames with `transforms`' turn, a host window's with
/// `window_transforms`'; 0 or -errno, without streams then. No streams (a closed
/// session's, CameraCaptureSessionImpl's IdleDrainListener) only let the surfaces go: the host keeps its streams, and
/// no request comes for them.
jint LocalCameraDevice_configure(JNIEnv *env, jclass, jlong handle, jobjectArray surfaces, jintArray formats,
                                 jintArray widths, jintArray heights, jintArray transforms,
                                 jintArray window_transforms, jint jpeg_max) {
    Device *device = device_of(handle);
    const WindowFunctions *functions = window_functions();
    if (device == nullptr || functions == nullptr) return -EINVAL;
    const jsize count = env->GetArrayLength(surfaces);
    if (count > APKRT_CAMERA_MAX_STREAMS) return -EINVAL;
    std::vector<jint> format(count), width(count), height(count), transform(count), window_transform(count);
    env->GetIntArrayRegion(formats, 0, count, format.data());
    env->GetIntArrayRegion(widths, 0, count, width.data());
    env->GetIntArrayRegion(heights, 0, count, height.data());
    env->GetIntArrayRegion(transforms, 0, count, transform.data());
    env->GetIntArrayRegion(window_transforms, 0, count, window_transform.data());
    release_surfaces(*device);
    if (count == 0) return 0;
    std::vector<Stream> streams;
    std::vector<apkrt_camera_stream> wire;
    bool jpeg = false;
    for (jsize index = 0; index < count; index++) {
        jobject surface = env->GetObjectArrayElement(surfaces, index);
        ANativeWindow *window = surface == nullptr ? nullptr : minato_surface_window(env, surface);
        if (surface != nullptr) env->DeleteLocalRef(surface);
        const int claimed = window == nullptr ? -ENODEV : functions->claim(window);
        if (claimed != 0) {
            if (window != nullptr) ANativeWindow_release(window);
            release_streams(streams);
            return claimed;
        }
        Stream stream;
        stream.format = format[index], stream.width = width[index], stream.height = height[index];
        stream.window = window;
        minato_window_info info{};
        if (functions->isQueue(window) == 0 && functions->info(window, &info) == 0) stream.host_window = info.id;
        stream.transform = stream.host_window != 0 ? window_transform[index] : transform[index];
        if (stream.host_window == 0) {
            if (stream.format == APKRT_CAMERA_FORMAT_JPEG) {
                ANativeWindow_setBuffersGeometry(window, jpeg_max, 1, AHARDWAREBUFFER_FORMAT_BLOB);
            } else {
                ANativeWindow_setBuffersGeometry(window, stream.width, stream.height, 0);
            }
        }
        stream.video = functions->isVideoStream(window) != 0;
        jpeg |= stream.format == APKRT_CAMERA_FORMAT_JPEG;
        streams.push_back(stream);
        wire.push_back({static_cast<uint32_t>(stream.format), static_cast<uint32_t>(stream.width),
                        static_cast<uint32_t>(stream.height), 0});
    }
    apkrt_camera call{};
    call.id = device->id;
    call.count = static_cast<uint32_t>(wire.size());
    call.data = reinterpret_cast<uintptr_t>(wire.data());
    const long configured = camera_call(APKRT_CAMERA_CONFIGURE, &call);
    if (configured != 0) {
        release_streams(streams);
        return static_cast<jint>(configured);
    }
    {
        const std::lock_guard<std::mutex> hold(device->lock);
        device->streams = std::move(streams);
        device->jpeg.assign(jpeg ? static_cast<size_t>(jpeg_max) : 0, 0);
    }
    if (!device->thread_made) {
        device->holders.fetch_add(1);
        device->thread_made = pthread_create(&device->thread, nullptr, frame_thread, device) == 0;
        if (!device->thread_made) {
            drop(env, device);
            release_surfaces(*device);
            return -EAGAIN;
        }
        pthread_detach(device->thread);
    }
    return 0;
}

/// The display turned: the host windows' streams, in the session's order, have these transforms from now on.
void LocalCameraDevice_turn(JNIEnv *env, jclass, jlong handle, jintArray window_transforms) {
    Device *device = device_of(handle);
    if (device == nullptr) return;
    std::vector<jint> transforms(static_cast<size_t>(env->GetArrayLength(window_transforms)));
    env->GetIntArrayRegion(window_transforms, 0, static_cast<jsize>(transforms.size()), transforms.data());
    const std::lock_guard<std::mutex> hold(device->lock);
    for (size_t index = 0; index < device->streams.size() && index < transforms.size(); index++) {
        if (device->streams[index].host_window != 0) device->streams[index].transform = transforms[index];
    }
}

/// A request: `values` as LocalCameraDevice packs them, `zoom` its zoom ratio; 0 or -errno.
jint LocalCameraDevice_request(JNIEnv *env, jclass, jlong handle, jintArray values, jfloat zoom, jlong number,
                               jint targets, jboolean repeating) {
    Device *device = device_of(handle);
    if (device == nullptr || env->GetArrayLength(values) < 24) return -EINVAL;
    jint v[24];
    env->GetIntArrayRegion(values, 0, 24, v);
    apkrt_camera_controls controls{};
    controls.af_mode = static_cast<uint8_t>(v[0]), controls.af_trigger = static_cast<uint8_t>(v[1]);
    controls.ae_mode = static_cast<uint8_t>(v[2]), controls.ae_lock = static_cast<uint8_t>(v[3]);
    controls.ae_precapture = static_cast<uint8_t>(v[4]);
    controls.awb_mode = static_cast<uint8_t>(v[5]), controls.awb_lock = static_cast<uint8_t>(v[6]);
    controls.flash_mode = static_cast<uint8_t>(v[7]), controls.face_detect = static_cast<uint8_t>(v[8]);
    controls.jpeg_quality = static_cast<uint8_t>(v[9]);
    controls.ae_compensation = v[10], controls.jpeg_orientation = v[11];
    controls.fps_min = v[12], controls.fps_max = v[13];
    for (int n = 0; n < 5; n++) controls.af_region[n] = v[14 + n], controls.ae_region[n] = v[19 + n];
    controls.zoom_ratio = zoom;
    // Android's camera service plays no sound for a camera2 still; the app does (MediaActionSound).
    controls.quiet = 1;
    apkrt_camera call{};
    call.id = device->id;
    call.data = reinterpret_cast<uintptr_t>(&controls);
    call.number = static_cast<uint64_t>(number);
    call.targets = static_cast<uint32_t>(targets);
    call.flags = repeating ? APKRT_CAMERA_REPEATING : 0;
    return static_cast<jint>(camera_call(APKRT_CAMERA_REQUEST, &call));
}

jint simple(jlong handle, uint64_t op) {
    Device *device = device_of(handle);
    if (device == nullptr) return -EINVAL;
    apkrt_camera call{};
    call.id = device->id;
    return static_cast<jint>(camera_call(op, &call));
}

jint LocalCameraDevice_stopRepeating(JNIEnv *, jclass, jlong handle) {
    return simple(handle, APKRT_CAMERA_STOP_REPEATING);
}

jint LocalCameraDevice_flush(JNIEnv *, jclass, jlong handle) {
    return simple(handle, APKRT_CAMERA_FLUSH);
}

/// The camera closed and its surfaces let go; the device's thread ends after the call it is in.
void LocalCameraDevice_close(JNIEnv *env, jclass, jlong handle) {
    Device *device = device_of(handle);
    if (device == nullptr) return;
    device->closing.store(true);
    simple(handle, APKRT_CAMERA_CLOSE);
    release_surfaces(*device);
    drop(env, device);
}

/// Camera `index`'s default settings of `template_id` as a compact camera_metadata buffer, or null.
jbyteArray LocalCameraDevice_defaultRequest(JNIEnv *env, jclass, jint index, jint template_id) {
    std::vector<unsigned char> bytes(APKRT_CAMERA_MAX_FACTS);
    apkrt_camera call{};
    call.camera = static_cast<uint32_t>(index);
    call.data = reinterpret_cast<uintptr_t>(bytes.data());
    call.size = bytes.size();
    minato::camera::Facts facts;
    if (camera_call(APKRT_CAMERA_FACTS, &call) != 0 ||
        !minato::camera::read_facts(bytes.data(), static_cast<size_t>(call.size), &facts)) {
        return nullptr;
    }
    camera_metadata_t *metadata = minato::camera::default_request(facts, template_id);
    if (metadata == nullptr) return nullptr;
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

const JNINativeMethod gNatives[] = {
        {"nativeOpen", "(I)J", (void *)LocalCameraDevice_open},
        {"nativeConfigure", "(J[Landroid/view/Surface;[I[I[I[I[II)I", (void *)LocalCameraDevice_configure},
        {"nativeTurn", "(J[I)V", (void *)LocalCameraDevice_turn},
        {"nativeRequest", "(J[IFJIZ)I", (void *)LocalCameraDevice_request},
        {"nativeStopRepeating", "(J)I", (void *)LocalCameraDevice_stopRepeating},
        {"nativeFlush", "(J)I", (void *)LocalCameraDevice_flush},
        {"nativeClose", "(J)V", (void *)LocalCameraDevice_close},
        {"nativeDefaultRequest", "(II)[B", (void *)LocalCameraDevice_defaultRequest},
};

}  // namespace

int register_android_hardware_LocalCameraDevice(JNIEnv *env) {
    jclass clazz = FindClassOrDie(env, kClassName);
    gMethods.onFrame = GetMethodIDOrDie(env, clazz, "onFrame", "(JJJJJIIFF)I");
    gMethods.onDelivered = GetMethodIDOrDie(env, clazz, "onDelivered", "(JI)V");
    gMethods.onLost = GetMethodIDOrDie(env, clazz, "onLost", "()V");
    return RegisterMethodsOrDie(env, kClassName, gNatives, NELEM(gNatives));
}

}  // namespace android
