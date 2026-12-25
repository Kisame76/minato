// ADR-0073 step f's test of the NDK's camera functions (Camera2NdkApplication.java). Callbacks only note what they
// heard; this thread waits for it, each wait bounded, and writes the lines in order.
#include <android/native_window.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <jni.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <pthread.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

std::vector<std::string> lines;

void add(const std::string &line) {
    lines.push_back(line);
}

const char *yes(bool value) {
    return value ? "true" : "false";
}

std::string number(long long value) {
    return std::to_string(value);
}

/// What the callbacks heard.
struct Heard {
    std::mutex lock;
    std::condition_variable changed;
    std::set<std::string> available;
    std::set<std::string> gone;                      // cameras that were heard as unavailable
    int ready = 0, active = 0, sessions_closed = 0;
    int first_disconnected = 0, first_errors = 0, second_disconnected = 0;
    int completed = 0, failed = 0;
    std::map<int64_t, int> started;                  // timestamps of onCaptureStarted
    std::map<int64_t, int> results;                  // SENSOR_TIMESTAMP of the results
    std::map<int, int64_t> sequences;                // ended sequences, their last frame
    std::vector<int64_t> v2_started;                 // onCaptureStartedV2's frame numbers
    void *context_of_request = nullptr;              // the user context of the last completed request
    std::set<int64_t> images;                        // the YUV images' timestamps
    int jpegs = 0;
    bool jpeg_marked = false;                        // a JPEG starts with FF D8 and ends with FF D9
    std::string jpeg_facts;                          // its image's size and strides

    template <typename Wanted>
    bool wait(int seconds, Wanted wanted) {
        std::unique_lock<std::mutex> hold(lock);
        return changed.wait_for(hold, std::chrono::seconds(seconds), wanted);
    }

    template <typename Change>
    void note(Change change) {
        const std::lock_guard<std::mutex> hold(lock);
        change();
        changed.notify_all();
    }
};

Heard &of(void *context) {
    return *static_cast<Heard *>(context);
}

void on_available(void *context, const char *id) {
    of(context).note([&] { of(context).available.insert(id); });
}

void on_unavailable(void *context, const char *id) {
    of(context).note([&] {
        of(context).available.erase(id);
        of(context).gone.insert(id);
    });
}

void on_first_disconnected(void *context, ACameraDevice *) {
    of(context).note([&] { of(context).first_disconnected++; });
}

void on_second_disconnected(void *context, ACameraDevice *) {
    of(context).note([&] { of(context).second_disconnected++; });
}

void on_error(void *context, ACameraDevice *, int) {
    of(context).note([&] { of(context).first_errors++; });
}

void on_ready(void *context, ACameraCaptureSession *) {
    of(context).note([&] { of(context).ready++; });
}

void on_active(void *context, ACameraCaptureSession *) {
    of(context).note([&] { of(context).active++; });
}

void on_closed(void *context, ACameraCaptureSession *) {
    of(context).note([&] { of(context).sessions_closed++; });
}

void on_started(void *context, ACameraCaptureSession *, const ACaptureRequest *, int64_t timestamp) {
    of(context).note([&] { of(context).started[timestamp]++; });
}

void on_started_v2(void *context, ACameraCaptureSession *, const ACaptureRequest *, int64_t, int64_t frame) {
    of(context).note([&] { of(context).v2_started.push_back(frame); });
}

void on_completed(void *context, ACameraCaptureSession *, ACaptureRequest *request, const ACameraMetadata *result) {
    ACameraMetadata_const_entry entry{};
    const bool has = ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_TIMESTAMP, &entry) == ACAMERA_OK &&
                     entry.type == ACAMERA_TYPE_INT64 && entry.count == 1;
    void *user = nullptr;
    ACaptureRequest_getUserContext(request, &user);
    of(context).note([&] {
        of(context).completed++;
        of(context).context_of_request = user;
        if (has) of(context).results[entry.data.i64[0]]++;
    });
}

void on_failed(void *context, ACameraCaptureSession *, ACaptureRequest *, ACameraCaptureFailure *) {
    of(context).note([&] { of(context).failed++; });
}

void on_sequence_end(void *context, ACameraCaptureSession *, int sequence, int64_t frame) {
    of(context).note([&] { of(context).sequences[sequence] = frame; });
}

void on_yuv(void *context, AImageReader *reader) {
    AImage *image = nullptr;
    if (AImageReader_acquireNextImage(reader, &image) != AMEDIA_OK || image == nullptr) return;
    int64_t timestamp = 0;
    AImage_getTimestamp(image, &timestamp);
    AImage_delete(image);
    of(context).note([&] { of(context).images.insert(timestamp); });
}

