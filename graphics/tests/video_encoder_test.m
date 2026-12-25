/* graphics.video_encoder (ADR-0060's encoders): graphics/host's video encoders (video_encoder.m), VideoToolbox behind
   the functions minato_graphics_set_video_encoders gives the runtime, without the runtime: the order of the units (the
   parameter sets, then one unit a frame at its frame's time), key frames where the interval, a flush or a request puts
   them, Annex B with whole NAL units, the end of the stream with and without a frame, frames refused until units are
   taken, a changed bit rate, a flush whose earlier frames give nothing, the streams refused, and frames of hardware
   buffers: their colours in NV12 by BT.601 and BT.709 in both ranges, scaled, from RGBA and from YUV 420.
   graphics.video_encoder_asan runs the cases with the encoders' own source under AddressSanitizer and VideoToolbox's
   encode call replaced (MINATO_VIDEO_ENCODER_TESTING), for one more: a session iOS ended. That the units decode to the
   frames is media-codec-video-encoder-test's to check. Exits 1 after the cases when one failed. */
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"
#include "video_encoder_testing.h"
#include "video_frames.h"

enum { linux_eio = 5, linux_eagain = 11, linux_einval = 22 };
enum { end_flag = APKRT_VIDEO_ENCODER_END_OF_STREAM, key_flag = APKRT_VIDEO_ENCODER_KEY_FRAME,
       config_flag = APKRT_VIDEO_ENCODER_CONFIG };

static const struct apkrt_video_encoders *table;
static const char *test;
static int failures;

static void check(BOOL holds, NSString *what) {
    if (holds) return;
    fprintf(stderr, "FAILED  %s: %s\n", test, what.UTF8String);
    failures++;
}

static struct apkrt_video_encoder_description stream(uint32_t width, uint32_t height) {
    return (struct apkrt_video_encoder_description){
        .type = APKRT_VIDEO_ENCODER_AVC, .width = width, .height = height, .bitrate = width * height * 4,
        .frame_rate = 30000, .key_interval_ms = 1000, .profile = APKRT_VIDEO_ENCODER_PROFILE_BASELINE,
        .mode = APKRT_VIDEO_ENCODER_MODE_VBR};
}

static uint64_t make(struct apkrt_video_encoder_description description) {
    uint64_t handle = 0;
    const int answer = table->create(NULL, &description, &handle);
    check(answer == 0 && handle != 0, [NSString stringWithFormat:@"create answered %d", answer]);
    return handle;
}

/* The units taken: "<NAL types without SEI> <time> <flags>" each, or "bad" for bytes that are not Annex B. */
static NSString *describe(const struct apkrt_video_unit *unit) {
    const uint8_t *bytes = unit->data;
    NSMutableArray<NSString *> *types = [NSMutableArray array];
    if (unit->size > 0 && (unit->size < 5 || memcmp(bytes, "\0\0\0\1", 4) != 0)) return @"bad";
    for (uint64_t at = 0; at + 4 < unit->size; at++) {
        if (memcmp(bytes + at, "\0\0\0\1", 4) != 0) continue;
        const int type = bytes[at + 4] & 0x1f;
        if (type != 6) [types addObject:@(type).stringValue];
        at += 4;
    }
    return [NSString stringWithFormat:@"[%@] %lld %u", [types componentsJoinedByString:@" "], unit->time_us,
                                      unit->flags];
}

static NSArray<NSString *> *take(uint64_t handle) {
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    struct apkrt_video_unit unit;
    while (table->peek(NULL, handle, &unit) == 0) {
        [units addObject:describe(&unit)];
        table->pop(NULL, handle);
    }
    return units;
}

/* Frame `index` of `width` x `height` with a moving ramp, in rows of `stride` bytes and `slice` of them. */
static NSData *picture(uint32_t width, uint32_t height, uint32_t stride, uint32_t slice, int index) {
    NSMutableData *frame = [NSMutableData dataWithLength:(NSUInteger)stride * (slice + (height + 1) / 2)];
    uint8_t *bytes = frame.mutableBytes;
    for (uint32_t row = 0; row < height; row++) {
        for (uint32_t column = 0; column < width; column++) {
            bytes[row * stride + column] = (uint8_t)(column + row + (uint32_t)index * 4);
        }
    }
    memset(bytes + (size_t)stride * slice, 128, (size_t)stride * ((height + 1) / 2));
    return frame;
}

