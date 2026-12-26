// The libbinder NDK's parcel functions that hwui's natives of Bitmap, Gainmap and Region call (jni/ScopedParcel.cpp,
// Bitmap.cpp's readBlob and writeBlob, ndk::AParcel_readVector and AParcel_writeVector of an int32_t vector), over
// minato_parcel.h's Parcel. Each follows its namesake in android-15.0.0_r1's libs/binder/ndk: parcel.cpp, status.cpp's
// PruneStatusT, parcel_jni.cpp's AParcel_fromJavaParcel, parcel_internal.h's AParcel, and libs/binder's
// ParcelFileDescriptor and Parcel.cpp for the file descriptor's form. The comments name where Minato differs.
// They are named minato_AParcel_<name>: libbinder_ndk.so's AParcel_<name> forwards to them, found through dlopen at
// its first call (runtime/android/binder_parcel_forwards.cpp), as Android's libbinder_ndk finds parcelForJavaObject
// through libandroid_runtime_lazy, so that it needs no libandroid_runtime where there is no Java.
#define LOG_TAG "AParcel"

#include "minato_parcel.h"

#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <log/log.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <new>

// parcel_internal.h's AParcel for a Java parcel's: it does not own the Parcel (shouldOwn false), which the Java
// object keeps. AParcel_create's parcels, which own theirs, are not among these functions.
struct AParcel {
    android::Parcel *parcel;
};

namespace android {
Parcel *parcelForJavaObject(JNIEnv *env, jobject obj);
}  // namespace android

