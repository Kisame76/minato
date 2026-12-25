/* graphics/host's video decoders (ADR-0060 e2b3), which minato_graphics_set_providers gives the runtime
   (apkrt_set_video_decoders, whose contract they keep): one VTDecompressionSession per decoder, H.264 and HEVC, and
   VP9 and AV1 where VideoToolbox decodes them on this device (create refuses them elsewhere).
   - Input: an access unit in Annex B, as MediaCodec takes it. Its parameter sets (H.264's SPS and PPS, HEVC's VPS,
     SPS and PPS), from the codec data or in the stream, are kept by their IDs (video_parameters.c). The format
     description has the active SPS, the one the access unit's first slice names through its PPS, with every PPS that
     names it and HEVC's VPS that it names: VideoToolbox takes the size from the first SPS, so that an older one beside
     it would lose every frame of a stream that goes on in another size under another ID. Where these change, a new
     session decodes the unit, after the old one's frames; a set that comes again as it was (H.264's nal_ref_idc aside),
     or that the active one has no part in, changes nothing. Without a slice whose sets can be read, all of them. Access
     unit delimiters go; the other NAL units are decoded, each with a 4-byte length as VideoToolbox takes them. A
     unit before any parameter set, or one VideoToolbox refuses, decodes to nothing, as garbage does on Android's
     software decoder [inferred].
   - VP9 and AV1 have no NAL units: a unit (a VP9 frame or superframe, an AV1 temporal unit) goes to VideoToolbox as it
     is, under a format description with the stream's size, depth, chroma and range, which VP9's key frames and AV1's
     sequence headers give (video_parameters.c). A key frame of another size or kind starts a new session, after the old
     one's frames. A unit gives out one picture at most, a VP9 superframe its last, as libvpx does [read].
   - What VP9 and AV1 cannot decode [verified on Android 15: media-codec-vp9-av1-test]: a VP9 unit VideoToolbox
     refuses, or one before any key frame, ends the stream in an error, which peek answers (-EIO) after the frames
     before it, as Android's codec goes to its error state; AV1's frames without their references are missing alone.
     A stream VideoToolbox makes no session for (a size, a depth or a chroma it does not take) is the same error, so
     that an app falls back instead of waiting. VideoToolbox refuses VP9 frames that change the size without being key
     frames (an encoder's own downscaling), a stream that starts with an intra-only frame and, on the devices seen, VP9
     of an odd width or height. No error: VP9's units up to the next key frame after a flush or after iOS ended the
     session, whose references went with it; those frames are missing.
   - Output: VideoToolbox's native 4:2:0 ('420v' or '420f', so that it converts nothing) copied into NV12 frames of
     the host's own, in presentation order, as Android's decoders hand them out: decoded frames are held, sorted by
     time, while there are no more of them than the reorder depth of the active SPS, the one the access unit's first
     slice names through its PPS (video_parameters.c: 16 where it cannot be read), and the earliest becomes ready when
     one more comes. Once eight frames are ready, a queue answers -EAGAIN until frames are popped, as it does while
     VideoToolbox has eight units and the reorder depth's (which its temporal processing may hold), but never for the
     end of the stream alone, which makes VideoToolbox hand them out: a decoder has at most those units' frames, the
     held ones and eight ready ones more. A decoded image beyond the
     runtime's limits (APKRT_VIDEO_DECODER_MAX_DIMENSION) or not 4:2:0 in two planes of 8 bits is dropped, so that no
     frame reaches the runtime that it would refuse. The crop is the picture's whole size, which VideoToolbox's
     buffers have.
   - The end of the stream: the delayed frames, then a frame of size 0 with APKRT_VIDEO_DECODER_END_OF_STREAM.
   - A decoder for a surface (APKRT_VIDEO_DECODER_SURFACE, ADR-0060 e2c) keeps VideoToolbox's image instead of a copy:
     peek gives the frame a token of the decoder's, pop puts it among the waiting ones (at most
     APKRT_VIDEO_DECODER_MAX_WAITING, peek -EAGAIN past them), and render draws it into the guest's hardware buffer, a
     slot of the surface's queue, by one copy on the GPU (decision 3), scaled to its size: VTPixelTransferSession into
     a YUV 420 buffer ('420v', an ImageReader's), and our Metal pass into an RGBA one (a SurfaceTexture's, a
     TextureView's, an RGBA reader's; RGBX and PRIVATE are 'RGBA' too): the image's planes as R8 and RG8 textures,
     chroma filtered linearly, through the matrix of its attachments (BT.601, BT.709 or BT.2020; without one BT.601
     below 720 rows and BT.709 from there, as Android takes an unspecified stream) and its range (video for '420v',
     full for '420f'), alpha 1. The pass ends before render returns, as Minato's queues have no fences. In the
     background render answers -EIO without the GPU, and a provider of "scheduled" waits for the renders that began
     before it (ADR-0032, decision 6); a surface Metal cannot wrap (a side past 16384, rows off its alignment) answers
     -EINVAL or -EIO, never Metal's abort.
   - render_window (ADR-0060 e2c3) draws a waiting frame into a host window (a SurfaceView's or the activity's, found
     by its ID with apkrt_window_layer): the next drawable of its layer, BGRA8Unorm as window.m's and of the frame's
     size, as Android's codec sets the surface's buffers to it, by a render pass of the same conversion, the layer's
     gravity stretching the frame to the window (SCALE_TO_FIT) or filling it cropped (SCALE_TO_FIT_WITH_CROPPING),
     given back stretched at the decoder's end or its switch to another window;
     presented at once or at the time asked (the guest's CLOCK_MONOTONIC is Darwin's CLOCK_UPTIME_RAW, Core
     Animation's host time; more than a second ahead at once, as Android's), shown again with its drawable when
     window.m's hide rule hid the layer, and counted for the window. It is in flight from its drawable on, as
     window.m's present, and its command buffer is scheduled before render_window returns, so the same provider of
     "scheduled" covers it; it keeps the image until the GPU read it. In the background it answers -EIO without the
     GPU, -ENODEV for a window that is gone and -EINVAL for one without a Metal layer (apk-run's).
   - Each unit in VideoToolbox has a token of its own, which its call back or its refusal ends once. A flush or a
     destroy ends every token, so that no frame of its earlier input comes after it, waits for VideoToolbox's frames in
     flight and ends the session; a flush's next input makes a new one, as the next unit does after VideoToolbox ended
     a session (iOS in the background) or found its decoder broken. Whenever a session ends, its units' tokens end (no
     call back may come for them), and the frames it held are ready, before any frame of the next session, whose
     reorder depth applies from then on.
   VideoToolbox calls back on threads of its own; a decoder's mutex guards its frames, tokens and reorder depth and is
   never held across a call into VideoToolbox. The runtime calls a decoder's functions one at a time, from the guest's
   syscall: no Objective-C exception leaves them (an allocation that fails answers -ENOMEM, anything else thrown
   -EIO), and the mutex is let go on the way out of one. ARC, with -fobjc-arc-exceptions. */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>

#include <pthread.h>
#include <simd/simd.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"
#include "present_pace.h"
#include "video_decoder_testing.h"
#include "video_frames.h"
#include "video_parameters.h"

/* Linux's errno values, which the guest gets. */
enum { linux_eio = 5, linux_eagain = 11, linux_enomem = 12, linux_enodev = 19, linux_einval = 22 };

/* The decoded frames a decoder holds before a queue waits for pops. */
static const NSUInteger max_frames = 8;

/* The standard's IDs: H.264's SPSs and PPSs (HEVC's are fewer). */
enum { max_sps_ids = 32, max_pps_ids = 256 };

@interface MinatoDecodedFrame : NSObject {
@public
    NSMutableData *bytes;     // a ByteBuffer decoder's frame
    CVPixelBufferRef image;   // a surface decoder's, retained
    struct apkrt_video_frame frame;
}
@end

@implementation MinatoDecodedFrame
- (void)dealloc {
    if (image != NULL) CVPixelBufferRelease(image);
}
@end

