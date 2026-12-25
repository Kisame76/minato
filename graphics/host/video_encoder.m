/* graphics/host's video encoders (ADR-0060, the encoders' amendment), which minato_graphics_set_providers gives the
   runtime (apkrt_set_video_encoders, whose contract they keep): one VTCompressionSession per encoder, H.264.
   - Input: an NV12 frame of the encoder's size, copied into a buffer of the session's pool, or a hardware buffer of
     the guest's drawn into one on the GPU (video_frames.h). No frame is reordered, so
     the units come in the order of the frames; each frame has a token of its own, which keeps the app's time, and
     VideoToolbox gets a time that always grows (the app's, or one microsecond after the frame before it). While eight
     frames are in VideoToolbox or eight units are ready, a frame answers -EAGAIN; the end of the stream never does.
   - Output: Annex B, as MediaCodec gives it: VideoToolbox's 4-byte lengths become start codes. Before the first unit,
     and before one whose parameter sets are others than those given last, a unit with APKRT_VIDEO_ENCODER_CONFIG has
     the format description's SPS and PPS; with APKRT_VIDEO_ENCODER_PREPEND_CONFIG each key unit begins with them too.
   - The end of the stream: every frame in VideoToolbox first, then the flag on the last frame's unit when the end came
     with that frame, else on an empty unit at the end's time.
   - A key frame comes at the first frame, after a flush, where one is asked for, and every key_interval_ms by the
     frame rate's count, as Android's encoders count them.
   - A hardware buffer's frame that comes in the background, where iOS allows no GPU work, gives no unit, and the frame
     after it is a key frame.
   - A session VideoToolbox ended (iOS does that in the background) or whose encoder broke goes with its frames in
     flight, which give no unit; the next frame makes a new one and is a key frame. After max_failures frames in a row
     without one the encoder answers -EIO.
   VideoToolbox calls back on threads of its own; an encoder's mutex guards its units and tokens and is never held
   across a call into VideoToolbox. The runtime calls an encoder's functions one at a time, from the guest's syscall:
   no Objective-C exception leaves them (-ENOMEM for memory, else -EIO). ARC, with -fobjc-arc-exceptions. */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"
#include "video_encoder_testing.h"
#include "video_frames.h"

/* Linux's errno values, which the guest gets. */
enum { linux_eio = 5, linux_eagain = 11, linux_enomem = 12, linux_einval = 22 };

/* The frames in VideoToolbox, and the units ready, at which a frame has to wait. */
static const NSUInteger max_in_flight = 8, max_ready = 8;
/* The NV12 bytes of the frames in VideoToolbox, which bound them above 1080p: four of 3840 x 2160, but never fewer than
   min_in_flight, as an encoder may hold a frame until the next one comes. */
static const uint64_t max_in_flight_bytes = 50000000;
static const NSUInteger min_in_flight = 3;
/* The frames in a row that no session took before the encoder answers -EIO. */
static const unsigned max_failures = 60;

@interface MinatoEncodedUnit : NSObject {
@public
    NSData *bytes;
    int64_t time_us;
    uint32_t flags;
}
@end

@implementation MinatoEncodedUnit
@end

@interface MinatoVideoEncoder : NSObject {
@public
    struct apkrt_video_encoder_description description;
    VTCompressionSessionRef session;  // NULL until the first frame after a create, a flush or a broken one
    VTPixelTransferSessionRef transfer;  // for YUV hardware buffers, made at the first
    BOOL key_due;                     // the next frame is a key frame
    BOOL ended;                       // the end of the stream came: no more frames until a flush
    unsigned failures;                // frames in a row that no session took
    int64_t last_time;                // the time VideoToolbox was given last
    BOOL has_last_time;
    uint64_t last_token;              // tokens count up from 1 and are never used again
    pthread_mutex_t mutex;            // for the fields below
    NSMutableDictionary<NSNumber *, NSNumber *> *in_flight;  // the frames' times by their tokens
    NSMutableArray<MinatoEncodedUnit *> *ready;              // in the order of the frames
    NSData *config;                                          // the parameter sets given last, in Annex B
    BOOL broken;                                             // VideoToolbox answered an error: a new session is due
}
@end

