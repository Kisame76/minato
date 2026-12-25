// The camera_metadata buffer behind a Java CameraMetadataNative (android_hardware_camera2_CameraMetadata.cpp), for the
// NDK's camera objects (camera_ndk.h), and the two functions of frameworks/av's CameraMetadata that both use.
#pragma once

#include <jni.h>
#include <system/camera_metadata.h>

#include <cstddef>
#include <cstdint>

namespace android {

/// A copy of the buffer of a CameraMetadataNative, whose getMetadataPtr() gave `ptr`; NULL for an empty one. The
/// caller frees it with free_camera_metadata.
camera_metadata_t *camera_metadata_copy_of(jlong ptr);

/// Gives the CameraMetadataNative of `ptr` a copy of `metadata` in place of what it held.
void camera_metadata_give(jlong ptr, const camera_metadata_t *metadata);

/// Sets `count` values of `tag` in `buffer`, which grows (or is made, when NULL) as CameraMetadata::update grows its
/// own: 0, -EINVAL for a tag that is none, -ENOMEM. `data` has the tag's own type.
int camera_metadata_set(camera_metadata_t **buffer, uint32_t tag, const void *data, size_t count);

/// The tag of a key's name ("android.lens.facing"), as CameraMetadata::getTagFromName finds it without vendor tags.
bool camera_metadata_tag_from_name(const char *name, uint32_t *tag);

}  // namespace android