static int put(uint64_t handle, uint32_t width, uint32_t height, int index, uint32_t flags) {
    const uint32_t stride = width + 6, slice = height + 2;
    NSData *frame = picture(width, height, stride, slice, index);
    const struct apkrt_video_input input = {frame.bytes, frame.length, stride, slice, index * 1000000LL / 30, flags};
    return table->encode(NULL, handle, &input);
}

static int put_end(uint64_t handle, int64_t time) {
    const struct apkrt_video_input input = {NULL, 0, 0, 0, time, end_flag};
    return table->encode(NULL, handle, &input);
}

/* `count` frames from `from`, each put once the encoder takes it, the units taken on the way into `units`. */
static void encode_all(uint64_t handle, uint32_t width, uint32_t height, int from, int count, uint32_t last_flags,
                       NSMutableArray<NSString *> *units) {
    const time_t deadline = time(NULL) + 30;
    for (int index = from; index < from + count && time(NULL) < deadline;) {
        const int answer = put(handle, width, height, index, index == from + count - 1 ? last_flags : 0);
        if (answer == 0) {
            index++;
        } else if (answer != -linux_eagain) {
            check(NO, [NSString stringWithFormat:@"frame %d answered %d", index, answer]);
            return;
        } else {
            usleep(1000);
        }
        [units addObjectsFromArray:take(handle)];
    }
}

static void check_units(NSArray<NSString *> *units, NSArray<NSString *> *expected) {
    check([units isEqualToArray:expected],
          [NSString stringWithFormat:@"units\n  %@\nexpected\n  %@", [units componentsJoinedByString:@"\n  "],
                                     [expected componentsJoinedByString:@"\n  "]]);
}

/* The units of frames `from` to `to`, key frames where `key` says so. */
static NSArray<NSString *> *frames(int from, int to, BOOL (^key)(int index)) {
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    for (int index = from; index < to; index++) {
        [units addObject:[NSString stringWithFormat:@"[%d] %lld %d", key(index) ? 5 : 1, index * 1000000LL / 30,
                                                    key(index) ? key_flag : 0]];
    }
    return units;
}

static void whole_streams(void) {
    const uint32_t sizes[][2] = {{640, 360}, {1280, 720}, {642, 362}, {176, 144}};
    for (size_t at = 0; at < sizeof sizes / sizeof *sizes; at++) {
        const uint64_t handle = make(stream(sizes[at][0], sizes[at][1]));
        NSMutableArray<NSString *> *units = [NSMutableArray array];
        encode_all(handle, sizes[at][0], sizes[at][1], 0, 60, 0, units);
        check(put_end(handle, 2000000) == 0, @"the end");
        [units addObjectsFromArray:take(handle)];
        NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
        [expected addObjectsFromArray:frames(0, 60, ^BOOL(int index) { return index % 30 == 0; })];
        [expected addObject:@"[] 2000000 1"];
        check_units(units, expected);
        check(put(handle, sizes[at][0], sizes[at][1], 60, 0) == -linux_einval, @"a frame after the end");
        table->destroy(NULL, handle);
    }
}

static void end_with_a_frame(void) {
    struct apkrt_video_encoder_description description = stream(320, 240);
    description.flags = APKRT_VIDEO_ENCODER_PREPEND_CONFIG;
    description.key_interval_ms = 0;  // every frame
    const uint64_t handle = make(description);
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    encode_all(handle, 320, 240, 0, 3, end_flag, units);
    [units addObjectsFromArray:take(handle)];
    check_units(units, @[ @"[7 8] 0 4", @"[7 8 5] 0 2", @"[7 8 5] 33333 2", @"[7 8 5] 66666 3" ]);
    table->destroy(NULL, handle);
}