void on_jpeg(void *context, AImageReader *reader) {
    AImage *image = nullptr;
    if (AImageReader_acquireNextImage(reader, &image) != AMEDIA_OK || image == nullptr) return;
    uint8_t *data = nullptr;
    int length = 0;
    const bool marked = AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK && length > 4 &&
                        data[0] == 0xFF && data[1] == 0xD8 && data[length - 2] == 0xFF && data[length - 1] == 0xD9;
    int32_t width = 0, height = 0, wanted_width = 0, wanted_height = 0, planes = 0, stride = 0;
    AImage_getWidth(image, &width);
    AImage_getHeight(image, &height);
    AImageReader_getWidth(reader, &wanted_width);
    AImageReader_getHeight(reader, &wanted_height);
    AImage_getNumberOfPlanes(image, &planes);
    const std::string facts = std::string("its size the reader's ") +
                              yes(width == wanted_width && height == wanted_height) + ", planes " + number(planes) +
                              ", row stride " + number(AImage_getPlaneRowStride(image, 0, &stride)) +
                              ", pixel stride " + number(AImage_getPlanePixelStride(image, 0, &stride));
    AImage_delete(image);
    of(context).note([&] {
        of(context).jpegs++;
        of(context).jpeg_marked = marked;
        of(context).jpeg_facts = facts;
    });
}

ACameraDevice_StateCallbacks device_calls(Heard &heard, ACameraDevice_StateCallback disconnected) {
    ACameraDevice_StateCallbacks calls{};
    calls.context = &heard;
    calls.onDisconnected = disconnected;
    calls.onError = on_error;
    return calls;
}

int first_i32(const ACameraMetadata *metadata, uint32_t tag, int fallback) {
    ACameraMetadata_const_entry entry{};
    if (ACameraMetadata_getConstEntry(metadata, tag, &entry) != ACAMERA_OK || entry.count == 0) return fallback;
    return entry.type == ACAMERA_TYPE_BYTE ? entry.data.u8[0] : entry.data.i32[0];
}