namespace {

using android::Parcel;
using android::status_t;

// status.cpp's PruneStatusT.
binder_status_t PruneStatusT(status_t status) {
    switch (status) {
        case android::OK:
            return STATUS_OK;
        case android::NO_MEMORY:
            return STATUS_NO_MEMORY;
        case android::INVALID_OPERATION:
            return STATUS_INVALID_OPERATION;
        case android::BAD_VALUE:
            return STATUS_BAD_VALUE;
        case android::BAD_TYPE:
            return STATUS_BAD_TYPE;
        case android::NAME_NOT_FOUND:
            return STATUS_NAME_NOT_FOUND;
        case android::PERMISSION_DENIED:
            return STATUS_PERMISSION_DENIED;
        case android::NO_INIT:
            return STATUS_NO_INIT;
        case android::ALREADY_EXISTS:
            return STATUS_ALREADY_EXISTS;
        case android::DEAD_OBJECT:
            return STATUS_DEAD_OBJECT;
        case android::FAILED_TRANSACTION:
            return STATUS_FAILED_TRANSACTION;
        case android::BAD_INDEX:
            return STATUS_BAD_INDEX;
        case android::NOT_ENOUGH_DATA:
            return STATUS_NOT_ENOUGH_DATA;
        case android::WOULD_BLOCK:
            return STATUS_WOULD_BLOCK;
        case android::TIMED_OUT:
            return STATUS_TIMED_OUT;
        case android::UNKNOWN_TRANSACTION:
            return STATUS_UNKNOWN_TRANSACTION;
        case android::FDS_NOT_ALLOWED:
            return STATUS_FDS_NOT_ALLOWED;
        case android::UNEXPECTED_NULL:
            return STATUS_UNEXPECTED_NULL;
        case android::UNKNOWN_ERROR:
            return STATUS_UNKNOWN_ERROR;
        default:
            ALOGW("%s: Unknown status_t (%d) pruned into STATUS_UNKNOWN_ERROR", __func__, status);
            return STATUS_UNKNOWN_ERROR;
    }
}

// An array's length: -1 is the null array, and only it.
binder_status_t WriteAndValidateArraySize(AParcel *parcel, bool isNullArray, int32_t length) {
    if (length < -1) return STATUS_BAD_VALUE;
    if (!isNullArray && length < 0) {
        ALOGE("%s: non-null array but length is %d", __func__, length);
        return STATUS_BAD_VALUE;
    }
    if (isNullArray && length > 0) {
        ALOGE("%s: null buffer cannot be for size %d array.", __func__, length);
        return STATUS_BAD_VALUE;
    }
    if (const status_t status = parcel->parcel->writeInt32(length); status != android::OK) return PruneStatusT(status);
    return STATUS_OK;
}

// A length below -1 is refused, and so is one beyond the data left, before any allocator sees it (it counts
// elements against bytes, as parcel.cpp's does: readInplace checks the bytes).
binder_status_t ReadAndValidateArraySize(const AParcel *parcel, int32_t *length) {
    if (const status_t status = parcel->parcel->readInt32(length); status != android::OK) return PruneStatusT(status);
    if (*length < -1) return STATUS_BAD_VALUE;
    if (*length <= 0) return STATUS_OK;
    if (static_cast<size_t>(*length) > parcel->parcel->dataAvail()) return STATUS_NO_MEMORY;
    return STATUS_OK;
}

template <typename T>
binder_status_t WriteArray(AParcel *parcel, const T *array, int32_t length) {
    if (const binder_status_t status = WriteAndValidateArraySize(parcel, array == nullptr, length);
        status != STATUS_OK) {
        return status;
    }
    if (length <= 0) return STATUS_OK;
    int32_t size = 0;
    if (__builtin_mul_overflow(sizeof(T), length, &size)) return STATUS_NO_MEMORY;
    void *const data = parcel->parcel->writeInplace(static_cast<size_t>(size));
    if (data == nullptr) return STATUS_NO_MEMORY;
    memcpy(data, array, static_cast<size_t>(size));
    return STATUS_OK;
}

// The allocator gets -1 for a null array and 0 for an empty one, and is asked for a buffer of `length` elements only
// after the length's check.
template <typename T>
binder_status_t ReadArray(const AParcel *parcel, void *arrayData, bool (*allocator)(void *, int32_t, T **)) {
    int32_t length;
    if (const binder_status_t status = ReadAndValidateArraySize(parcel, &length); status != STATUS_OK) return status;
    // Minato: null until the allocator sets it, where parcel.cpp leaves it unset; one that answers true without a
    // buffer gets NO_MEMORY either way below.
    T *array = nullptr;
    if (!allocator(arrayData, length, &array)) return length < 0 ? STATUS_UNEXPECTED_NULL : STATUS_NO_MEMORY;
    if (length <= 0) return STATUS_OK;
    if (array == nullptr) return STATUS_NO_MEMORY;
    int32_t size = 0;
    if (__builtin_mul_overflow(sizeof(T), length, &size)) return STATUS_NO_MEMORY;
    const void *const data = parcel->parcel->readInplace(static_cast<size_t>(size));
    if (data == nullptr) return STATUS_NO_MEMORY;
    memcpy(array, data, static_cast<size_t>(size));
    return STATUS_OK;
}

// Parcel.cpp's readParcelFileDescriptor: a flag for a comm channel, the descriptor, and the comm channel's descriptor
// after it, which is told DETACHED (ParcelFileDescriptor.java's status, big-endian). BAD_TYPE where an object is not a
// descriptor.
int readParcelFileDescriptor(const Parcel *parcel) {
    const int32_t hasComm = parcel->readInt32();
    const int fd = parcel->readFileDescriptor();
    if (hasComm != 0) {
        const int comm = parcel->readFileDescriptor();
        constexpr int32_t kDetached = 2;
        const int32_t message = static_cast<int32_t>(__builtin_bswap32(kDetached));
        const ssize_t written = TEMP_FAILURE_RETRY(write(comm, &message, sizeof(message)));
        if (written != static_cast<ssize_t>(sizeof(message))) {
            ALOGW("Failed to detach ParcelFileDescriptor written: %zd err: %s", written, strerror(errno));
            return android::BAD_TYPE;
        }
    }
    return fd;
}

}  // namespace