@implementation MinatoVideoEncoder
- (instancetype)init {
    self = [super init];
    if (self != nil) {
        pthread_mutex_init(&mutex, NULL);
        in_flight = [NSMutableDictionary dictionary];
        ready = [NSMutableArray array];
        key_due = YES;
    }
    return self;
}
- (void)dealloc {
    if (transfer != NULL) {
        VTPixelTransferSessionInvalidate(transfer);
        CFRelease(transfer);
    }
    pthread_mutex_destroy(&mutex);
}
@end

#ifdef MINATO_VIDEO_ENCODER_TESTING
static _Atomic(minato_video_encode_function) encode_function = VTCompressionSessionEncodeFrame;

void minato_video_encoder_set_encode_for_testing(minato_video_encode_function encode) {
    atomic_store(&encode_function, encode != NULL ? encode : VTCompressionSessionEncodeFrame);
}
#else
static const minato_video_encode_function encode_function = VTCompressionSessionEncodeFrame;
#endif

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, MinatoVideoEncoder *> *encoders;
static uint64_t last_handle;  // handles count up from 1 and are never used again

/* Runs `work` with the encoder's mutex held, which an exception inside it lets go of too. */
static void locked(MinatoVideoEncoder *encoder, void (^work)(void)) {
    pthread_mutex_lock(&encoder->mutex);
    @try {
        work();
    } @finally {
        pthread_mutex_unlock(&encoder->mutex);
    }
}

/* What was thrown, as the guest's answer: -ENOMEM for memory the host could not get, -EIO for anything else. */
static int exception_errno(id thrown) {
    const BOOL memory =
        [thrown isKindOfClass:[NSException class]] && [((NSException *)thrown).name isEqualToString:NSMallocException];
    return memory ? -linux_enomem : -linux_eio;
}

static MinatoVideoEncoder *find_encoder(uint64_t handle) {
    pthread_mutex_lock(&state_lock);
    MinatoVideoEncoder *encoder = nil;
    @try {
        encoder = encoders[@(handle)];
    } @finally {
        pthread_mutex_unlock(&state_lock);
    }
    return encoder;
}

static const uint8_t start_code[4] = {0, 0, 0, 1};

/* The format description's SPS and PPS in Annex B, nil without them. */
static NSData *parameter_sets(CMFormatDescriptionRef format) {
    size_t count = 0;
    if (format == NULL ||
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, &count, NULL) != noErr) {
        return nil;
    }
    NSMutableData *sets = [NSMutableData data];
    for (size_t index = 0; index < count; index++) {
        const uint8_t *bytes = NULL;
        size_t size = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, index, &bytes, &size, NULL, NULL) != noErr) {
            return nil;
        }
        [sets appendBytes:start_code length:sizeof start_code];
        [sets appendBytes:bytes length:size];
    }
    return sets.length > 0 ? sets : nil;
}

/* A sample's NAL units in Annex B after `before`, nil where its lengths do not hold. */
static NSData *annex_b(CMSampleBufferRef sample, NSData *before) {
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    int length_size = 0;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    if (block == NULL || format == NULL ||
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &length_size) != noErr ||
        length_size != (int)sizeof start_code) {
        return nil;
    }
    const size_t size = CMBlockBufferGetDataLength(block), first = before.length;
    NSMutableData *unit = [NSMutableData dataWithLength:first + size];
    uint8_t *bytes = unit.mutableBytes;
    if (first > 0) memcpy(bytes, before.bytes, first);
    if (CMBlockBufferCopyDataBytes(block, 0, size, bytes + first) != noErr) return nil;
    for (size_t at = first; at < first + size;) {
        if (first + size - at < sizeof start_code) return nil;
        const size_t length = (size_t)bytes[at] << 24 | (size_t)bytes[at + 1] << 16 | (size_t)bytes[at + 2] << 8 |
                              bytes[at + 3];
        memcpy(bytes + at, start_code, sizeof start_code);
        at += sizeof start_code;
        if (length > first + size - at) return nil;
        at += length;
    }
    return unit;
}

static BOOL is_key(CMSampleBufferRef sample) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments == NULL || CFArrayGetCount(attachments) == 0) return YES;
    CFBooleanRef not_sync = NULL;
    return !CFDictionaryGetValueIfPresent(CFArrayGetValueAtIndex(attachments, 0), kCMSampleAttachmentKey_NotSync,
                                          (const void **)&not_sync) ||
           !CFBooleanGetValue(not_sync);
}

