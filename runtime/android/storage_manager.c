// libandroid.so's OBB functions (storage_manager.h) as Android 15 answers them: there an app's AStorageManager_mountObb
// never hears back, for an OBB of its own package or of another, and nothing is mounted; getMountedObbPath gives an
// empty string, not NULL (the emulator's Android 15, two runs of obb-mount-test). Minato has no vold to mount an OBB's
// FAT image either; an OBB that the app reads as a file, as most do, needs no mount. A key is logged as Android's
// libandroid logs it.
#include <android/log.h>
#include <android/storage_manager.h>
#include <stdlib.h>

struct AStorageManager {
    int unused;
};

AStorageManager* AStorageManager_new(void) {
    return calloc(1, sizeof(AStorageManager));
}

void AStorageManager_delete(AStorageManager* mgr) {
    free(mgr);
}

void AStorageManager_mountObb(AStorageManager* mgr, const char* filename, const char* key,
                              AStorageManager_obbCallbackFunc cb, void* data) {
    (void)mgr;
    (void)filename;
    (void)cb;
    (void)data;
    if (key != NULL && key[0] != '\0') {
        __android_log_print(ANDROID_LOG_ERROR, "NStorage", "mounting encrypted OBBs is no longer supported");
    }
}

void AStorageManager_unmountObb(AStorageManager* mgr, const char* filename, const int force,
                                AStorageManager_obbCallbackFunc cb, void* data) {
    (void)mgr;
    (void)filename;
    (void)force;
    (void)cb;
    (void)data;
}

int AStorageManager_isObbMounted(AStorageManager* mgr, const char* filename) {
    (void)mgr;
    (void)filename;
    return 0;
}

const char* AStorageManager_getMountedObbPath(AStorageManager* mgr, const char* filename) {
    (void)mgr;
    (void)filename;
    return "";
}
