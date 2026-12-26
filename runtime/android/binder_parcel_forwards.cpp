// libbinder_ndk.so's parcel functions that hwui's natives of Bitmap, Gainmap and Region call. Android's build
// them on libbinder's Parcel, and AParcel_fromJavaParcel takes a Java parcel's through libandroid_runtime_lazy; ours
// call the functions of the same names that libandroid_runtime exports for them over its Parcel
// (framework/native/android_runtime/aparcel.cpp, minato_AParcel_<name>), looked up through dlopen at the first call,
// so that libbinder_ndk needs no libandroid_runtime where there is no Java. There AParcel_fromJavaParcel answers NULL
// and logs once, as its stub did; no other of these functions can be reached then, since only it makes an AParcel,
// and they answer what their stubs answered. The NDK's other parcel functions stay stubs (stubgen.py).
#include <android/binder_parcel.h>
#include <android/binder_parcel_jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>

extern "C" bool AParcel_getAllowFds(const AParcel* parcel);

namespace {

struct Functions {
    decltype(&AParcel_fromJavaParcel) fromJavaParcel;
    decltype(&AParcel_delete) remove;
    decltype(&AParcel_getAllowFds) getAllowFds;
    decltype(&AParcel_writeInt32) writeInt32;
    decltype(&AParcel_writeUint32) writeUint32;
    decltype(&AParcel_writeFloat) writeFloat;
    decltype(&AParcel_readInt32) readInt32;
    decltype(&AParcel_readUint32) readUint32;
    decltype(&AParcel_readFloat) readFloat;
    decltype(&AParcel_writeByteArray) writeByteArray;
    decltype(&AParcel_readByteArray) readByteArray;
    decltype(&AParcel_writeInt32Array) writeInt32Array;
    decltype(&AParcel_readInt32Array) readInt32Array;
    decltype(&AParcel_writeParcelFileDescriptor) writeParcelFileDescriptor;
    decltype(&AParcel_readParcelFileDescriptor) readParcelFileDescriptor;
};

Functions functions;
bool found;
pthread_once_t looked_up = PTHREAD_ONCE_INIT;

template <typename T>
bool find(void* library, const char* name, T* out) {
    *out = reinterpret_cast<T>(dlsym(library, name));
    return *out != nullptr;
}

void look_up() {
    // Only a process with Java has the library already; this never loads it.
    void* library = dlopen("libandroid_runtime.so", RTLD_NOW | RTLD_NOLOAD);
    Functions f{};
    found = library != nullptr && find(library, "minato_AParcel_fromJavaParcel", &f.fromJavaParcel) &&
            find(library, "minato_AParcel_delete", &f.remove) &&
            find(library, "minato_AParcel_getAllowFds", &f.getAllowFds) &&
            find(library, "minato_AParcel_writeInt32", &f.writeInt32) &&
            find(library, "minato_AParcel_writeUint32", &f.writeUint32) &&
            find(library, "minato_AParcel_writeFloat", &f.writeFloat) &&
            find(library, "minato_AParcel_readInt32", &f.readInt32) &&
            find(library, "minato_AParcel_readUint32", &f.readUint32) &&
            find(library, "minato_AParcel_readFloat", &f.readFloat) &&
            find(library, "minato_AParcel_writeByteArray", &f.writeByteArray) &&
            find(library, "minato_AParcel_readByteArray", &f.readByteArray) &&
            find(library, "minato_AParcel_writeInt32Array", &f.writeInt32Array) &&
            find(library, "minato_AParcel_readInt32Array", &f.readInt32Array) &&
            find(library, "minato_AParcel_writeParcelFileDescriptor", &f.writeParcelFileDescriptor) &&
            find(library, "minato_AParcel_readParcelFileDescriptor", &f.readParcelFileDescriptor);
    if (found) {
        functions = f;
    } else {
        __android_log_print(ANDROID_LOG_WARN, "libbinder_ndk",
                            "AParcel_fromJavaParcel: no parcel without libandroid_runtime.so's functions for it: %s",
                            library != nullptr ? "a function is missing" : dlerror());
    }
}

const Functions* get() {
    pthread_once(&looked_up, look_up);
    return found ? &functions : nullptr;
}

// What the stubs answered: -ENOSYS for a status (STATUS_INVALID_OPERATION).
constexpr binder_status_t kStub = -ENOSYS;

}  // namespace

extern "C" {

AParcel* AParcel_fromJavaParcel(JNIEnv* env, jobject parcel) {
    const Functions* f = get();
    return f != nullptr ? f->fromJavaParcel(env, parcel) : nullptr;
}

void AParcel_delete(AParcel* parcel) {
    if (const Functions* f = get()) f->remove(parcel);
}

bool AParcel_getAllowFds(const AParcel* parcel) {
    const Functions* f = get();
    return f != nullptr && f->getAllowFds(parcel);
}

binder_status_t AParcel_writeInt32(AParcel* parcel, int32_t value) {
    const Functions* f = get();
    return f != nullptr ? f->writeInt32(parcel, value) : kStub;
}

binder_status_t AParcel_writeUint32(AParcel* parcel, uint32_t value) {
    const Functions* f = get();
    return f != nullptr ? f->writeUint32(parcel, value) : kStub;
}

binder_status_t AParcel_writeFloat(AParcel* parcel, float value) {
    const Functions* f = get();
    return f != nullptr ? f->writeFloat(parcel, value) : kStub;
}

binder_status_t AParcel_readInt32(const AParcel* parcel, int32_t* value) {
    const Functions* f = get();
    return f != nullptr ? f->readInt32(parcel, value) : kStub;
}

binder_status_t AParcel_readUint32(const AParcel* parcel, uint32_t* value) {
    const Functions* f = get();
    return f != nullptr ? f->readUint32(parcel, value) : kStub;
}

binder_status_t AParcel_readFloat(const AParcel* parcel, float* value) {
    const Functions* f = get();
    return f != nullptr ? f->readFloat(parcel, value) : kStub;
}

binder_status_t AParcel_writeByteArray(AParcel* parcel, const int8_t* arrayData, int32_t length) {
    const Functions* f = get();
    return f != nullptr ? f->writeByteArray(parcel, arrayData, length) : kStub;
}

binder_status_t AParcel_readByteArray(const AParcel* parcel, void* arrayData, AParcel_byteArrayAllocator allocator) {
    const Functions* f = get();
    return f != nullptr ? f->readByteArray(parcel, arrayData, allocator) : kStub;
}

binder_status_t AParcel_writeInt32Array(AParcel* parcel, const int32_t* arrayData, int32_t length) {
    const Functions* f = get();
    return f != nullptr ? f->writeInt32Array(parcel, arrayData, length) : kStub;
}

binder_status_t AParcel_readInt32Array(const AParcel* parcel, void* arrayData, AParcel_int32ArrayAllocator allocator) {
    const Functions* f = get();
    return f != nullptr ? f->readInt32Array(parcel, arrayData, allocator) : kStub;
}

binder_status_t AParcel_writeParcelFileDescriptor(AParcel* parcel, int fd) {
    const Functions* f = get();
    return f != nullptr ? f->writeParcelFileDescriptor(parcel, fd) : kStub;
}

binder_status_t AParcel_readParcelFileDescriptor(const AParcel* parcel, int* fd) {
    const Functions* f = get();
    return f != nullptr ? f->readParcelFileDescriptor(parcel, fd) : kStub;
}

}  // extern "C"
