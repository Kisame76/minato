// libandroid_runtime.so's registration (ADR-0039 decision 10, b3.3), which app_process calls on the main thread right
// after JNI_CreateJavaVM, where AOSP's AndroidRuntime::start calls its private startReg; and the argument block that
// AOSP's AppRuntime is made with, for AndroidRuntime::setArgv0.
#pragma once

#include <jni.h>
#include <stddef.h>

namespace android {

// Records the VM for AndroidRuntime::getJavaVM and getJNIEnv, then registers the natives of framework.jar's classes
// in gRegJNI's order. 0, or -1 when a registration fails.
int register_framework_natives(JNIEnv *env);

// app_process's argument block, from argv[0] to the last argument's NUL, as app_main.cpp makes its AppRuntime with it
// (mArgBlockStart, computeArgBlockSize): the memory /proc/self/cmdline reads.
void register_argument_block(char *start, size_t length);

// AndroidRuntime::setArgv0 at the tag, which Process.setArgV0 calls: with set_proc_name, the calling thread's name
// from the name's last 15 characters (TASK_COMM_LEN); then the block cleared and given the name, cut to the block's
// length, and bionic's progname pointed at it. Without a registered block only the thread's name changes.
void set_argv0(const char *name, bool set_proc_name);

}  // namespace android