@interface MinatoVideoDecoder : NSObject {
@public
    uint32_t type;
    BOOL surface;                       // frames by tokens, for render
    VTPixelTransferSessionRef transfer; // render's into YUV buffers, made at the first; the runtime's thread alone
    uint64_t cropped_window;            // the window a render left cropped (e2c3), given back at the end or a switch
    NSMutableDictionary<NSNumber *, NSData *> *sets[3];  // the stream's VPSs, SPSs and PPSs, by their IDs
    int sps_depth[max_sps_ids];                          // each SPS's reorder depth, -1 for none
    int pps_sps[max_pps_ids];                            // the SPS each PPS names, -1 for none
    int pending_depth;                                   // the active SPS's, for the next unit's session; -1 for none
    int active_sps;                                      // the last slice's, -1 for none
    BOOL parameters_changed;             // a set or the active SPS, since the session's sets were chosen
    BOOL not_now;                        // the last session was not to be had for a reason that is not the stream's
    NSArray<NSData *> *session_sets;     // the session's format description's
    struct minato_stream_config config, session_config;  // VP9's and AV1's: the stream's (a size of 0: none yet), and
                                                         // the session's
    struct minato_stream_config decoded_config;          // the last one VideoToolbox made a session for
    CMVideoFormatDescriptionRef format;
    VTDecompressionSessionRef session;
    pthread_mutex_t mutex;  // for the fields below, VideoToolbox's threads and the runtime's
    NSMutableArray<MinatoDecodedFrame *> *frames;  // ready, in presentation order
    NSMutableArray<MinatoDecodedFrame *> *held;    // decoded, not yet ready, in presentation order
    NSUInteger reorder_depth;                      // the frames held before the earliest is ready
    NSMutableIndexSet *in_flight;                  // the tokens of units in VideoToolbox, not yet called back
    NSUInteger next_token;
    NSUInteger strict_from;  // VP9: the first token whose references are there; NSUIntegerMax: none until a key frame
    BOOL refused;            // VP9's and AV1's stream cannot be decoded: an error once the ready frames are out
    MinatoDecodedFrame *peeked;
    NSMutableDictionary<NSNumber *, MinatoDecodedFrame *> *waiting;  // a surface decoder's popped frames, by token
    uint64_t next_frame_token;
}
@end

@implementation MinatoVideoDecoder
- (instancetype)init {
    self = [super init];
    if (self != nil) {
        pthread_mutex_init(&mutex, NULL);
        frames = [NSMutableArray array];
        held = [NSMutableArray array];
        reorder_depth = 16;
        pending_depth = -1;
        active_sps = -1;
        in_flight = [NSMutableIndexSet indexSet];
        next_token = 1;
        strict_from = NSUIntegerMax;
        waiting = [NSMutableDictionary dictionary];
        next_frame_token = 1;
        for (int kind = 0; kind < 3; kind++) sets[kind] = [NSMutableDictionary dictionary];
        for (int id = 0; id < max_sps_ids; id++) sps_depth[id] = -1;
        for (int id = 0; id < max_pps_ids; id++) pps_sps[id] = -1;
    }
    return self;
}

- (void)dealloc {
    if (session != NULL) {  // ended before, by a destroy; kept as a guard for the call back's context
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (format != NULL) {
        CFRelease(format);
    }
    if (transfer != NULL) {
        VTPixelTransferSessionInvalidate(transfer);
        CFRelease(transfer);
    }
    pthread_mutex_destroy(&mutex);
}
@end

/* VideoToolbox's decode call, or the test's in its place in graphics.video_decoder_asan's own build of this file. */
#ifdef MINATO_VIDEO_DECODER_TESTING
static _Atomic(minato_video_decode_function) decode_function = VTDecompressionSessionDecodeFrame;

void minato_video_decoder_set_decode_for_testing(minato_video_decode_function decode) {
    decode_function = decode != NULL ? decode : VTDecompressionSessionDecodeFrame;
}
#else
static const minato_video_decode_function decode_function = VTDecompressionSessionDecodeFrame;
#endif

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, MinatoVideoDecoder *> *decoders;
static uint64_t last_handle;  // handles count up from 1 and are never used again

/* Runs `work` with the decoder's mutex held, which an exception inside it lets go of too. */
static void locked(MinatoVideoDecoder *decoder, void (^work)(void)) {
    pthread_mutex_lock(&decoder->mutex);
    @try {
        work();
    } @finally {
        pthread_mutex_unlock(&decoder->mutex);
    }
}

/* What was thrown, as the guest's answer: -ENOMEM for memory the host could not get, -EIO for anything else. */
static int exception_errno(id thrown) {
    const BOOL memory =
        [thrown isKindOfClass:[NSException class]] && [((NSException *)thrown).name isEqualToString:NSMallocException];
    return memory ? -linux_enomem : -linux_eio;
}

static MinatoVideoDecoder *find_decoder(uint64_t handle) {
    pthread_mutex_lock(&state_lock);
    MinatoVideoDecoder *decoder = nil;
    @try {
        decoder = decoders[@(handle)];
    } @finally {
        pthread_mutex_unlock(&state_lock);
    }
    return decoder;
}

/* Whether the stream's units have no NAL units and no parameter sets: VP9's frames and AV1's temporal units. */
static BOOL is_plain(uint32_t type) {
    return type == APKRT_VIDEO_DECODER_VP9 || type == APKRT_VIDEO_DECODER_AV1;
}

void minato_video_register_decoders(void) {
    if (@available(iOS 26.2, macOS 11.0, *)) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        });
    }
}

/* Whether VideoToolbox has a decoder for the type here: always for H.264 and HEVC; AV1 from the A17 Pro and the M3 on;
   VP9 once the process has asked for it (iOS 26.2, macOS 11). */
static BOOL is_there(uint32_t type) {
    if (!is_plain(type)) return YES;
    const CMVideoCodecType codec = type == APKRT_VIDEO_DECODER_VP9 ? kCMVideoCodecType_VP9 : kCMVideoCodecType_AV1;
    if (type == APKRT_VIDEO_DECODER_VP9) minato_video_register_decoders();
    return VTIsHardwareDecodeSupported(codec);
}

/* A NAL unit's type, H.264's or HEVC's. */
static unsigned nal_type(uint32_t type, const uint8_t *nal) {
    return type == APKRT_VIDEO_DECODER_HEVC ? (nal[0] >> 1) & 0x3fu : nal[0] & 0x1fu;
}

/* Whether a NAL unit of `kind` is a slice: H.264's types 1 to 5, HEVC's slice segments 0 to 9 and 16 to 21. */
static BOOL is_slice(BOOL hevc, unsigned kind) {
    return hevc ? kind <= 9 || (kind >= 16 && kind <= 21) : kind >= 1 && kind <= 5;
}

/* Calls `each` for every NAL unit of the Annex B bytes, without its start code. */
static void each_nal(const uint8_t *bytes, size_t size, void (^each)(const uint8_t *nal, size_t length)) {
    size_t at = 0, start = SIZE_MAX;
    while (at + 3 <= size) {
        if (bytes[at] == 0 && bytes[at + 1] == 0 && bytes[at + 2] == 1) {
            if (start != SIZE_MAX) {
                size_t end = at;
                while (end > start && bytes[end - 1] == 0) end--;  // a 4-byte start code's leading zero
                if (end > start) each(bytes + start, end - start);
            }
            at += 3;
            start = at;
        } else {
            at++;
        }
    }
    if (start != SIZE_MAX && start < size) each(bytes + start, size - start);
}

/* Whether two parameter sets are the same, H.264's nal_ref_idc bits aside. */
static BOOL same_set(NSData *a, NSData *b, BOOL hevc) {
    if (a == nil || b == nil || a.length != b.length || a.length == 0) return NO;
    const uint8_t *x = a.bytes, *y = b.bytes;
    const uint8_t mask = hevc ? 0xff : 0x1f;
    return (x[0] & mask) == (y[0] & mask) && memcmp(x + 1, y + 1, a.length - 1) == 0;
}

/* read_units for VP9 and AV1: the configuration a unit brings, and the unit as it is. A record alone (WebM's
   CodecPrivate, vpcC, av1C), as MediaCodec's codec data, is no unit to decode. */
static void read_plain(MinatoVideoDecoder *decoder, const uint8_t *bytes, size_t size, NSMutableData *units) {
    if (size == 0) return;
    const BOOL vp9 = decoder->type == APKRT_VIDEO_DECODER_VP9;
    struct minato_stream_config config;
    if (vp9 ? minato_vp9_config(bytes, size, &config) : minato_av1_config(bytes, size, &config)) {
        if (memcmp(&config, &decoder->config, sizeof config) != 0) {
            decoder->config = config, decoder->parameters_changed = YES;
        }
        if (vp9) {
            locked(decoder, ^{
                decoder->strict_from = decoder->next_token;
            });
        }
    }
    decoder->pending_depth = 0;  // each unit gives out one frame, in their order
    if (vp9 ? bytes[0] >> 6 == 2 : (bytes[0] & 0x80) == 0) [units appendBytes:bytes length:size];
}

/* Takes the stream's parameter sets in by their IDs; appends its other units, each with a 4-byte length, to `units`.
   The first slice's PPS names the active SPS, whose reorder depth the unit's session takes. */
