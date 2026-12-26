// aparcel_test's stand-in for the kernel's linux/ioctl.h on the host, for bionic's linux/android/binder.h: its enums
// of commands take these macros, which the parcel never uses (the encoding is asm-generic's).
#pragma once

#define _IOC(dir, type, nr, size) \
    ((unsigned int)(((dir) << 30) | ((type) << 8) | (nr) | ((unsigned int)(size) << 16)))
#define _IO(type, nr) _IOC(0U, (type), (nr), 0)
#define _IOW(type, nr, size) _IOC(1U, (type), (nr), sizeof(size))
#define _IOR(type, nr, size) _IOC(2U, (type), (nr), sizeof(size))
#define _IOWR(type, nr, size) _IOC(3U, (type), (nr), sizeof(size))