/// 640 x 480 when the camera lists it for `format`, else its smallest size.
bool choose(const ACameraMetadata *metadata, int32_t format, int32_t *width, int32_t *height) {
    ACameraMetadata_const_entry entry{};
    if (ACameraMetadata_getConstEntry(metadata, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &entry) !=
        ACAMERA_OK) {
        return false;
    }
    int64_t best = 0;
    for (uint32_t at = 0; at + 3 < entry.count; at += 4) {
        const int32_t *stream = entry.data.i32 + at;
        if (stream[0] != format || stream[3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) continue;
        const int64_t area = static_cast<int64_t>(stream[1]) * stream[2];
        const bool wanted = stream[1] == 640 && stream[2] == 480;
        if (best == 0 || wanted || area < best) {
            *width = stream[1];
            *height = stream[2];
            best = area;
        }
        if (wanted) return true;
    }
    return best != 0;
}

/// The metadata of one camera: types, a missing key, a copy that outlives its source.
ACameraMetadata *check_metadata(ACameraManager *manager, const std::string &id) {
    ACameraMetadata *facts = nullptr;
    add("characteristics: " + number(ACameraManager_getCameraCharacteristics(manager, id.c_str(), &facts)));
    if (facts == nullptr) return nullptr;
    ACameraMetadata_const_entry entry{};
    camera_status_t status = ACameraMetadata_getConstEntry(facts, ACAMERA_LENS_FACING, &entry);
    add("LENS_FACING: " + number(status) + ", type " + number(entry.type) + ", count " + number(entry.count));
    status = ACameraMetadata_getConstEntry(facts, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, &entry);
    add("SENSOR_INFO_ACTIVE_ARRAY_SIZE: " + number(status) + ", type " + number(entry.type) + ", count " +
        number(entry.count));
    add("a request's key in the characteristics: " +
        number(ACameraMetadata_getConstEntry(facts, ACAMERA_JPEG_ORIENTATION, &entry)));
    add("no metadata: " + number(ACameraMetadata_getConstEntry(nullptr, ACAMERA_LENS_FACING, &entry)));
    int32_t count = 0;
    const uint32_t *tags = nullptr;
    status = ACameraMetadata_getAllTags(facts, &count, &tags);
    add("all tags: " + number(status) + ", more than 40 " + yes(count > 40));
    add("device tags " + number(count));
    ACameraMetadata *copy = ACameraMetadata_copy(facts);
    const int facing = first_i32(facts, ACAMERA_LENS_FACING, -1);
    ACameraMetadata_free(facts);
    add(std::string("a copy after its source is freed: the same facing ") +
        yes(copy != nullptr && first_i32(copy, ACAMERA_LENS_FACING, -2) == facing));
    return copy;
}

/// A request's entries: the template's, one set and read back, refusals, its copy and its user context.
ACaptureRequest *check_request(ACameraDevice *device, Heard &heard) {
    ACaptureRequest *request = nullptr;
    add("preview request: " + number(ACameraDevice_createCaptureRequest(device, TEMPLATE_PREVIEW, &request)));
    if (request == nullptr) return nullptr;
    ACameraMetadata_const_entry entry{};
    camera_status_t status = ACaptureRequest_getConstEntry(request, ACAMERA_CONTROL_CAPTURE_INTENT, &entry);
    add("its capture intent: " + number(status) + ", preview " +
        yes(status == ACAMERA_OK && entry.data.u8[0] == ACAMERA_CONTROL_CAPTURE_INTENT_PREVIEW));
    const int32_t orientation = 90;
    add("JPEG_ORIENTATION set: " + number(ACaptureRequest_setEntry_i32(request, ACAMERA_JPEG_ORIENTATION, 1,
                                                                       &orientation)));
    status = ACaptureRequest_getConstEntry(request, ACAMERA_JPEG_ORIENTATION, &entry);
    add("JPEG_ORIENTATION read back: " + number(status) + ", " +
        (status == ACAMERA_OK ? number(entry.data.i32[0]) : "nothing"));
    const uint8_t byte = 1;
    add("JPEG_ORIENTATION as a byte: " + number(ACaptureRequest_setEntry_u8(request, ACAMERA_JPEG_ORIENTATION, 1,
                                                                            &byte)));
    add("a characteristic as a request's key: " +
        number(ACaptureRequest_setEntry_u8(request, ACAMERA_LENS_FACING, 1, &byte)));
    add("user context: " + number(ACaptureRequest_setUserContext(request, &heard)));
    ACaptureRequest *copy = ACaptureRequest_copy(request);
    void *user = nullptr;
    ACaptureRequest_getUserContext(copy, &user);
    status = ACaptureRequest_getConstEntry(copy, ACAMERA_JPEG_ORIENTATION, &entry);
    add(std::string("its copy: JPEG_ORIENTATION 90 ") + yes(status == ACAMERA_OK && entry.data.i32[0] == 90) +
        ", the same user context " + yes(user == &heard));
    ACaptureRequest_free(copy);
    return request;
}

void check_camera(ACameraManager *manager, const std::string &id, const ACameraMetadata *facts) {
    Heard heard;
    ACameraDevice_StateCallbacks first_calls = device_calls(heard, on_first_disconnected);
    ACameraDevice *device = nullptr;
    add("open: " + number(ACameraManager_openCamera(manager, id.c_str(), &first_calls, &device)));
    if (device == nullptr) return;
    add(std::string("its ID the one asked ") + yes(id == ACameraDevice_getId(device)));
    ACaptureRequest *preview = check_request(device, heard);
    ACaptureRequest *still = nullptr;
    add("still request: " + number(ACameraDevice_createCaptureRequest(device, TEMPLATE_STILL_CAPTURE, &still)));
    if (preview == nullptr || still == nullptr) {
        ACameraDevice_close(device);
        return;
    }

    // A YUV and a JPEG reader as the session's outputs.
    int32_t width = 0, height = 0, jpeg_width = 0, jpeg_height = 0;
    add(std::string("sizes for YUV and JPEG: ") + yes(choose(facts, AIMAGE_FORMAT_YUV_420_888, &width, &height)) + " " +
        yes(choose(facts, AIMAGE_FORMAT_JPEG, &jpeg_width, &jpeg_height)));
    AImageReader *yuv = nullptr, *jpeg = nullptr;
    AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, 4, &yuv);
    AImageReader_new(jpeg_width, jpeg_height, AIMAGE_FORMAT_JPEG, 2, &jpeg);
    AImageReader_ImageListener yuv_listener{&heard, on_yuv}, jpeg_listener{&heard, on_jpeg};
    AImageReader_setImageListener(yuv, &yuv_listener);
    AImageReader_setImageListener(jpeg, &jpeg_listener);
    ANativeWindow *yuv_window = nullptr, *jpeg_window = nullptr;
    AImageReader_getWindow(yuv, &yuv_window);
    AImageReader_getWindow(jpeg, &jpeg_window);
    ACaptureSessionOutputContainer *container = nullptr;
    ACaptureSessionOutput *yuv_output = nullptr, *jpeg_output = nullptr;
    add("outputs: " + number(ACaptureSessionOutputContainer_create(&container)) + " " +
        number(ACaptureSessionOutput_create(yuv_window, &yuv_output)) + " " +
        number(ACaptureSessionOutput_create(jpeg_window, &jpeg_output)) + " " +
        number(ACaptureSessionOutputContainer_add(container, yuv_output)) + " " +
        number(ACaptureSessionOutputContainer_add(container, jpeg_output)));
    ACaptureSessionOutput *no_output = nullptr;
    add("an output of no window: " + number(ACaptureSessionOutput_create(nullptr, &no_output)));

    ACameraCaptureSession_stateCallbacks session_calls{&heard, on_closed, on_ready, on_active};
    ACameraCaptureSession *session = nullptr;
    add("session: " + number(ACameraDevice_createCaptureSession(device, container, &session_calls, &session)));
    if (session == nullptr) {
        ACameraDevice_close(device);
        return;
    }
    add(std::string("onReady within 5 s ") + yes(heard.wait(5, [&] { return heard.ready > 0; })));
    ACameraDevice *owner = nullptr;
    ACameraCaptureSession_getDevice(session, &owner);
    add(std::string("the session's device the one opened ") + yes(owner == device));

    // The repeating preview.
    ACameraCaptureSession_captureCallbacks calls{};
    calls.context = &heard;
    calls.onCaptureStarted = on_started;
    calls.onCaptureCompleted = on_completed;
    calls.onCaptureFailed = on_failed;
    calls.onCaptureSequenceCompleted = on_sequence_end;
    int repeating = -1;
    add("a request without a target: " +
        number(ACameraCaptureSession_capture(session, &calls, 1, &preview, &repeating)));
    ACameraOutputTarget *yuv_target = nullptr, *jpeg_target = nullptr;
    add("targets: " + number(ACameraOutputTarget_create(yuv_window, &yuv_target)) + " " +
        number(ACaptureRequest_addTarget(preview, yuv_target)) + " " +
        number(ACameraOutputTarget_create(jpeg_window, &jpeg_target)) + " " +
        number(ACaptureRequest_addTarget(still, jpeg_target)));
    add("repeating request: " +
        number(ACameraCaptureSession_setRepeatingRequest(session, &calls, 1, &preview, &repeating)) +
        ", a sequence ID " + yes(repeating >= 0));
    add(std::string("onActive within 5 s ") + yes(heard.wait(5, [&] { return heard.active > 0; })));
    add(std::string("5 results within 10 s ") + yes(heard.wait(10, [&] { return heard.completed >= 5; })));
    add(std::string("an image with a result's timestamp, which onCaptureStarted gave, within 5 s ") +
        yes(heard.wait(5, [&] {
            for (const auto &result : heard.results) {
                if (heard.images.count(result.first) != 0 && heard.started.count(result.first) != 0) return true;
            }
            return false;
        })));
    add(std::string("the request's user context in onCaptureCompleted ") +
        yes(heard.wait(1, [&] { return heard.context_of_request == &heard; })));

    // A still beside it.
    int sequence = -1;
    add("still: " + number(ACameraCaptureSession_capture(session, &calls, 1, &still, &sequence)) +
        ", another sequence ID " + yes(sequence >= 0 && sequence != repeating));
    add(std::string("its JPEG within 10 s ") + yes(heard.wait(10, [&] { return heard.jpegs > 0; })) +
        ", from FFD8 to FFD9 " + yes(heard.jpeg_marked) + ", " + heard.jpeg_facts);
    add(std::string("its sequence's end within 5 s ") +
        yes(heard.wait(5, [&] { return heard.sequences.count(sequence) != 0; })));

    // The V2 calls of API 33, looked up as an app for API 29 does.
    using CaptureV2 = camera_status_t (*)(ACameraCaptureSession *, ACameraCaptureSession_captureCallbacksV2 *, int,
                                          ACaptureRequest **, int *);
    void *library = dlopen("libcamera2ndk.so", RTLD_NOW);
    auto capture_v2 = library == nullptr
                          ? nullptr
                          : reinterpret_cast<CaptureV2>(dlsym(library, "ACameraCaptureSession_captureV2"));
    add(std::string("captureV2 there ") + yes(capture_v2 != nullptr));
    if (capture_v2 != nullptr) {
        ACameraCaptureSession_captureCallbacksV2 v2{};
        v2.context = &heard;
        v2.onCaptureStarted = on_started_v2;
        v2.onCaptureSequenceCompleted = on_sequence_end;
        int v2_sequence = -1;
        add("captureV2: " + number(capture_v2(session, &v2, 1, &preview, &v2_sequence)));
        add(std::string("its frame number the one its sequence ends with, within 5 s ") + yes(heard.wait(5, [&] {
                const auto end = heard.sequences.find(v2_sequence);
                return end != heard.sequences.end() && heard.v2_started.size() == 1 &&
                       heard.v2_started[0] == end->second;
            })));
    }

    // The stop: the repeating sequence ends and the session is ready again.
    int ready = 0;
    heard.note([&] { ready = heard.ready; });
    add("stopRepeating: " + number(ACameraCaptureSession_stopRepeating(session)));
    add(std::string("the repeating sequence's end within 5 s ") +
        yes(heard.wait(5, [&] { return heard.sequences.count(repeating) != 0; })));
    add(std::string("onReady again within 5 s ") + yes(heard.wait(5, [&] { return heard.ready > ready; })));
    heard.note([&] {
        add("device results " + number(heard.completed) + ", failed " + number(heard.failed) + ", images " +
            number(static_cast<long long>(heard.images.size())) + ", JPEG size " + number(jpeg_width) + "x" +
            number(jpeg_height));
    });

    // Another open of the camera takes it from this device.
    ACameraDevice_StateCallbacks second_calls = device_calls(heard, on_second_disconnected);
    ACameraDevice *second = nullptr;
    add("open again: " + number(ACameraManager_openCamera(manager, id.c_str(), &second_calls, &second)));
    add(std::string("the first device's onDisconnected within 5 s ") +
        yes(heard.wait(5, [&] { return heard.first_disconnected == 1; })));
    add("a request on the first device's session: " +
        number(ACameraCaptureSession_capture(session, &calls, 1, &preview, nullptr)));
    ACameraCaptureSession_close(session);
    add(std::string("the session's onClosed within 5 s ") +
        yes(heard.wait(5, [&] { return heard.sessions_closed == 1; })));
    add("closes: " + number(ACameraDevice_close(device)) + " " +
        (second != nullptr ? number(ACameraDevice_close(second)) : "none"));
    heard.note([&] {
        add("onError " + number(heard.first_errors) + ", the second device's onDisconnected " +
            number(heard.second_disconnected));
    });

    ACaptureRequest_removeTarget(preview, yuv_target);
    ACameraOutputTarget_free(yuv_target);
    ACameraOutputTarget_free(jpeg_target);
    ACaptureRequest_free(preview);
    ACaptureRequest_free(still);
    ACaptureSessionOutputContainer_remove(container, yuv_output);
    ACaptureSessionOutputContainer_free(container);
    ACaptureSessionOutput_free(yuv_output);
    ACaptureSessionOutput_free(jpeg_output);
    AImageReader_delete(yuv);
    AImageReader_delete(jpeg);
}