static void read_units(MinatoVideoDecoder *decoder, const uint8_t *bytes, size_t size, NSMutableData *units) {
    if (is_plain(decoder->type)) {
        read_plain(decoder, bytes, size, units);
        return;
    }
    __block BOOL sliced = NO;
    each_nal(bytes, size, ^(const uint8_t *nal, size_t length) {
        const unsigned kind = nal_type(decoder->type, nal);
        const BOOL hevc = decoder->type == APKRT_VIDEO_DECODER_HEVC;
        int which = -1;  // VPS 0, SPS 1, PPS 2
        if (hevc ? kind == 32 : NO) {
            which = 0;
        } else if (hevc ? kind == 33 : kind == 7) {
            which = 1;
        } else if (hevc ? kind == 34 : kind == 8) {
            which = 2;
        }
        if (which >= 0) {
            const int id = hevc ? minato_hevc_parameter_set_id(nal, length) : minato_avc_parameter_set_id(nal, length);
            if (id < 0) return;  // a set it cannot read: VideoToolbox would refuse it too
            @autoreleasepool {
                NSData *data = [NSData dataWithBytes:nal length:length];
                if (same_set(decoder->sets[which][@(id)], data, hevc)) return;
                decoder->sets[which][@(id)] = data;
                decoder->parameters_changed = YES;
            }
            if (which == 1 && id < max_sps_ids) {
                const int depth = hevc ? minato_hevc_reorder_depth(nal, length) : minato_avc_reorder_depth(nal, length);
                decoder->sps_depth[id] = depth >= 0 ? depth : 16;
            } else if (which == 2 && id < max_pps_ids) {
                decoder->pps_sps[id] = hevc ? minato_hevc_pps_sps_id(nal, length) : minato_avc_pps_sps_id(nal, length);
            }
            return;
        }
        if (hevc ? kind == 35 : kind == 9) {
            return;  // an access unit delimiter
        }
        if (!sliced && is_slice(hevc, kind)) {
            sliced = YES;
            const int pps = hevc ? minato_hevc_slice_pps_id(nal, length) : minato_avc_slice_pps_id(nal, length);
            const int sps = pps >= 0 && pps < max_pps_ids ? decoder->pps_sps[pps] : -1;
            const int depth = sps >= 0 && sps < max_sps_ids ? decoder->sps_depth[sps] : -1;
            if (depth >= 0) decoder->pending_depth = depth;  // after the old session's frames
            if (sps != decoder->active_sps) decoder->active_sps = sps, decoder->parameters_changed = YES;
        }
        if (length > UINT32_MAX) return;
        const uint8_t length_bytes[4] = {(uint8_t)(length >> 24), (uint8_t)(length >> 16), (uint8_t)(length >> 8),
                                         (uint8_t)length};
        [units appendBytes:length_bytes length:4];
        [units appendBytes:nal length:length];
    });
}

/* Inserts `frame` into `list` by its time. */
static void insert_by_time(NSMutableArray<MinatoDecodedFrame *> *list, MinatoDecodedFrame *frame) {
    NSUInteger at = list.count;
    while (at > 0 && list[at - 1]->frame.time_us > frame->frame.time_us) at--;
    [list insertObject:frame atIndex:at];
}

/* Moves the earliest held frames to the ready ones while more than `keep` are held, with the decoder's mutex held. */
static void release_held(MinatoVideoDecoder *decoder, NSUInteger keep) {
    while (decoder->held.count > keep) {
        [decoder->frames addObject:decoder->held[0]];
        [decoder->held removeObjectAtIndex:0];
    }
}

/* The stream ends in an error after the frames that are there, with the decoder's mutex held. */
static void refuse(MinatoVideoDecoder *decoder) {
    decoder->refused = YES;
    release_held(decoder, 0);
}

/* Whether VideoToolbox's answer for a unit says that it cannot decode it, and not that its session is gone. */
static BOOL is_undecodable(OSStatus status) {
    return status == kVTVideoDecoderBadDataErr || status == kVTVideoDecoderUnsupportedDataFormatErr;
}

/* An NV12 frame of the decoder's from a decoded image, or nil. */
static MinatoDecodedFrame *copy_image(CVImageBufferRef image, int64_t time_us) {
    const OSType pixels = CVPixelBufferGetPixelFormatType(image);
    if (CVPixelBufferGetPlaneCount(image) != 2 || (pixels != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
                                                   pixels != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)) {
        return nil;
    }
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return nil;
    const size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
    const size_t luma_row = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    const size_t chroma_row = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
    const size_t stride = luma_row > chroma_row ? luma_row : chroma_row, chroma_rows = (height + 1) / 2;
    const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
    MinatoDecodedFrame *made = nil;
    // The runtime's limits, so that it never refuses a frame of ours (frame_bytes in runtime/src/video_decoders.cpp).
    const size_t limit = APKRT_VIDEO_DECODER_MAX_DIMENSION;
    NSMutableData *bytes = nil;
    @try {
        if (width > 0 && height > 0 && width <= limit && height <= limit && stride >= width && stride <= 4 * limit &&
            luma != NULL && chroma != NULL && CVPixelBufferGetHeightOfPlane(image, 0) >= height &&
            CVPixelBufferGetHeightOfPlane(image, 1) >= chroma_rows &&
            (bytes = [NSMutableData dataWithLength:stride * (height + chroma_rows)]) != nil) {
            made = [MinatoDecodedFrame new];
            made->bytes = bytes;
            uint8_t *out = made->bytes.mutableBytes;
            for (size_t row = 0; row < height; row++) {
                memcpy(out + row * stride, luma + row * luma_row, luma_row);
            }
            for (size_t row = 0; row < chroma_rows; row++) {
                memcpy(out + (height + row) * stride, chroma + row * chroma_row, chroma_row);
            }
            made->frame = (struct apkrt_video_frame){
                .size = made->bytes.length, .width = (uint32_t)width, .height = (uint32_t)height,
                .stride = (uint32_t)stride, .slice_height = (uint32_t)height, .crop_right = (uint16_t)(width - 1),
                .crop_bottom = (uint16_t)(height - 1), .time_us = time_us};
        }
    } @catch (id thrown) {
        made = nil;  // the frame's memory could not be had: it is dropped
    } @finally {
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    }
    return made;
}

/* A surface decoder's frame of a decoded image, which it keeps, or nil: the same images copy_image takes. */
static MinatoDecodedFrame *keep_image(CVImageBufferRef image, int64_t time_us) {
    const OSType pixels = CVPixelBufferGetPixelFormatType(image);
    const size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
    const size_t limit = APKRT_VIDEO_DECODER_MAX_DIMENSION;
    if (CVPixelBufferGetPlaneCount(image) != 2 ||
        (pixels != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
         pixels != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
        width == 0 || height == 0 || width > limit || height > limit) {
        return nil;
    }
    MinatoDecodedFrame *made = nil;
    @try {
        made = [MinatoDecodedFrame new];
    } @catch (id thrown) {
        return nil;
    }
    made->image = CVPixelBufferRetain(image);
    made->frame = (struct apkrt_video_frame){.width = (uint32_t)width, .height = (uint32_t)height,
                                             .crop_right = (uint16_t)(width - 1), .crop_bottom = (uint16_t)(height - 1),
                                             .time_us = time_us};
    return made;
}

/* VideoToolbox's answer for one unit: its frame is held, and the earliest one becomes ready past the reorder depth. */
static void decoded(void *context, void *frame_context, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime time, CMTime duration) {
    (void)duration;
    MinatoVideoDecoder *decoder = (__bridge MinatoVideoDecoder *)context;
    @autoreleasepool {
        const int64_t time_us =
            CMTimeConvertScale(time, 1000000, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value;
        const BOOL kept = status == noErr && image != NULL && (flags & kVTDecodeInfo_FrameDropped) == 0;
        MinatoDecodedFrame *made = !kept ? nil : decoder->surface ? keep_image(image, time_us)
                                                                  : copy_image(image, time_us);
        @try {
            locked(decoder, ^{
                if ([decoder->in_flight containsIndex:(NSUInteger)(uintptr_t)frame_context]) {
                    [decoder->in_flight removeIndex:(NSUInteger)(uintptr_t)frame_context];
                    if (is_undecodable(status) && (NSUInteger)(uintptr_t)frame_context >= decoder->strict_from) {
                        refuse(decoder);
                    }
                    if (made != nil && !decoder->refused) {
                        insert_by_time(decoder->held, made);
                        release_held(decoder, decoder->reorder_depth);
                    }
                }
            });
        } @catch (id thrown) {
            // On VideoToolbox's thread, nothing to answer: the frame is lost, as one VideoToolbox drops.
        }
    }
}

/* Waits for VideoToolbox's frames in flight and ends the session, with the decoder's mutex not held. */
static void end_session(MinatoVideoDecoder *decoder) {
    if (decoder->session == NULL) return;
    VTDecompressionSessionWaitForAsynchronousFrames(decoder->session);
    VTDecompressionSessionInvalidate(decoder->session);
    CFRelease(decoder->session);
    decoder->session = NULL;
}

/* After a session ended: its units' tokens end, so that they count no more and a late call back of one is dropped,
   and the frames it held are ready, before any frame of the next session. */
static void session_gone(MinatoVideoDecoder *decoder) {
    locked(decoder, ^{
        [decoder->in_flight removeAllIndexes];
        release_held(decoder, 0);
    });
}

/* The next session has none of the stream's frames: VP9's units fail until a key frame without an error. */
static void references_gone(MinatoVideoDecoder *decoder) {
    locked(decoder, ^{
        decoder->strict_from = NSUIntegerMax;
    });
}

/* The parameter sets of the active SPS, the VPS first (HEVC), then the SPS and its PPSs by their IDs; every set the
   stream gave while no slice named one. */
static NSArray<NSData *> *active_sets(MinatoVideoDecoder *decoder, BOOL hevc) {
    NSData *sps = decoder->active_sps >= 0 ? decoder->sets[1][@(decoder->active_sps)] : nil;
    // HEVC's sps_video_parameter_set_id: the four bits after the NAL unit's header of two bytes.
    const int vps = hevc && sps.length > 2 ? ((const uint8_t *)sps.bytes)[2] >> 4 : -1;
    NSMutableArray<NSData *> *chosen = [NSMutableArray array];
    for (int which = hevc ? 0 : 1; which < 3; which++) {
        NSArray<NSNumber *> *ids = [decoder->sets[which].allKeys sortedArrayUsingSelector:@selector(compare:)];
        for (NSNumber *id in ids) {
            const int number = id.intValue;
            const BOOL named = which == 0   ? number == vps
                               : which == 1 ? number == decoder->active_sps
                                            : decoder->pps_sps[number] == decoder->active_sps;
            if (sps == nil || named) [chosen addObject:decoder->sets[which][id]];
        }
    }
    return chosen;
}

/* The format description of an H.264 or HEVC stream's parameter sets, or NULL. */
static CMVideoFormatDescriptionRef format_of_sets(NSArray<NSData *> *chosen, BOOL hevc) {
    CMVideoFormatDescriptionRef format = NULL;
    // At most 16 + 32 + 256, which the parser's limits on the IDs keep to; more are refused here as well.
    const uint8_t *sets[16 + 32 + 256];
    size_t sizes[16 + 32 + 256], count = 0;
    for (NSData *data in chosen) {
        if (count == sizeof sets / sizeof *sets) return NULL;
        sets[count] = data.bytes, sizes[count] = data.length, count++;
    }
    const OSStatus status =
        hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, &format)
             : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &format);
    return status == noErr ? format : NULL;
}