static MinatoEncodedUnit *make_unit(NSData *bytes, int64_t time_us, uint32_t flags) {
    MinatoEncodedUnit *unit = [MinatoEncodedUnit new];
    unit->bytes = bytes;
    unit->time_us = time_us;
    unit->flags = flags;
    return unit;
}

/* VideoToolbox's answer for one frame: its unit is ready, the parameter sets before it where they are new. */
static void encoded(void *context, void *frame_context, OSStatus status, VTEncodeInfoFlags flags,
                    CMSampleBufferRef sample) {
    MinatoVideoEncoder *encoder = (__bridge MinatoVideoEncoder *)context;
    @autoreleasepool {
        @try {
            const BOOL whole = status == noErr && sample != NULL && (flags & kVTEncodeInfo_FrameDropped) == 0;
            const BOOL key = whole && is_key(sample);
            NSData *sets = whole && key ? parameter_sets(CMSampleBufferGetFormatDescription(sample)) : nil;
            const BOOL prepend = (encoder->description.flags & APKRT_VIDEO_ENCODER_PREPEND_CONFIG) != 0;
            NSData *bytes = whole ? annex_b(sample, prepend ? sets : nil) : nil;
            NSNumber *token = @((uint64_t)(uintptr_t)frame_context);
            locked(encoder, ^{
                NSNumber *time = encoder->in_flight[token];
                if (time == nil) return;  // flushed, or its session is gone
                [encoder->in_flight removeObjectForKey:token];
                if (status != noErr) encoder->broken = YES;
                if (bytes == nil) return;
                const int64_t time_us = time.longLongValue;
                if (sets != nil && ![sets isEqualToData:encoder->config]) {
                    encoder->config = sets;
                    [encoder->ready addObject:make_unit(sets, time_us, APKRT_VIDEO_ENCODER_CONFIG)];
                }
                [encoder->ready addObject:make_unit(bytes, time_us, key ? APKRT_VIDEO_ENCODER_KEY_FRAME : 0)];
            });
        } @catch (id thrown) {
            // On VideoToolbox's thread, nothing to answer: the unit is lost, as one VideoToolbox drops.
        }
    }
}

/* Ends the session with its frames in flight: with `finish` after their units, else they give none. The encoder's
   mutex is not held. */
static void end_session(MinatoVideoEncoder *encoder, BOOL finish) {
    if (!finish) {
        locked(encoder, ^{
            [encoder->in_flight removeAllObjects];
        });
    }
    if (encoder->session != NULL) {
        VTCompressionSessionCompleteFrames(encoder->session, kCMTimeInvalid);
        VTCompressionSessionInvalidate(encoder->session);
        CFRelease(encoder->session);
        encoder->session = NULL;
    }
    locked(encoder, ^{
        [encoder->in_flight removeAllObjects];  // those whose call back never came
        encoder->broken = NO;
    });
    encoder->key_due = YES;
}

static CFStringRef profile_level(uint32_t profile) {
    switch (profile) {
        case APKRT_VIDEO_ENCODER_PROFILE_MAIN: return kVTProfileLevel_H264_Main_AutoLevel;
        case APKRT_VIDEO_ENCODER_PROFILE_HIGH: return kVTProfileLevel_H264_High_AutoLevel;
        default: return kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel;
    }
}

/* MediaFormat's KEY_COLOR_STANDARD and KEY_COLOR_TRANSFER as the SPS's color description; NULL for none. */
static CFStringRef primaries_of(uint8_t standard) {
    switch (standard) {
        case 1: return kCMFormatDescriptionColorPrimaries_ITU_R_709_2;
        case 2: return kCMFormatDescriptionColorPrimaries_EBU_3213;
        case 4: return kCMFormatDescriptionColorPrimaries_SMPTE_C;
        case 6: return kCMFormatDescriptionColorPrimaries_ITU_R_2020;
        default: return NULL;
    }
}

static CFStringRef matrix_of(uint8_t standard) {
    switch (standard) {
        case 1: return kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2;
        case 2:
        case 4: return kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4;
        case 6: return kCMFormatDescriptionYCbCrMatrix_ITU_R_2020;
        default: return NULL;
    }
}

static CFStringRef transfer_of(uint8_t transfer) {
    switch (transfer) {
        case 1: return kCMFormatDescriptionTransferFunction_Linear;
        case 3: return kCMFormatDescriptionTransferFunction_ITU_R_709_2;
        case 6: return kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ;
        case 7: return kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG;
        default: return NULL;
    }
}