extern "C" {

// parcel_jni.cpp: the Java parcel's own Parcel, which the AParcel does not own.
AParcel *minato_AParcel_fromJavaParcel(JNIEnv *env, jobject jparcel) {
    if (jparcel == nullptr) return nullptr;
    Parcel *parcel = android::parcelForJavaObject(env, jparcel);
    if (parcel == nullptr) return nullptr;
    return new (std::nothrow) AParcel{parcel};
}

void minato_AParcel_delete(AParcel *parcel) {
    delete parcel;
}

bool minato_AParcel_getAllowFds(const AParcel *parcel) {
    return parcel->parcel->allowFds();
}

binder_status_t minato_AParcel_writeInt32(AParcel *parcel, int32_t value) {
    return PruneStatusT(parcel->parcel->writeInt32(value));
}

binder_status_t minato_AParcel_writeUint32(AParcel *parcel, uint32_t value) {
    return PruneStatusT(parcel->parcel->writeUint32(value));
}

binder_status_t minato_AParcel_writeFloat(AParcel *parcel, float value) {
    return PruneStatusT(parcel->parcel->writeFloat(value));
}

binder_status_t minato_AParcel_readInt32(const AParcel *parcel, int32_t *value) {
    return PruneStatusT(parcel->parcel->readInt32(value));
}

binder_status_t minato_AParcel_readUint32(const AParcel *parcel, uint32_t *value) {
    return PruneStatusT(parcel->parcel->readUint32(value));
}

binder_status_t minato_AParcel_readFloat(const AParcel *parcel, float *value) {
    return PruneStatusT(parcel->parcel->readFloat(value));
}

binder_status_t minato_AParcel_writeByteArray(AParcel *parcel, const int8_t *arrayData, int32_t length) {
    return WriteArray<int8_t>(parcel, arrayData, length);
}

binder_status_t minato_AParcel_readByteArray(const AParcel *parcel, void *arrayData,
                                             AParcel_byteArrayAllocator allocator) {
    return ReadArray<int8_t>(parcel, arrayData, allocator);
}

binder_status_t minato_AParcel_writeInt32Array(AParcel *parcel, const int32_t *arrayData, int32_t length) {
    return WriteArray<int32_t>(parcel, arrayData, length);
}

binder_status_t minato_AParcel_readInt32Array(const AParcel *parcel, void *arrayData,
                                              AParcel_int32ArrayAllocator allocator) {
    return ReadArray<int32_t>(parcel, arrayData, allocator);
}

// A null marker (0 for -1), then ParcelFileDescriptor's form: no comm channel and a dup the parcel owns
// (writeDupParcelFileDescriptor, which dups before it writes, so that a failed dup writes nothing after the marker).
binder_status_t minato_AParcel_writeParcelFileDescriptor(AParcel *parcel, int fd) {
    if (fd < 0) {
        if (fd != -1) return STATUS_UNKNOWN_ERROR;
        return PruneStatusT(parcel->parcel->writeInt32(0));  // null
    }
    status_t status = parcel->parcel->writeInt32(1);  // not-null
    if (status != android::OK) return PruneStatusT(status);
    const int dupFd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) return PruneStatusT(-errno);
    status = parcel->parcel->writeInt32(0);
    // Minato: the parcel takes a dup of its own (writeDupFileDescriptor), so this one closes here; libbinder's
    // writeFileDescriptor takes the first dup over.
    if (status == android::OK) status = parcel->parcel->writeDupFileDescriptor(dupFd);
    close(dupFd);
    return PruneStatusT(status);
}

// -1 for the null marker; else a dup the caller owns (readUniqueParcelFileDescriptor). readParcelable's marker
// counts as present when it is not 0.
binder_status_t minato_AParcel_readParcelFileDescriptor(const AParcel *parcel, int *fd) {
    int32_t present;
    if (const status_t status = parcel->parcel->readInt32(&present); status != android::OK) {
        return PruneStatusT(status);
    }
    if (present == 0) {
        *fd = -1;
        return STATUS_OK;
    }
    const int got = readParcelFileDescriptor(parcel->parcel);
    if (got == android::BAD_TYPE) return STATUS_BAD_TYPE;
    const int dupFd = fcntl(got, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) return STATUS_BAD_VALUE;
    *fd = dupFd;
    return STATUS_OK;
}

}  // extern "C"
