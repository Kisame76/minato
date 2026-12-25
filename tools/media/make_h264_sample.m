/* make-h264-sample (ADR-0060 e2b): Minato's own H.264 test streams, made with VideoToolbox's encoder on the Mac, so
   that the emulator and Minato decode the same bytes and no third-party media is needed. 320 x 180 pixels (coded
   192 rows, so the decoder crops), 30 frames at 30 per second: a gradient with a white block that moves 8 pixels a
   frame and a block whose color changes each frame. Two streams:
   - baseline: Baseline profile, no reordering, a key frame at frames 0 and 15;
   - main: Main profile with frame reordering allowed (B-frames), key frames as above.
   Each is written as Annex B (<name>.h264: every access unit in decode order, the parameter sets before each key
   frame, 4-byte start codes) and an index (<name>.idx: one line per access unit, "<offset> <size> <pts in us>
   <1 for a key frame, else 0>"), which media-codec-test reads to queue one access unit per input buffer.
   With --bench (ADR-0060 e2c's iPhone measurement, media-bench-test): hd at 1920 x 1080 and uhd at 3840 x 2160, Main
   with reordering, 60 frames at 30 per second, the same picture, key frames every 15, at 8 and 20 Mbit/s.
   With --sizes (media-codec-adaptive-test, a stream that changes its size): small at 320 x 180 and large at 640 x 360,
   Main with reordering, 12 frames at 30 per second, the same picture, one key frame, at 400 and 800 kbit/s; each as
   H.264 (.h264) and as HEVC Main (.h265), with an index of its own (.idx, .idx5); and moved, large as H.264 with its
   SPS under ID 1.
   Usage: make-h264-sample [--bench | --sizes] <output directory> */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

static const int kRate = 30;
/* The stream's size and length: the test streams' by default, a bench stream's with --bench. */
static int stream_width = 320, stream_height = 180, stream_frames = 30;

/* The frame's pixels, BGRA: a gradient, a white 32 x 32 block at (8 x frame, 40), and a 48 x 48 block at (240, 100)
   whose color steps with the frame. */
static CVPixelBufferRef frame_pixels(int frame) {
    NSDictionary *attributes = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferRef pixels = NULL;
    if (CVPixelBufferCreate(NULL, stream_width, stream_height, kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef)attributes, &pixels) != kCVReturnSuccess) {
        return NULL;
    }
    CVPixelBufferLockBaseAddress(pixels, 0);
    uint8_t *base = CVPixelBufferGetBaseAddress(pixels);
    const size_t row = CVPixelBufferGetBytesPerRow(pixels);
    for (int y = 0; y < stream_height; y++) {
        for (int x = 0; x < stream_width; x++) {
            uint8_t *pixel = base + (size_t)y * row + (size_t)x * 4;
            int r = x * 255 / stream_width, g = y * 255 / stream_height, b = 128;
            if (x >= 8 * frame && x < 8 * frame + 32 && y >= 40 && y < 72) {
                r = g = b = 255;
            } else if (x >= 240 && x < 288 && y >= 100 && y < 148) {
                r = (frame * 37) % 256, g = (frame * 91) % 256, b = (255 - frame * 8) % 256;
            }
            pixel[0] = (uint8_t)b, pixel[1] = (uint8_t)g, pixel[2] = (uint8_t)r, pixel[3] = 255;
        }
    }
    CVPixelBufferUnlockBaseAddress(pixels, 0);
    return pixels;
}

@interface Stream : NSObject
@property NSMutableData *bytes;
@property NSMutableString *index;
@property OSStatus status;
@property BOOL hevc;
@property BOOL moved;  // the SPS under ID 1, which the PPS (still ID 0) names
@end
@implementation Stream
@end

static void append_start_code(NSMutableData *bytes) {
    static const uint8_t start[4] = {0, 0, 0, 1};
    [bytes appendBytes:start length:sizeof start];
}

/* One of the format's parameter sets, or their count. */
static void parameter_set(BOOL hevc, CMFormatDescriptionRef description, size_t index, const uint8_t **set,
                          size_t *size, size_t *count) {
    if (hevc) {
        CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(description, index, set, size, count, NULL);
    } else {
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex(description, index, set, size, count, NULL);
    }
}