static BOOL set_property(VTCompressionSessionRef session, CFStringRef key, CFTypeRef value) {
    return value == NULL || VTSessionSetProperty(session, key, value) == noErr;
}

static void set_bit_rate(VTCompressionSessionRef session, const struct apkrt_video_encoder_description *asked) {
    NSNumber *rate = @(asked->bitrate);
    // CBR is a hint where the encoder has no constant rate: the average then, as VBR.
    if (asked->mode == APKRT_VIDEO_ENCODER_MODE_CBR &&
        set_property(session, kVTCompressionPropertyKey_ConstantBitRate, (__bridge CFTypeRef)rate)) {
        return;
    }
    set_property(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)rate);
}

/* A session for the encoder's description; NO where VideoToolbox gives none or does not take its profile. */
static BOOL ensure_session(MinatoVideoEncoder *encoder) {
    if (encoder->session != NULL) return YES;
    const struct apkrt_video_encoder_description *asked = &encoder->description;
    const OSType full = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    const OSType limited = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *source = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(asked->color_range == 1 ? full : limited),
        (id)kCVPixelBufferWidthKey : @(asked->width),
        (id)kCVPixelBufferHeightKey : @(asked->height),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    VTCompressionSessionRef session = NULL;
    if (VTCompressionSessionCreate(NULL, (int32_t)asked->width, (int32_t)asked->height, kCMVideoCodecType_H264, NULL,
                                   (__bridge CFDictionaryRef)source, NULL, encoded, (__bridge void *)encoder,
                                   &session) != noErr) {
        return NO;
    }
    // A frame rate below one a second is one; an interval below 0 is the first frame alone, 0 is every frame.
    const double rate = asked->frame_rate / 1000.0;
    const double frames = rate * asked->key_interval_ms / 1000.0;
    const int32_t interval = asked->key_interval_ms < 0 ? INT32_MAX
                             : frames < 1               ? 1
                             : frames > INT32_MAX       ? INT32_MAX
                                                        : (int32_t)(frames + 0.5);
    const BOOL taken =
        set_property(session, kVTCompressionPropertyKey_ProfileLevel, profile_level(asked->profile)) &&
        set_property(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    if (!taken) {
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        return NO;
    }
    set_property(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef) @(rate));
    set_property(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef) @(interval));
    if (asked->real_time != 0) set_property(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    set_property(session, kVTCompressionPropertyKey_ColorPrimaries, primaries_of(asked->color_standard));
    set_property(session, kVTCompressionPropertyKey_YCbCrMatrix, matrix_of(asked->color_standard));
    set_property(session, kVTCompressionPropertyKey_TransferFunction, transfer_of(asked->color_transfer));
    set_bit_rate(session, asked);
    VTCompressionSessionPrepareToEncodeFrames(session);
    encoder->session = session;
    encoder->has_last_time = NO;
    encoder->key_due = YES;
    return YES;
}

/* The guest's NV12 rows into the image of the session's pool: 0, or -ENOMEM. */
static int copy_frame(MinatoVideoEncoder *encoder, const struct apkrt_video_input *input, CVPixelBufferRef image) {
    if (CVPixelBufferLockBaseAddress(image, 0) != kCVReturnSuccess) return -linux_enomem;
    const uint8_t *from = input->data;
    const size_t width = encoder->description.width, height = encoder->description.height;
    for (size_t plane = 0; plane < 2; plane++) {
        uint8_t *to = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        const size_t rows = plane == 0 ? height : (height + 1) / 2, bytes = plane == 0 ? width : (width + 1) / 2 * 2;
        if (stride == input->stride) {
            memcpy(to, from, stride * (rows - 1) + bytes);
        } else {
            for (size_t row = 0; row < rows; row++) memcpy(to + row * stride, from + row * input->stride, bytes);
        }
        from += (size_t)input->stride * input->slice_height;
    }
    CVPixelBufferUnlockBaseAddress(image, 0);
    return 0;
}

/* One frame, the input's bytes or with `source` a hardware buffer, into VideoToolbox: 0; -ENOMEM without a buffer for
   it; -EINVAL for a hardware buffer the host does not read; -EIO once max_failures frames in a row found no session or
   no GPU in the foreground. A frame that finds none otherwise gives no unit, as one VideoToolbox drops. */