/* A VP9 or an AV1 stream's, of its configuration, or NULL. */
static CMVideoFormatDescriptionRef format_of_config(const struct minato_stream_config *config, BOOL vp9) {
    if (config->width > APKRT_VIDEO_DECODER_MAX_DIMENSION || config->height > APKRT_VIDEO_DECODER_MAX_DIMENSION) {
        return NULL;
    }
    NSData *record = [NSData dataWithBytes:config->record length:config->record_size];
    NSDictionary *extensions = @{
        (__bridge id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms:
            @{(vp9 ? @"vpcC" : @"av1C"): record},
    };
    CMVideoFormatDescriptionRef format = NULL;
    const OSStatus status = CMVideoFormatDescriptionCreate(
        NULL, vp9 ? kCMVideoCodecType_VP9 : kCMVideoCodecType_AV1, (int32_t)config->width, (int32_t)config->height,
        (__bridge CFDictionaryRef)extensions, &format);
    return status == noErr ? format : NULL;
}

/* A session for the active parameter sets, or VP9's and AV1's configuration, the old one's frames first; NO while they
   are incomplete or refused. */
static BOOL ensure_session(MinatoVideoDecoder *decoder) {
    if (decoder->session != NULL && !decoder->parameters_changed) return YES;
    const BOOL hevc = decoder->type == APKRT_VIDEO_DECODER_HEVC, plain = is_plain(decoder->type);
    if (plain ? decoder->config.record_size == 0
              : decoder->sets[1].count == 0 || decoder->sets[2].count == 0 || (hevc && decoder->sets[0].count == 0)) {
        return NO;
    }
    NSArray<NSData *> *chosen = plain ? @[] : active_sets(decoder, hevc);
    if (decoder->session != NULL &&
        (plain ? memcmp(&decoder->config, &decoder->session_config, sizeof decoder->config) == 0
               : [chosen isEqualToArray:decoder->session_sets])) {
        decoder->parameters_changed = NO;
        return YES;
    }
    if (decoder->session != NULL) {
        VTDecompressionSessionFinishDelayedFrames(decoder->session);
        end_session(decoder);
        session_gone(decoder);
    }
    decoder->parameters_changed = NO;
    decoder->session_sets = chosen;
    decoder->session_config = decoder->config;
    CMVideoFormatDescriptionRef format =
        plain ? format_of_config(&decoder->config, decoder->type == APKRT_VIDEO_DECODER_VP9)
              : format_of_sets(chosen, hevc);
    if (format == NULL) return NO;
    if (decoder->format != NULL) CFRelease(decoder->format);
    decoder->format = format;
    NSDictionary *attributes = @{
        (id)kCVPixelBufferPixelFormatTypeKey: @[
            @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        ],
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,  // rows Metal wraps, for the RGBA pass
    };
    const VTDecompressionOutputCallbackRecord callback = {decoded, (__bridge void *)decoder};
    VTDecompressionSessionRef session = NULL;
    const OSStatus status =
        VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)attributes, &callback, &session);
    decoder->not_now = status == kVTVideoDecoderNotAvailableNowErr || status == kVTAllocationFailedErr;
    if (status != noErr) return NO;
    decoder->session = session;
    decoder->decoded_config = decoder->config;
    return YES;
}

/* After ensure_session's NO for a unit of VP9 or AV1: whether no later unit of the stream can change it. That is a
   configuration VideoToolbox never made a session for, and a VP9 stream without a key frame. */
static BOOL is_hopeless(MinatoVideoDecoder *decoder) {
    if (!is_plain(decoder->type)) return NO;
    if (decoder->config.record_size == 0) return decoder->strict_from != NSUIntegerMax;
    return !decoder->not_now && memcmp(&decoder->config, &decoder->decoded_config, sizeof decoder->config) != 0;
}

/* Decodes the units of one access unit with its time, under a token of its own. An exception of the decode call goes
   on to the caller, with the unit no more in flight. */
static void decode(MinatoVideoDecoder *decoder, NSData *units, int64_t time_us) {
    CMBlockBufferRef block = NULL;
    if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, units.length, NULL, NULL, 0, units.length,
                                           kCMBlockBufferAssureMemoryNowFlag, &block) != kCMBlockBufferNoErr) {
        return;
    }
    if (CMBlockBufferReplaceDataBytes(units.bytes, block, 0, units.length) != kCMBlockBufferNoErr) {
        CFRelease(block);
        return;
    }
    const CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(time_us, 1000000), kCMTimeInvalid};
    const size_t size = units.length;
    CMSampleBufferRef sample = NULL;
    if (CMSampleBufferCreateReady(NULL, block, decoder->format, 1, 1, &timing, 1, &size, &sample) == noErr) {
        __block NSUInteger token = 0;
        @try {
            locked(decoder, ^{
                token = decoder->next_token++;
                [decoder->in_flight addIndex:token];
            });
        } @catch (id thrown) {
            CFRelease(sample);
            CFRelease(block);
            @throw;
        }
        VTDecodeFrameFlags flags =
            kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_EnableTemporalProcessing;
        // VideoToolbox gives a VP9 frame out that the stream does not show, where it comes as a unit of its own.
        if (decoder->type == APKRT_VIDEO_DECODER_VP9 && minato_vp9_hidden(units.bytes, units.length)) {
            flags |= kVTDecodeFrame_DoNotOutputFrame;
        }
        OSStatus status = noErr;
        @try {
            status = decode_function(decoder->session, sample, flags, (void *)(uintptr_t)token, NULL);
        } @catch (id thrown) {
            status = kVTVideoDecoderBadDataErr;
            @throw;
        } @finally {
            if (status != noErr) {  // no call back comes for it, or one came already: the token ends once
                locked(decoder, ^{
                    [decoder->in_flight removeIndex:token];
                    if (is_undecodable(status) && token >= decoder->strict_from) refuse(decoder);
                });
            }
            CFRelease(sample);
            CFRelease(block);
        }
        if (status == kVTInvalidSessionErr || status == kVTVideoDecoderMalfunctionErr) {
            end_session(decoder);  // iOS ended it in the background, or its decoder broke: the next unit makes one
            session_gone(decoder);
            decoder->parameters_changed = YES;
            references_gone(decoder);
        }
        return;
    }
    CFRelease(block);
}

