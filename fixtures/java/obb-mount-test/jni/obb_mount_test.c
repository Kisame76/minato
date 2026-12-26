// obb-mount-test's NDK half: libandroid's AStorageManager functions on the OBB files ObbMountApplication wrote, one
// line each, which it logs. A mount's callback is waited for with a deadline, and each line says the state it heard,
// for which path and on which thread; the calls Android answers without a callback share one wait at the end. No
// line names an address, a path or anything else of one device, so that Android 15's log and Minato's compare.
#include <android/storage_manager.h>
#include <errno.h>
#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { kMaxLines = 24, kLineSize = 256 };

static char lines[kMaxLines][kLineSize];
static int count;

static void add(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void add(const char *format, ...) {
    if (count == kMaxLines) return;
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(lines[count++], kLineSize, format, arguments);
    va_end(arguments);
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

// What one callback heard: how often, the last state, whether for the call's path and on the caller's thread. Each
// lives as long as the library, so that a late callback still finds it.
struct Heard {
    char path[512];
    pthread_t caller;
    int calls;
    int32_t state;
    int same_path;
    int same_thread;
};

static void heard(const char *filename, const int32_t state, void *data) {
    struct Heard *what = data;
    pthread_mutex_lock(&lock);
    ++what->calls;
    what->state = state;
    what->same_path = filename != NULL && strcmp(filename, what->path) == 0;
    what->same_thread = pthread_equal(pthread_self(), what->caller);
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}

static const char *state_name(int32_t state) {
    switch (state) {
        case AOBB_STATE_MOUNTED: return "MOUNTED";
        case AOBB_STATE_UNMOUNTED: return "UNMOUNTED";
        case AOBB_STATE_ERROR_INTERNAL: return "ERROR_INTERNAL";
        case AOBB_STATE_ERROR_COULD_NOT_MOUNT: return "ERROR_COULD_NOT_MOUNT";
        case AOBB_STATE_ERROR_COULD_NOT_UNMOUNT: return "ERROR_COULD_NOT_UNMOUNT";
        case AOBB_STATE_ERROR_NOT_MOUNTED: return "ERROR_NOT_MOUNTED";
        case AOBB_STATE_ERROR_ALREADY_MOUNTED: return "ERROR_ALREADY_MOUNTED";
        case AOBB_STATE_ERROR_PERMISSION_DENIED: return "ERROR_PERMISSION_DENIED";
        default: return "another state";
    }
}

// Waits up to `millis` for a first call of `what`; 1 if it came.
static int wait_for(struct Heard *what, long millis) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += millis / 1000;
    deadline.tv_nsec += (millis % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&lock);
    int result = 0;
    while (what->calls == 0 && result != ETIMEDOUT) result = pthread_cond_timedwait(&changed, &lock, &deadline);
    const int came = what->calls > 0;
    pthread_mutex_unlock(&lock);
    return came;
}

static struct Heard mine, theirs, quiet;

static void expect(struct Heard *what, const char *path) {
    pthread_mutex_lock(&lock);
    snprintf(what->path, sizeof what->path, "%s", path);
    what->caller = pthread_self();
    what->calls = 0;
    pthread_mutex_unlock(&lock);
}

static void mount_and_wait(AStorageManager *manager, const char *name, struct Heard *what, const char *path) {
    expect(what, path);
    AStorageManager_mountObb(manager, path, NULL, heard, what);
    if (wait_for(what, 5000)) {
        pthread_mutex_lock(&lock);
        add("AStorageManager_mountObb, %s: heard %s (%d) for %s, on %s", name, state_name(what->state), what->state,
            what->same_path ? "its path" : "another path", what->same_thread ? "the calling thread" : "another thread");
        pthread_mutex_unlock(&lock);
    } else {
        add("AStorageManager_mountObb, %s: nothing within 5000 ms", name);
    }
}

static const char *text(jstring string, JNIEnv *env) {
    return (*env)->GetStringUTFChars(env, string, NULL);
}

JNIEXPORT jobjectArray JNICALL Java_io_github_kisame76_minato_test_obbmount_ObbMountApplication_check(
    JNIEnv *env, jclass clazz, jstring own_string, jstring other_string, jstring plain_string, jstring missing_string) {
    (void)clazz;
    count = 0;
    const char *own = text(own_string, env), *other = text(other_string, env);
    const char *plain = text(plain_string, env), *missing = text(missing_string, env);
    AStorageManager *manager = AStorageManager_new();
    add("AStorageManager_new: %s", manager != NULL ? "a manager" : "NULL");
    if (manager != NULL) {
        mount_and_wait(manager, "own package", &mine, own);
        mount_and_wait(manager, "another package", &theirs, other);
        expect(&quiet, own);
        AStorageManager_mountObb(manager, own, "secret", heard, &quiet);
        AStorageManager_mountObb(manager, plain, NULL, heard, &quiet);
        AStorageManager_mountObb(manager, missing, NULL, heard, &quiet);
        AStorageManager_unmountObb(manager, own, 0, heard, &quiet);
        add("AStorageManager_isObbMounted: %d", AStorageManager_isObbMounted(manager, own));
        const char *mounted = AStorageManager_getMountedObbPath(manager, own);
        add("AStorageManager_getMountedObbPath: %s",
            mounted == NULL ? "NULL" : mounted[0] == '\0' ? "an empty string" : "a path");
        struct timespec pause = {2, 0};
        nanosleep(&pause, NULL);
        pthread_mutex_lock(&lock);
        add("with a key, no footer, a missing file and an unmount: %d callbacks within 2000 ms", quiet.calls);
        add("the two mounts' callbacks: %d and %d calls", mine.calls, theirs.calls);
        pthread_mutex_unlock(&lock);
        AStorageManager_delete(manager);
    }
    (*env)->ReleaseStringUTFChars(env, own_string, own);
    (*env)->ReleaseStringUTFChars(env, other_string, other);
    (*env)->ReleaseStringUTFChars(env, plain_string, plain);
    (*env)->ReleaseStringUTFChars(env, missing_string, missing);

    jclass string = (*env)->FindClass(env, "java/lang/String");
    jobjectArray result = (*env)->NewObjectArray(env, count, string, NULL);
    for (int i = 0; i < count && result != NULL; ++i) {
        jstring line = (*env)->NewStringUTF(env, lines[i]);
        (*env)->SetObjectArrayElement(env, result, i, line);
        (*env)->DeleteLocalRef(env, line);
    }
    return result;
}
