// Ours in place of AOSP's DngCreator natives in core/jni, whose TIFF writer is frameworks/av's libimg_utils: no camera
// of Minato's offers RAW (ADR-0073), so there is no picture that a DNG file could be written from. The class itself is
// AOSP's: it is made and takes its settings as on any phone, and writeImage refuses every image that is not
// RAW_SENSOR in Java. The two natives that would write an app's own bytes answer as AOSP's do for a camera whose
// characteristics have no colour filter arrangement: IllegalArgumentException, nothing written.
#define LOG_TAG "DngCreator_JNI"

#include <jni.h>
#include <nativehelper/JNIHelp.h>

#include "core_jni_helpers.h"

namespace android {
namespace {

constexpr const char *kClassName = "android/hardware/camera2/DngCreator";

void refuse(JNIEnv *env) {
    jniThrowException(env, "java/lang/IllegalArgumentException",
                      "Missing metadata fields for tag CFAPattern (828e)");
}

void DngCreator_nativeClassInit(JNIEnv *, jclass) {}
void DngCreator_init(JNIEnv *, jobject, jobject, jobject, jstring) {}
void DngCreator_destroy(JNIEnv *, jobject) {}
void DngCreator_nativeSetOrientation(JNIEnv *, jobject, jint) {}
void DngCreator_nativeSetDescription(JNIEnv *, jobject, jstring) {}
void DngCreator_nativeSetGpsTags(JNIEnv *, jobject, jintArray, jstring, jintArray, jstring, jstring, jintArray) {}
void DngCreator_nativeSetThumbnail(JNIEnv *, jobject, jobject, jint, jint) {}

void DngCreator_nativeWriteImage(JNIEnv *env, jobject, jobject, jint, jint, jobject, jint, jint, jlong, jboolean) {
    refuse(env);
}

void DngCreator_nativeWriteInputStream(JNIEnv *env, jobject, jobject, jobject, jint, jint, jlong) { refuse(env); }

const JNINativeMethod gNatives[] = {
        {"nativeClassInit", "()V", (void *)DngCreator_nativeClassInit},
        {"nativeInit",
         "(Landroid/hardware/camera2/impl/CameraMetadataNative;"
         "Landroid/hardware/camera2/impl/CameraMetadataNative;Ljava/lang/String;)V",
         (void *)DngCreator_init},
        {"nativeDestroy", "()V", (void *)DngCreator_destroy},
        {"nativeSetOrientation", "(I)V", (void *)DngCreator_nativeSetOrientation},
        {"nativeSetDescription", "(Ljava/lang/String;)V", (void *)DngCreator_nativeSetDescription},
        {"nativeSetGpsTags", "([ILjava/lang/String;[ILjava/lang/String;Ljava/lang/String;[I)V",
         (void *)DngCreator_nativeSetGpsTags},
        {"nativeSetThumbnail", "(Ljava/nio/ByteBuffer;II)V", (void *)DngCreator_nativeSetThumbnail},
        {"nativeWriteImage", "(Ljava/io/OutputStream;IILjava/nio/ByteBuffer;IIJZ)V",
         (void *)DngCreator_nativeWriteImage},
        {"nativeWriteInputStream", "(Ljava/io/OutputStream;Ljava/io/InputStream;IIJ)V",
         (void *)DngCreator_nativeWriteInputStream},
};

}  // namespace

int register_android_hardware_camera2_DngCreator(JNIEnv *env) {
    return RegisterMethodsOrDie(env, kClassName, gNatives, NELEM(gNatives));
}

}  // namespace android
