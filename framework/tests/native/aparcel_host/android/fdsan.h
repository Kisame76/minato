// aparcel_test's stand-in for bionic's android/fdsan.h on the host: the parcel's tags are not checked, and a tagged
// close is a close.
#pragma once

#include <stdint.h>
#include <unistd.h>

enum android_fdsan_owner_type { ANDROID_FDSAN_OWNER_TYPE_PARCEL = 7 };

inline uint64_t android_fdsan_create_owner_tag(android_fdsan_owner_type type, uint64_t tag) {
    return (static_cast<uint64_t>(type) << 56) | (tag & 0x00FFFFFFFFFFFFFF);
}

inline void android_fdsan_exchange_owner_tag(int, uint64_t, uint64_t) {}

inline int android_fdsan_close_with_tag(int fd, uint64_t) {
    return close(fd);
}