static int create(void *context, const struct apkrt_video_decoder_description *description, uint64_t *handle) {
    (void)context;
    if ((description->type != APKRT_VIDEO_DECODER_AVC && description->type != APKRT_VIDEO_DECODER_HEVC &&
         !is_plain(description->type)) ||
        !is_there(description->type)) {
        return -linux_einval;
    }
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = [MinatoVideoDecoder new];
            if (decoder == nil) return -linux_enomem;
            decoder->type = description->type;
            decoder->surface = (description->flags & APKRT_VIDEO_DECODER_SURFACE) != 0;
            if (decoder->type == APKRT_VIDEO_DECODER_VP9) decoder->strict_from = 0;
            if (description->codec_data != NULL && description->codec_data_size > 0) {
                NSMutableData *ignored = [NSMutableData data];
                read_units(decoder, description->codec_data, description->codec_data_size, ignored);
            }
            uint64_t made = 0;
            pthread_mutex_lock(&state_lock);
            @try {
                if (decoders == nil) decoders = [NSMutableDictionary dictionary];
                decoders[@(last_handle + 1)] = decoder;
                made = ++last_handle;
            } @finally {
                pthread_mutex_unlock(&state_lock);
            }
            *handle = made;
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static int queue(void *context, uint64_t handle, const void *data, size_t size, int64_t time_us, uint32_t flags) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil) return -linux_einval;
            __block BOOL full = NO, refused = NO;
            locked(decoder, ^{
                refused = decoder->refused;
                full = decoder->frames.count >= max_frames ||
                       (size > 0 && decoder->in_flight.count >= max_frames + decoder->reorder_depth);
            });
            if (full) return -linux_eagain;
            if (refused) return 0;  // peek answers the error, after the frames that are ready
            if (size > 0) {
                NSMutableData *units = [NSMutableData data];
                read_units(decoder, data, size, units);
                if (units.length > 0 && ensure_session(decoder)) {
                    if (decoder->pending_depth >= 0) {
                        const NSUInteger depth = (NSUInteger)decoder->pending_depth;
                        decoder->pending_depth = -1;
                        locked(decoder, ^{
                            decoder->reorder_depth = depth;
                        });
                    }
                    decode(decoder, units, time_us);
                } else if (units.length > 0 && is_hopeless(decoder)) {
                    locked(decoder, ^{
                        refuse(decoder);
                    });
                }
            }
            if ((flags & APKRT_VIDEO_DECODER_END_OF_STREAM) != 0) {
                if (decoder->session != NULL) {
                    VTDecompressionSessionFinishDelayedFrames(decoder->session);
                    VTDecompressionSessionWaitForAsynchronousFrames(decoder->session);
                }
                MinatoDecodedFrame *end = [MinatoDecodedFrame new];
                end->frame =
                    (struct apkrt_video_frame){.time_us = time_us, .flags = APKRT_VIDEO_DECODER_END_OF_STREAM};
                locked(decoder, ^{
                    release_held(decoder, 0);  // every frame has come: the session waited for them
                    if (!decoder->refused) [decoder->frames addObject:end];
                });
            }
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static int peek(void *context, uint64_t handle, struct apkrt_video_frame *frame) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil) return -linux_einval;
            __block int result = -linux_eagain;
            locked(decoder, ^{
                if (decoder->frames.count > 0 && decoder->waiting.count < APKRT_VIDEO_DECODER_MAX_WAITING) {
                    MinatoDecodedFrame *first = decoder->frames[0];
                    if (first->image != NULL && first->frame.token == 0) {
                        first->frame.token = decoder->next_frame_token++;
                    }
                    decoder->peeked = first;
                    *frame = first->frame;
                    frame->data = first->bytes.bytes;
                    result = 0;
                } else if (decoder->frames.count == 0 && decoder->refused) {
                    result = -linux_eio;
                }
            });
            return result;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static void pop(void *context, uint64_t handle) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil) return;
            locked(decoder, ^{
                if (decoder->peeked != nil) {
                    MinatoDecodedFrame *popped = decoder->peeked;
                    if (popped->image != NULL) decoder->waiting[@(popped->frame.token)] = popped;
                    [decoder->frames removeObjectIdenticalTo:popped];
                    decoder->peeked = nil;
                }
            });
        }
    } @catch (id thrown) {
        // Nothing to answer: the frame stays for the next peek.
    }
}

/* Ends every token and drops every frame; the session ends after its frames in flight, which are dropped too. The
   frames go also when something on the way throws, so that no waiting image stays pinned past a flush whose failure
   the runtime hears (it keeps its tokens then, whose render answers -EINVAL and whose discard nothing). */
static void drop_all(MinatoVideoDecoder *decoder) {
    @try {
        locked(decoder, ^{
            [decoder->in_flight removeAllIndexes];
        });
        end_session(decoder);
    } @finally {
        locked(decoder, ^{
            [decoder->frames removeAllObjects];
            [decoder->held removeAllObjects];
            [decoder->in_flight removeAllIndexes];
            [decoder->waiting removeAllObjects];
            decoder->peeked = nil;
            decoder->refused = NO;
        });
    }
}

static int flush(void *context, uint64_t handle) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil) return -linux_einval;
            drop_all(decoder);
            decoder->parameters_changed = YES;  // a new session at the next unit, with the sets the stream had
            references_gone(decoder);
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static void give_back_gravity(uint64_t window);

static void destroy(void *context, uint64_t handle) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil) return;
            @try {
                if (decoder->cropped_window != 0) give_back_gravity(decoder->cropped_window);
                drop_all(decoder);
            } @finally {
                pthread_mutex_lock(&state_lock);
                @try {
                    [decoders removeObjectForKey:@(handle)];
                } @finally {
                    pthread_mutex_unlock(&state_lock);
                }
            }
        }
    } @catch (id thrown) {
        // Nothing to answer: the runtime has let go of the decoder either way.
    }
}

/* The waiting frame of the token, which leaves the waiting ones, or nil. */
static MinatoDecodedFrame *take_waiting(MinatoVideoDecoder *decoder, uint64_t token) {
    __block MinatoDecodedFrame *frame = nil;
    locked(decoder, ^{
        frame = decoder->waiting[@(token)];
        [decoder->waiting removeObjectForKey:@(token)];
    });
    return frame;
}

/* AHardwareBuffer's formats the render draws into: Y8Cb8Cr8_420 (an ImageReader's YUV_420_888, hardware_buffer.m's
   '420v'), and R8G8B8A8, R8G8B8X8 and PRIVATE, which hardware_buffer.m makes as 'RGBA'. */
enum { rgba_format = 1, rgbx_format = 2, private_format = 0x22, yuv_420_format = 0x23 };

/* The Metal pass's conversion: rgb = matrix * (ycbcr - offset), all in 0 to 1, as the kernel's struct. */
struct conversion {
    simd_float3x3 matrix;
    simd_float3 offset;
};

/* minato_rgba_to_nv12 is the way back, for the video encoders: a thread per chroma sample, which writes the luma of its
   four pixels too (ycbcr = matrix * rgb + offset). */
