// The NDK's parcel functions over minato_parcel (framework/native/android_runtime/aparcel.cpp) on the host, under
// ASan and UBSan (tools/framework-host-check.sh), with the stand-ins of aparcel_host for fdsan, liblog and String8:
// - arrays: the lengths -2, -1, 0, beyond the data and within it but cut, each with whether the allocator was asked,
//   and the writes' checks of a null array;
// - scalars past the end;
// - file descriptors: the null marker, a dup the caller owns, a marker without an object, a parcel without
//   descriptors, and a comm channel told DETACHED;
// - a Bitmap's parcel as hwui's Bitmap_writeToParcel writes it, read back as Bitmap_createFromParcel and readBlob read
//   it (the same calls in the same order), cut at every length and with every int set to every lying value; in place
//   from marshalled bytes, and in shared memory on a live parcel with its descriptor.
// ASan stops the test at any read or write outside a buffer. The lie loops check no answer, only that no read or
// write leaves a buffer; the other checks say what each case answers.
#include "../../native/android_runtime/minato_parcel.h"

#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

int aparcel_test_log_lines = 0;

// android_os_Parcel.cpp's, which aparcel.cpp takes a Java parcel's Parcel from: here the "Java parcel" is the Parcel.
namespace android {
Parcel *parcelForJavaObject(JNIEnv *, jobject obj) {
    return reinterpret_cast<Parcel *>(obj);
}
}  // namespace android

extern "C" {
AParcel *minato_AParcel_fromJavaParcel(JNIEnv *env, jobject parcel);
void minato_AParcel_delete(AParcel *parcel);
bool minato_AParcel_getAllowFds(const AParcel *parcel);
binder_status_t minato_AParcel_writeInt32(AParcel *parcel, int32_t value);
binder_status_t minato_AParcel_readInt32(const AParcel *parcel, int32_t *value);
binder_status_t minato_AParcel_readUint32(const AParcel *parcel, uint32_t *value);
binder_status_t minato_AParcel_readFloat(const AParcel *parcel, float *value);
binder_status_t minato_AParcel_writeByteArray(AParcel *parcel, const int8_t *arrayData, int32_t length);
binder_status_t minato_AParcel_readByteArray(const AParcel *parcel, void *arrayData,
                                             AParcel_byteArrayAllocator allocator);
binder_status_t minato_AParcel_writeInt32Array(AParcel *parcel, const int32_t *arrayData, int32_t length);
binder_status_t minato_AParcel_readInt32Array(const AParcel *parcel, void *arrayData,
                                              AParcel_int32ArrayAllocator allocator);
binder_status_t minato_AParcel_writeParcelFileDescriptor(AParcel *parcel, int fd);
binder_status_t minato_AParcel_readParcelFileDescriptor(const AParcel *parcel, int *fd);
}

