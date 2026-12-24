// camera2's static characteristics of a host camera (ADR-0073 decisions 1 and 4, step c): what the local camera
// service's getCameraCharacteristics gives, built from the camera's facts (camera_parameters.h's read_facts) as a
// LIMITED device with BACKWARD_COMPATIBLE lists its keys, each value written with its tag's type from
// libcamera_metadata's tables.
#pragma once

#include <system/camera_metadata.h>

#include <cstdint>
#include <vector>

#include "camera_parameters.h"

namespace minato::camera {

/// The characteristics of the camera of `facts`, sorted, or NULL without memory. Without the caller's CAMERA grant
/// (`granted` false) the keys that need the permission are left out and named in
/// REQUEST_CHARACTERISTIC_KEYS_NEEDING_PERMISSION, as cameraservice does it for a client without the permission; with
/// the grant there is no such list. The caller frees the buffer with free_camera_metadata.
camera_metadata_t *characteristics(const Facts &facts, bool granted);

/// The default settings of `template_id` (CameraDevice.TEMPLATE_*) for the camera of `facts`, as CameraDevice's
/// template documentation describes them: AUTO control, AE on at the template's frame rate range, the template's AF
/// mode where the camera has it (continuous picture or video, else AUTO, else OFF), FAST processing. NULL for a
/// template a LIMITED device without ZSL reprocessing or manual sensor control does not give (ZERO_SHUTTER_LAG,
/// MANUAL), and without memory.
camera_metadata_t *default_request(const Facts &facts, int template_id);

/// The keys a request may set (REQUEST_AVAILABLE_REQUEST_KEYS): those the camera takes or reports back as it is.
const std::vector<int32_t> &request_keys();

/// The keys a result holds (REQUEST_AVAILABLE_RESULT_KEYS).
const std::vector<int32_t> &result_keys();

}  // namespace minato::camera
