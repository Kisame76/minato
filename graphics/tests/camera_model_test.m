/* graphics.camera_model (ADR-0073 decision 10): graphics/host's model cameras (camera_model.m) behind the functions
   minato_graphics_set_camera_model gives the runtime, without the runtime: the two cameras' facts, one open each, a
   repeating capture at its rate with the frame numbers, tokens and times it gives, a single JPEG capture before the
   repeating one's next frame whose picture decodes to the bars and the block, the AF trigger's FOCUSING frames, the
   waiting tokens' discard and flush, a burst of as many single captures as wait, none lost, single captures one per
   frame duration, and the close; and the iPhone's photo at another size (camera_picture.m).
   Usage: graphics-camera-model-test. Exits 1 after the cases when one failed. */
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#import "camera_picture.h"
#include "minato_graphics.h"

enum { linux_eagain = 11, linux_ebusy = 16, linux_einval = 22, linux_enospc = 28 };

static int failures;

#define EXPECT(condition)                                                                    \
    do {                                                                                     \
        if (!(condition)) {                                                                  \
            fprintf(stderr, "FAILED  %s:%d: %s\n", __func__, __LINE__, #condition);          \
            failures++;                                                                      \
        }                                                                                    \
    } while (0)

static const struct apkrt_cameras *table;

/* The value of `key` in a facts list, its first I32, or -1. */
static int32_t fact_i32(const uint8_t *bytes, size_t size, uint32_t key) {
    for (size_t at = 0; at + 12 <= size;) {
        uint32_t header[3];
        memcpy(header, bytes + at, sizeof header);
        const size_t length = 12 + (size_t)header[2] * (header[1] == APKRT_CAMERA_TYPE_I64 ? 8 : 4);
        if (header[0] == key && header[1] == APKRT_CAMERA_TYPE_I32 && header[2] > 0) {
            int32_t value;
            memcpy(&value, bytes + at + 12, 4);
            return value;
        }
        at += (length + 7) & ~(size_t)7;
    }
    return -1;
}

static void facts_of_both(void) {
    EXPECT(table->count(table->context) == 2);
    uint8_t bytes[4096];
    size_t size = 0;
    EXPECT(table->facts(table->context, 0, bytes, 8, &size) == -linux_enospc && size > 8);
    EXPECT(table->facts(table->context, 0, bytes, sizeof bytes, &size) == 0);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_FACING) == 1);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_ORIENTATION) == 90);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_FLASH) == 1);
    EXPECT(table->facts(table->context, 1, bytes, sizeof bytes, &size) == 0);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_FACING) == 0);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_ORIENTATION) == 270);
    EXPECT(fact_i32(bytes, size, APKRT_CAMERA_KEY_AF_MODES) == 0);  // fixed focus
    EXPECT(table->facts(table->context, 2, bytes, sizeof bytes, &size) == -linux_einval);
}

static struct apkrt_camera_controls controls(void) {
    struct apkrt_camera_controls c = {0};
    c.af_mode = 4, c.awb_mode = 1, c.ae_mode = 1, c.jpeg_quality = 90, c.zoom_ratio = 1, c.fps_min = 30;
    c.fps_max = 30;
    return c;
}

/* The next frame, waiting up to a second for it. */
static int next_frame(uint64_t handle, struct apkrt_camera_capture *capture) {
    for (int tries = 0; tries < 200; tries++) {
        const int answer = table->peek(table->context, handle, capture);
        if (answer != -linux_eagain) return answer;
        usleep(5000);
    }
    return -linux_eagain;
}