/* An H.264 SPS or PPS of the encoder's (IDs 0) with the SPS's ID as 1: its Exp-Golomb code '1' written as '010', the
   bits after it moved, without and again with the emulation prevention bytes. */
static NSData *with_sps_id_one(const uint8_t *set, size_t size) {
    NSMutableData *plain = [NSMutableData data], *out = [NSMutableData data];
    for (size_t at = 0; at < size; at++) {
        if (at >= 2 && set[at] == 3 && set[at - 1] == 0 && set[at - 2] == 0) continue;
        [plain appendBytes:set + at length:1];
    }
    const uint8_t *in = plain.bytes;
    // The SPS's ID after its header, profile, constraints and level; the PPS's second code after its own ID's '1'.
    const size_t id = (in[0] & 31) == 7 ? 4 * 8 : 8 + 1;
    size_t end = plain.length * 8;
    while (end > 0 && ((in[(end - 1) / 8] >> (7 - (end - 1) % 8)) & 1) == 0) end--;  // after the stop bit
    NSMutableData *moved = [NSMutableData dataWithLength:(end + 2 + 7) / 8];
    uint8_t *bits = moved.mutableBytes;
    for (size_t at = 0; at < end; at++) {
        const size_t to = at < id ? at : at == id ? at + 1 : at + 2;
        if ((in[at / 8] >> (7 - at % 8)) & 1) bits[to / 8] |= (uint8_t)(1 << (7 - to % 8));
    }
    int zeros = 0;
    for (size_t at = 0; at < moved.length; at++) {
        static const uint8_t prevention = 3;
        if (zeros >= 2 && bits[at] <= 3) [out appendBytes:&prevention length:1], zeros = 0;
        [out appendBytes:bits + at length:1];
        zeros = bits[at] == 0 ? zeros + 1 : 0;
    }
    return out;
}

/* Appends one encoded frame as an Annex B access unit and its index line. */
static void encoded(void *context, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    (void)frame, (void)flags;
    Stream *stream = (__bridge Stream *)context;
    if (status != noErr || sample == NULL) {
        stream.status = status != noErr ? status : -1;
        return;
    }
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    const BOOL key = attachments == NULL || CFArrayGetCount(attachments) == 0 ||
                     !CFDictionaryContainsKey(CFArrayGetValueAtIndex(attachments, 0), kCMSampleAttachmentKey_NotSync);
    const NSUInteger offset = stream.bytes.length;
    if (key) {
        CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
        size_t count = 0;
        parameter_set(stream.hevc, description, 0, NULL, NULL, &count);
        for (size_t index = 0; index < count; index++) {
            const uint8_t *set = NULL;
            size_t size = 0;
            parameter_set(stream.hevc, description, index, &set, &size, NULL);
            append_start_code(stream.bytes);
            [stream.bytes appendData:stream.moved ? with_sps_id_one(set, size)
                                                  : [NSData dataWithBytes:set length:size]];
        }
    }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t length = 0;
    char *data = NULL;
    if (CMBlockBufferGetDataPointer(block, 0, NULL, &length, &data) != kCMBlockBufferNoErr) {
        stream.status = -2;
        return;
    }
    // The encoder's NAL units carry 4-byte big-endian lengths, which become start codes.
    for (size_t at = 0; at + 4 <= length;) {
        const uint32_t size = ((uint32_t)(uint8_t)data[at] << 24) | ((uint32_t)(uint8_t)data[at + 1] << 16) |
                              ((uint32_t)(uint8_t)data[at + 2] << 8) | (uint32_t)(uint8_t)data[at + 3];
        if (size > length - at - 4) {
            stream.status = -3;
            return;
        }
        append_start_code(stream.bytes);
        [stream.bytes appendBytes:data + at + 4 length:size];
        at += 4 + size;
    }
    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    [stream.index appendFormat:@"%lu %lu %lld %d\n", (unsigned long)offset,
                               (unsigned long)(stream.bytes.length - offset),
                               (long long)(CMTimeGetSeconds(pts) * 1000000.0 + 0.5), key ? 1 : 0];
}