static int encode_frame(MinatoVideoEncoder *encoder, const struct apkrt_video_input *input,
                        const struct apkrt_video_target *source) {
    __block BOOL broken = NO;
    locked(encoder, ^{
        broken = encoder->broken;
    });
    if (broken) end_session(encoder, NO);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!ensure_session(encoder)) break;
        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(encoder->session);
        CVPixelBufferRef image = NULL;
        if (pool == NULL || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &image) != kCVReturnSuccess) {
            return -linux_enomem;
        }
        const int filled = source != NULL ? minato_video_frame_read(source, image, encoder->description.color_standard,
                                                                    &encoder->transfer)
                                          : copy_frame(encoder, input, image);
        if (filled != 0) {
            CVPixelBufferRelease(image);
            if (filled != -linux_eio) return filled;
            encoder->key_due = YES;  // the background, most likely: this frame gives no unit
            break;
        }
        int64_t time = input->time_us;
        if (encoder->has_last_time && time <= encoder->last_time) time = encoder->last_time + 1;
        const uint64_t token = ++encoder->last_token;
        const int64_t time_us = input->time_us;
        const BOOL key = encoder->key_due || (input->flags & APKRT_VIDEO_ENCODER_KEY_FRAME) != 0;
        locked(encoder, ^{
            encoder->in_flight[@(token)] = @(time_us);
        });
        NSDictionary *options = key ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} : nil;
        const OSStatus status = encode_function(encoder->session, image, CMTimeMake(time, 1000000), kCMTimeInvalid,
                                                (__bridge CFDictionaryRef)options, (void *)(uintptr_t)token, NULL);
        CVPixelBufferRelease(image);
        if (status == noErr) {
            encoder->last_time = time;
            encoder->has_last_time = YES;
            encoder->key_due = NO;
            encoder->failures = 0;
            return 0;
        }
        locked(encoder, ^{
            [encoder->in_flight removeObjectForKey:@(token)];
        });
        end_session(encoder, NO);  // a new one takes the frame, once
    }
    if (apkrt_is_background()) return 0;  // iOS gives neither then: the frames after it in the foreground go on
    return ++encoder->failures >= max_failures ? -linux_eio : 0;
}

