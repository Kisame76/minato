/* graphics/host's JPEG sizes (ADR-0073 decision 10): AVFoundation takes a photo only at the sizes its format lists,
   while an Android camera gives a JPEG at 1920 x 1080, 1280 x 720, 640 x 480 and 320 x 240 as well
   (SCALER_STREAM_CONFIGURATION_MAP's required sizes), so camera_avf.m makes those from a larger photo. */
#ifndef MINATO_GRAPHICS_CAMERA_PICTURE_H
#define MINATO_GRAPHICS_CAMERA_PICTURE_H

#import <Foundation/Foundation.h>

/* `jpeg` as a JPEG of width x height: its picture cut to their aspect about its center and scaled, at `quality` (0 to
   1), its metadata kept (the EXIF orientation among them, which is not applied to the pixels). `jpeg` itself when its
   picture has that size already, nil when it is no picture or cannot be written. A picture that is upright where the
   size lies (or the other way round) gets the size turned by 90 degrees. */
NSData *minato_camera_fit_jpeg(NSData *jpeg, int32_t width, int32_t height, double quality);

#endif
