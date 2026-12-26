/* graphics/host's model cameras (ADR-0073 decision 10), which apk-run on the Mac and the Simulator give the runtime
   (apkrt_set_cameras, whose contract they keep) in place of the iPhone's AVFoundation cameras, so that the guest's
   camera code runs where there is no camera:
   - "0" back (facing 1, orientation 90, a 4032 x 3024 array, autofocus and a flash) and "1" front (facing 0,
     orientation 270, 3088 x 2316, fixed focus, no flash), each with YUV and PRIVATE streams of 320 x 240, 640 x 480,
     1280 x 720 and 1920 x 1080 at 15 to 30 fps and a JPEG of its array's size and of those, zoom 1 to 8 (back) or 1
     to 4 (front);
   - frames made when the guest asks for one, one per frame duration as a sensor gives them: a capture is due at its
     request's frame rate (fps_max) after the one before, a single one before the repeating one's; each is NV12
     ('420v', IOSurface-backed) color bars with a white block that moves 16 pixels a frame, so that a test can check
     their order and content, and a JPEG of the same picture (ImageIO) for a JPEG stream, at the JPEG quality asked,
     its JPEG_ORIENTATION in its EXIF orientation tag (90 as 6, 180 as 3, 270 as 8), as the emulator's camera marks it;
   - its timestamp is the capture's time on CLOCK_UPTIME_RAW; the exposure 10 ms at ISO 100, the frame duration the
     rate's; after an AF trigger the FOCUSING bit for 3 frames, then FOCUSED; after an AE precapture trigger EXPOSING
     for 3 frames; a fixed-focus camera is always FOCUSED;
   - one camera runs at a time, as on the iPhone (camera_avf.m): an open takes the camera open before from its holder,
     whose configure, request and peek answer -ENODEV until its close;
   - at most 4 captured frames wait for peek; an older one of the repeating request goes, its tokens ended, never a
     single capture's, whose request waits until there is room. A frame's PRIVATE and YUV tokens wait for render,
     render_window or discard, which draw through video_frames.h as the decoders do. MINATO_CAMERA_MODEL_DRAW_MS makes
     each render and render_window take that long, as a busy GPU does, for the tests of what comes during one, and
     MINATO_CAMERA_MODEL_LOG=1 logs the transform of a window's frames and a repeating request's controls when they
     change ("camera model: ...").
   It runs on the guest's thread inside its syscall, as the decoders do, and never throws. */
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"
#include "video_frames.h"

enum {
    linux_eio = 5,
    linux_eagain = 11,
    linux_enomem = 12,
    linux_ebusy = 16,
    linux_enodev = 19,
    linux_einval = 22
};

static const uint32_t max_captured = 4;
static const uint32_t settle_frames = 3;

struct model {
    int32_t facing, orientation, width, height, flash, autofocus;
    float zoom_max;
};

static const struct model models[2] = {
    {1, 90, 4032, 3024, 1, 1, 8.0f},
    {0, 270, 3088, 2316, 0, 0, 4.0f},
};

/* A captured frame: the guest's description, its images by stream, its JPEG. */
@interface MinatoModelFrame : NSObject {
@public
    struct apkrt_camera_frame frame;
    CVPixelBufferRef images[4];
    NSData *jpeg;
    BOOL single;  // a single capture's, which the guest waits for
}
@end

@implementation MinatoModelFrame
- (void)dealloc {
    for (int n = 0; n < 4; n++) {
        if (images[n] != NULL) CVPixelBufferRelease(images[n]);
    }
}
@end

@interface MinatoModelCamera : NSObject {
@public
    uint32_t index;
    struct apkrt_camera_stream streams[APKRT_CAMERA_MAX_STREAMS];
    uint32_t stream_count;
    BOOL repeating;
    struct apkrt_camera_controls repeating_controls;
    uint64_t repeating_number;
    uint32_t repeating_targets;
    NSMutableArray<NSValue *> *singles;  // struct single, waiting captures
    NSMutableArray<MinatoModelFrame *> *captured;
    NSMutableDictionary<NSNumber *, NSValue *> *waiting;  // token to its retained CVPixelBufferRef
    uint64_t frames, next_token;
    uint64_t due_ns;  // the next capture, on CLOCK_UPTIME_RAW
    uint32_t focusing, exposing;
    VTPixelTransferSessionRef transfer;
    uint64_t cropped_window;
    uint64_t logged_window;  // the window and flags logged last
    uint32_t logged_flags;
    _Atomic(bool) lost;  // another open took it
}
@end