static void requests_and_flush(void) {
    struct apkrt_video_encoder_description description = stream(320, 240);
    description.key_interval_ms = -1;  // the first alone
    const uint64_t handle = make(description);
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    encode_all(handle, 320, 240, 0, 40, key_flag, units);  // the 40th asked for
    check(table->set_bitrate(NULL, handle, 100000) == 0, @"the bit rate");
    encode_all(handle, 320, 240, 40, 5, 0, units);
    check(table->flush(NULL, handle) == 0, @"flush");
    for (int index = 0; index < 10; index++) usleep(1000);
    check(take(handle).count == 0, @"a unit after the flush");
    [units removeAllObjects];
    encode_all(handle, 320, 240, 50, 4, 0, units);
    put_end(handle, 7);
    [units addObjectsFromArray:take(handle)];
    NSArray<NSString *> *after = [frames(50, 54, ^BOOL(int index) { return index == 50; })
        arrayByAddingObject:@"[] 7 1"];
    check_units(units, after);
    // After the end a flush takes frames again.
    check(table->room(NULL, handle) == -linux_einval && table->flush(NULL, handle) == 0 &&
              table->room(NULL, handle) == 0,
          @"a flush after the end");
    table->destroy(NULL, handle);

    const uint64_t second = make(description);
    [units removeAllObjects];
    encode_all(second, 320, 240, 0, 40, key_flag, units);
    put_end(second, 0);
    [units addObjectsFromArray:take(second)];
    NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
    [expected addObjectsFromArray:frames(0, 40, ^BOOL(int index) { return index == 0 || index == 39; })];
    [expected addObject:@"[] 0 1"];
    check_units(units, expected);
    table->destroy(NULL, second);
}

static void frames_wait_for_room(void) {
    const uint64_t handle = make(stream(176, 144));
    int taken = 0, refused = 0;
    const time_t deadline = time(NULL) + 10;
    while (refused < 200 && time(NULL) < deadline) {
        if (table->room(NULL, handle) == 0) {
            check(put(handle, 176, 144, taken, 0) == 0, @"a frame the encoder has room for");
            taken++;
        } else {
            refused++;
            usleep(500);
        }
    }
    check(refused == 200 && taken >= 7 && taken <= 16, [NSString stringWithFormat:@"%d frames without a take", taken]);
    check(put(handle, 176, 144, taken, 0) == -linux_eagain, @"a frame without room");
    check(put_end(handle, 5) == 0, @"the end without room");
    const NSUInteger units = take(handle).count;
    check(units == (NSUInteger)taken + 2, [NSString stringWithFormat:@"%lu units of %d frames", units, taken]);
    table->destroy(NULL, handle);
}

/* 3840 x 2160, whose frames in VideoToolbox are bounded by their bytes: all come out. */
static void large_frames(void) {
    const uint64_t handle = make(stream(3840, 2160));
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    encode_all(handle, 3840, 2160, 0, 10, 0, units);
    check(put_end(handle, 9) == 0, @"the end");
    [units addObjectsFromArray:take(handle)];
    NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
    [expected addObjectsFromArray:frames(0, 10, ^BOOL(int index) { return index == 0; })];
    [expected addObject:@"[] 9 1"];
    check_units(units, expected);
    table->destroy(NULL, handle);
}

static void refusals(void) {
    struct apkrt_video_encoder_description description = stream(640, 360);
    description.type = 2;
    uint64_t handle = 0;
    check(table->create(NULL, &description, &handle) == -linux_einval && handle == 0, @"an unknown type");
    struct apkrt_video_unit unit;
    check(table->peek(NULL, 12345, &unit) == -linux_einval && table->room(NULL, 12345) == -linux_einval &&
              table->flush(NULL, 12345) == -linux_einval && put_end(12345, 0) == -linux_einval,
          @"a handle that is not there");
    table->pop(NULL, 12345);
    table->destroy(NULL, 12345);
    const uint64_t held = make(stream(640, 360));  // a destroy with frames in VideoToolbox
    for (int index = 0; index < 4; index++) put(held, 640, 360, index, 0);
    table->destroy(NULL, held);
}

