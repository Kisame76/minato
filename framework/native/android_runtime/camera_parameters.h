// The legacy android.hardware.Camera's parameters (ADR-0073 step e): Camera.Parameters as Android 15's cameraservice
// makes them for a camera (frameworks/av api1/client2/Parameters.cpp's initialize at android-15.0.0_r1), from the
// camera's static characteristics in camera2's terms, which Minato makes from the host's facts. Plain C++, so that
// its test runs on the host.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace minato::camera {

/// A camera's static characteristics as camera2's metadata has them (ANDROID_* tags), HAL formats and all; an
/// optional entry is one a camera may lack.
struct StaticInfo {
    struct Stream {
        int32_t format, width, height;
        bool input;
    };
    struct Duration {
        int64_t format, width, height, duration;
    };
    int32_t hardware_level = 0;                     // INFO_SUPPORTED_HARDWARE_LEVEL
    std::array<int32_t, 4> active_array{};          // SENSOR_INFO_ACTIVE_ARRAY_SIZE: xmin, ymin, width, height
    std::array<int32_t, 2> pixel_array{};           // SENSOR_INFO_PIXEL_ARRAY_SIZE
    std::array<float, 2> physical_size{};           // SENSOR_INFO_PHYSICAL_SIZE, millimetres
    std::vector<float> focal_lengths;               // LENS_INFO_AVAILABLE_FOCAL_LENGTHS
    float preview_focal_length = 0;                 // the PREVIEW template's LENS_FOCAL_LENGTH
    std::optional<float> min_focus_distance;        // LENS_INFO_MINIMUM_FOCUS_DISTANCE
    std::optional<int32_t> focus_calibration;       // LENS_INFO_FOCUS_DISTANCE_CALIBRATION
    std::vector<Stream> streams;                    // SCALER_AVAILABLE_STREAM_CONFIGURATIONS
    std::vector<Duration> min_durations;            // SCALER_AVAILABLE_MIN_FRAME_DURATIONS
    std::vector<int32_t> fps_ranges;                // CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, pairs
    std::optional<std::vector<int32_t>> awb_modes, effects, antibanding_modes, scene_modes, af_modes, ae_modes,
            face_detect_modes, video_stabilization_modes;
    std::optional<int32_t> max_faces;               // STATISTICS_INFO_MAX_FACE_COUNT
    std::optional<bool> flash_available;            // FLASH_INFO_AVAILABLE
    std::array<int32_t, 3> max_regions{};           // CONTROL_MAX_REGIONS: AE, AWB, AF
    std::array<int32_t, 2> ae_compensation_range{};  // CONTROL_AE_COMPENSATION_RANGE
    std::array<int32_t, 2> ae_compensation_step{0, 1};  // CONTROL_AE_COMPENSATION_STEP, a rational
    std::optional<bool> ae_lock_available, awb_lock_available;
    float max_digital_zoom = 1;                     // SCALER_AVAILABLE_MAX_DIGITAL_ZOOM
    std::vector<int32_t> thumbnail_sizes;           // JPEG_AVAILABLE_THUMBNAIL_SIZES, pairs
    // What only camera2's characteristics use (ADR-0073 step c), from the facts where they have it:
    std::vector<float> apertures;                   // LENS_INFO_AVAILABLE_APERTURES
    std::vector<Duration> stall_durations;          // SCALER_AVAILABLE_STALL_DURATIONS (JPEG's)
    std::optional<std::array<int32_t, 2>> sensitivity_range;  // SENSOR_INFO_SENSITIVITY_RANGE
    std::optional<std::array<int64_t, 2>> exposure_range;     // SENSOR_INFO_EXPOSURE_TIME_RANGE, ns
    float min_zoom = 1;                             // CONTROL_ZOOM_RATIO_RANGE's least ratio
};

/// The video sizes' bounds, MediaProfiles' video encoders' least and largest sizes (enc.vid.width/height.min/max).
struct VideoBounds {
    int32_t min_width, min_height, max_width, max_height;
};

