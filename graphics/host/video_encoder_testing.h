/* graphics.video_encoder_asan's way into graphics/host's video encoders (video_encoder.m, ADR-0060's encoders):
   VideoToolbox's encode call replaced, so that a test makes the answer iOS gives in the background (a session that is
   no longer valid) at will. Only that test's own build of video_encoder.m has it (MINATO_VIDEO_ENCODER_TESTING), not
   the library the app links. */
#pragma once

#include <VideoToolbox/VideoToolbox.h>

typedef OSStatus (*minato_video_encode_function)(VTCompressionSessionRef session, CVImageBufferRef image, CMTime time,
                                                 CMTime duration, CFDictionaryRef properties, void *frame_context,
                                                 VTEncodeInfoFlags *info);

#ifdef MINATO_VIDEO_ENCODER_TESTING
/* Every later encode goes to `encode`, or to VideoToolbox's VTCompressionSessionEncodeFrame again for NULL. */
void minato_video_encoder_set_encode_for_testing(minato_video_encode_function encode);
#endif
