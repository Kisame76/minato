// Ours in place of AOSP's core/jni/android_util_Process.cpp, for its thread priorities only (the Unity test APK probe's blocker
// 7): android.os.Process's setThreadPriority, both forms, and getThreadPriority as the tag's, over the runtime's
// setpriority and getpriority, which keep a nice value per thread (ADR-0033 decision 8, changed 2026-10-08). Their
// exceptions are the tag's signalExceptionForPriorityError and signalExceptionForError, with the same messages. A set
// goes as libutils' androidSetThreadPriority at the tag does (Threads.cpp): nothing when getpriority already gives the
// value, no task profiles; GUARD_THREAD_PRIORITY is 0 at the tag. setArgV0Native names the process as the tag's
// android_os_Process_setArgV0 (AndroidRuntime::setArgv0 with setProcName). getElapsedCpuTime, getUidForName and
// getGidForName are the tag's: the process clock and bionic's getpwnam and getgrnam, which know Android's ids. The rest
// of AOSP's file (process groups, cgroups, /proc's readers) has no counterpart on Minato yet.
#include <errno.h>
#include <grp.h>
#include <jni.h>
#include <pwd.h>
#include <stdlib.h>
#include <nativehelper/JNIHelp.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <string>

#include "core_jni_helpers.h"
#include "register_framework_natives.h"

namespace android {
namespace {

void SignalExceptionForError(JNIEnv *env, int err, int tid) {
    switch (err) {
        case EINVAL:
            jniThrowExceptionFmt(env, "java/lang/IllegalArgumentException", "Invalid argument: %d", tid);
            break;
        case ESRCH:
            jniThrowExceptionFmt(env, "java/lang/IllegalArgumentException", "Given thread %d does not exist", tid);
            break;
        case EPERM:
            jniThrowExceptionFmt(env, "java/lang/SecurityException", "No permission to modify given thread %d", tid);
            break;
        default:
            jniThrowException(env, "java/lang/RuntimeException", "Unknown error");
            break;
    }
}

void SignalExceptionForPriorityError(JNIEnv *env, int err, int tid) {
    if (err == EACCES) {
        jniThrowExceptionFmt(env, "java/lang/SecurityException", "No permission to set the priority of %d", tid);
    } else {
        SignalExceptionForError(env, err, tid);
    }
}

void SetThreadPriority(JNIEnv *env, jclass, jint tid, jint priority) {
    // A thread that already has the value stays as it is, which for an unknown thread is getpriority's -1.
    if (getpriority(PRIO_PROCESS, tid) == priority) {
        return;
    }
    if (setpriority(PRIO_PROCESS, tid, priority) < 0) {
        SignalExceptionForPriorityError(env, errno, tid);
    }
}

void SetCallingThreadPriority(JNIEnv *env, jclass clazz, jint priority) {
    SetThreadPriority(env, clazz, gettid(), priority);
}

jint GetThreadPriority(JNIEnv *env, jclass, jint tid) {
    errno = 0;
    jint priority = getpriority(PRIO_PROCESS, tid);
    if (errno != 0) {
        SignalExceptionForPriorityError(env, errno, tid);
    }
    return priority;
}

// The tag's android_os_Process_setArgV0: NullPointerException for null, nothing for "". The tag converts the UTF-16
// to UTF-8 with String8; GetStringUTFChars' modified UTF-8 differs only for NUL and characters outside the BMP.
void SetArgV0(JNIEnv *env, jclass, jstring name) {
    if (name == nullptr) {
        jniThrowNullPointerException(env, nullptr);
        return;
    }
    const char *utf = env->GetStringUTFChars(name, nullptr);
    if (utf == nullptr) {
        return;  // OutOfMemoryError is pending
    }
    const std::string text(utf);
    env->ReleaseStringUTFChars(name, utf);
    if (!text.empty()) {
        set_argv0(text.c_str(), true);
    }
}

// The tag's android_os_Process_getElapsedCpuTime: the process's CPU time in milliseconds, 0 if the clock fails.
jlong GetElapsedCpuTime(JNIEnv *, jclass) {
    struct timespec ts {};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return static_cast<jlong>(ts.tv_sec) * 1000 + static_cast<jlong>(ts.tv_nsec) / 1000000;
}

// The name as the tag's reads it: NullPointerException for null (with false), its UTF-8 otherwise.
bool NameOf(JNIEnv *env, jstring name, std::string *out) {
    if (name == nullptr) {
        jniThrowNullPointerException(env, nullptr);
        return false;
    }
    const char *utf = env->GetStringUTFChars(name, nullptr);
    if (utf == nullptr) {
        return false;  // OutOfMemoryError is pending
    }
    out->assign(utf);
    env->ReleaseStringUTFChars(name, utf);
    return true;
}

bool AllDigits(const std::string &text) {
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

// The tag's android_os_Process_getUidForName: digits as a number, a name through getpwnam, -1 for none or "".
jint GetUidForName(JNIEnv *env, jclass, jstring name) {
    std::string text;
    if (!NameOf(env, name, &text) || text.empty()) {
        return -1;
    }
    if (AllDigits(text)) {
        return atoi(text.c_str());
    }
    struct passwd *pwd = getpwnam(text.c_str());
    return pwd == nullptr ? -1 : static_cast<jint>(pwd->pw_uid);
}

// The tag's android_os_Process_getGidForName: as getUidForName, through getgrnam.
jint GetGidForName(JNIEnv *env, jclass, jstring name) {
    std::string text;
    if (!NameOf(env, name, &text) || text.empty()) {
        return -1;
    }
    if (AllDigits(text)) {
        return atoi(text.c_str());
    }
    struct group *grp = getgrnam(text.c_str());
    return grp == nullptr ? -1 : static_cast<jint>(grp->gr_gid);
}

const JNINativeMethod gProcessMethods[] = {
        {"setThreadPriority", "(II)V", reinterpret_cast<void *>(SetThreadPriority)},
        {"setThreadPriority", "(I)V", reinterpret_cast<void *>(SetCallingThreadPriority)},
        {"getThreadPriority", "(I)I", reinterpret_cast<void *>(GetThreadPriority)},
        {"setArgV0Native", "(Ljava/lang/String;)V", reinterpret_cast<void *>(SetArgV0)},
        {"getElapsedCpuTime", "()J", reinterpret_cast<void *>(GetElapsedCpuTime)},
        {"getUidForName", "(Ljava/lang/String;)I", reinterpret_cast<void *>(GetUidForName)},
        {"getGidForName", "(Ljava/lang/String;)I", reinterpret_cast<void *>(GetGidForName)},
};

}  // namespace

int register_android_os_Process(JNIEnv *env) {
    return RegisterMethodsOrDie(env, "android/os/Process", gProcessMethods, NELEM(gProcessMethods));
}

}  // namespace android
