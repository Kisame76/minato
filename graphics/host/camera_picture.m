/* A photo as a JPEG of another size (camera_picture.h), by CoreGraphics and ImageIO. */
#import "camera_picture.h"

#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <math.h>

/* `picture` cut to width x height's aspect about its center and scaled to them, in its own color space where a bitmap
   can have it. */
static CGImageRef create_fitted(CGImageRef picture, size_t width, size_t height) {
    const CGBitmapInfo info = (CGBitmapInfo)kCGImageAlphaNoneSkipLast;
    CGContextRef context = NULL;
    CGColorSpaceRef space = CGImageGetColorSpace(picture);
    if (space != NULL && CGColorSpaceGetModel(space) == kCGColorSpaceModelRGB && CGColorSpaceSupportsOutput(space)) {
        context = CGBitmapContextCreate(NULL, width, height, 8, 0, space, info);
    }
    if (context == NULL) {
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        context = CGBitmapContextCreate(NULL, width, height, 8, 0, srgb, info);
        CGColorSpaceRelease(srgb);
    }
    if (context == NULL) return NULL;
    const CGFloat from_width = (CGFloat)CGImageGetWidth(picture), from_height = (CGFloat)CGImageGetHeight(picture);
    const CGFloat scale = fmax((CGFloat)width / from_width, (CGFloat)height / from_height);
    const CGFloat drawn_width = from_width * scale, drawn_height = from_height * scale;
    CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
    CGContextDrawImage(context,
                       CGRectMake(((CGFloat)width - drawn_width) / 2, ((CGFloat)height - drawn_height) / 2, drawn_width,
                                  drawn_height),
                       picture);
    CGImageRef fitted = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return fitted;
}

/* The source's metadata for a picture of the new size, at `quality`. */
static NSDictionary *options_for(CGImageSourceRef source, size_t width, size_t height, double quality) {
    NSDictionary *had = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    NSMutableDictionary *options = had != nil ? [had mutableCopy] : [NSMutableDictionary dictionary];
    [options removeObjectForKey:(id)kCGImagePropertyPixelWidth];
    [options removeObjectForKey:(id)kCGImagePropertyPixelHeight];
    NSDictionary *exif = options[(id)kCGImagePropertyExifDictionary];
    if (exif != nil) {
        NSMutableDictionary *sized = [exif mutableCopy];
        sized[(id)kCGImagePropertyExifPixelXDimension] = @(width);
        sized[(id)kCGImagePropertyExifPixelYDimension] = @(height);
        options[(id)kCGImagePropertyExifDictionary] = sized;
    }
    options[(id)kCGImageDestinationLossyCompressionQuality] = @(quality);
    return options;
}

NSData *minato_camera_fit_jpeg(NSData *jpeg, int32_t width, int32_t height, double quality) {
    if (jpeg.length == 0 || width <= 0 || height <= 0) return nil;
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
    if (source == NULL) return nil;
    NSData *fitted = nil;
    CGImageRef picture = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    if (picture != NULL) {
        size_t w = (size_t)width, h = (size_t)height;
        if ((CGImageGetWidth(picture) > CGImageGetHeight(picture)) != (w > h)) w = (size_t)height, h = (size_t)width;
        if (CGImageGetWidth(picture) == w && CGImageGetHeight(picture) == h) {
            fitted = jpeg;
        } else {
            CGImageRef scaled = create_fitted(picture, w, h);
            NSMutableData *bytes = [NSMutableData data];
            CGImageDestinationRef destination =
                CGImageDestinationCreateWithData((__bridge CFMutableDataRef)bytes, CFSTR("public.jpeg"), 1, NULL);
            if (scaled != NULL && destination != NULL) {
                CGImageDestinationAddImage(destination, scaled,
                                           (__bridge CFDictionaryRef)options_for(source, w, h, quality));
                if (CGImageDestinationFinalize(destination)) fitted = bytes;
            }
            if (destination != NULL) CFRelease(destination);
            CGImageRelease(scaled);
        }
        CGImageRelease(picture);
    }
    CFRelease(source);
    return fitted;
}