/* A hardware buffer of graphics/host's own, its left half red (200, 30, 60) and its right green (20, 180, 90) as RGBA,
   or as YUV 420 one colour, Y 90, Cb 110 and Cr 160. */
static struct apkrt_video_target buffer_of(uint32_t format, uint32_t width, uint32_t height) {
    const struct apkrt_hardware_buffers *buffers = minato_graphics_hardware_buffers();
    struct apkrt_video_target target = {.buffers = buffers->context,
                                        .description = {width, height, 1, format, 0x333}};  // GPU, CPU often
    check(buffers->allocate(buffers->context, &target.description, &target.handle, &target.stride) == 0, @"a buffer");
    IOSurfaceRef surface = (IOSurfaceRef)minato_graphics_hardware_buffer_surface(target.handle);
    if (surface == NULL) return target;
    IOSurfaceLock(surface, 0, NULL);
    if (format == 0x23) {
        memset(IOSurfaceGetBaseAddressOfPlane(surface, 0), 90, IOSurfaceGetBytesPerRowOfPlane(surface, 0) * height);
        uint8_t *chroma = IOSurfaceGetBaseAddressOfPlane(surface, 1);
        const size_t size = IOSurfaceGetBytesPerRowOfPlane(surface, 1) * ((height + 1) / 2);
        for (size_t at = 0; at < size; at++) chroma[at] = at % 2 == 0 ? 110 : 160;
    } else {
        for (uint32_t row = 0; row < height; row++) {
            uint8_t *pixels = (uint8_t *)IOSurfaceGetBaseAddress(surface) + row * IOSurfaceGetBytesPerRow(surface);
            for (uint32_t column = 0; column < width; column++) {
                const uint8_t left[4] = {200, 30, 60, 255}, right[4] = {20, 180, 90, 255};
                memcpy(pixels + column * 4, column < width / 2 ? left : right, 4);
            }
        }
    }
    IOSurfaceUnlock(surface, 0, NULL);
    CFRelease(surface);
    return target;
}

static void free_buffer(struct apkrt_video_target target) {
    minato_graphics_hardware_buffers()->free(target.buffers, target.handle);
}

/* The Y, Cb and Cr a quarter of the way in from the left (`right` NO) or the right edge, in the middle row. */
static void sample(CVPixelBufferRef image, BOOL right, int out[3]) {
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    const size_t column = CVPixelBufferGetWidth(image) / 4 * (right ? 3 : 1), row = CVPixelBufferGetHeight(image) / 2;
    const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    const uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
    out[0] = luma[row * CVPixelBufferGetBytesPerRowOfPlane(image, 0) + column];
    chroma += row / 2 * CVPixelBufferGetBytesPerRowOfPlane(image, 1) + column / 2 * 2;
    out[1] = chroma[0], out[2] = chroma[1];
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}

/* `rgb` by the matrix of kr and kb, in full or video range. */
static void ycbcr(const double rgb[3], double kr, double kb, BOOL full, double out[3]) {
    const double y = kr * rgb[0] + (1 - kr - kb) * rgb[1] + kb * rgb[2];
    out[0] = full ? y : 16 + y * 219 / 255;
    out[1] = 128 + (rgb[2] - y) / (2 * (1 - kb)) * (full ? 1 : 224.0 / 255);
    out[2] = 128 + (rgb[0] - y) / (2 * (1 - kr)) * (full ? 1 : 224.0 / 255);
}