/// A camera with one YUV stream, its session and a preview request into it.
struct Stream {
    ACameraDevice *device = nullptr;
    ACameraCaptureSession *session = nullptr;
    ACaptureRequest *request = nullptr;
    AImageReader *reader = nullptr;
    ANativeWindow *window = nullptr;
    ACaptureSessionOutputContainer *container = nullptr;
    ACaptureSessionOutput *output = nullptr;
    ACameraOutputTarget *target = nullptr;
    AImageReader_ImageListener listener{};

    /// The statuses of the open, the request and the session.
    std::string open(ACameraManager *manager, const std::string &id, const ACameraMetadata *facts, Heard &heard,
                     ACameraDevice_StateCallbacks *calls, const ACameraCaptureSession_stateCallbacks *session_calls) {
        int32_t width = 0, height = 0;
        choose(facts, AIMAGE_FORMAT_YUV_420_888, &width, &height);
        AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, 4, &reader);
        listener = {&heard, on_yuv};
        AImageReader_setImageListener(reader, &listener);
        AImageReader_getWindow(reader, &window);
        ACaptureSessionOutputContainer_create(&container);
        ACaptureSessionOutput_create(window, &output);
        ACaptureSessionOutputContainer_add(container, output);
        ACameraOutputTarget_create(window, &target);
        std::string statuses = number(ACameraManager_openCamera(manager, id.c_str(), calls, &device));
        if (device == nullptr) return statuses;
        statuses += " " + number(ACameraDevice_createCaptureRequest(device, TEMPLATE_PREVIEW, &request));
        ACaptureRequest_addTarget(request, target);
        return statuses + " " + number(ACameraDevice_createCaptureSession(device, container, session_calls, &session));
    }

    ~Stream() {
        if (request != nullptr) ACaptureRequest_free(request);
        ACameraOutputTarget_free(target);
        ACaptureSessionOutputContainer_free(container);
        ACaptureSessionOutput_free(output);
        AImageReader_delete(reader);
    }
};

