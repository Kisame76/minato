// libreserve-test: the JNI half of reserve-test (fixtures/java/reserve-test). It reserves address space the way two
// engines of Android apps do at their start, beside ART's running heap, and touches what they then use of it:
//   Dart (every release Flutter app; compressed pointers on Android arm64): its heap's cage, VirtualMemory::Reserve of
//   4 GiB at a 4 GiB boundary, one PROT_NONE MAP_NORESERVE mapping of 8 GiB less a page, its head and tail then
//   unmapped (runtime/vm/virtual_memory_posix.cc, GenericMapAligned); a 2 MiB heap page committed at each end of the
//   cage with a MAP_FIXED read-write mapping and named, then decommitted with a MAP_FIXED PROT_NONE MAP_NORESERVE one.
//   Dart ends the process when that mmap fails with any errno but ENOMEM.
//   Hermes (React Native's engine; its contiguous heap on Android): ContiguousVAStorageProvider of 3 GiB + 16 MiB at
//   a 4 MiB boundary, with a random address hint below 0x3800000000, one PROT_NONE MAP_NORESERVE mapping of that plus
//   4 MiB less a page, trimmed the same way (lib/VM/StorageProvider.cpp, lib/Support/OSCompatPosix.cpp); its first
//   and last 4 MiB segment committed and named, the last uncommitted again. One per runtime: an app with a second
//   runtime (worklets) makes a second one, and both stay while the runtimes live.
// Each function answers one line for Main to print; the reservations stay until Main.release.
#include <errno.h>
#include <jni.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

static const uintptr_t mib = (uintptr_t)1 << 20, gib = (uintptr_t)1 << 30;

/// What stays mapped until Main.release: Dart's cage and Hermes' heaps.
static struct {
    uintptr_t start, size;
} kept[3];
static int kept_count;

static uintptr_t round_up(uintptr_t value, uintptr_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

static const char *errno_name(int error) {
    switch (error) {
    case ENOMEM: return "ENOMEM";
    case EINVAL: return "EINVAL";
    case EACCES: return "EACCES";
    case EPERM: return "EPERM";
    default: return "another errno";
    }
}

static jstring answer(JNIEnv *env, const char *format, ...) __attribute__((format(printf, 2, 3)));
static jstring answer(JNIEnv *env, const char *format, ...) {
    char line[200];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    return (*env)->NewStringUTF(env, line);
}

/// GenericMapAligned and Hermes' vm_mmap_aligned: `size` at an `alignment` boundary out of one larger reservation, its
/// head and tail unmapped. 0 with errno when the mapping or an unmap fails.
static uintptr_t reserve_aligned(void *hint, uintptr_t size, uintptr_t alignment) {
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    const uintptr_t allocated = size + alignment - page;
    void *const raw = mmap(hint, allocated, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return 0;
    const uintptr_t base = (uintptr_t)raw, aligned = round_up(base, alignment);
    if (aligned > base && munmap(raw, aligned - base) != 0) return 0;
    if (base + allocated > aligned + size && munmap((void *)(aligned + size), base + allocated - aligned - size) != 0) {
        return 0;
    }
    return aligned;
}

/// Commit as both engines do: a fixed read-write mapping over the reservation, named (which may fail: neither checks),
/// then a byte written at each end and read back. 0 when it holds.
static int commit(uintptr_t address, uintptr_t size, const char *name) {
    void *const at = (void *)address;
    if (mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != at) return -1;
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, address, size, name);
    volatile unsigned char *const bytes = at;
    bytes[0] = 0x5a;
    bytes[size - 1] = 0xa5;
    return bytes[0] == 0x5a && bytes[size - 1] == 0xa5 ? 0 : -1;
}

/// Decommit as both engines do: a fixed PROT_NONE MAP_NORESERVE mapping over the committed part.
static int decommit(uintptr_t address, uintptr_t size) {
    void *const at = (void *)address;
    return mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == at ? 0 : -1;
}

JNIEXPORT jstring JNICALL Java_Main_dart(JNIEnv *env, jclass main) {
    (void)main;
    const uintptr_t size = 4 * gib, heap_page = 2 * mib;
    errno = 0;
    const uintptr_t cage = reserve_aligned(NULL, size, 4 * gib);
    if (cage == 0) return answer(env, "reserving 8 GiB less a page failed: %s", errno_name(errno));
    kept[kept_count].start = cage;
    kept[kept_count++].size = size;
    if (cage % (4 * gib) != 0) return answer(env, "the cage is not at a 4 GiB boundary");
    if (commit(cage, heap_page, "dart-heap") != 0 || commit(cage + size - heap_page, heap_page, "dart-heap") != 0) {
        return answer(env, "committing a heap page failed: %s", errno_name(errno));
    }
    if (decommit(cage, heap_page) != 0 || decommit(cage + size - heap_page, heap_page) != 0) {
        return answer(env, "decommitting a heap page failed: %s", errno_name(errno));
    }
    return answer(env, "4 GiB at a 4 GiB boundary, a 2 MiB page at each end written and decommitted");
}

JNIEXPORT jstring JNICALL Java_Main_hermes(JNIEnv *env, jclass main) {
    (void)main;
    const uintptr_t segment = 4 * mib, size = 3 * gib + 4 * segment;
    // getMmapHint: two random 32-bit halves, masked to 39 bits' worth and rounded up to a segment.
    const uintptr_t random = ((uintptr_t)arc4random() << 32) | arc4random();
    void *const hint = (void *)round_up(random & 0x37ffffffffu, segment);
    errno = 0;
    const uintptr_t heap = reserve_aligned(hint, size, segment);
    if (heap == 0) return answer(env, "reserving 3 GiB + 20 MiB less a page failed: %s", errno_name(errno));
    kept[kept_count].start = heap;
    kept[kept_count++].size = size;
    if (heap % segment != 0) return answer(env, "the heap is not at a 4 MiB boundary");
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, heap, size, "hermes-free-heap");
    if (commit(heap, segment, "hermes-runtime") != 0 || commit(heap + size - segment, segment, "hermes-heap") != 0) {
        return answer(env, "committing a segment failed: %s", errno_name(errno));
    }
    if (decommit(heap + size - segment, segment) != 0) {
        return answer(env, "uncommitting a segment failed: %s", errno_name(errno));
    }
    return answer(env, "3 GiB + 16 MiB at a 4 MiB boundary, its first and last segment written, the last uncommitted");
}

/// Unmaps what the others kept: how many reservations that were.
JNIEXPORT jint JNICALL Java_Main_release(JNIEnv *env, jclass main) {
    (void)env;
    (void)main;
    jint released = 0;
    for (int i = 0; i < kept_count; i++) {
        if (munmap((void *)kept[i].start, kept[i].size) == 0) released++;
    }
    kept_count = 0;
    return released;
}