/// Minato's bounds for the video sizes, in place of the encoders Minato does not have yet (a named limit: Android's
/// come from MediaProfiles' H.264 encoder): 176 x 144 to 1920 x 1080.
inline constexpr VideoBounds kVideoBounds = {176, 144, 1920, 1080};

/// What CamcorderProfile names for one of its quality levels: H.264 at this size, frame rate and bit rate.
struct RecordingProfile {
    int32_t width, height, frame_rate, bit_rate;
};

/// The profile of `quality` (CamcorderProfile.QUALITY_*, a time lapse one as its plain one) for the camera: there is
/// one for each size of the levels that the camera streams within `video` at 24 frames a second or more, at 30 at
/// most; LOW is the smallest and HIGH the largest of them. None for a size the camera lacks, for the high speed
/// levels, which no camera of Minato's has, and for an unknown level.
std::optional<RecordingProfile> recording_profile(const StaticInfo &info, int32_t quality, const VideoBounds &video);

/// A camera of the host's (guest_interface.h's camera facts) in camera2's terms: its facing and orientation, and the
/// static characteristics of a LIMITED camera with BACKWARD_COMPATIBLE (ADR-0073 decision 1).
struct Facts {
    int32_t facing = 0, orientation = 0;  // camera2's LENS_FACING (0 front, 1 back) and SENSOR_ORIENTATION
    StaticInfo info;
};

/// The host's facts list read into `facts`: false for one that does not hold (an entry past the end) or lacks what
/// a camera needs (facing, orientation, the arrays, a stream, a frame rate).
bool read_facts(const unsigned char *data, size_t size, Facts *facts);

/// The camera's initial parameters, flattened as CameraParameters::flatten does (each key=value, in the keys'
/// order, joined by ';'); empty where Parameters::initialize fails (no preview size, no frame rate, no JPEG size, no
/// thumbnail size, no compensation range or step).
std::string legacy_parameters(const StaticInfo &info, const VideoBounds &video);

/// Whether Parameters::set takes `asked` for a camera whose initial parameters are `initial` (each value one of the
/// camera's lists or within its ranges: the preview, picture and video sizes, the frame rate range, the preview
/// format, the JPEG and thumbnail qualities, the rotation, the effect, antibanding, scene, flash, white balance and
/// focus modes, the exposure compensation and the zoom); a camera then gives `asked` back as its parameters, as
/// CameraParameters2 keeps them.
/// The focus and metering areas are each a single (0,0,0,0,0) or as many as the camera takes, within -1000 to 1000 and
/// not empty, with weights of 1 to 1000; a fixed focus takes no focus area.
/// While the preview runs (`previewing`), its size and format must stay those in force (`initial` then holds them),
/// as Parameters::set refuses another one in its PREVIEW state.
bool accept_parameters(const std::string &initial, const std::string &asked, bool previewing = false);

/// A request's controls in camera2's terms, those of the parameters a request takes from them.
struct Controls {
    int32_t af_mode = 0, ae_mode = 1, awb_mode = 1;  // CONTROL_AF_MODE_*, CONTROL_AE_MODE_*, CONTROL_AWB_MODE_*
    int32_t flash_mode = 0;                          // FLASH_MODE_*: OFF, or TORCH (2) for "torch"
    bool ae_lock = false, awb_lock = false;
    int32_t ae_compensation = 0;
    float zoom_ratio = 1;
    // Left, top, right, bottom and weight in the active array's pixels, within what a camera zoomed to `zoom_ratio`
    // sees (CONTROL_ZOOM_RATIO's coordinates); a weight of 0 for none.
    std::array<int32_t, 5> af_region{}, ae_region{};
    bool operator==(const Controls &) const = default;
};

/// The controls Parameters::updateRequest gives a request for `parameters`, which accept_parameters took: the flash
/// mode as an exposure mode or the torch, the locks, the compensation, the white balance and the focus modes, the
/// zoom's step as a ratio, and the first focus and metering areas, whose -1000 to 1000 span the preview's picture.
Controls request_controls(const StaticInfo &info, const std::string &parameters);

}  // namespace minato::camera