/// Callbacks without a function in them, and none at all: nothing is called, and the images come.
void check_no_callbacks(ACameraManager *manager, const std::string &id, const ACameraMetadata *facts) {
    Heard heard;
    ACameraDevice_StateCallbacks none{};
    ACameraCaptureSession_stateCallbacks no_state{};
    ACameraCaptureSession_captureCallbacks no_calls{};
    Stream stream;
    add("without a callback: open, request and session " + stream.open(manager, id, facts, heard, &none, &no_state));
    if (stream.session == nullptr) return;
    add("its captures: " +
        number(ACameraCaptureSession_capture(stream.session, &no_calls, 1, &stream.request, nullptr)) + " " +
        number(ACameraCaptureSession_capture(stream.session, nullptr, 1, &stream.request, nullptr)) +
        ", 2 images within 10 s " + yes(heard.wait(10, [&] { return heard.images.size() >= 2; })));
    ACameraDevice *second = nullptr;
    add("open again: " + number(ACameraManager_openCamera(manager, id.c_str(), &none, &second)));
    ACameraCaptureSession_close(stream.session);
    add("closes: " + number(ACameraDevice_close(stream.device)) + " " +
        (second != nullptr ? number(ACameraDevice_close(second)) : "none"));
}

/// What a result's callback needs to close its session.
struct Closing {
    Heard *heard;
    bool closed = false;
};

