// aparcel_test's stand-in for the kernel's linux/types.h on the host, for bionic's linux/android/binder.h: the types
// that header names, at the sizes they have on arm64.
#pragma once

#include <stdint.h>

typedef uint8_t __u8;
typedef int32_t __s32;
typedef uint32_t __u32;
typedef int64_t __s64;
typedef uint64_t __u64;
typedef int __kernel_pid_t;
typedef unsigned int __kernel_uid32_t;
