// A MediaRecorder's recording on the legacy Camera's side (android_hardware_Camera.cpp), what StagefrightRecorder's
// CameraSource does over cameraservice: the camera is set up at the recorder's start, its frames go into the encoder's
// window beside the preview, and the preview goes on alone after the recording's end.
#pragma once

#include <jni.h>

#include <cstdint>

struct ANativeWindow;

namespace android::camera_recording {

/// Whether `camera` is an open android.hardware.Camera; false with the RuntimeException of a released one.
bool usable(JNIEnv *env, jobject camera);

/// The camera for pictures of `width` x `height` at `rate` a second: `camera`, which its app has unlocked, or for null
/// camera 0, opened for the recorder. Its parameters take the video size and the frame rate, `preview` (null: the
/// window it has) becomes its preview's window. The recording's number, 1 or more, or 0: the camera is not unlocked or
/// does not open, or lacks the size or the rate; it stays unlocked then, as after CameraSource's failure.
int64_t prepare(JNIEnv *env, jobject camera, int32_t width, int32_t height, int32_t rate, ANativeWindow *preview);

/// The frames into `video` (its own reference) from now on; the app has its camera again. False when the camera refuses
/// it, without a preview window or while it takes a picture; end the recording then too.
bool start(int64_t recording, ANativeWindow *video);

/// The recording's end: the preview goes on without it if it still ran, and the recorder's own camera closes. Nothing
/// for a recording whose camera was released, and for 0.
void end(JNIEnv *env, int64_t recording);

}  // namespace android::camera_recording