@implementation MinatoModelCamera
- (void)dealloc {
    for (NSValue *value in waiting.allValues) CVPixelBufferRelease((CVPixelBufferRef)value.pointerValue);
    if (transfer != NULL) {
        VTPixelTransferSessionInvalidate(transfer);
        CFRelease(transfer);
    }
}
@end

struct single {
    struct apkrt_camera_controls controls;
    uint64_t number;
    uint32_t targets;
};

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, MinatoModelCamera *> *cameras;
static uint64_t last_handle;
static BOOL camera_open[2];

static MinatoModelCamera *find_camera(uint64_t handle) {
    pthread_mutex_lock(&state_lock);
    MinatoModelCamera *camera = cameras[@(handle)];
    pthread_mutex_unlock(&state_lock);
    return camera;
}

static uint32_t count(void *context) {
    (void)context;
    return 2;
}

/* The facts' list as guest_interface.h has it. */
static void add(NSMutableData *list, uint32_t key, uint32_t type, const void *values, uint32_t count_of) {
    const uint32_t header[3] = {key, type, count_of};
    [list appendBytes:header length:sizeof header];
    [list appendBytes:values length:(NSUInteger)count_of * (type == APKRT_CAMERA_TYPE_I64 ? 8 : 4)];
    while (list.length % 8 != 0) [list appendBytes:"" length:1];
}

static NSData *facts_of(uint32_t index) {
    const struct model *model = &models[index];
    NSMutableData *list = [NSMutableData data];
    add(list, APKRT_CAMERA_KEY_FACING, APKRT_CAMERA_TYPE_I32, &model->facing, 1);
    add(list, APKRT_CAMERA_KEY_ORIENTATION, APKRT_CAMERA_TYPE_I32, &model->orientation, 1);
    const int32_t array[2] = {model->width, model->height};
    add(list, APKRT_CAMERA_KEY_PIXEL_ARRAY, APKRT_CAMERA_TYPE_I32, array, 2);
    const int32_t active[4] = {0, 0, model->width, model->height};
    add(list, APKRT_CAMERA_KEY_ACTIVE_ARRAY, APKRT_CAMERA_TYPE_I32, active, 4);
    const float physical[2] = {5.6f, 4.2f}, focal = 4.3f, aperture = 1.8f;
    add(list, APKRT_CAMERA_KEY_PHYSICAL_SIZE, APKRT_CAMERA_TYPE_F32, physical, 2);
    add(list, APKRT_CAMERA_KEY_FOCAL_LENGTHS, APKRT_CAMERA_TYPE_F32, &focal, 1);
    add(list, APKRT_CAMERA_KEY_APERTURES, APKRT_CAMERA_TYPE_F32, &aperture, 1);
    const float min_focus = model->autofocus ? 10.0f : 0.0f;
    add(list, APKRT_CAMERA_KEY_MIN_FOCUS_DISTANCE, APKRT_CAMERA_TYPE_F32, &min_focus, 1);
    add(list, APKRT_CAMERA_KEY_FLASH, APKRT_CAMERA_TYPE_I32, &model->flash, 1);
    const int32_t compensation[4] = {-12, 12, 1, 6};
    add(list, APKRT_CAMERA_KEY_AE_COMPENSATION, APKRT_CAMERA_TYPE_I32, compensation, 4);
    const float zoom[2] = {1.0f, model->zoom_max};
    add(list, APKRT_CAMERA_KEY_ZOOM, APKRT_CAMERA_TYPE_F32, zoom, 2);
    const int32_t fps[4] = {15, 30, 30, 30};
    add(list, APKRT_CAMERA_KEY_FPS_RANGES, APKRT_CAMERA_TYPE_I32, fps, 4);
    const int32_t iso[2] = {100, 1600};
    add(list, APKRT_CAMERA_KEY_ISO, APKRT_CAMERA_TYPE_I32, iso, 2);
    const int64_t exposure[2] = {100000, 66666666};
    add(list, APKRT_CAMERA_KEY_EXPOSURE_NS, APKRT_CAMERA_TYPE_I64, exposure, 2);
    const int32_t af_auto[3] = {0, 1, 4}, af_fixed[1] = {0};
    add(list, APKRT_CAMERA_KEY_AF_MODES, APKRT_CAMERA_TYPE_I32, model->autofocus ? af_auto : af_fixed,
        model->autofocus ? 3 : 1);
    const int32_t awb = 1, faces = 0;
    add(list, APKRT_CAMERA_KEY_AWB_MODES, APKRT_CAMERA_TYPE_I32, &awb, 1);
    add(list, APKRT_CAMERA_KEY_FACES, APKRT_CAMERA_TYPE_I32, &faces, 1);
    const int64_t frame_ns = 33333333;
    // The sizes every Android camera lists, for YUV and as a JPEG, and the largest JPEG before them.
    enum { size_count = 4, still_count = size_count + 1 };
    const int64_t sizes[size_count][2] = {{1920, 1080}, {1280, 720}, {640, 480}, {320, 240}};
    int64_t streams[4 * (size_count + still_count)], stalls[4 * still_count];
    for (int n = 0; n < size_count; n++) {
        const int64_t stream[4] = {APKRT_CAMERA_FORMAT_YUV_420_888, sizes[n][0], sizes[n][1], frame_ns};
        memcpy(&streams[4 * n], stream, sizeof stream);
    }
    for (int n = 0; n < still_count; n++) {
        const int64_t width = n == 0 ? model->width : sizes[n - 1][0];
        const int64_t height = n == 0 ? model->height : sizes[n - 1][1];
        const int64_t stream[4] = {APKRT_CAMERA_FORMAT_JPEG, width, height, frame_ns};
        const int64_t stall[4] = {APKRT_CAMERA_FORMAT_JPEG, width, height, 200000000};
        memcpy(&streams[4 * (size_count + n)], stream, sizeof stream);
        memcpy(&stalls[4 * n], stall, sizeof stall);
    }
    add(list, APKRT_CAMERA_KEY_STREAMS, APKRT_CAMERA_TYPE_I64, streams, 4 * (size_count + still_count));
    add(list, APKRT_CAMERA_KEY_STALLS, APKRT_CAMERA_TYPE_I64, stalls, 4 * still_count);
    return list;
}