void on_completed_close(void *context, ACameraCaptureSession *session, ACaptureRequest *, const ACameraMetadata *) {
    Closing &closing = *static_cast<Closing *>(context);
    if (closing.closed) return;
    closing.closed = true;
    ACameraCaptureSession_close(session);
    closing.heard->note([&] { closing.heard->completed++; });
}

/// A session closed by its own result's callback, the next one on the same stream, and the device closed while that
/// one's captures are on their way.
void check_ends(ACameraManager *manager, const std::string &id, const ACameraMetadata *facts) {
    Heard heard;
    ACameraDevice_StateCallbacks calls = device_calls(heard, on_first_disconnected);
    ACameraCaptureSession_stateCallbacks session_calls{&heard, on_closed, on_ready, on_active};
    Stream stream;
    add("another open, request and session: " + stream.open(manager, id, facts, heard, &calls, &session_calls));
    if (stream.session == nullptr) return;
    Closing closing{&heard};
    ACameraCaptureSession_captureCallbacks closes{};
    closes.context = &closing;
    closes.onCaptureCompleted = on_completed_close;
    add("a repeating request whose first result closes the session: " +
        number(ACameraCaptureSession_setRepeatingRequest(stream.session, &closes, 1, &stream.request, nullptr)));
    add(std::string("closed there within 10 s ") + yes(heard.wait(10, [&] { return heard.completed == 1; })) +
        ", its onClosed within 5 s " + yes(heard.wait(5, [&] { return heard.sessions_closed == 1; })));
    stream.session = nullptr;
    add("the next session: " +
        number(ACameraDevice_createCaptureSession(stream.device, stream.container, &session_calls, &stream.session)));
    if (stream.session == nullptr) return;

    ACameraCaptureSession_captureCallbacks capture_calls{};
    capture_calls.context = &heard;
    capture_calls.onCaptureStarted = on_started;
    capture_calls.onCaptureCompleted = on_completed;
    capture_calls.onCaptureFailed = on_failed;
    std::string statuses;
    for (int at = 0; at < 5; at++) {
        statuses += " " + number(ACameraCaptureSession_capture(stream.session, &capture_calls, 1, &stream.request,
                                                               nullptr));
    }
    add("5 captures:" + statuses);
    add(std::string("one started within 5 s ") + yes(heard.wait(5, [&] { return !heard.started.empty(); })));
    add("the device's close with captures on their way: " + number(ACameraDevice_close(stream.device)));
    auto calls_heard = [&] {
        int count = 0;
        heard.note([&] { count = heard.completed + heard.failed + static_cast<int>(heard.started.size()); });
        return count;
    };
    const int before = calls_heard();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    add(std::string("no capture's callback after it ") + yes(calls_heard() == before));
    int sequence = 7;
    add("a request on its session: " +
        number(ACameraCaptureSession_capture(stream.session, &capture_calls, 1, &stream.request, &sequence)));
    ACameraCaptureSession_close(stream.session);
    add(std::string("the session's close after the device's: onClosed within 5 s ") +
        yes(heard.wait(5, [&] { return heard.sessions_closed == 2; })));
    heard.note([&] {
        add("onError " + number(heard.first_errors) + ", onDisconnected " + number(heard.first_disconnected));
        add("device captures before the close: started " + number(static_cast<long long>(heard.started.size())) +
            ", completed " + number(heard.completed - 1) + ", failed " + number(heard.failed));
    });
}

