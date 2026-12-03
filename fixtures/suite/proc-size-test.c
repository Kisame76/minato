// The sizes the kernel hands out for the /proc and /sys files the runtime writes (proc.cpp, sys_cpu.cpp), printed the
// same way on Android and on Minato: fstat, fstatat(fd, "", AT_EMPTY_PATH) and stat by path give st_size, st_blocks and
// st_blksize, and lseek(fd, 0, SEEK_END), SEEK_DATA and SEEK_HOLE give an offset or an error. procfs reports size 0
// for its files and seeks a seq_file only from the start or the position; sysfs reports a page for an attribute. An
// app that sizes a buffer by /proc/self/maps' st_size takes another branch where the size is the content's.
// The expected file is the AVD's output with one change: its /sys lines give 16384, where the AVD prints 4096. kernfs
// sizes an attribute by the kernel's PAGE_SIZE (also its block size), the AVD runs a 4 KiB kernel, and the runtime
// presents a 16 KiB one (AT_PAGESZ, ADR-0007). So tools/android-reference.sh shows those eight lines as differing.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *error_name(int error) {
    switch (error) {
        case EINVAL: return "EINVAL";
        case ENXIO: return "ENXIO";
        case ESPIPE: return "ESPIPE";
        case ENOENT: return "ENOENT";
        case EBADF: return "EBADF";
        case EACCES: return "EACCES";
        default: return "errno";
    }
}

static void sizes(const char *name, int ok, const struct stat *status) {
    if (!ok) {
        printf(" %s=%s", name, error_name(errno));
        return;
    }
    printf(" %s=%lld/%lld/%ld", name, (long long)status->st_size, (long long)status->st_blocks,
           (long)status->st_blksize);
}

static void seek(const char *name, int fd, int whence) {
    const off_t at = lseek(fd, 0, whence);
    if (at < 0) printf(" %s=%s", name, error_name(errno));
    else printf(" %s=%lld", name, (long long)at);
}

static void probe(const char *path, int directory) {
    printf("%s:", path);
    const int fd = open(path, O_RDONLY | O_CLOEXEC | (directory ? O_DIRECTORY : 0));
    if (fd < 0) {
        printf(" open=%s\n", error_name(errno));
        return;
    }
    struct stat status;
    sizes("fstat", fstat(fd, &status) == 0, &status);
    sizes("empty", fstatat(fd, "", &status, AT_EMPTY_PATH) == 0, &status);
    sizes("stat", stat(path, &status) == 0, &status);
    if (!directory) {
        seek("end", fd, SEEK_END);
        seek("data", fd, SEEK_DATA);
        seek("hole", fd, SEEK_HOLE);
        // The content is still there from the start, whatever the seeks did.
        char first = 0;
        const off_t start = lseek(fd, 0, SEEK_SET);
        printf(" read=%s", start == 0 && read(fd, &first, 1) == 1 ? "ok" : "none");
    }
    close(fd);
    printf("\n");
}

int main(void) {
    static const char *const proc[] = {"/proc/self/maps",    "/proc/self/smaps", "/proc/self/stat",
                                       "/proc/self/cmdline", "/proc/self/status", "/proc/meminfo",
                                       "/proc/cpuinfo"};
    for (size_t i = 0; i < sizeof proc / sizeof proc[0]; ++i) probe(proc[i], 0);
    static const char *const sys[] = {"/sys/devices/system/cpu/possible",
                                      "/sys/devices/system/cpu/present",
                                      "/sys/devices/system/cpu/online",
                                      "/sys/devices/system/cpu/offline",
                                      "/sys/devices/system/cpu/kernel_max",
                                      "/sys/devices/system/cpu/cpu0/cpu_capacity",
                                      "/sys/devices/system/cpu/cpu0/topology/core_id"};
    for (size_t i = 0; i < sizeof sys / sizeof sys[0]; ++i) probe(sys[i], 0);
    probe("/sys/devices/system/cpu", 1);
    return 0;
}