static int facts(void *context, uint32_t camera, void *data, size_t capacity, size_t *size) {
    (void)context;
    if (camera >= 2) return -linux_einval;
    @autoreleasepool {
        NSData *list = facts_of(camera);
        *size = list.length;
        if (capacity < list.length) return -28;  // ENOSPC
        memcpy(data, list.bytes, list.length);
        return 0;
    }
}

static int open_camera(void *context, uint32_t index, uint64_t *handle) {
    (void)context;
    if (index >= 2) return -linux_einval;
    MinatoModelCamera *camera = [MinatoModelCamera new];
    if (camera == nil) return -linux_enomem;
    camera->index = index;
    camera->singles = [NSMutableArray array];
    camera->captured = [NSMutableArray array];
    camera->waiting = [NSMutableDictionary dictionary];
    pthread_mutex_lock(&state_lock);
    if (camera_open[index]) {
        pthread_mutex_unlock(&state_lock);
        return -linux_ebusy;
    }
    if (cameras == nil) cameras = [NSMutableDictionary dictionary];
    for (MinatoModelCamera *older in cameras.allValues) atomic_store(&older->lost, true);
    *handle = ++last_handle;
    cameras[@(*handle)] = camera;
    camera_open[index] = YES;
    pthread_mutex_unlock(&state_lock);
    return 0;
}

static void end_token(MinatoModelCamera *camera, uint64_t token) {
    NSValue *value = camera->waiting[@(token)];
    if (value == nil) return;
    CVPixelBufferRelease((CVPixelBufferRef)value.pointerValue);
    [camera->waiting removeObjectForKey:@(token)];
}

static int configure(void *context, uint64_t handle, const struct apkrt_camera_stream *streams, uint32_t count_of) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera == nil || count_of > APKRT_CAMERA_MAX_STREAMS) return -linux_einval;
    if (atomic_load(&camera->lost)) return -linux_enodev;
    memcpy(camera->streams, streams, count_of * sizeof *streams);
    camera->stream_count = count_of;
    camera->repeating = NO;
    [camera->singles removeAllObjects];
    [camera->captured removeAllObjects];
    return 0;
}

