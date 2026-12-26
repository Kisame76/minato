// libandroid.so's OBB scanner (obb.h), as Android 15's frameworks/base/native/android/obb.cpp answers through
// libandroidfw's ObbFile: an OBB's footer read from the end of the file, or NULL for a file that cannot be opened or
// whose footer ObbFile::parseObbFile refuses. The footer: the footer's size and the signature 0x01059983 last, before
// them signature version 1's fields (the package's version, the flags, an 8-byte salt, the package name's length and
// its bytes), all little-endian.
#include <android/obb.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct AObbInfo {
    int32_t version;
    int32_t flags;
    char package[];
};

enum {
    kFooterTagSize = 8,       // the footer's size and the signature
    kFooterMinSize = 33,      // with a package name of one byte
    kMaxFooterSize = 32768,
    kSigVersion = 1,
    kVersionOffset = 4,
    kFlagsOffset = 8,
    kNameLengthOffset = 20,
    kNameOffset = 24,
};
static const uint32_t kSignature = 0x01059983u;

static uint32_t get4le(const unsigned char* bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static int read_at(int fd, void* buffer, size_t size, off_t offset) {
    ssize_t got;
    do {
        got = pread(fd, buffer, size, offset);
    } while (got < 0 && errno == EINTR);
    return got == (ssize_t)size;
}

static AObbInfo* parse(int fd) {
    const off_t file_length = lseek(fd, 0, SEEK_END);
    unsigned char tag[kFooterTagSize];
    if (file_length < kFooterMinSize || !read_at(fd, tag, sizeof tag, file_length - kFooterTagSize) ||
        get4le(tag + 4) != kSignature) {
        return NULL;
    }
    const uint32_t footer_size = get4le(tag);
    if (footer_size > (uint64_t)file_length - kFooterTagSize || footer_size > kMaxFooterSize ||
        footer_size < kFooterMinSize - kFooterTagSize) {
        return NULL;
    }
    unsigned char* footer = malloc(footer_size);
    if (footer == NULL) return NULL;
    AObbInfo* info = NULL;
    if (read_at(fd, footer, footer_size, file_length - kFooterTagSize - (off_t)footer_size) &&
        get4le(footer) == kSigVersion) {
        const uint32_t name_length = get4le(footer + kNameLengthOffset);
        if (name_length != 0 && name_length <= footer_size - kNameOffset &&
            (info = malloc(sizeof(AObbInfo) + name_length + 1)) != NULL) {
            info->version = (int32_t)get4le(footer + kVersionOffset);
            info->flags = (int32_t)get4le(footer + kFlagsOffset);
            memcpy(info->package, footer + kNameOffset, name_length);
            info->package[name_length] = '\0';
        }
    }
    free(footer);
    return info;
}

AObbInfo* AObbScanner_getObbInfo(const char* filename) {
    if (filename == NULL) return NULL;  // open fails with EFAULT on Android 15
    const int fd = open(filename, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    AObbInfo* info = parse(fd);
    close(fd);
    return info;
}

void AObbInfo_delete(AObbInfo* obbInfo) {
    free(obbInfo);
}

const char* AObbInfo_getPackageName(AObbInfo* obbInfo) {
    return obbInfo->package;
}

int32_t AObbInfo_getVersion(AObbInfo* obbInfo) {
    return obbInfo->version;
}

int32_t AObbInfo_getFlags(AObbInfo* obbInfo) {
    return obbInfo->flags;
}