static int create(void *context, const struct apkrt_video_encoder_description *description, uint64_t *handle) {
    (void)context;
    if (description->type != APKRT_VIDEO_ENCODER_AVC) return -linux_einval;
    @try {
        @autoreleasepool {
            MinatoVideoEncoder *encoder = [MinatoVideoEncoder new];
            if (encoder == nil) return -linux_enomem;
            encoder->description = *description;
            if (!ensure_session(encoder)) return -linux_einval;  // configure's error, not the first frame's
            pthread_mutex_lock(&state_lock);
            @try {
                if (encoders == nil) encoders = [NSMutableDictionary dictionary];
                encoders[@(last_handle + 1)] = encoder;
                *handle = ++last_handle;
            } @catch (id thrown) {
                end_session(encoder, NO);
                @throw;
            } @finally {
                pthread_mutex_unlock(&state_lock);
            }
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static BOOL is_full(MinatoVideoEncoder *encoder) {
    const uint64_t frame = (uint64_t)encoder->description.width * encoder->description.height * 3 / 2;
    const uint64_t fitting = max_in_flight_bytes / frame;
    const NSUInteger most = fitting >= max_in_flight   ? max_in_flight
                            : fitting <= min_in_flight ? min_in_flight
                                                       : (NSUInteger)fitting;
    __block BOOL full = NO;
    locked(encoder, ^{
        full = encoder->in_flight.count >= most || encoder->ready.count >= max_ready;
    });
    return full;
}

static int room(void *context, uint64_t handle) {
    (void)context;
    @try {
        MinatoVideoEncoder *encoder = find_encoder(handle);
        if (encoder == nil || encoder->ended) return -linux_einval;
        return is_full(encoder) ? -linux_eagain : 0;
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static int encode(void *context, uint64_t handle, const struct apkrt_video_input *input) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoEncoder *encoder = find_encoder(handle);
            if (encoder == nil || encoder->ended) return -linux_einval;
            const BOOL end = (input->flags & APKRT_VIDEO_ENCODER_END_OF_STREAM) != 0;
            if (input->size > 0) {
                if (is_full(encoder)) return -linux_eagain;
                const int answer = encode_frame(encoder, input, NULL);
                if (answer != 0) return answer;
            }
            if (!end) return 0;
            const uint64_t last = encoder->last_token;
            const BOOL with_frame = input->size > 0;
            if (encoder->session != NULL) VTCompressionSessionCompleteFrames(encoder->session, kCMTimeInvalid);
            const int64_t time_us = input->time_us;
            locked(encoder, ^{
                const BOOL came = with_frame && encoder->in_flight[@(last)] == nil && encoder->ready.count > 0;
                MinatoEncodedUnit *unit = encoder->ready.lastObject;
                if (came && unit->time_us == time_us && (unit->flags & APKRT_VIDEO_ENCODER_CONFIG) == 0) {
                    unit->flags |= APKRT_VIDEO_ENCODER_END_OF_STREAM;
                } else {
                    [encoder->ready addObject:make_unit([NSData data], time_us, APKRT_VIDEO_ENCODER_END_OF_STREAM)];
                }
            });
            encoder->ended = YES;
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static int encode_buffer(void *context, uint64_t handle, const struct apkrt_video_target *source, int64_t time_us,
                         uint32_t flags) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoEncoder *encoder = find_encoder(handle);
            if (encoder == nil || encoder->ended) return -linux_einval;
            if (is_full(encoder)) return -linux_eagain;
            const struct apkrt_video_input input = {.time_us = time_us, .flags = flags};
            return encode_frame(encoder, &input, source);
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static int peek(void *context, uint64_t handle, struct apkrt_video_unit *unit) {
    (void)context;
    @try {
        MinatoVideoEncoder *encoder = find_encoder(handle);
        if (encoder == nil) return -linux_einval;
        __block MinatoEncodedUnit *oldest = nil;
        locked(encoder, ^{
            oldest = encoder->ready.firstObject;
        });
        if (oldest == nil) return -linux_eagain;
        // The unit stays in the list, which only the runtime's calls shorten, until its pop.
        *unit = (struct apkrt_video_unit){oldest->bytes.length > 0 ? oldest->bytes.bytes : NULL, oldest->bytes.length,
                                          oldest->time_us, oldest->flags};
        return 0;
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static void pop(void *context, uint64_t handle) {
    (void)context;
    @try {
        MinatoVideoEncoder *encoder = find_encoder(handle);
        if (encoder == nil) return;
        locked(encoder, ^{
            if (encoder->ready.count > 0) [encoder->ready removeObjectAtIndex:0];
        });
    } @catch (id thrown) {
        // Nothing to answer: the unit stays.
    }
}

static int set_bitrate(void *context, uint64_t handle, uint32_t bitrate) {
    (void)context;
    @try {
        MinatoVideoEncoder *encoder = find_encoder(handle);
        if (encoder == nil) return -linux_einval;
        encoder->description.bitrate = bitrate;
        if (encoder->session != NULL) set_bit_rate(encoder->session, &encoder->description);
        return 0;
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

/* Drops every frame and unit; the session stays, and its next frame is a key frame. */
static int flush(void *context, uint64_t handle) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoEncoder *encoder = find_encoder(handle);
            if (encoder == nil) return -linux_einval;
            locked(encoder, ^{
                [encoder->in_flight removeAllObjects];
            });
            if (encoder->session != NULL) VTCompressionSessionCompleteFrames(encoder->session, kCMTimeInvalid);
            locked(encoder, ^{
                [encoder->ready removeAllObjects];
            });
            encoder->key_due = YES;
            encoder->ended = NO;
            return 0;
        }
    } @catch (id thrown) {
        return exception_errno(thrown);
    }
}

static void destroy(void *context, uint64_t handle) {
    (void)context;
    @try {
        @autoreleasepool {
            MinatoVideoEncoder *encoder = find_encoder(handle);
            if (encoder == nil) return;
            @try {
                end_session(encoder, NO);
            } @finally {
                pthread_mutex_lock(&state_lock);
                @try {
                    [encoders removeObjectForKey:@(handle)];
                } @finally {
                    pthread_mutex_unlock(&state_lock);
                }
            }
        }
    } @catch (id thrown) {
        // Nothing to answer: the runtime has let go of the encoder either way.
    }
}

static const struct apkrt_video_encoders functions = {create,      room,  encode,  encode_buffer, peek, pop,
                                                      set_bitrate, flush, destroy, NULL};

const struct apkrt_video_encoders *minato_graphics_video_encoders(void) {
    return &functions;
}

int minato_graphics_set_video_encoders(void) {
    return apkrt_set_video_encoders(&functions);
}