static void log_controls(MinatoModelCamera *camera, const struct apkrt_camera_controls *controls) {
    const int32_t *focus = controls->af_region, *metering = controls->ae_region;
    fprintf(stderr, "camera model: camera %u repeats with focus %u at %d %d %d %d %d, exposure %u at %d %d %d %d %d, "
            "compensation %d, lock %u, flash %u, white balance %u, zoom %.2f\n", camera->index, controls->af_mode,
            focus[0], focus[1], focus[2], focus[3], focus[4], controls->ae_mode, metering[0], metering[1], metering[2],
            metering[3], metering[4], controls->ae_compensation, controls->ae_lock, controls->flash_mode,
            controls->awb_mode, controls->zoom_ratio);
}

static int request(void *context, uint64_t handle, const struct apkrt_camera_controls *controls, uint64_t number,
                   uint32_t targets, uint32_t flags) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera == nil) return -linux_einval;
    if (atomic_load(&camera->lost)) return -linux_enodev;
    if (controls->af_trigger == 1) camera->focusing = settle_frames;  // CONTROL_AF_TRIGGER_START
    if (controls->ae_precapture == 1) camera->exposing = settle_frames;
    if ((flags & APKRT_CAMERA_REPEATING) != 0) {
        if (getenv("MINATO_CAMERA_MODEL_LOG") != NULL &&
            (!camera->repeating || memcmp(&camera->repeating_controls, controls, sizeof *controls) != 0)) {
            log_controls(camera, controls);
        }
        camera->repeating = YES;
        camera->repeating_controls = *controls;
        camera->repeating_number = number;
        camera->repeating_targets = targets;
        return 0;
    }
    if (camera->singles.count >= APKRT_CAMERA_MAX_WAITING) return -linux_eagain;
    const struct single single = {*controls, number, targets};
    [camera->singles addObject:[NSValue valueWithBytes:&single objCType:@encode(struct single)]];
    return 0;
}

static void stop_repeating(void *context, uint64_t handle) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera != nil) camera->repeating = NO;
}

/* The bars' colors, as Y, Cb, Cr: white, yellow, cyan, green, magenta, red, blue, black. */
static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                   {106, 202, 222}, {81, 90, 240},  {41, 240, 110}, {16, 128, 128}};

/* The column or row of the unzoomed picture, `size` long, that `at` shows at `zoom`, about its middle. */
static uint32_t unzoomed(uint32_t at, uint32_t size, float zoom) {
    const double middle = size / 2.0;
    return (uint32_t)((at + 0.5 - middle) / fmax((double)zoom, 1) + middle);
}

/* The frame's picture into an NV12 image of the stream's size: bars, and a white block at 16 x frame; at a zoom its
   middle. */
static CVPixelBufferRef pattern(uint32_t width, uint32_t height, uint64_t frame, float zoom) {
    NSDictionary *attributes = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    CVPixelBufferRef image = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attributes, &image) != kCVReturnSuccess) {
        return NULL;
    }
    CVPixelBufferLockBaseAddress(image, 0);
    uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
    const size_t luma_row = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    const size_t chroma_row = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
    const uint32_t block = height / 8, left = (uint32_t)((frame * 16) % (width > block ? width - block : 1));
    for (uint32_t row = 0; row < height; row++) {
        const uint32_t y = unzoomed(row, height, zoom);
        for (uint32_t column = 0; column < width; column++) {
            const uint32_t x = unzoomed(column, width, zoom);
            const BOOL in_block = x >= left && x < left + block && y >= block && y < 2 * block;
            luma[row * luma_row + column] = in_block ? 235 : bars[x * 8 / width][0];
        }
    }
    for (uint32_t row = 0; row < (height + 1) / 2; row++) {
        const uint32_t y = unzoomed(2 * row, height, zoom);
        for (uint32_t column = 0; column < (width + 1) / 2; column++) {
            const uint32_t x = unzoomed(2 * column, width, zoom);
            const BOOL in_block = x >= left && x < left + block && y >= block && y < 2 * block;
            const uint8_t *color = bars[x * 8 / width];
            chroma[row * chroma_row + 2 * column] = in_block ? 128 : color[1];
            chroma[row * chroma_row + 2 * column + 1] = in_block ? 128 : color[2];
        }
    }
    CVPixelBufferUnlockBaseAddress(image, 0);
    return image;
}