static int make(NSString *directory, NSString *name, CFStringRef profile, BOOL reorder, int bit_rate, BOOL hevc) {
    Stream *stream = [Stream new];
    stream.hevc = hevc;
    stream.moved = [name isEqualToString:@"moved"];
    stream.bytes = [NSMutableData data];
    stream.index = [NSMutableString string];
    VTCompressionSessionRef session = NULL;
    OSStatus status = VTCompressionSessionCreate(NULL, stream_width, stream_height,
                                                 hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, NULL, NULL,
                                                 NULL, encoded, (__bridge void *)stream, &session);
    if (status != noErr) {
        fprintf(stderr, "make-h264-sample: no %s encoder (%d)\n", hevc ? "HEVC" : "H.264", (int)status);
        return 1;
    }
    VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, profile);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, reorder ? kCFBooleanTrue
                                                                                          : kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef) @15);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef) @(bit_rate));
    VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef) @(kRate));
    for (int frame = 0; frame < stream_frames && stream.status == noErr; frame++) {
        CVPixelBufferRef pixels = frame_pixels(frame);
        if (pixels == NULL) {
            stream.status = -4;
            break;
        }
        NSDictionary *properties = frame % 15 == 0 ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
        status = VTCompressionSessionEncodeFrame(session, pixels, CMTimeMake(frame, kRate), CMTimeMake(1, kRate),
                                                 (__bridge CFDictionaryRef)properties, NULL, NULL);
        CVPixelBufferRelease(pixels);
        if (status != noErr) {
            stream.status = status;
        }
    }
    VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    if (stream.status != noErr) {
        fprintf(stderr, "make-h264-sample: %s failed (%d)\n", name.UTF8String, (int)stream.status);
        return 1;
    }
    NSString *base = [directory stringByAppendingPathComponent:name];
    if (![stream.bytes writeToFile:[base stringByAppendingString:hevc ? @".h265" : @".h264"]
                       atomically:YES] ||
        ![stream.index writeToFile:[base stringByAppendingString:hevc ? @".idx5" : @".idx"] atomically:YES
                          encoding:NSUTF8StringEncoding
                             error:NULL]) {
        fprintf(stderr, "make-h264-sample: cannot write %s\n", base.UTF8String);
        return 1;
    }
    printf("%s: %lu bytes, %lu access units\n", name.UTF8String, (unsigned long)stream.bytes.length,
           (unsigned long)[stream.index componentsSeparatedByString:@"\n"].count - 1);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL bench = argc == 3 && strcmp(argv[1], "--bench") == 0;
        const BOOL sizes = argc == 3 && strcmp(argv[1], "--sizes") == 0;
        if (argc != 2 && !bench && !sizes) {
            fprintf(stderr, "Usage: make-h264-sample [--bench | --sizes] <output directory>\n");
            return 2;
        }
        NSString *directory = @(argv[argc - 1]);
        const CFStringRef main_profile = kVTProfileLevel_H264_Main_AutoLevel;
        if (sizes) {
            const CFStringRef hevc_main = kVTProfileLevel_HEVC_Main_AutoLevel;
            stream_frames = 12;
            if (make(directory, @"small", main_profile, YES, 400000, NO) ||
                make(directory, @"small", hevc_main, YES, 400000, YES)) {
                return 1;
            }
            stream_width = 640, stream_height = 360;
            return make(directory, @"large", main_profile, YES, 800000, NO) ||
                   make(directory, @"moved", main_profile, YES, 800000, NO) ||
                   make(directory, @"large", hevc_main, YES, 800000, YES);
        }
        if (!bench) {
            return make(directory, @"baseline", kVTProfileLevel_H264_Baseline_AutoLevel, NO, 400000, NO) ||
                   make(directory, @"main", main_profile, YES, 400000, NO);
        }
        stream_frames = 60;
        stream_width = 1920, stream_height = 1080;
        if (make(directory, @"hd", main_profile, YES, 8000000, NO)) return 1;
        stream_width = 3840, stream_height = 2160;
        return make(directory, @"uhd", main_profile, YES, 20000000, NO);
    }
}
