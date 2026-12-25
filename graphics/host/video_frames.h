/* graphics/host's drawing of a video image into the guest's surfaces (ADR-0060 e2c and e2c3), which the video
   decoders (video_decoder.m) and the media players (media_player.m, ADR-0060 e2e1) share: an NV12 image ('420v' or
   '420f', IOSurface-backed) into a hardware buffer of the guest's or into a host window, as video_decoder.m's comment
   has it; and the way back, a hardware buffer into an NV12 image, for the video encoders (video_encoder.m). All run
   on the guest's thread inside its syscall, never throw, and answer -EIO in the background. */
#pragma once

#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdint.h>

#include "APKRuntime/apkrt.h"

/* VideoToolbox's VP9 decoder for this process, which AVFoundation then uses too: iOS has it from 26.2 on, for a process
   that asked for it. Once; without an effect where there is none. */
void minato_video_register_decoders(void);

/* The image drawn into the target, scaled to its size: 0; -EINVAL for a target of another table, more than one
   layer, a format the host does not draw into or a surface Metal cannot wrap; -EIO. A YUV 420 target's copy takes
   `*transfer`, a VTPixelTransferSession made at the first, which the caller keeps and releases. */
int minato_video_frame_render(CVPixelBufferRef image, const struct apkrt_video_target *target,
                              VTPixelTransferSessionRef *transfer);

/* The guest's hardware buffer drawn into the NV12 image, scaled to its size: 0; -EINVAL for a buffer as above; -EIO.
   RGBA becomes the image's range by `standard`, MediaFormat's KEY_COLOR_STANDARD (0: BT.709 from 720 rows on, else
   BT.601); a YUV 420 buffer's copy takes `*transfer` as above. */
int minato_video_frame_read(const struct apkrt_video_target *source, CVPixelBufferRef image, uint8_t standard,
                            VTPixelTransferSessionRef *transfer);

/* The image drawn into the host window of ID `window`, presented at `time_ns` (CLOCK_UPTIME_RAW; 0 at once) and
   scaled and turned by `flags` (APKRT_VIDEO_DECODER_CROP and APKRT_CAMERA_TRANSFORM's bits, or 0): 0; -EINVAL for
   other flags, a window without a Metal layer or an image Metal cannot wrap; -ENODEV for a window that is not there;
   -EIO. `*cropped_window` is the window the caller's last render left cropped, given back stretched at a switch to
   another and updated. */
int minato_video_frame_render_window(CVPixelBufferRef image, uint64_t window, int64_t time_ns, uint32_t flags,
                                     uint64_t *cropped_window);

/* The window given back stretched, Core Animation's default, when a render left it cropped (the caller's end). */
void minato_video_frame_give_back_gravity(uint64_t window);