static void captures_in_order(void) {
    uint64_t handle = 0, other = 0;
    EXPECT(table->open(table->context, 0, &handle) == 0 && handle != 0);
    EXPECT(table->open(table->context, 0, &other) == -linux_ebusy);
    const struct apkrt_camera_stream streams[2] = {{APKRT_CAMERA_FORMAT_YUV_420_888, 640, 480, 0},
                                                   {APKRT_CAMERA_FORMAT_JPEG, 4032, 3024, 0}};
    EXPECT(table->configure(table->context, handle, streams, 2) == 0);
    struct apkrt_camera_controls repeating = controls();
    EXPECT(table->request(table->context, handle, &repeating, 1, 1, APKRT_CAMERA_REPEATING) == 0);
    struct apkrt_camera_capture capture;
    int64_t last_time = 0;
    uint64_t tokens[3] = {0};
    for (int n = 0; n < 3; n++) {
        EXPECT(next_frame(handle, &capture) == 0);
        EXPECT(capture.frame.number == 1 && capture.frame.frame == (uint64_t)n && capture.frame.streams == 1);
        EXPECT(capture.frame.tokens[0] != 0 && capture.jpeg_size == 0);
        EXPECT((capture.frame.states & APKRT_CAMERA_STATE_FOCUSED) != 0);
        if (n > 0) EXPECT(capture.frame.timestamp_ns - last_time >= 30000000);  // at 30 fps
        last_time = capture.frame.timestamp_ns;
        tokens[n] = capture.frame.tokens[0];
        table->pop(table->context, handle);
    }
    EXPECT(tokens[0] != tokens[1] && tokens[1] != tokens[2]);
    // A single JPEG capture comes before the repeating one's next frame, with an AF trigger's FOCUSING after it.
    struct apkrt_camera_controls still = controls();
    still.af_trigger = 1;
    EXPECT(table->request(table->context, handle, &still, 2, 2, 0) == 0);
    EXPECT(next_frame(handle, &capture) == 0);
    EXPECT(capture.frame.number == 2 && capture.frame.streams == 2 && capture.frame.tokens[1] == 0);
    EXPECT((capture.frame.states & APKRT_CAMERA_STATE_FOCUSING) != 0);
    EXPECT(capture.jpeg_size > 1000 && ((const uint8_t *)capture.jpeg)[0] == 0xff &&
           ((const uint8_t *)capture.jpeg)[1] == 0xd8);
    NSData *jpeg = [NSData dataWithBytes:capture.jpeg length:(NSUInteger)capture.jpeg_size];
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
    CGImageRef picture = source != NULL ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
    EXPECT(picture != NULL && CGImageGetWidth(picture) == 4032 && CGImageGetHeight(picture) == 3024);
    if (picture != NULL) {
        // The first bar is white, the second yellow (no blue), at mid height.
        uint8_t pixels[4 * 2] = {0};
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef context =
            CGBitmapContextCreate(pixels, 2, 1, 8, 8, space, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
        CGContextDrawImage(context, CGRectMake(-252, -1512, 4032, 3024), picture);  // x 252 and 756 to 0 and 1
        CGContextRelease(context);
        CGColorSpaceRelease(space);
        EXPECT(pixels[0] > 200 && pixels[1] > 200 && pixels[2] > 200);
        CGImageRelease(picture);
    }
    if (source != NULL) CFRelease(source);
    table->pop(table->context, handle);
    for (int n = 0; n < 2; n++) {
        EXPECT(next_frame(handle, &capture) == 0 && capture.frame.number == 1);
        EXPECT((capture.frame.states & APKRT_CAMERA_STATE_FOCUSING) != 0);  // the trigger's 3 frames
        table->pop(table->context, handle);
    }
    EXPECT(next_frame(handle, &capture) == 0 && (capture.frame.states & APKRT_CAMERA_STATE_FOCUSED) != 0);
    table->pop(table->context, handle);
    // The waiting tokens: one discarded, then a flush ends the rest, whose render then finds none.
    table->discard(table->context, handle, tokens[0]);
    EXPECT(table->render_window(table->context, handle, tokens[0], 1, 0, 0) == -linux_einval);
    EXPECT(table->flush(table->context, handle) == 0);
    EXPECT(table->render_window(table->context, handle, tokens[1], 1, 0, 0) == -linux_einval);
    table->stop_repeating(table->context, handle);
    table->close(table->context, handle);
    EXPECT(table->open(table->context, 0, &other) == 0);  // free again after the close
    table->close(table->context, other);
}

/* As many single captures as may wait, beside a repeating one: each has its frame, in their order, however late the
   guest takes them; one more is refused until the first has its frame. */
static void burst_whole(void) {
    uint64_t handle = 0;
    EXPECT(table->open(table->context, 0, &handle) == 0);
    const struct apkrt_camera_stream stream = {APKRT_CAMERA_FORMAT_YUV_420_888, 640, 480, 0};
    EXPECT(table->configure(table->context, handle, &stream, 1) == 0);
    const struct apkrt_camera_controls c = controls();
    EXPECT(table->request(table->context, handle, &c, 1, 1, APKRT_CAMERA_REPEATING) == 0);
    struct apkrt_camera_capture capture;
    EXPECT(next_frame(handle, &capture) == 0 && capture.frame.number == 1);
    table->pop(table->context, handle);
    for (uint64_t n = 0; n < APKRT_CAMERA_MAX_WAITING; n++) {
        EXPECT(table->request(table->context, handle, &c, 2 + n, 1, 0) == 0);
    }
    EXPECT(table->request(table->context, handle, &c, 99, 1, 0) == -linux_eagain);
    for (uint64_t n = 0; n < APKRT_CAMERA_MAX_WAITING; n++) {
        usleep(40000);  // a repeating frame is due meanwhile
        EXPECT(next_frame(handle, &capture) == 0 && capture.frame.number == 2 + n && capture.frame.streams == 1);
        table->pop(table->context, handle);
        table->discard(table->context, handle, capture.frame.tokens[0]);
    }
    EXPECT(next_frame(handle, &capture) == 0 && capture.frame.number == 1);
    table->close(table->context, handle);
}

/* Single captures come one per frame duration, as a sensor gives them, not all at once. */
static void singles_at_the_frame_rate(void) {
    uint64_t handle = 0;
    EXPECT(table->open(table->context, 0, &handle) == 0);
    const struct apkrt_camera_stream stream = {APKRT_CAMERA_FORMAT_YUV_420_888, 640, 480, 0};
    EXPECT(table->configure(table->context, handle, &stream, 1) == 0);
    const struct apkrt_camera_controls c = controls();  // 30 fps
    for (uint64_t n = 1; n <= 3; n++) EXPECT(table->request(table->context, handle, &c, n, 1, 0) == 0);
    int64_t last = 0;
    for (uint64_t n = 1; n <= 3; n++) {
        struct apkrt_camera_capture capture;
        EXPECT(next_frame(handle, &capture) == 0 && capture.frame.number == n);
        EXPECT(n == 1 || capture.frame.timestamp_ns - last >= 30000000);
        last = capture.frame.timestamp_ns;
        table->pop(table->context, handle);
        table->discard(table->context, handle, capture.frame.tokens[0]);
    }
    table->close(table->context, handle);
}

/* A JPEG of width x height, blue in its top and bottom tenths and red between them, with EXIF orientation 6. */
static NSData *banded(size_t width, size_t height) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(NULL, width, height, 8, 0, space, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(space);
    CGContextSetRGBFillColor(context, 0, 0, 1, 1);
    CGContextFillRect(context, CGRectMake(0, 0, (CGFloat)width, (CGFloat)height));
    CGContextSetRGBFillColor(context, 1, 0, 0, 1);
    CGContextFillRect(context, CGRectMake(0, (CGFloat)height / 10, (CGFloat)width, (CGFloat)height * 4 / 5));
    CGImageRef picture = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    NSMutableData *bytes = [NSMutableData data];
    CGImageDestinationRef destination =
        CGImageDestinationCreateWithData((__bridge CFMutableDataRef)bytes, CFSTR("public.jpeg"), 1, NULL);
    NSDictionary *options = @{
        (id)kCGImagePropertyOrientation : @6,
        (id)kCGImagePropertyExifDictionary : @{(id)kCGImagePropertyExifFNumber : @1.75},
    };
    CGImageDestinationAddImage(destination, picture, (__bridge CFDictionaryRef)options);
    EXPECT(CGImageDestinationFinalize(destination));
    CFRelease(destination);
    CGImageRelease(picture);
    return bytes;
}

/* The JPEG's size, EXIF orientation and f-number as expected, and red in its corners: the blue bands cut away. */
static void expect_fitted(NSData *jpeg, size_t width, size_t height) {
    EXPECT(jpeg != nil);
    if (jpeg == nil) return;
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
    CGImageRef picture = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    EXPECT(CGImageGetWidth(picture) == width && CGImageGetHeight(picture) == height);
    EXPECT([properties[(id)kCGImagePropertyOrientation] intValue] == 6);
    NSDictionary *exif = properties[(id)kCGImagePropertyExifDictionary];
    EXPECT(fabs([exif[(id)kCGImagePropertyExifFNumber] doubleValue] - 1.75) < 0.01);
    EXPECT([exif[(id)kCGImagePropertyExifPixelXDimension] unsignedLongValue] == width);
    uint8_t *pixels = calloc(width * height, 4);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(pixels, width, height, 8, width * 4, space, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
    CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)width, (CGFloat)height), picture);
    const size_t corners[2] = {0, (width * height - 1) * 4};
    for (int n = 0; n < 2; n++) EXPECT(pixels[corners[n]] > 200 && pixels[corners[n] + 2] < 60);
    CGContextRelease(context);
    CGColorSpaceRelease(space);
    free(pixels);
    CGImageRelease(picture);
    CFRelease(source);
}

/* The iPhone's 4:3 photo as the 16:9 JPEG a stream asks for: cut above and below, scaled, its metadata kept. */
static void photo_fitted(void) {
    NSData *photo = banded(1920, 1440);
    expect_fitted(minato_camera_fit_jpeg(photo, 1280, 720, 0.9), 1280, 720);
    EXPECT(minato_camera_fit_jpeg(photo, 1920, 1440, 0.5) == photo);
    EXPECT(minato_camera_fit_jpeg(photo, 1440, 1920, 0.5) == photo);
    expect_fitted(minato_camera_fit_jpeg(banded(1440, 1080), 640, 360, 0.9), 640, 360);
    EXPECT(minato_camera_fit_jpeg([@"no picture" dataUsingEncoding:NSUTF8StringEncoding], 640, 480, 0.9) == nil);
}

int main(void) {
    @autoreleasepool {
        table = minato_graphics_camera_model();
        facts_of_both();
        captures_in_order();
        burst_whole();
        singles_at_the_frame_rate();
        photo_fitted();
        EXPECT(minato_graphics_set_camera_model() == 0);
    }
    if (failures == 0) printf("graphics.camera_model: ok\n");
    return failures == 0 ? 0 : 1;
}