/// A thread of the app's own, which Java does not know, asks for the cameras and ends.
void *ask_and_end(void *out) {
    ACameraManager *manager = ACameraManager_create();
    ACameraIdList *ids = nullptr;
    const camera_status_t status = ACameraManager_getCameraIdList(manager, &ids);
    ACameraMetadata *facts = nullptr;
    const bool camera = ids != nullptr && ids->numCameras > 0;
    const camera_status_t read =
        camera ? ACameraManager_getCameraCharacteristics(manager, ids->cameraIds[0], &facts) : status;
    *static_cast<std::string *>(out) = number(status) + ", a camera " + yes(camera) + ", its characteristics " +
                                       number(read);
    if (facts != nullptr) ACameraMetadata_free(facts);
    if (ids != nullptr) ACameraManager_deleteCameraIdList(ids);
    ACameraManager_delete(manager);
    return nullptr;
}

void check_thread() {
    std::string said;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, ask_and_end, &said) != 0 || pthread_join(thread, nullptr) != 0) {
        said = "no thread";
    }
    add("a pthread's camera list: " + said);
}

/// The bytes of one value of an entry.
size_t size_of(uint8_t type) {
    switch (type) {
        case ACAMERA_TYPE_BYTE: return 1;
        case ACAMERA_TYPE_INT32:
        case ACAMERA_TYPE_FLOAT: return 4;
        default: return 8;
    }
}

/// The stream configurations of dynamic depth and HEIC, two lists that Android 15's emulator gives differently through
/// the two doors (Minato's camera has neither).
constexpr uint32_t kDynamicDepthStreams = 0x190006, kHeicStreams = 0x1C0000;

/// The tags whose entries differ between two cameras' characteristics, or that only one has, but for those two.
std::string differences(const ACameraMetadata *one, const ACameraMetadata *other) {
    std::set<uint32_t> all;
    for (const ACameraMetadata *metadata : {one, other}) {
        int32_t count = 0;
        const uint32_t *tags = nullptr;
        if (ACameraMetadata_getAllTags(metadata, &count, &tags) != ACAMERA_OK) return " unread";
        all.insert(tags, tags + count);
    }
    std::string out;
    for (const uint32_t tag : all) {
        if (tag == kDynamicDepthStreams || tag == kHeicStreams) continue;
        ACameraMetadata_const_entry left{}, right{};
        if (ACameraMetadata_getConstEntry(one, tag, &left) != ACAMERA_OK ||
            ACameraMetadata_getConstEntry(other, tag, &right) != ACAMERA_OK || left.type != right.type ||
            left.count != right.count ||
            (left.count != 0 && std::memcmp(left.data.u8, right.data.u8, left.count * size_of(left.type)) != 0)) {
            out += " " + number(tag);
        }
    }
    return out;
}

/// The camera IDs and characteristics that Java's CameraManager gave: the same through the NDK.
void check_java(JNIEnv *env, ACameraManager *manager, const ACameraIdList *ids, jobjectArray java_ids,
                jobjectArray java_characteristics) {
    // Of API 30, looked up as an app for API 29 does.
    using FromJava = ACameraMetadata *(*)(JNIEnv *, jobject);
    void *library = dlopen("libcamera2ndk.so", RTLD_NOW);
    auto from_java = library == nullptr
                         ? nullptr
                         : reinterpret_cast<FromJava>(dlsym(library, "ACameraMetadata_fromCameraMetadata"));
    if (from_java == nullptr) {
        add("no ACameraMetadata_fromCameraMetadata");
        return;
    }
    const int cameras = env->GetArrayLength(java_ids);
    bool same_ids = cameras == ids->numCameras;
    bool same_facts = same_ids;
    for (int at = 0; same_ids && at < cameras; at++) {
        auto id = static_cast<jstring>(env->GetObjectArrayElement(java_ids, at));
        const char *text = env->GetStringUTFChars(id, nullptr);
        same_ids = std::strcmp(text, ids->cameraIds[at]) == 0;
        env->ReleaseStringUTFChars(id, text);
        env->DeleteLocalRef(id);
        jobject characteristics = env->GetObjectArrayElement(java_characteristics, at);
        ACameraMetadata *java = from_java(env, characteristics);
        ACameraMetadata *own = nullptr;
        ACameraManager_getCameraCharacteristics(manager, ids->cameraIds[at], &own);
        const std::string different = java == nullptr || own == nullptr ? " unread" : differences(java, own);
        if (!different.empty()) {
            same_facts = false;
            add("device camera " + std::string(ids->cameraIds[at]) + "'s tags unlike Java's:" + different);
        }
        ACameraMetadata_free(java);
        ACameraMetadata_free(own);
        env->DeleteLocalRef(characteristics);
    }
    add(std::string("Java's camera IDs in Java's order ") + yes(same_ids) +
        ", each camera's characteristics Java's, tag by tag but for dynamic depth's and HEIC's streams " +
        yes(same_facts));
}

