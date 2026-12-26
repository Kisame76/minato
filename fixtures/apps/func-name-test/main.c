// func-name-test (ADR-0069 step 4a): a NativeActivity without Java code whose manifest names its entry,
// func_name_test_onCreate, in android.app.func_name. The library has Android's default entry too,
// ANativeActivity_onCreate, which logs that it was called: a host that ignores the meta-data starts that one, and the
// log differs from Android's. The activity logs its lifecycle, finishes itself in onResume and logs "done" in
// onDestroy. It sets no window or focus callbacks: whether the window comes before the finish is a race on Android
// too, and a log line of it would make two runs differ.
#include <android/log.h>
#include <android/native_activity.h>
#include <stddef.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "func-name-test", __VA_ARGS__)

static void on_start(ANativeActivity *activity) {
    (void)activity;
    LOG("onStart");
}

static void on_resume(ANativeActivity *activity) {
    LOG("onResume: finish");
    ANativeActivity_finish(activity);
}

static void on_pause(ANativeActivity *activity) {
    (void)activity;
    LOG("onPause");
}

static void on_stop(ANativeActivity *activity) {
    (void)activity;
    LOG("onStop");
}

static void on_destroy(ANativeActivity *activity) {
    (void)activity;
    LOG("onDestroy");
    LOG("done");
}

// The lifecycle callbacks, after the line of the entry that NativeActivity called.
static void start(ANativeActivity *activity, const char *entry, size_t size) {
    LOG("%s: sdkVersion %d, saved state %zu bytes", entry, (int)activity->sdkVersion, size);
    activity->callbacks->onStart = on_start;
    activity->callbacks->onResume = on_resume;
    activity->callbacks->onPause = on_pause;
    activity->callbacks->onStop = on_stop;
    activity->callbacks->onDestroy = on_destroy;
}

// The entry that the manifest names.
__attribute__((visibility("default"))) void func_name_test_onCreate(ANativeActivity *activity, void *state,
                                                                    size_t size) {
    (void)state;
    start(activity, "func_name_test_onCreate", size);
}

// Android's default entry, which the manifest does not name: NativeActivity must not call it.
__attribute__((visibility("default"))) void ANativeActivity_onCreate(ANativeActivity *activity, void *state,
                                                                     size_t size) {
    (void)state;
    LOG("ANativeActivity_onCreate called, though android.app.func_name names func_name_test_onCreate");
    start(activity, "ANativeActivity_onCreate", size);
}