namespace {

using android::Parcel;

int failures = 0;
int cases = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        ++cases;                                                             \
        if (!(condition)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

// A parcel with its AParcel, as ScopedParcel holds one.
struct Wrapped {
    Parcel parcel;
    AParcel *a;
    Wrapped() : a(minato_AParcel_fromJavaParcel(nullptr, reinterpret_cast<jobject>(&parcel))) {}
    ~Wrapped() { minato_AParcel_delete(a); }
    Wrapped(const Wrapped &) = delete;
    Wrapped &operator=(const Wrapped &) = delete;
};

// Parcel.unmarshall's way (android_os_Parcel.cpp): the bytes become the data, at position 0.
void unmarshall(Parcel *parcel, const uint8_t *bytes, size_t length) {
    parcel->setDataSize(length);
    parcel->setDataPosition(0);
    void *raw = parcel->writeInplace(length);
    if (raw != nullptr && length > 0) memcpy(raw, bytes, length);
    parcel->setDataPosition(0);
}

// An allocator that records what it was asked, and gives a buffer of exactly that size.
template <typename T>
struct Probe {
    int calls = 0;
    int32_t asked = INT32_MIN;
    bool answer = true;
    std::unique_ptr<T[]> buffer;

    static bool allocate(void *data, int32_t length, T **out) {
        auto *probe = static_cast<Probe *>(data);
        ++probe->calls;
        probe->asked = length;
        if (!probe->answer) return false;
        if (length > 0) {
            probe->buffer = std::make_unique<T[]>(static_cast<size_t>(length));
            *out = probe->buffer.get();
        }
        return true;
    }
};

void arrays_round_trip_and_null() {
    Wrapped w;
    const int8_t bytes[] = {1, 2, 3};
    CHECK(minato_AParcel_writeByteArray(w.a, bytes, 3) == STATUS_OK);
    CHECK(minato_AParcel_writeByteArray(w.a, nullptr, -1) == STATUS_OK);
    CHECK(w.parcel.dataSize() == 12);  // 4 + 3 padded to 4, then -1
    w.parcel.setDataPosition(0);
    Probe<int8_t> probe;
    CHECK(minato_AParcel_readByteArray(w.a, &probe, Probe<int8_t>::allocate) == STATUS_OK);
    CHECK(probe.asked == 3 && probe.buffer[0] == 1 && probe.buffer[1] == 2 && probe.buffer[2] == 3);
    Probe<int8_t> null;
    null.answer = false;
    CHECK(minato_AParcel_readByteArray(w.a, &null, Probe<int8_t>::allocate) == STATUS_UNEXPECTED_NULL);
    CHECK(null.calls == 1 && null.asked == -1);
    CHECK(w.parcel.dataAvail() == 0);
}

void array_writes_check_null_and_length() {
    Wrapped w;
    const int8_t bytes[] = {1};
    CHECK(minato_AParcel_writeByteArray(w.a, nullptr, 3) == STATUS_BAD_VALUE);
    CHECK(minato_AParcel_writeByteArray(w.a, bytes, -1) == STATUS_BAD_VALUE);
    CHECK(minato_AParcel_writeByteArray(w.a, bytes, -2) == STATUS_BAD_VALUE);
    CHECK(minato_AParcel_writeInt32Array(w.a, nullptr, -2) == STATUS_BAD_VALUE);
    CHECK(w.parcel.dataSize() == 0);
}

// A byte array's length `length` followed by `follow` bytes.
void byte_length(int32_t length, size_t follow, binder_status_t expected, int calls) {
    Wrapped w;
    w.parcel.writeInt32(length);
    for (size_t i = 0; i < follow; i += 4) w.parcel.writeInt32(0x01020304);
    w.parcel.setDataPosition(0);
    Probe<int8_t> probe;
    CHECK(minato_AParcel_readByteArray(w.a, &probe, Probe<int8_t>::allocate) == expected);
    CHECK(probe.calls == calls);
}

void array_lengths() {
    byte_length(-2, 8, STATUS_BAD_VALUE, 0);
    byte_length(INT32_MIN, 8, STATUS_BAD_VALUE, 0);
    byte_length(0, 8, STATUS_OK, 1);
    byte_length(8, 8, STATUS_OK, 1);
    byte_length(9, 8, STATUS_NO_MEMORY, 0);    // beyond the data: no allocator
    byte_length(INT32_MAX, 8, STATUS_NO_MEMORY, 0);
    // An int32 array counts elements against bytes (parcel.cpp): 4 elements pass the check with 8 bytes left, and the
    // read of 16 fails after the allocator gave 4.
    Wrapped w;
    w.parcel.writeInt32(4);
    w.parcel.writeInt32(7);
    w.parcel.writeInt32(8);
    w.parcel.setDataPosition(0);
    Probe<int32_t> probe;
    CHECK(minato_AParcel_readInt32Array(w.a, &probe, Probe<int32_t>::allocate) == STATUS_NO_MEMORY);
    CHECK(probe.calls == 1 && probe.asked == 4);
}

void scalars_past_the_end() {
    Wrapped w;
    int32_t i = 5;
    uint32_t u = 5;
    float f = 5;
    CHECK(minato_AParcel_readInt32(w.a, &i) == STATUS_NOT_ENOUGH_DATA);
    CHECK(minato_AParcel_readUint32(w.a, &u) == STATUS_NOT_ENOUGH_DATA);
    CHECK(minato_AParcel_readFloat(w.a, &f) == STATUS_NOT_ENOUGH_DATA);
    CHECK(minato_AParcel_getAllowFds(w.a));
}

ino_t inode(int fd) {
    struct stat st{};
    return fstat(fd, &st) == 0 ? st.st_ino : 0;
}

void descriptors() {
    int pipeFds[2];
    CHECK(pipe(pipeFds) == 0);
    {
        Wrapped w;
        CHECK(minato_AParcel_writeParcelFileDescriptor(w.a, -2) == STATUS_UNKNOWN_ERROR);
        CHECK(w.parcel.dataSize() == 0);
        CHECK(minato_AParcel_writeParcelFileDescriptor(w.a, -1) == STATUS_OK);
        CHECK(minato_AParcel_writeParcelFileDescriptor(w.a, pipeFds[0]) == STATUS_OK);
        CHECK(w.parcel.hasFileDescriptors());
        w.parcel.setDataPosition(0);
        int fd = 7;
        CHECK(minato_AParcel_readParcelFileDescriptor(w.a, &fd) == STATUS_OK && fd == -1);
        CHECK(minato_AParcel_readParcelFileDescriptor(w.a, &fd) == STATUS_OK);
        CHECK(fd >= 0 && fd != pipeFds[0] && inode(fd) == inode(pipeFds[0]));
        if (fd >= 0) close(fd);
        CHECK(minato_AParcel_readParcelFileDescriptor(w.a, &fd) == STATUS_NOT_ENOUGH_DATA);
    }
    {
        // A marker without a descriptor after it.
        Wrapped w;
        w.parcel.writeInt32(1);
        w.parcel.writeInt32(0);
        w.parcel.writeInt32(3);
        w.parcel.setDataPosition(0);
        int fd = 7;
        CHECK(minato_AParcel_readParcelFileDescriptor(w.a, &fd) == STATUS_BAD_TYPE);
    }
    {
        Wrapped w;
        w.parcel.pushAllowFds(false);
        CHECK(!minato_AParcel_getAllowFds(w.a));
        CHECK(minato_AParcel_writeParcelFileDescriptor(w.a, pipeFds[0]) == STATUS_FDS_NOT_ALLOWED);
        CHECK(!w.parcel.hasFileDescriptors());
    }
    {
        // A comm channel (ParcelFileDescriptor.java's form with one): its descriptor is told DETACHED, big-endian.
        int comm[2];
        CHECK(pipe(comm) == 0);
        Wrapped w;
        w.parcel.writeInt32(1);
        w.parcel.writeInt32(1);
        w.parcel.writeDupFileDescriptor(pipeFds[0]);
        w.parcel.writeDupFileDescriptor(comm[1]);
        w.parcel.setDataPosition(0);
        int fd = -1;
        CHECK(minato_AParcel_readParcelFileDescriptor(w.a, &fd) == STATUS_OK && fd >= 0);
        if (fd >= 0) close(fd);
        uint8_t message[4] = {};
        CHECK(read(comm[0], message, sizeof(message)) == 4);
        CHECK(message[0] == 0 && message[1] == 0 && message[2] == 0 && message[3] == 2);
        close(comm[0]);
        close(comm[1]);
    }
    close(pipeFds[0]);
    close(pipeFds[1]);
}

// hwui's Bitmap_writeToParcel for an 8x8 N32 bitmap with a color space, its pixels in place (IN_PLACE, a byte array)
// or in shared memory (ASHMEM: the size, then the descriptor).
void writeBitmap(Wrapped *w, int ashmemFd) {
    std::vector<int8_t> colorSpace(52, 3);
    std::vector<int8_t> pixels(256, 9);
    minato_AParcel_writeInt32(w->a, 1);  // mutable
    minato_AParcel_writeInt32(w->a, 4);  // kRGBA_8888_SkColorType
    minato_AParcel_writeInt32(w->a, 2);  // kPremul_SkAlphaType
    minato_AParcel_writeByteArray(w->a, colorSpace.data(), static_cast<int32_t>(colorSpace.size()));
    minato_AParcel_writeInt32(w->a, 8);
    minato_AParcel_writeInt32(w->a, 8);
    minato_AParcel_writeInt32(w->a, 32);
    minato_AParcel_writeInt32(w->a, 160);
    if (ashmemFd < 0) {
        minato_AParcel_writeInt32(w->a, 0);
        minato_AParcel_writeByteArray(w->a, pixels.data(), static_cast<int32_t>(pixels.size()));
    } else {
        minato_AParcel_writeInt32(w->a, 1);
        minato_AParcel_writeInt32(w->a, 256);
        minato_AParcel_writeParcelFileDescriptor(w->a, ashmemFd);
    }
}

// ScopedParcel::readInt32: 0 for a failed read.
int32_t scopedInt(const AParcel *a) {
    int32_t value = 0;
    if (minato_AParcel_readInt32(a, &value) != STATUS_OK) value = 0;
    return value;
}

// hwui's Bitmap_createFromParcel on the parcel's reads: the fields, ScopedParcel::readData's color space, the checks
// before any allocation (a simplified SkImageInfo for N32), and readBlob with its in-place and ashmem callbacks.
// Answers the blob's status, or 1 for a refused field.
int readBitmap(const AParcel *a) {
    scopedInt(a);
    scopedInt(a);
    scopedInt(a);
    struct Data {
        void *ptr = nullptr;
        size_t size = 0;
    } colorSpace;
    const binder_status_t csStatus =
            minato_AParcel_readByteArray(a, &colorSpace, [](void *arrayData, int32_t length, int8_t **out) -> bool {
                auto *data = static_cast<Data *>(arrayData);
                if (length > 0) {
                    data->ptr = malloc(static_cast<size_t>(length));
                    if (data->ptr == nullptr) return false;
                    *out = static_cast<int8_t *>(data->ptr);
                    data->size = static_cast<size_t>(length);
                }
                return true;
            });
    if (csStatus == STATUS_OK && colorSpace.size > 0) {
        // SkColorSpace::Deserialize reads every byte.
        const auto *serialized = static_cast<const int8_t *>(colorSpace.ptr);
        const std::vector<int8_t> copy(serialized, serialized + colorSpace.size);
        if (copy.front() == 99) ++aparcel_test_log_lines;
    }
    free(colorSpace.ptr);
    const int32_t width = scopedInt(a);
    const int32_t height = scopedInt(a);
    const int32_t rowBytes = scopedInt(a);
    scopedInt(a);
    // SkBitmap::setInfo (validateImageInfo) for N32: sizes that fit an int32, rowBytes 0 or at least the width's in
    // whole pixels; then computeAllocationSize, and 0015's check that the allocation holds the pixels
    // (computeMinByteSize, stricter than AOSP).
    const int64_t minRowBytes = static_cast<int64_t>(width) * 4;
    if (width < 0 || height < 0 || minRowBytes > INT32_MAX || rowBytes < 0) return 1;
    if (rowBytes != 0 && (rowBytes < minRowBytes || rowBytes % 4 != 0)) return 1;
    size_t allocationSize = 0;
    if (__builtin_mul_overflow(static_cast<size_t>(rowBytes), static_cast<size_t>(height), &allocationSize) ||
        allocationSize > INT32_MAX || allocationSize < static_cast<size_t>(height) * static_cast<size_t>(minRowBytes)) {
        return 1;
    }
    int32_t type = 0;
    if (binder_status_t error = minato_AParcel_readInt32(a, &type); error != STATUS_OK) return error;
    if (type == 0) {
        struct Blob {
            std::unique_ptr<int8_t[]> ptr;
            int32_t size = 0;
        } blob;
        binder_status_t error = minato_AParcel_readByteArray(a, &blob, [](void *arrayData, int32_t length,
                                                                          int8_t **out) {
            auto *data = static_cast<Blob *>(arrayData);
            if (length > 0) {
                data->ptr = std::make_unique<int8_t[]>(static_cast<size_t>(length));
                data->size = length;
                *out = data->ptr.get();
            }
            return data->ptr != nullptr;
        });
        if (error != STATUS_OK) return error;
        if (allocationSize > static_cast<size_t>(blob.size)) return STATUS_BAD_VALUE;
        std::unique_ptr<int8_t[]> pixels = std::make_unique<int8_t[]>(allocationSize);
        memcpy(pixels.get(), blob.ptr.get(), allocationSize);
        return STATUS_OK;
    }
    if (type == 1) {
        int32_t size = 0;
        if (binder_status_t error = minato_AParcel_readInt32(a, &size); error != STATUS_OK) return error;
        int fd = -1;
        if (binder_status_t error = minato_AParcel_readParcelFileDescriptor(a, &fd); error != STATUS_OK) return error;
        // The ashmem callback: the size against the allocation (a negative one passes, as size_t), 0015's check of
        // the file's pages, then the mapping, whose pixels the bitmap reads.
        binder_status_t error = STATUS_OK;
        struct stat region{};
        const long page = sysconf(_SC_PAGESIZE);
        if (allocationSize > static_cast<size_t>(size)) {
            error = STATUS_BAD_VALUE;
        } else if (size > 0 && fstat(fd, &region) == 0 && S_ISREG(region.st_mode) &&
                   size > (region.st_size + page - 1) / page * page) {
            error = STATUS_NO_MEMORY;
        } else {
            void *addr = mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED, fd, 0);
            if (addr == MAP_FAILED) {
                error = STATUS_NO_MEMORY;
            } else {
                const auto *pixels = static_cast<const int8_t *>(addr);
                const std::vector<int8_t> copy(pixels, pixels + allocationSize);
                if (!copy.empty() && copy.front() == 99) ++aparcel_test_log_lines;
                munmap(addr, static_cast<size_t>(size));
            }
        }
        if (fd >= 0) close(fd);
        return error;
    }
    return STATUS_UNKNOWN_ERROR;
}

// writeBitmap's layout: three ints, the color space (its length and 52 bytes), width at 68, height, rowBytes at 76,
// density, the blob type at 84, then the byte array's length or the shared blob's size at 88.
constexpr size_t kRowBytesAt = 76;
constexpr size_t kBlobSizeAt = 88;

const int32_t kLies[] = {INT32_MIN, -2, -1, 0, 1, 2, 3, 4, 31, 32, 52, 255, 256, 257, 4096, INT32_MAX};

void bitmap_in_place_cut_and_lying() {
    Wrapped written;
    writeBitmap(&written, -1);
    const std::vector<uint8_t> bytes(written.parcel.data(), written.parcel.data() + written.parcel.dataSize());
    {
        Wrapped w;
        unmarshall(&w.parcel, bytes.data(), bytes.size());
        CHECK(readBitmap(w.a) == STATUS_OK);
        CHECK(w.parcel.dataAvail() == 0);
    }
    {
        // rowBytes 0: a row size below the width, which 0015 refuses (stricter than AOSP).
        std::vector<uint8_t> copy = bytes;
        const int32_t zero = 0;
        memcpy(copy.data() + kRowBytesAt, &zero, sizeof(zero));
        Wrapped w;
        unmarshall(&w.parcel, copy.data(), copy.size());
        CHECK(readBitmap(w.a) == 1);
    }
    // Every cut is refused, but one that unmarshall's padding (writeInplace, to 4 bytes, as libbinder's) turns into
    // the whole parcel with zeros for the last pixels' bytes.
    for (size_t length = 0; length < bytes.size(); length++) {
        Wrapped w;
        unmarshall(&w.parcel, bytes.data(), length);
        const bool whole = ((length + 3) & ~size_t{3}) >= bytes.size();
        CHECK((readBitmap(w.a) == STATUS_OK) == whole);
    }
    for (size_t at = 0; at + 4 <= bytes.size(); at += 4) {
        for (int32_t lie : kLies) {
            std::vector<uint8_t> copy = bytes;
            memcpy(copy.data() + at, &lie, sizeof(lie));
            Wrapped w;
            unmarshall(&w.parcel, copy.data(), copy.size());
            readBitmap(w.a);
        }
    }
}

void bitmap_in_shared_memory_cut_and_lying() {
    // The region: a file of 256 bytes, as a memfd is one, gone from its folder at once.
    const char *folder = getenv("TMPDIR");
    std::string path = std::string(folder != nullptr && *folder != '\0' ? folder : "/tmp") + "/aparcel-test-XXXXXX";
    const int region = mkstemp(path.data());
    CHECK(region >= 0);
    if (region < 0) return;
    unlink(path.c_str());
    CHECK(ftruncate(region, 256) == 0);
    size_t size;
    {
        Wrapped w;
        writeBitmap(&w, region);
        size = w.parcel.dataSize();
        w.parcel.setDataPosition(0);
        CHECK(readBitmap(w.a) == STATUS_OK);
    }
    {
        // A size above the file's pages: 0015 refuses it before the mmap, as ashmem's mmap does.
        Wrapped w;
        writeBitmap(&w, region);
        w.parcel.setDataPosition(kBlobSizeAt);
        w.parcel.writeInt32(static_cast<int32_t>(sysconf(_SC_PAGESIZE)) + 4);
        w.parcel.setDataPosition(0);
        CHECK(readBitmap(w.a) == STATUS_NO_MEMORY);
    }
    for (size_t length = 0; length < size; length++) {
        Wrapped w;
        writeBitmap(&w, region);
        w.parcel.setDataSize(length);
        w.parcel.setDataPosition(0);
        CHECK(readBitmap(w.a) != STATUS_OK);
    }
    for (size_t at = 0; at + 4 <= size; at += 4) {
        for (int32_t lie : kLies) {
            Wrapped w;
            writeBitmap(&w, region);
            w.parcel.setDataPosition(at);
            w.parcel.writeInt32(lie);
            w.parcel.setDataPosition(0);
            readBitmap(w.a);
        }
    }
    close(region);
}

}  // namespace

int main() {
    arrays_round_trip_and_null();
    array_writes_check_null_and_length();
    array_lengths();
    scalars_past_the_end();
    descriptors();
    bitmap_in_place_cut_and_lying();
    bitmap_in_shared_memory_cut_and_lying();
    std::printf("aparcel-test: %d checks, %d failures, %d log lines\n", cases, failures, aparcel_test_log_lines);
    return failures == 0 ? 0 : 1;
}
