// camera2's characteristics of a host camera (camera_characteristics.h). The keys are those a LIMITED device with
// BACKWARD_COMPATIBLE must list [read: CameraCharacteristics.java's per-key levels and cameraservice's
// CameraProviderManager at android-15.0.0_r1], the values from the camera's facts where they say it and Minato's
// fixed answers where they do not (ADR-0073 decision 1): no manual sensor or post-processing, no RAW, no
// reprocessing, every processing mode FAST or OFF, timestamps on the boot clock (REALTIME).
#include "camera_characteristics.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace minato::camera {
namespace {

// HAL pixel formats, as camera_parameters.cpp names them.
constexpr int32_t kBlob = 0x21;

/// One key's values in the widest type; written with the tag's own type. A rational is two values.
struct Entry {
    uint32_t tag;
    std::vector<double> values;
};

class Builder {
  public:
    void put(uint32_t tag, std::vector<double> values) {
        entries_.push_back({tag, std::move(values)});
    }

    template <typename T>
    void put_all(uint32_t tag, const std::vector<T> &values) {
        put(tag, std::vector<double>(values.begin(), values.end()));
    }

    void drop(uint32_t tag) {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                      [tag](const Entry &entry) { return entry.tag == tag; }),
                       entries_.end());
    }

    bool has(uint32_t tag) const {
        return std::any_of(entries_.begin(), entries_.end(), [tag](const Entry &entry) { return entry.tag == tag; });
    }

    std::vector<int32_t> tags() const {
        std::vector<int32_t> out;
        for (const Entry &entry : entries_) out.push_back(static_cast<int32_t>(entry.tag));
        return out;
    }

    camera_metadata_t *build() const {
        size_t data = 0;
        for (const Entry &entry : entries_) {
            const int type = get_camera_metadata_tag_type(entry.tag);
            if (type < 0) return nullptr;
            data += calculate_camera_metadata_entry_data_size(static_cast<uint8_t>(type), count(entry, type));
        }
        camera_metadata_t *buffer = allocate_camera_metadata(entries_.size(), data);
        if (buffer == nullptr) return nullptr;
        for (const Entry &entry : entries_) {
            if (!add(buffer, entry)) {
                free_camera_metadata(buffer);
                return nullptr;
            }
        }
        sort_camera_metadata(buffer);
        return buffer;
    }

  private:
    static size_t count(const Entry &entry, int type) {
        return type == TYPE_RATIONAL ? entry.values.size() / 2 : entry.values.size();
    }

    static bool add(camera_metadata_t *buffer, const Entry &entry) {
        const int type = get_camera_metadata_tag_type(entry.tag);
        const size_t n = count(entry, type);
        const std::vector<double> &v = entry.values;
        switch (type) {
            case TYPE_BYTE: {
                std::vector<uint8_t> out(v.begin(), v.end());
                return add_camera_metadata_entry(buffer, entry.tag, out.data(), n) == 0;
            }
            case TYPE_INT32: {
                std::vector<int32_t> out(v.begin(), v.end());
                return add_camera_metadata_entry(buffer, entry.tag, out.data(), n) == 0;
            }
            case TYPE_FLOAT: {
                std::vector<float> out(v.begin(), v.end());
                return add_camera_metadata_entry(buffer, entry.tag, out.data(), n) == 0;
            }
            case TYPE_INT64: {
                std::vector<int64_t> out(v.begin(), v.end());
                return add_camera_metadata_entry(buffer, entry.tag, out.data(), n) == 0;
            }
            case TYPE_DOUBLE: return add_camera_metadata_entry(buffer, entry.tag, v.data(), n) == 0;
            case TYPE_RATIONAL: {
                std::vector<camera_metadata_rational_t> out;
                for (size_t index = 0; index + 1 < v.size(); index += 2) {
                    out.push_back({static_cast<int32_t>(v[index]), static_cast<int32_t>(v[index + 1])});
                }
                return add_camera_metadata_entry(buffer, entry.tag, out.data(), n) == 0;
            }
            default: return false;
        }
    }

    std::vector<Entry> entries_;
};

/// The keys of AOSP's kKeysNeedingPermission (CameraProviderManager) a camera of ours can list.
const std::vector<uint32_t> kNeedingPermission = {ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE,
                                                  ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE};

}  // namespace