static void buffers_become_nv12(void) {
    const struct {
        uint32_t format, width, height, image_width, image_height;
        uint8_t standard;
        BOOL full, bt709;
    } cases[] = {{1, 640, 360, 640, 360, 0, NO, NO},      {1, 1280, 720, 1280, 720, 0, NO, YES},
                 {2, 640, 360, 640, 360, 1, NO, YES},     {1, 1280, 720, 1280, 720, 4, YES, NO},
                 {1, 400, 200, 640, 360, 0, NO, NO}};  // the last one scaled
    VTPixelTransferSessionRef transfer = NULL;
    for (size_t at = 0; at < sizeof cases / sizeof *cases; at++) {
        struct apkrt_video_target source = buffer_of(cases[at].format, cases[at].width, cases[at].height);
        CVPixelBufferRef image = NULL;
        CVPixelBufferCreate(NULL, cases[at].image_width, cases[at].image_height,
                            cases[at].full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                           : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef) @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}}, &image);
        const int answer = minato_video_frame_read(&source, image, cases[at].standard, &transfer);
        check(answer == 0, [NSString stringWithFormat:@"case %zu answered %d", at, answer]);
        const double colors[2][3] = {{200, 30, 60}, {20, 180, 90}};
        for (int side = 0; side < 2 && answer == 0; side++) {
            int got[3];
            double want[3];
            sample(image, side == 1, got);
            ycbcr(colors[side], cases[at].bt709 ? 0.2126 : 0.299, cases[at].bt709 ? 0.0722 : 0.114, cases[at].full,
                  want);
            BOOL near = YES;
            for (int each = 0; each < 3; each++) near = near && fabs(got[each] - want[each]) <= 1.5;
            check(near, [NSString stringWithFormat:@"case %zu side %d: %d %d %d, expected %.0f %.0f %.0f", at, side,
                                                   got[0], got[1], got[2], want[0], want[1], want[2]]);
        }
        CVPixelBufferRelease(image);
        free_buffer(source);
    }
    struct apkrt_video_target yuv = buffer_of(0x23, 320, 240);
    CVPixelBufferRef image = NULL;
    CVPixelBufferCreate(NULL, 320, 240, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                        (__bridge CFDictionaryRef) @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}}, &image);
    int got[3] = {0};
    check(minato_video_frame_read(&yuv, image, 0, &transfer) == 0, @"a YUV buffer");
    sample(image, NO, got);
    check(got[0] == 90 && got[1] == 110 && got[2] == 160,
          [NSString stringWithFormat:@"the YUV buffer's %d %d %d", got[0], got[1], got[2]]);
    struct apkrt_video_target wrong = yuv;
    wrong.buffers = &wrong;
    check(minato_video_frame_read(&wrong, image, 0, &transfer) == -linux_einval, @"another table's buffer");
    wrong = yuv, wrong.description.format = 4;
    check(minato_video_frame_read(&wrong, image, 0, &transfer) == -linux_einval, @"RGB_565");
    CVPixelBufferRelease(image);
    free_buffer(yuv);
    if (transfer != NULL) CFRelease(transfer);
}

static void encoded_buffers(void) {
    const uint64_t handle = make(stream(640, 360));
    struct apkrt_video_target source = buffer_of(1, 640, 360);
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    const time_t deadline = time(NULL) + 20;
    for (int index = 0; index < 20 && time(NULL) < deadline;) {
        const uint32_t flags = index == 7 ? key_flag : 0;
        const int answer = table->encode_buffer(NULL, handle, &source, index * 1000000LL / 30, flags);
        if (answer == 0) index++;
        else if (answer != -linux_eagain) break;
        [units addObjectsFromArray:take(handle)];
    }
    struct apkrt_video_target wrong = source;
    wrong.buffers = &wrong;
    check(put_end(handle, 0) == 0, @"the end");
    check(table->encode_buffer(NULL, handle, &source, 0, 0) == -linux_einval, @"a frame after the end");
    [units addObjectsFromArray:take(handle)];
    NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
    [expected addObjectsFromArray:frames(0, 20, ^BOOL(int index) { return index == 0 || index == 7; })];
    [expected addObject:@"[] 0 1"];
    check_units(units, expected);
    check(table->flush(NULL, handle) == 0, @"flush");
    check(table->encode_buffer(NULL, handle, &wrong, 0, 0) == -linux_einval, @"another table's buffer");
    table->destroy(NULL, handle);
    free_buffer(source);
}

/* Buffers' frames in the background: each is taken and gives no unit, "scheduled" has nothing to wait for, and the
   first frame after the return is a key frame. */