static NSString *const conversion_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Conversion { float3x3 matrix; float3 offset; };\n"
     "kernel void minato_nv12_to_rgba(texture2d<float, access::sample> luma [[texture(0)]],\n"
     "                                texture2d<float, access::sample> chroma [[texture(1)]],\n"
     "                                texture2d<float, access::write> out [[texture(2)]],\n"
     "                                constant Conversion &conversion [[buffer(0)]],\n"
     "                                uint2 at [[thread_position_in_grid]]) {\n"
     "    if (at.x >= out.get_width() || at.y >= out.get_height()) return;\n"
     "    constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);\n"
     "    const float2 place = (float2(at) + 0.5) / float2(out.get_width(), out.get_height());\n"
     "    const float3 ycbcr = float3(luma.sample(linear, place).r, chroma.sample(linear, place).rg);\n"
     "    out.write(float4(clamp(conversion.matrix * (ycbcr - conversion.offset), 0.0, 1.0), 1.0), at);\n"
     "}\n"
     "kernel void minato_rgba_to_nv12(texture2d<float, access::sample> in [[texture(0)]],\n"
     "                                texture2d<float, access::write> luma [[texture(1)]],\n"
     "                                texture2d<float, access::write> chroma [[texture(2)]],\n"
     "                                constant Conversion &conversion [[buffer(0)]],\n"
     "                                uint2 at [[thread_position_in_grid]]) {\n"
     "    constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);\n"
     "    const float2 size = float2(luma.get_width(), luma.get_height());\n"
     "    float3 sum = 0;\n"
     "    for (uint corner = 0; corner < 4; corner++) {\n"
     "        const uint2 pixel = min(at * 2 + uint2(corner & 1, corner >> 1), uint2(size) - 1);\n"
     "        const float3 rgb = in.sample(linear, (float2(pixel) + 0.5) / size).rgb;\n"
     "        const float3 ycbcr = conversion.matrix * rgb + conversion.offset;\n"
     "        luma.write(float4(clamp(ycbcr.x, 0.0, 1.0)), pixel);\n"
     "        sum += ycbcr;\n"
     "    }\n"
     "    chroma.write(float4(clamp(sum.yz / 4, 0.0, 1.0), 0, 1), at);\n"
     "}\n"
     "struct Placed { float4 position [[position]]; float2 place; };\n"
     "vertex Placed minato_window_vertex(uint corner [[vertex_id]], constant uint &transform [[buffer(0)]]) {\n"
     "    const float2 place = float2((corner << 1) & 2, corner & 2);\n"
     "    float2 from = (transform & 4) != 0 ? float2(place.y, 1 - place.x) : place;\n"  // turned 90 clockwise last
     "    if ((transform & 1) != 0) from.x = 1 - from.x;\n"
     "    if ((transform & 2) != 0) from.y = 1 - from.y;\n"
     "    return {float4(place * float2(2, -2) + float2(-1, 1), 0, 1), from};\n"
     "}\n"
     "fragment float4 minato_window_fragment(Placed in [[stage_in]],\n"
     "                                       texture2d<float, access::sample> luma [[texture(0)]],\n"
     "                                       texture2d<float, access::sample> chroma [[texture(1)]],\n"
     "                                       constant Conversion &conversion [[buffer(0)]]) {\n"
     "    constexpr sampler linear(coord::normalized, filter::linear, address::clamp_to_edge);\n"
     "    const float3 ycbcr = float3(luma.sample(linear, in.place).r, chroma.sample(linear, in.place).rg);\n"
     "    return float4(clamp(conversion.matrix * (ycbcr - conversion.offset), 0.0, 1.0), 1.0);\n"
     "}\n";

/* A Metal texture's largest side on Apple's GPUs (hardware_buffer.m makes no image buffer past it). */
static const size_t max_texture_side = 16384;

static id<MTLDevice> metal_device;
static id<MTLCommandQueue> metal_queue;
static id<MTLComputePipelineState> conversion_pipeline;
static id<MTLRenderPipelineState> window_pipeline;  // the same conversion into a window's drawable (e2c3)
static id<MTLComputePipelineState> encoding_pipeline;  // RGBA into an encoder's NV12
static pthread_mutex_t metal_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic BOOL metal_made;

/* The device, its queue and the pass's pipeline, made at the first call that gets them all, under a lock: without a
   device yet it is tried again at the next render, a pipeline that does not compile on the device is not (it would
   compile at every frame); NO without them. */
static BOOL metal_ready(void) {
    if (metal_made) return YES;
    pthread_mutex_lock(&metal_lock);
    @try {
        static BOOL told, pipeline_failed;
        if (!metal_made && !pipeline_failed) {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            id<MTLCommandQueue> queue = [device newCommandQueue];
            NSError *error = nil;
            id<MTLLibrary> library = [device newLibraryWithSource:conversion_source options:nil error:&error];
            id<MTLFunction> kernel = [library newFunctionWithName:@"minato_nv12_to_rgba"];
            id<MTLComputePipelineState> pipeline =
                kernel != nil ? [device newComputePipelineStateWithFunction:kernel error:&error] : nil;
            id<MTLFunction> back = [library newFunctionWithName:@"minato_rgba_to_nv12"];
            id<MTLComputePipelineState> encoding =
                back != nil ? [device newComputePipelineStateWithFunction:back error:&error] : nil;
            MTLRenderPipelineDescriptor *drawing = [[MTLRenderPipelineDescriptor alloc] init];
            drawing.vertexFunction = [library newFunctionWithName:@"minato_window_vertex"];
            drawing.fragmentFunction = [library newFunctionWithName:@"minato_window_fragment"];
            drawing.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> window = drawing.vertexFunction != nil && drawing.fragmentFunction != nil
                                                    ? [device newRenderPipelineStateWithDescriptor:drawing error:&error]
                                                    : nil;
            if (queue != nil && pipeline != nil && window != nil && encoding != nil) {
                metal_device = device;
                metal_queue = queue;
                conversion_pipeline = pipeline;
                window_pipeline = window;
                encoding_pipeline = encoding;
                metal_made = YES;
            } else if (device != nil) {
                pipeline_failed = YES;
            }
            if (!metal_made && !told) {
                told = YES;
                fprintf(stderr, "minato graphics: no video frames into RGBA buffers yet: %s\n",
                        error != nil ? error.localizedDescription.UTF8String : "no Metal device");
            }
        }
    } @finally {
        pthread_mutex_unlock(&metal_lock);
    }
    return metal_made;
}

/* The image's conversion: its matrix by its attachment (or by its height without one) and its range by its format. */
static struct conversion conversion_of(CVPixelBufferRef image) {
    CFTypeRef matrix = CVBufferCopyAttachment(image, kCVImageBufferYCbCrMatrixKey, NULL);
    float kr = 0.299f, kb = 0.114f;  // BT.601
    if (matrix != NULL ? CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)
                       : CVPixelBufferGetHeight(image) >= 720) {
        kr = 0.2126f, kb = 0.0722f;
    } else if (matrix != NULL && CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_2020)) {
        kr = 0.2627f, kb = 0.0593f;
    }
    if (matrix != NULL) CFRelease(matrix);
    const BOOL full = CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    const float y_scale = full ? 1.0f : 255.0f / 219.0f, c_scale = full ? 1.0f : 255.0f / 224.0f;
    const float kg = 1.0f - kr - kb;
    struct conversion made;
    made.matrix = simd_matrix(simd_make_float3(y_scale, y_scale, y_scale),
                              simd_make_float3(0, -2 * kb * (1 - kb) / kg * c_scale, 2 * (1 - kb) * c_scale),
                              simd_make_float3(2 * (1 - kr) * c_scale, -2 * kr * (1 - kr) / kg * c_scale, 0));
    made.offset = simd_make_float3(full ? 0 : 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f);
    return made;
}

/* A texture of the IOSurface's plane, or nil. */
static id<MTLTexture> plane_texture(IOSurfaceRef surface, size_t plane, MTLPixelFormat format, MTLTextureUsage usage) {
    // Metal ends the process at a texture of a surface past its largest side or with rows off its alignment.
    const size_t alignment = [metal_device minimumLinearTextureAlignmentForPixelFormat:format];
    const size_t width = IOSurfaceGetWidthOfPlane(surface, plane), height = IOSurfaceGetHeightOfPlane(surface, plane);
    if (width == 0 || height == 0 || width > max_texture_side || height > max_texture_side || alignment == 0 ||
        IOSurfaceGetBytesPerRowOfPlane(surface, plane) % alignment != 0) {
        return nil;
    }
    MTLTextureDescriptor *descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
    descriptor.usage = usage;
    descriptor.storageMode = MTLStorageModeShared;
    return [metal_device newTextureWithDescriptor:descriptor iosurface:surface plane:plane];
}