const std::vector<int32_t> &request_keys() {
    static const std::vector<int32_t> keys = {
        ANDROID_COLOR_CORRECTION_ABERRATION_MODE, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, ANDROID_CONTROL_AE_REGIONS, ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_REGIONS, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_CAPTURE_INTENT, ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, ANDROID_CONTROL_ZOOM_RATIO,
        ANDROID_EDGE_MODE, ANDROID_FLASH_MODE, ANDROID_HOT_PIXEL_MODE, ANDROID_JPEG_GPS_COORDINATES,
        ANDROID_JPEG_GPS_PROCESSING_METHOD, ANDROID_JPEG_GPS_TIMESTAMP, ANDROID_JPEG_ORIENTATION, ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY, ANDROID_JPEG_THUMBNAIL_SIZE, ANDROID_LENS_APERTURE,
        ANDROID_LENS_FILTER_DENSITY, ANDROID_LENS_FOCAL_LENGTH, ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE, ANDROID_SCALER_CROP_REGION, ANDROID_SENSOR_TEST_PATTERN_MODE,
        ANDROID_SHADING_MODE, ANDROID_STATISTICS_FACE_DETECT_MODE, ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
        ANDROID_STATISTICS_LENS_SHADING_MAP_MODE, ANDROID_BLACK_LEVEL_LOCK,
    };
    return keys;
}

const std::vector<int32_t> &result_keys() {
    static const std::vector<int32_t> keys = [] {
        std::vector<int32_t> out = request_keys();
        for (const int32_t key : {ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AWB_STATE,
                                  ANDROID_FLASH_STATE, ANDROID_LENS_STATE, ANDROID_LENS_FOCUS_DISTANCE,
                                  ANDROID_LENS_FOCUS_RANGE, ANDROID_REQUEST_PIPELINE_DEPTH, ANDROID_SENSOR_TIMESTAMP,
                                  ANDROID_SENSOR_EXPOSURE_TIME, ANDROID_SENSOR_SENSITIVITY,
                                  ANDROID_SENSOR_FRAME_DURATION, ANDROID_SENSOR_ROLLING_SHUTTER_SKEW,
                                  ANDROID_STATISTICS_FACE_RECTANGLES, ANDROID_STATISTICS_FACE_SCORES,
                                  ANDROID_STATISTICS_SCENE_FLICKER}) {
            out.push_back(key);
        }
        return out;
    }();
    return keys;
}