static void buffers_in_the_background(void) {
    struct apkrt_video_encoder_description description = stream(640, 360);
    description.key_interval_ms = -1;
    const uint64_t handle = make(description);
    struct apkrt_video_target source = buffer_of(1, 640, 360);
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    for (int index = 0; index < 100; index++) {
        const BOOL behind = index >= 2 && index < 98;  // more than the frames in a row without a session
        apkrt_set_background(behind ? 1 : 0);
        const int answer = table->encode_buffer(NULL, handle, &source, index * 1000000LL / 30, 0);
        if (answer != 0) check(NO, [NSString stringWithFormat:@"frame %d answered %d", index, answer]);
        if (behind && index == 50) check(apkrt_wait_scheduled(1) == 1, @"scheduled");
        [units addObjectsFromArray:take(handle)];
    }
    apkrt_set_background(0);
    check(put_end(handle, 5000000) == 0, @"the end");
    [units addObjectsFromArray:take(handle)];
    NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
    [expected addObjectsFromArray:frames(0, 2, ^BOOL(int index) { return index == 0; })];
    [expected addObjectsFromArray:frames(98, 100, ^BOOL(int index) { return index == 98; })];
    [expected addObject:@"[] 5000000 1"];
    check_units(units, expected);
    table->destroy(NULL, handle);
    free_buffer(source);
}

#ifdef MINATO_VIDEO_ENCODER_TESTING
static int broken_calls;

/* iOS's answer for a session it ended in the background, `broken_calls` times. */
static OSStatus broken(VTCompressionSessionRef session, CVImageBufferRef image, CMTime time, CMTime duration,
                       CFDictionaryRef properties, void *frame_context, VTEncodeInfoFlags *info) {
    if (broken_calls > 0) {
        broken_calls--;
        return kVTInvalidSessionErr;
    }
    return VTCompressionSessionEncodeFrame(session, image, time, duration, properties, frame_context, info);
}

static void a_session_that_ended(void) {
    struct apkrt_video_encoder_description description = stream(320, 240);
    description.key_interval_ms = -1;
    const uint64_t handle = make(description);
    NSMutableArray<NSString *> *units = [NSMutableArray array];
    encode_all(handle, 320, 240, 0, 1, 0, units);
    while (units.count < 2) [units addObjectsFromArray:take(handle)];
    minato_video_encoder_set_encode_for_testing(broken);
    broken_calls = 1;  // the frame goes into a new session, as its key frame
    encode_all(handle, 320, 240, 1, 3, 0, units);
    put_end(handle, 9);
    [units addObjectsFromArray:take(handle)];
    NSMutableArray<NSString *> *expected = [NSMutableArray arrayWithObject:@"[7 8] 0 4"];
    [expected addObjectsFromArray:frames(0, 4, ^BOOL(int index) { return index < 2; })];
    [expected addObject:@"[] 9 1"];
    check_units(units, expected);
    table->destroy(NULL, handle);
    const uint64_t lost = make(description);
    broken_calls = 1000;
    int answer = 0, count = 0;
    while (answer == 0 && count < 200) {
        answer = put(lost, 320, 240, count, 0);
        count++;
    }
    check(answer == -linux_eio && count == 60, [NSString stringWithFormat:@"%d after %d frames", answer, count]);
    broken_calls = 0;
    minato_video_encoder_set_encode_for_testing(NULL);
    table->destroy(NULL, lost);
}
#endif

static void run(const char *name, void (*body)(void)) {
    test = name;
    const int before = failures;
    @autoreleasepool {
        body();
    }
    printf("%s  %s\n", failures == before ? "ok    " : "FAILED", name);
}

int main(void) {
    table = minato_graphics_video_encoders();
    run("whole streams", whole_streams);
    run("the end with a frame, parameter sets before each key unit", end_with_a_frame);
    run("requests and a flush", requests_and_flush);
    run("frames wait for room", frames_wait_for_room);
    run("large frames", large_frames);
    run("refusals", refusals);
    run("buffers become NV12", buffers_become_nv12);
    run("frames of buffers", encoded_buffers);
    run("frames of buffers in the background", buffers_in_the_background);
#ifdef MINATO_VIDEO_ENCODER_TESTING
    run("a session that ended", a_session_that_ended);
#endif
    return failures == 0 ? 0 : 1;
}