/* A JPEG of the frame's picture at the stream's size, at the zoom and the quality (1 to 100) asked, with camera2's
   JPEG_ORIENTATION (0, 90, 180 or 270) as its EXIF orientation and EXIF's Flash: 9 for one that fired, 16 for one that
   was off, 32 without a flash unit. */
static NSData *jpeg_of(uint32_t width, uint32_t height, uint64_t frame, const struct apkrt_camera_controls *controls,
                       int flash) {
    const uint8_t quality = controls->jpeg_quality;
    const int32_t orientation = controls->jpeg_orientation;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(NULL, width, height, 8, 0, space, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(space);
    if (context == NULL) return nil;
    const CGFloat zoom = fmax((CGFloat)controls->zoom_ratio, 1);
    CGContextTranslateCTM(context, (CGFloat)width / 2, (CGFloat)height / 2);
    CGContextScaleCTM(context, zoom, zoom);
    CGContextTranslateCTM(context, -(CGFloat)width / 2, -(CGFloat)height / 2);
    const CGFloat rgb[8][3] = {{1, 1, 1}, {1, 1, 0}, {0, 1, 1}, {0, 1, 0}, {1, 0, 1}, {1, 0, 0}, {0, 0, 1}, {0, 0, 0}};
    for (int n = 0; n < 8; n++) {
        CGContextSetRGBFillColor(context, rgb[n][0], rgb[n][1], rgb[n][2], 1);
        CGContextFillRect(context, CGRectMake((CGFloat)n * width / 8, 0, (CGFloat)width / 8 + 1, height));
    }
    const uint32_t block = height / 8, left = (uint32_t)((frame * 16) % (width > block ? width - block : 1));
    CGContextSetRGBFillColor(context, 1, 1, 1, 1);
    CGContextFillRect(context, CGRectMake(left, height - 2 * block, block, block));  // CG's y runs up
    CGImageRef picture = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    if (picture == NULL) return nil;
    NSMutableData *bytes = [NSMutableData data];
    CGImageDestinationRef destination =
            CGImageDestinationCreateWithData((__bridge CFMutableDataRef)bytes, CFSTR("public.jpeg"), 1, NULL);
    if (destination != NULL) {
        const int32_t turn = ((orientation % 360) + 360) % 360;
        const int exif = turn == 90 ? 6 : turn == 180 ? 3 : turn == 270 ? 8 : 1;
        NSDictionary *options = @{
            (id)kCGImageDestinationLossyCompressionQuality : @(quality / 100.0),
            (id)kCGImagePropertyOrientation : @(exif),
            (id)kCGImagePropertyExifDictionary : @{(id)kCGImagePropertyExifFlash : @(flash)},
        };
        CGImageDestinationAddImage(destination, picture, (__bridge CFDictionaryRef)options);
        if (!CGImageDestinationFinalize(destination)) bytes = nil;
        CFRelease(destination);
    }
    CGImageRelease(picture);
    return bytes;
}

static uint64_t uptime_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* Room for one more captured frame, past max_captured the oldest repeating one's (its images go with it); NO when only
   single captures' frames wait. */
static BOOL make_room(MinatoModelCamera *camera) {
    if (camera->captured.count < max_captured) return YES;
    for (NSUInteger n = 0; n < camera->captured.count; n++) {
        if (camera->captured[n]->single) continue;
        [camera->captured removeObjectAtIndex:n];
        return YES;
    }
    return NO;
}

/* One capture of `targets` with `controls` for request `number`, into the captured frames, which have room. */
static BOOL capture(MinatoModelCamera *camera, const struct apkrt_camera_controls *controls, uint64_t number,
                    uint32_t targets, BOOL single) {
    MinatoModelFrame *frame = [MinatoModelFrame new];
    if (frame == nil) return NO;
    frame->single = single;
    const uint64_t now = uptime_ns();
    const int32_t fps = controls->fps_max > 0 ? controls->fps_max : 30;
    frame->frame.number = number;
    frame->frame.frame = camera->frames;
    frame->frame.timestamp_ns = (int64_t)now;
    frame->frame.exposure_ns = 10000000;
    frame->frame.frame_duration_ns = 1000000000 / fps;
    frame->frame.iso = 100;
    frame->frame.zoom_ratio = controls->zoom_ratio;
    const BOOL autofocus = models[camera->index].autofocus != 0;
    if (camera->focusing > 0) {
        camera->focusing--;
        frame->frame.states |= APKRT_CAMERA_STATE_FOCUSING;
    } else {
        frame->frame.states |= APKRT_CAMERA_STATE_FOCUSED;
    }
    if (camera->exposing > 0) {
        camera->exposing--;
        frame->frame.states |= APKRT_CAMERA_STATE_EXPOSING;
    }
    // A flash unit is charged, and lit for a frame whose request has the torch on (FLASH_MODE_TORCH) and for a photo
    // with the flash (AE_MODE_ON_ALWAYS_FLASH, or FLASH_MODE_SINGLE with AE_MODE_ON), as camera_avf.m takes them;
    // camera2 reports both as FLASH_STATE_FIRED.
    int flash = 32;
    if (models[camera->index].flash) {
        BOOL photo = NO;
        for (uint32_t n = 0; n < camera->stream_count; n++) {
            photo = photo || ((targets & (1u << n)) != 0 && camera->streams[n].format == APKRT_CAMERA_FORMAT_JPEG);
        }
        const BOOL fired = photo && (controls->ae_mode == 3 || (controls->ae_mode == 1 && controls->flash_mode == 1));
        const BOOL lit = fired || controls->flash_mode == 2;
        frame->frame.states |= lit ? APKRT_CAMERA_STATE_FLASH_FIRED : APKRT_CAMERA_STATE_FLASH_READY;
        flash = fired ? 9 : 16;
    }
    frame->frame.focus_distance = autofocus ? 1.0f : 0.0f;
    for (uint32_t n = 0; n < camera->stream_count; n++) {
        if ((targets & (1u << n)) == 0) continue;
        const struct apkrt_camera_stream *stream = &camera->streams[n];
        if (stream->format == APKRT_CAMERA_FORMAT_JPEG) {
            frame->jpeg = jpeg_of(stream->width, stream->height, camera->frames, controls, flash);
            if (frame->jpeg == nil) continue;  // the stream's buffer fails
        } else {
            frame->images[n] = pattern(stream->width, stream->height, camera->frames, controls->zoom_ratio);
            if (frame->images[n] == NULL) continue;
            frame->frame.tokens[n] = ++camera->next_token;
        }
        frame->frame.streams |= 1u << n;
    }
    camera->frames++;
    [camera->captured addObject:frame];
    return YES;
}

/* The capture due now, one per frame duration: the oldest single request's, else the repeating one's. */
static void capture_due(MinatoModelCamera *camera) {
    const uint64_t now = uptime_ns();
    const BOOL single = camera->singles.count > 0;
    if (now < camera->due_ns || (!single && !camera->repeating) || !make_room(camera)) return;
    struct single asked = {camera->repeating_controls, camera->repeating_number, camera->repeating_targets};
    if (single) {
        [camera->singles[0] getValue:&asked];
        [camera->singles removeObjectAtIndex:0];
    }
    const int32_t fps = asked.controls.fps_max > 0 ? asked.controls.fps_max : 30;
    capture(camera, &asked.controls, asked.number, asked.targets, single);
    camera->due_ns = now + 1000000000ull / (uint64_t)fps;
}

static int peek(void *context, uint64_t handle, struct apkrt_camera_capture *out) {
    (void)context;
    @autoreleasepool {
        MinatoModelCamera *camera = find_camera(handle);
        if (camera == nil) return -linux_einval;
        if (atomic_load(&camera->lost)) return -linux_enodev;
        capture_due(camera);
        if (camera->captured.count == 0) return -linux_eagain;
        MinatoModelFrame *frame = camera->captured[0];
        out->frame = frame->frame;
        out->jpeg = frame->jpeg.bytes;
        out->jpeg_size = frame->jpeg.length;
        return 0;
    }
}

static void pop(void *context, uint64_t handle) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera == nil || camera->captured.count == 0) return;
    MinatoModelFrame *frame = camera->captured[0];
    for (int n = 0; n < 4; n++) {
        if (frame->images[n] == NULL) continue;
        camera->waiting[@(frame->frame.tokens[n])] = [NSValue valueWithPointer:frame->images[n]];
        frame->images[n] = NULL;  // the waiting entry holds it now
    }
    [camera->captured removeObjectAtIndex:0];
}

