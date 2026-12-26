// hidden-api-test's JNI lookup (HiddenApiApplication.lookUp): a method looked up on an object's own class, as NDK code
// does with a Context or PackageManager it was given. ART checks the hidden API flags of the method it resolves there
// (FindMethodJNI), so a denied override of an SDK method makes the lookup fail even though the SDK method above is
// public.
#include <jni.h>

JNIEXPORT jthrowable JNICALL Java_io_github_kisame76_minato_test_hiddenapi_HiddenApiApplication_lookUp(
    JNIEnv *env, jclass clazz, jobject object, jstring name, jstring signature) {
    (void)clazz;
    const char *method = (*env)->GetStringUTFChars(env, name, NULL);
    const char *type = (*env)->GetStringUTFChars(env, signature, NULL);
    jmethodID found = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, object), method, type);
    (*env)->ReleaseStringUTFChars(env, signature, type);
    (*env)->ReleaseStringUTFChars(env, name, method);
    if (found != NULL) return NULL;
    jthrowable thrown = (*env)->ExceptionOccurred(env);
    (*env)->ExceptionClear(env);
    return thrown;
}