camera_metadata_t *default_request(const Facts &facts, int template_id) {
    const StaticInfo &info = facts.info;
    constexpr int kPreview = 1, kRecord = 3, kVideoSnapshot = 4;  // 2 is a still's
    if (template_id < kPreview || template_id > kVideoSnapshot) return nullptr;
    const bool video = template_id == kRecord || template_id == kVideoSnapshot;
    const std::vector<int32_t> &af = *info.af_modes;
    const auto has = [&af](int32_t mode) { return std::find(af.begin(), af.end(), mode) != af.end(); };
    int32_t af_mode = ANDROID_CONTROL_AF_MODE_OFF;
    const int32_t wanted =
            video ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    if (has(wanted)) af_mode = wanted;
    else if (has(ANDROID_CONTROL_AF_MODE_AUTO)) af_mode = ANDROID_CONTROL_AF_MODE_AUTO;
    // The frame rate range: a fixed one for video (the highest fixed), else the widest with the highest maximum.
    int32_t fps_min = 0, fps_max = 0;
    for (size_t index = 0; index + 1 < info.fps_ranges.size(); index += 2) {
        const int32_t low = info.fps_ranges[index], high = info.fps_ranges[index + 1];
        const bool better = video ? (low == high && high > fps_max)
                                  : (high > fps_max || (high == fps_max && low < fps_min));
        if (fps_max == 0 || better) fps_min = low, fps_max = high;
    }
    Builder b;
    b.put(ANDROID_CONTROL_CAPTURE_INTENT, {static_cast<double>(template_id)});
    b.put(ANDROID_CONTROL_MODE, {ANDROID_CONTROL_MODE_AUTO});
    b.put(ANDROID_CONTROL_AE_MODE, {ANDROID_CONTROL_AE_MODE_ON});
    b.put(ANDROID_CONTROL_AE_LOCK, {ANDROID_CONTROL_AE_LOCK_OFF});
    b.put(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, {0});
    b.put(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, {static_cast<double>(fps_min), static_cast<double>(fps_max)});
    b.put(ANDROID_CONTROL_AE_ANTIBANDING_MODE, {ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    b.put(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, {ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE});
    b.put(ANDROID_CONTROL_AF_MODE, {static_cast<double>(af_mode)});
    b.put(ANDROID_CONTROL_AF_TRIGGER, {ANDROID_CONTROL_AF_TRIGGER_IDLE});
    b.put(ANDROID_CONTROL_AWB_MODE, {ANDROID_CONTROL_AWB_MODE_AUTO});
    b.put(ANDROID_CONTROL_AWB_LOCK, {ANDROID_CONTROL_AWB_LOCK_OFF});
    b.put(ANDROID_CONTROL_EFFECT_MODE, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    b.put(ANDROID_CONTROL_SCENE_MODE, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    b.put(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    b.put(ANDROID_CONTROL_ZOOM_RATIO, {1});
    b.put(ANDROID_FLASH_MODE, {ANDROID_FLASH_MODE_OFF});
    b.put(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST});
    b.put(ANDROID_EDGE_MODE, {ANDROID_EDGE_MODE_FAST});
    b.put(ANDROID_NOISE_REDUCTION_MODE, {ANDROID_NOISE_REDUCTION_MODE_FAST});
    b.put(ANDROID_HOT_PIXEL_MODE, {ANDROID_HOT_PIXEL_MODE_FAST});
    b.put(ANDROID_SHADING_MODE, {ANDROID_SHADING_MODE_FAST});
    b.put(ANDROID_STATISTICS_FACE_DETECT_MODE, {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    b.put(ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE, {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    b.put(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE, {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    b.put(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    b.put(ANDROID_LENS_FOCAL_LENGTH, {info.preview_focal_length});
    b.put(ANDROID_LENS_APERTURE, {info.apertures.empty() ? 2.0 : info.apertures[0]});
    b.put(ANDROID_LENS_FILTER_DENSITY, {0});
    b.put(ANDROID_SENSOR_TEST_PATTERN_MODE, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});
    b.put(ANDROID_SCALER_CROP_REGION, {static_cast<double>(info.active_array[0]),
                                       static_cast<double>(info.active_array[1]),
                                       static_cast<double>(info.active_array[2]),
                                       static_cast<double>(info.active_array[3])});
    b.put(ANDROID_JPEG_QUALITY, {95});
    b.put(ANDROID_JPEG_THUMBNAIL_QUALITY, {90});
    b.put(ANDROID_JPEG_ORIENTATION, {0});
    if (info.thumbnail_sizes.size() >= 2) {
        b.put(ANDROID_JPEG_THUMBNAIL_SIZE, {static_cast<double>(info.thumbnail_sizes[info.thumbnail_sizes.size() - 2]),
                                            static_cast<double>(info.thumbnail_sizes.back())});
    }
    b.put(ANDROID_BLACK_LEVEL_LOCK, {ANDROID_BLACK_LEVEL_LOCK_OFF});
    return b.build();
}

camera_metadata_t *characteristics(const Facts &facts, bool granted) {
    const StaticInfo &info = facts.info;
    Builder b;
    b.put(ANDROID_LENS_FACING, {static_cast<double>(facts.facing)});
    b.put(ANDROID_SENSOR_ORIENTATION, {static_cast<double>(facts.orientation)});
    b.put(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, {ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED});
    b.put(ANDROID_REQUEST_AVAILABLE_CAPABILITIES, {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});

    // The sensor.
    const std::vector<int32_t> active(info.active_array.begin(), info.active_array.end());
    b.put_all(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active);
    b.put_all(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, active);
    b.put(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {static_cast<double>(info.pixel_array[0]),
                                                static_cast<double>(info.pixel_array[1])});
    b.put(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, {info.physical_size[0], info.physical_size[1]});
    b.put(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, {ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME});
    if (info.sensitivity_range) {
        b.put(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, {static_cast<double>((*info.sensitivity_range)[0]),
                                                      static_cast<double>((*info.sensitivity_range)[1])});
    }
    if (info.exposure_range) {
        b.put(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, {static_cast<double>((*info.exposure_range)[0]),
                                                        static_cast<double>((*info.exposure_range)[1])});
    }
    int32_t slowest_fps = 0;
    for (size_t index = 0; index + 1 < info.fps_ranges.size(); index += 2) {
        if (slowest_fps == 0 || info.fps_ranges[index] < slowest_fps) slowest_fps = info.fps_ranges[index];
    }
    b.put(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, {slowest_fps > 0 ? 1e9 / slowest_fps : 1e9});
    b.put(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});

    // The lens.
    b.put_all(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, info.focal_lengths);
    b.put_all(ANDROID_LENS_INFO_AVAILABLE_APERTURES, info.apertures.empty() ? std::vector<float>{2.0f}
                                                                             : info.apertures);
    b.put(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, {0});
    b.put(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    b.put(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, {static_cast<double>(info.focus_calibration.value_or(0))});
    b.put(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, {info.min_focus_distance.value_or(0)});

    // 3A and the control modes.
    b.put_all(ANDROID_CONTROL_AF_AVAILABLE_MODES, *info.af_modes);
    b.put_all(ANDROID_CONTROL_AE_AVAILABLE_MODES, *info.ae_modes);
    b.put_all(ANDROID_CONTROL_AWB_AVAILABLE_MODES, *info.awb_modes);
    b.put_all(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, *info.antibanding_modes);
    b.put_all(ANDROID_CONTROL_AVAILABLE_EFFECTS, *info.effects);
    b.put_all(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, *info.scene_modes);
    b.put_all(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, *info.video_stabilization_modes);
    b.put_all(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, info.fps_ranges);
    b.put(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {static_cast<double>(info.ae_compensation_range[0]),
                                                  static_cast<double>(info.ae_compensation_range[1])});
    b.put(ANDROID_CONTROL_AE_COMPENSATION_STEP, {static_cast<double>(info.ae_compensation_step[0]),
                                                 static_cast<double>(info.ae_compensation_step[1])});
    b.put(ANDROID_CONTROL_AE_LOCK_AVAILABLE, {info.ae_lock_available.value_or(false) ? 1.0 : 0.0});
    b.put(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, {info.awb_lock_available.value_or(false) ? 1.0 : 0.0});
    b.put(ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_AUTO});
    b.put(ANDROID_CONTROL_MAX_REGIONS, {static_cast<double>(info.max_regions[0]),
                                        static_cast<double>(info.max_regions[1]),
                                        static_cast<double>(info.max_regions[2])});
    b.put(ANDROID_CONTROL_ZOOM_RATIO_RANGE, {info.min_zoom, info.max_digital_zoom});
    b.put(ANDROID_FLASH_INFO_AVAILABLE, {info.flash_available.value_or(false) ? 1.0 : 0.0});
    b.put_all(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, *info.face_detect_modes);
    b.put(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, {static_cast<double>(info.max_faces.value_or(0))});
    b.put(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES, {0});
    b.put(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES, {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});

    // Processing: OFF and FAST.
    b.put(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, {0, 1});
    b.put(ANDROID_EDGE_AVAILABLE_EDGE_MODES, {0, 1});
    b.put(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, {0, 1});
    b.put(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, {0, 1});
    b.put(ANDROID_SHADING_AVAILABLE_MODES, {0, 1});

    // Streams: each size of the facts as an output, its least frame duration and, for a JPEG, its stall.
    std::vector<double> configurations, durations, stalls;
    int64_t largest_jpeg = 0;
    for (const StaticInfo::Stream &stream : info.streams) {
        configurations.insert(configurations.end(), {static_cast<double>(stream.format),
                                                     static_cast<double>(stream.width),
                                                     static_cast<double>(stream.height),
                                                     ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
        if (stream.format == kBlob) {
            largest_jpeg = std::max<int64_t>(largest_jpeg, int64_t{stream.width} * stream.height);
        }
    }
    for (const StaticInfo::Duration &each : info.min_durations) {
        durations.insert(durations.end(), {static_cast<double>(each.format), static_cast<double>(each.width),
                                           static_cast<double>(each.height), static_cast<double>(each.duration)});
    }
    for (const StaticInfo::Duration &each : info.stall_durations) {
        stalls.insert(stalls.end(), {static_cast<double>(each.format), static_cast<double>(each.width),
                                     static_cast<double>(each.height), static_cast<double>(each.duration)});
    }
    b.put(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configurations);
    b.put(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations);
    b.put(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stalls);
    b.put(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, {info.max_digital_zoom});
    b.put(ANDROID_SCALER_CROPPING_TYPE, {ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY});
    b.put_all(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, info.thumbnail_sizes);
    // A JPEG buffer's size, as the emulator's HAL bounds it: one and a half bytes a pixel of the largest still.
    b.put(ANDROID_JPEG_MAX_SIZE, {static_cast<double>(std::max<int64_t>(largest_jpeg * 3 / 2, 64 * 1024))});

    // The request pipeline.
    b.put(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 3, 1});  // RAW, processed, stalling (JPEG)
    b.put(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, {0});
    b.put(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, {4});
    b.put(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, {1});
    b.put(ANDROID_SYNC_MAX_LATENCY, {ANDROID_SYNC_MAX_LATENCY_UNKNOWN});
    b.put_all(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, request_keys());
    b.put_all(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, result_keys());

    std::vector<int32_t> needing;
    for (const uint32_t tag : kNeedingPermission) {
        if (b.has(tag)) needing.push_back(static_cast<int32_t>(tag));
    }
    std::vector<int32_t> keys = b.tags();
    keys.push_back(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
    b.put_all(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, keys);
    if (!granted && !needing.empty()) {
        for (const int32_t tag : needing) b.drop(static_cast<uint32_t>(tag));
        b.put_all(ANDROID_REQUEST_CHARACTERISTIC_KEYS_NEEDING_PERMISSION, needing);
    }
    return b.build();
}

}  // namespace minato::camera