static CVPixelBufferRef take_waiting(MinatoModelCamera *camera, uint64_t token) {
    NSValue *value = camera->waiting[@(token)];
    if (value == nil) return NULL;
    [camera->waiting removeObjectForKey:@(token)];
    return (CVPixelBufferRef)value.pointerValue;
}

/* The time a drawing takes at least, for a test (MINATO_CAMERA_MODEL_DRAW_MS). */
static void draw_slowly(void) {
    const char *asked = getenv("MINATO_CAMERA_MODEL_DRAW_MS");
    const int milliseconds = asked != NULL ? atoi(asked) : 0;
    if (milliseconds > 0) usleep((useconds_t)(milliseconds < 1000 ? milliseconds : 1000) * 1000);
}

static int render(void *context, uint64_t handle, uint64_t token, const struct apkrt_video_target *target) {
    (void)context;
    draw_slowly();
    @autoreleasepool {
        MinatoModelCamera *camera = find_camera(handle);
        CVPixelBufferRef image = camera != nil ? take_waiting(camera, token) : NULL;
        if (image == NULL) return -linux_einval;
        const int answer = minato_video_frame_render(image, target, &camera->transfer);
        CVPixelBufferRelease(image);
        return answer;
    }
}

static void discard(void *context, uint64_t handle, uint64_t token) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera != nil) end_token(camera, token);
}