/* The image drawn into the RGBA IOSurface by the Metal pass, scaled to its size: 0, or -EIO. */
static int convert_into(CVPixelBufferRef image, IOSurfaceRef surface) {
    IOSurfaceRef source = CVPixelBufferGetIOSurface(image);
    if (!metal_ready() || source == NULL || IOSurfaceGetPlaneCount(source) != 2) return -linux_eio;
    id<MTLTexture> luma = plane_texture(source, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
    id<MTLTexture> chroma = plane_texture(source, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
    id<MTLTexture> out = plane_texture(surface, 0, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderWrite);
    id<MTLCommandBuffer> commands = [metal_queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    if (luma == nil || chroma == nil || out == nil || encoder == nil) {
        [encoder endEncoding];
        return -linux_eio;
    }
    const struct conversion conversion = conversion_of(image);
    [encoder setComputePipelineState:conversion_pipeline];
    [encoder setTexture:luma atIndex:0];
    [encoder setTexture:chroma atIndex:1];
    [encoder setTexture:out atIndex:2];
    [encoder setBytes:&conversion length:sizeof conversion atIndex:0];
    const MTLSize group = MTLSizeMake(16, 16, 1);
    [encoder dispatchThreadgroups:MTLSizeMake((out.width + 15) / 16, (out.height + 15) / 16, 1)
            threadsPerThreadgroup:group];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted ? 0 : -linux_eio;
}

/* The conversion from RGB into the image's range by `standard` (MediaFormat's KEY_COLOR_STANDARD: 1 BT.709, 2 and 4
   BT.601, 6 BT.2020; any other by the image's height, as conversion_of has it). */
static struct conversion conversion_into(CVPixelBufferRef image, uint8_t standard) {
    float kr = 0.299f, kb = 0.114f;
    if (standard == 6) {
        kr = 0.2627f, kb = 0.0593f;
    } else if (standard == 1 || (standard != 2 && standard != 4 && CVPixelBufferGetHeight(image) >= 720)) {
        kr = 0.2126f, kb = 0.0722f;
    }
    const BOOL full = CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    const float y_scale = full ? 1.0f : 219.0f / 255.0f, c_scale = full ? 1.0f : 224.0f / 255.0f;
    const float kg = 1.0f - kr - kb, cb = c_scale / (2 * (1 - kb)), cr = c_scale / (2 * (1 - kr));
    struct conversion made;
    made.matrix = simd_matrix(simd_make_float3(kr * y_scale, -kr * cb, (1 - kr) * cr),
                              simd_make_float3(kg * y_scale, -kg * cb, -kg * cr),
                              simd_make_float3(kb * y_scale, (1 - kb) * cb, -kb * cr));
    made.offset = simd_make_float3(full ? 0 : 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f);
    return made;
}

/* The RGBA IOSurface drawn into the NV12 image by the Metal pass, scaled to its size: 0, or -EIO. */
static int convert_from(IOSurfaceRef surface, CVPixelBufferRef image, uint8_t standard) {
    IOSurfaceRef target = CVPixelBufferGetIOSurface(image);
    if (!metal_ready() || target == NULL || IOSurfaceGetPlaneCount(target) != 2) return -linux_eio;
    id<MTLTexture> in = plane_texture(surface, 0, MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead);
    id<MTLTexture> luma = plane_texture(target, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderWrite);
    id<MTLTexture> chroma = plane_texture(target, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderWrite);
    id<MTLCommandBuffer> commands = [metal_queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    if (in == nil || luma == nil || chroma == nil || encoder == nil) {
        [encoder endEncoding];
        return -linux_eio;
    }
    const struct conversion conversion = conversion_into(image, standard);
    [encoder setComputePipelineState:encoding_pipeline];
    [encoder setTexture:in atIndex:0];
    [encoder setTexture:luma atIndex:1];
    [encoder setTexture:chroma atIndex:2];
    [encoder setBytes:&conversion length:sizeof conversion atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(chroma.width, chroma.height, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted ? 0 : -linux_eio;
}

/* Renders using the GPU now (the Metal pass, VTPixelTransferSession), each counted before it looks at the background,
   so that the scheduled provider below waits for any that began before the process went into the background
   (ADR-0032, decision 6; ADR-0030's count-then-flag, decision 13). */
static atomic_uint renders_in_flight;

/* A provider of "scheduled" (apkrt_add_scheduled_provider): each render ends its GPU work before it returns, so a
   render that has ended has every command of its scheduled. */
static int renders_scheduled(void *context, uint64_t deadline) {
    (void)context;
    while (atomic_load(&renders_in_flight) != 0) {
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) return 0;
        usleep(100);
    }
    return 1;
}

/* The image drawn into the target's surface on the GPU, never in the background: 0, -EIO, or -EINVAL. */
static int draw_into(VTPixelTransferSessionRef *transfer, CVPixelBufferRef image, IOSurfaceRef surface, BOOL yuv);

/* The image drawn into the target's surface: 0, -EINVAL for a surface it cannot draw into, or -EIO (also in the
   background, where iOS allows no GPU work). A YUV target's copy takes `transfer`, made at its first. */
static int render_into(VTPixelTransferSessionRef *transfer, CVPixelBufferRef image, IOSurfaceRef surface, BOOL yuv) {
    if (IOSurfaceGetWidth(surface) > max_texture_side || IOSurfaceGetHeight(surface) > max_texture_side) {
        return -linux_einval;  // hardware_buffer.m makes none, and Metal would end the process at one
    }
    atomic_fetch_add(&renders_in_flight, 1);
    @try {
        return apkrt_is_background() ? -linux_eio : draw_into(transfer, image, surface, yuv);
    } @finally {
        atomic_fetch_sub(&renders_in_flight, 1);
    }
}

static int draw_into(VTPixelTransferSessionRef *transfer, CVPixelBufferRef image, IOSurfaceRef surface, BOOL yuv) {
    if (!yuv) return IOSurfaceGetPixelFormat(surface) == 'RGBA' ? convert_into(image, surface) : -linux_einval;
    if (IOSurfaceGetPixelFormat(surface) != '420v' || IOSurfaceGetPlaneCount(surface) != 2) {
        return -linux_einval;  // the description's YUV 420 is graphics/host's NV12 in video range
    }
    if (*transfer == NULL) VTPixelTransferSessionCreate(NULL, transfer);
    CVPixelBufferRef into = NULL;
    if (*transfer == NULL ||
        CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, &into) != kCVReturnSuccess) {
        return -linux_eio;
    }
    const OSStatus status = VTPixelTransferSessionTransferImage(*transfer, image, into);
    CVPixelBufferRelease(into);
    return status == noErr ? 0 : -linux_eio;
}

/* The flags render_window takes: the crop and, for a camera's frame, its turn (the runtime refuses it elsewhere). */
static const uint32_t window_flags = APKRT_VIDEO_DECODER_CROP | APKRT_CAMERA_TRANSFORM_MASK;

#ifdef MINATO_VIDEO_DECODER_TESTING
static id<MTLTexture> last_window_texture;  // the last window render's drawable, for the test to read back
static int64_t last_window_time;           // the time it was presented at, 0 at once
#endif

/* Sets what the layer needs for the frame, in a transaction without animations: the device, the window's format,
   the frame's size and the gravity of the scaling mode. */
static void set_up_layer(CAMetalLayer *layer, CGSize size, uint32_t flags) {
    NSString *gravity = (flags & APKRT_VIDEO_DECODER_CROP) != 0 ? kCAGravityResizeAspectFill : kCAGravityResize;
    if (layer.device == metal_device && layer.pixelFormat == MTLPixelFormatBGRA8Unorm &&
        CGSizeEqualToSize(layer.drawableSize, size) && [layer.contentsGravity isEqualToString:gravity]) {
        return;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.device = metal_device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = size;
    layer.contentsGravity = gravity;
    [CATransaction commit];
    [CATransaction flush];
}

static int present_window(CVPixelBufferRef image, CAMetalLayer *layer, id<CAMetalDrawable> drawable,
                          id<MTLTexture> luma, id<MTLTexture> chroma, uint64_t window, int64_t time_ns,
                          uint32_t transform);

/* Gives the window back stretched, Core Animation's default, which the other producers take (their buffers bring no
   scaling mode of their own), when a render left it cropped: at the decoder's end or its switch to another window. */
static void give_back_gravity(uint64_t window) {
    id layer = (__bridge_transfer id)apkrt_window_layer(window);
    if (![layer isKindOfClass:[CAMetalLayer class]]) return;
    CAMetalLayer *metal = layer;
    if (![metal.contentsGravity isEqualToString:kCAGravityResizeAspectFill]) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    metal.contentsGravity = kCAGravityResize;
    [CATransaction commit];
    [CATransaction flush];
}

/* The image drawn into the layer's next drawable and presented, never in the background: 0, -EINVAL for an image
   Metal cannot wrap, or -EIO. As window.m's present, the render is counted for the provider of "scheduled" once it
   has its drawable (Core Animation's wait for one, up to a second, is not), and looks at the background flag after
   that count (ADR-0030's count-then-flag). */
static int draw_window(CVPixelBufferRef image, CAMetalLayer *layer, uint64_t window, int64_t time_ns, uint32_t flags) {
    IOSurfaceRef source = CVPixelBufferGetIOSurface(image);
    if (!metal_ready() || source == NULL || IOSurfaceGetPlaneCount(source) != 2) return -linux_eio;
    id<MTLTexture> luma = plane_texture(source, 0, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
    id<MTLTexture> chroma = plane_texture(source, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
    if (luma == nil || chroma == nil) return -linux_einval;
    const uint32_t transform = (flags & APKRT_CAMERA_TRANSFORM_MASK) >> 8;
    const BOOL upright = (transform & 4) == 0;  // else width and height change places
    set_up_layer(layer, CGSizeMake((CGFloat)(upright ? luma.width : luma.height),
                                   (CGFloat)(upright ? luma.height : luma.width)), flags);
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (drawable == nil) return -linux_eio;
    atomic_fetch_add(&renders_in_flight, 1);
    @try {
        if (apkrt_is_background()) return -linux_eio;
        return present_window(image, layer, drawable, luma, chroma, window, time_ns, transform);
    } @finally {
        atomic_fetch_sub(&renders_in_flight, 1);
    }
}

/* draw_window's render pass and present, counted in flight. A hidden layer is shown at once, whatever the time. */
static int present_window(CVPixelBufferRef image, CAMetalLayer *layer, id<CAMetalDrawable> drawable,
                          id<MTLTexture> luma, id<MTLTexture> chroma, uint64_t window, int64_t time_ns,
                          uint32_t transform) {
    // A drawable of the decoder's takes no record of the front libs' presents (ADR-0041 decision 11 c)).
    minato_present_unpaced((__bridge void *)drawable);
    id<MTLCommandBuffer> commands = [metal_queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (encoder == nil) return -linux_eio;
    const struct conversion conversion = conversion_of(image);
    [encoder setRenderPipelineState:window_pipeline];
    [encoder setVertexBytes:&transform length:sizeof transform atIndex:0];
    [encoder setFragmentTexture:luma atIndex:0];
    [encoder setFragmentTexture:chroma atIndex:1];
    [encoder setFragmentBytes:&conversion length:sizeof conversion atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    // The image stays until the GPU has read it, as VideoToolbox may take its IOSurface back once it is released.
    CVPixelBufferRef read = CVPixelBufferRetain(image);
    [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        CVPixelBufferRelease(read);
    }];
    // A time more than a second ahead is presented at once, as Android's consumer takes it for a wrong one
    // (BufferQueueConsumer's MAX_REASONABLE_NSEC): Core Animation would hold the drawable until then.
    if (time_ns > (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 1000000000) time_ns = 0;
#ifdef MINATO_VIDEO_DECODER_TESTING
    last_window_time = 0;
#endif
    if (layer.hidden) {
        // window.m's hide rule hid it: shown again with this drawable, in the transaction that presents it.
        layer.presentsWithTransaction = YES;
        [commands commit];
        [commands waitUntilScheduled];
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.hidden = NO;
        [drawable present];
        [CATransaction commit];
        layer.presentsWithTransaction = NO;
    } else {
        if (time_ns > 0) {
            [commands presentDrawable:drawable atTime:(CFTimeInterval)time_ns / 1e9];
#ifdef MINATO_VIDEO_DECODER_TESTING
            last_window_time = time_ns;
#endif
        } else {
            [commands presentDrawable:drawable];
        }
        [commands commit];
        [commands waitUntilScheduled];
    }
#ifdef MINATO_VIDEO_DECODER_TESTING
    [commands waitUntilCompleted];
    last_window_texture = drawable.texture;
#endif
    if (commands.status == MTLCommandBufferStatusError) return -linux_eio;
    apkrt_window_presented_as(window, APKRT_PRESENT_VIDEO);
    return 0;
}

int minato_video_frame_render_window(CVPixelBufferRef image, uint64_t window, int64_t time_ns, uint32_t flags,
                                     uint64_t *cropped_window) {
    if ((flags & ~window_flags) != 0) return -linux_einval;
    id layer = (__bridge_transfer id)apkrt_window_layer(window);
    int32_t width = 0, height = 0;
    if (layer == nil && apkrt_window_size(window, &width, &height) != 0) return -linux_enodev;
    if (![layer isKindOfClass:[CAMetalLayer class]]) return -linux_einval;  // a window there without one
    if (*cropped_window != 0 && *cropped_window != window) give_back_gravity(*cropped_window);
    *cropped_window = (flags & APKRT_VIDEO_DECODER_CROP) != 0 ? window : 0;
    return draw_window(image, layer, window, time_ns, flags);
}

void minato_video_frame_give_back_gravity(uint64_t window) {
    give_back_gravity(window);
}

static int render_window(void *context, uint64_t handle, uint64_t token, uint64_t window, int64_t time_ns,
                         uint32_t flags) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil || !decoder->surface) return -linux_einval;
            // The frame keeps its image until the render has read it.
            __attribute__((objc_precise_lifetime)) MinatoDecodedFrame *frame = take_waiting(decoder, token);
            if (frame == nil) return -linux_einval;
            return minato_video_frame_render_window(frame->image, window, time_ns, flags, &decoder->cropped_window);
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

#ifdef MINATO_VIDEO_DECODER_TESTING
id<MTLTexture> minato_video_decoder_window_texture_for_testing(void) {
    return last_window_texture;
}

int64_t minato_video_decoder_window_time_for_testing(void) {
    return last_window_time;
}

int minato_video_decoder_convert_for_testing(CVPixelBufferRef image, IOSurfaceRef target) {
    return convert_into(image, target);
}

int minato_video_decoder_scheduled_for_testing(uint64_t deadline) {
    return renders_scheduled(NULL, deadline);
}
#endif

int minato_video_frame_render(CVPixelBufferRef image, const struct apkrt_video_target *target,
                              VTPixelTransferSessionRef *transfer) {
    const uint32_t format = target != NULL ? target->description.format : 0;
    const BOOL yuv = format == yuv_420_format;
    if (target == NULL || target->buffers != minato_graphics_hardware_buffers()->context ||
        target->description.layers != 1 ||
        (!yuv && format != rgba_format && format != rgbx_format && format != private_format)) {
        return -linux_einval;
    }
    IOSurfaceRef surface = (IOSurfaceRef)minato_graphics_hardware_buffer_surface(target->handle);
    if (surface == NULL) return -linux_einval;
    @try {
        return render_into(transfer, image, surface, yuv);
    } @finally {
        CFRelease(surface);  // also when something on the way throws
    }
}

/* The buffer's surface drawn into the image on the GPU: 0, -EINVAL for a surface it does not read, or -EIO. */
static int draw_from(IOSurfaceRef surface, BOOL yuv, CVPixelBufferRef image, uint8_t standard,
                     VTPixelTransferSessionRef *transfer) {
    const OSType format = IOSurfaceGetPixelFormat(surface);
    if (!yuv) return format == 'RGBA' ? convert_from(surface, image, standard) : -linux_einval;
    if (format != '420v' || IOSurfaceGetPlaneCount(surface) != 2) return -linux_einval;
    if (*transfer == NULL) VTPixelTransferSessionCreate(NULL, transfer);
    CVPixelBufferRef from = NULL;
    if (*transfer == NULL || CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, &from) != kCVReturnSuccess) {
        return -linux_eio;
    }
    const OSStatus status = VTPixelTransferSessionTransferImage(*transfer, from, image);
    CVPixelBufferRelease(from);
    return status == noErr ? 0 : -linux_eio;
}

int minato_video_frame_read(const struct apkrt_video_target *source, CVPixelBufferRef image, uint8_t standard,
                            VTPixelTransferSessionRef *transfer) {
    const uint32_t format = source != NULL ? source->description.format : 0;
    const BOOL yuv = format == yuv_420_format;
    if (source == NULL || source->buffers != minato_graphics_hardware_buffers()->context ||
        source->description.layers != 1 ||
        (!yuv && format != rgba_format && format != rgbx_format && format != private_format)) {
        return -linux_einval;
    }
    IOSurfaceRef surface = (IOSurfaceRef)minato_graphics_hardware_buffer_surface(source->handle);
    if (surface == NULL) return -linux_einval;
    atomic_fetch_add(&renders_in_flight, 1);
    @try {
        if (IOSurfaceGetWidth(surface) > max_texture_side || IOSurfaceGetHeight(surface) > max_texture_side) {
            return -linux_einval;
        }
        return apkrt_is_background() ? -linux_eio : draw_from(surface, yuv, image, standard, transfer);
    } @finally {
        atomic_fetch_sub(&renders_in_flight, 1);
        CFRelease(surface);  // also when something on the way throws
    }
}

static int render(void *context, uint64_t handle, uint64_t token, const struct apkrt_video_target *target) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder == nil || !decoder->surface) return -linux_einval;
            __attribute__((objc_precise_lifetime)) MinatoDecodedFrame *frame = take_waiting(decoder, token);
            if (frame == nil) return -linux_einval;
            return minato_video_frame_render(frame->image, target, &decoder->transfer);
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static void discard(void *context, uint64_t handle, uint64_t token) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoDecoder *decoder = find_decoder(handle);
            if (decoder != nil) (void)take_waiting(decoder, token);
        }
    } @catch (id thrown) {
        // Nothing to answer: the token has ended for the runtime either way.
    }
}

static const struct apkrt_video_decoders functions = {create, queue,   peek,          pop, flush,
                                                       destroy, render, discard, render_window, NULL};

const struct apkrt_video_decoders *minato_graphics_video_decoders(void) {
    return &functions;
}

int minato_graphics_set_video_decoders(void) {
    // The provider first: no decoder renders without the background's accounting.
    return apkrt_add_scheduled_provider(renders_scheduled, NULL) == 0 && apkrt_set_video_decoders(&functions) == 0
               ? 0
               : -1;
}