void check(JNIEnv *env, jobjectArray java_ids, jobjectArray java_characteristics, bool granted) {
    ACameraManager *manager = ACameraManager_create();
    add(std::string("a manager: ") + yes(manager != nullptr));
    ACameraIdList *ids = nullptr;
    add("the camera list: " + number(ACameraManager_getCameraIdList(manager, &ids)) + ", a camera " +
        yes(ids != nullptr && ids->numCameras > 0));
    add("a list into nothing: " + number(ACameraManager_getCameraIdList(manager, nullptr)));
    ACameraMetadata *unknown = nullptr;
    add("an unknown camera's characteristics: " +
        number(ACameraManager_getCameraCharacteristics(manager, "no-camera", &unknown)));
    Heard waiting;
    ACameraDevice_StateCallbacks none = device_calls(waiting, on_first_disconnected);
    ACameraDevice *no_device = nullptr;
    add("an unknown camera's open: " + number(ACameraManager_openCamera(manager, "no-camera", &none, &no_device)));
    add(std::string("no Java exception left ") + yes(!env->ExceptionCheck()));
    check_thread();
    if (ids == nullptr || ids->numCameras == 0) return;
    check_java(env, manager, ids, java_ids, java_characteristics);
    if (!granted) {
        add("a camera's open: " + number(ACameraManager_openCamera(manager, ids->cameraIds[0], &none, &no_device)) +
            ", no device " + yes(no_device == nullptr) + ", no Java exception left " + yes(!env->ExceptionCheck()));
        ACameraManager_deleteCameraIdList(ids);
        ACameraManager_delete(manager);
        return;
    }

    ACameraManager_AvailabilityCallbacks calls{&waiting, on_available, on_unavailable};
    add("availability callback: " + number(ACameraManager_registerAvailabilityCallback(manager, &calls)));
    add(std::string("each camera heard as available within 5 s ") + yes(waiting.wait(5, [&] {
            for (int at = 0; at < ids->numCameras; at++) {
                if (waiting.available.count(ids->cameraIds[at]) == 0) return false;
            }
            return true;
        })));
    std::string back;
    for (int at = 0; at < ids->numCameras && back.empty(); at++) {
        ACameraMetadata *facts = nullptr;
        if (ACameraManager_getCameraCharacteristics(manager, ids->cameraIds[at], &facts) != ACAMERA_OK) continue;
        if (first_i32(facts, ACAMERA_LENS_FACING, -1) == ACAMERA_LENS_FACING_BACK) back = ids->cameraIds[at];
        ACameraMetadata_free(facts);
    }
    add("device cameras " + number(ids->numCameras) + ", the back one " + back);
    ACameraManager_deleteCameraIdList(ids);
    add(std::string("a back camera: ") + yes(!back.empty()));
    if (!back.empty()) {
        ACameraMetadata *facts = check_metadata(manager, back);
        if (facts != nullptr) {
            check_camera(manager, back, facts);
            check_no_callbacks(manager, back, facts);
            check_ends(manager, back, facts);
            ACameraMetadata_free(facts);
        }
        add(std::string("the camera heard as unavailable once it was open ") +
            yes(waiting.wait(5, [&] { return waiting.gone.count(back) != 0; })) + ", available again within 5 s " +
            yes(waiting.wait(5, [&] { return waiting.available.count(back) != 0; })));
    }
    add("availability callback gone: " + number(ACameraManager_unregisterAvailabilityCallback(manager, &calls)));
    ACameraManager_delete(manager);
}

}  // namespace

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_github_kisame76_minato_test_camera2ndk_Camera2NdkApplication_check(JNIEnv *env, jclass, jobjectArray ids,
                                                                              jobjectArray characteristics,
                                                                              jboolean granted) {
    check(env, ids, characteristics, granted);
    jclass string = env->FindClass("java/lang/String");
    jobjectArray out = env->NewObjectArray(static_cast<jsize>(lines.size()), string, nullptr);
    for (size_t at = 0; at < lines.size(); at++) {
        jstring line = env->NewStringUTF(lines[at].c_str());
        env->SetObjectArrayElement(out, static_cast<jsize>(at), line);
        env->DeleteLocalRef(line);
    }
    return out;
}