static int render_window(void *context, uint64_t handle, uint64_t token, uint64_t window, int64_t time_ns,
                         uint32_t flags) {
    (void)context;
    draw_slowly();
    @autoreleasepool {
        MinatoModelCamera *camera = find_camera(handle);
        CVPixelBufferRef image = camera != nil ? take_waiting(camera, token) : NULL;
        if (image == NULL) return -linux_einval;
        const int answer = minato_video_frame_render_window(image, window, time_ns, flags, &camera->cropped_window);
        if (answer == 0 && getenv("MINATO_CAMERA_MODEL_LOG") != NULL &&
            (window != camera->logged_window || flags != camera->logged_flags)) {
            camera->logged_window = window, camera->logged_flags = flags;
            fprintf(stderr, "camera model: camera %u, %zu x %zu into a window, transform %u\n", camera->index,
                    CVPixelBufferGetWidth(image), CVPixelBufferGetHeight(image),
                    (flags & APKRT_CAMERA_TRANSFORM_MASK) >> 8);
        }
        CVPixelBufferRelease(image);
        return answer;
    }
}

static int flush(void *context, uint64_t handle) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera == nil) return -linux_einval;
    [camera->singles removeAllObjects];
    [camera->captured removeAllObjects];
    for (NSNumber *token in camera->waiting.allKeys) end_token(camera, token.unsignedLongLongValue);
    return 0;
}

static void close_camera(void *context, uint64_t handle) {
    (void)context;
    MinatoModelCamera *camera = find_camera(handle);
    if (camera == nil) return;
    if (camera->cropped_window != 0) minato_video_frame_give_back_gravity(camera->cropped_window);
    pthread_mutex_lock(&state_lock);
    [cameras removeObjectForKey:@(handle)];
    camera_open[camera->index] = NO;
    pthread_mutex_unlock(&state_lock);
}

/* The torch without an open camera (APKRT_CAMERA_TORCH, CameraManager.setTorchMode): the back camera's flash unit
   takes it, the front camera has none. The model has no lamp, so a torch is set once the camera has a flash unit. */
static int torch(void *context, uint32_t camera, int on) {
    (void)context;
    if (camera >= 2 || (on != 0 && on != 1)) return -linux_einval;
    return models[camera].flash ? 0 : -linux_enodev;
}

static const struct apkrt_cameras functions = {count,    facts,  open_camera, configure, request,
                                               stop_repeating,   peek,        pop,       render,
                                               discard,  render_window, flush,  close_camera, NULL, torch};

const struct apkrt_cameras *minato_graphics_camera_model(void) {
    return &functions;
}

int minato_graphics_set_camera_model(void) {
    return apkrt_set_cameras(&functions) == 0 ? 0 : -1;
}
