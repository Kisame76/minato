// The guest's video encoders (ADR-0060, the encoders' amendment): the process's encoders by the runtime's IDs; the
// host's encoders (apkrt.h's apkrt_video_encoders) encode.
#pragma once

#include <cstdint>

namespace apkrt::video_encoders {

/// video_encoder (guest_interface.h): `op` with its argument, an ID or the address of a struct apkrt_video_encoder.
long call(std::uint64_t op, std::uint64_t argument);

}  // namespace apkrt::video_encoders
