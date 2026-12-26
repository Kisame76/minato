/* tools/make-tagged-samples.sh's ISO BMFF files for media-retriever-test: Minato's own baseline.mp4
   (make_mp4_sample.m's H.264 frames and AAC sine), copied sample for sample by AVAssetReader and AVAssetWriter without
   re-encoding, with tags written by AVAssetWriter:
   - tagged.mp4: iTunes tags (moov/udta/meta/ilst: title, artist, album artist, album, composer, year, genre, track
     3 of 12, disc 1 of 2, compilation, the PNG given as cover art), a location (which AVAssetWriter writes as 3GPP's
     loci box, beside titl and perf), and the video track turned by 90 degrees (its tkhd matrix);
   - tagged.3gp: the 3GPP user data boxes (udta: titl, perf, auth, gnre, albm, yrrc), no turn.
   Usage: make-tagged-mp4 <baseline.mp4> <artwork.png> <output directory> */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>

static AVMutableMetadataItem *item(NSString *space, NSString *key, id value, NSString *type) {
    AVMutableMetadataItem *item = [AVMutableMetadataItem metadataItem];
    item.keySpace = space;
    item.key = key;
    item.value = value;
    if (type != nil) item.dataType = type;
    return item;
}

/* trkn's and disk's data: two bytes of zero, the number, the total, and for trkn two more bytes of zero. */
static NSData *pair(uint16_t number, uint16_t total, BOOL trailer) {
    const uint8_t bytes[8] = {
        0, 0, (uint8_t)(number >> 8), (uint8_t)number, (uint8_t)(total >> 8), (uint8_t)total, 0, 0};
    return [NSData dataWithBytes:bytes length:trailer ? 8 : 6];
}

static BOOL copy_with_tags(NSURL *source, NSURL *target, AVFileType type, NSArray<AVMetadataItem *> *tags,
                           BOOL turn) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:source options:nil];
    NSError *error = nil;
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    [[NSFileManager defaultManager] removeItemAtURL:target error:NULL];
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:target fileType:type error:&error];
    if (reader == nil || writer == nil) {
        fprintf(stderr, "make-tagged-mp4: %s\n", error.localizedDescription.UTF8String);
        return NO;
    }
    writer.metadata = tags;
    NSMutableArray *pairs = [NSMutableArray array];
    for (AVAssetTrack *track in asset.tracks) {
        AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                                                     outputSettings:nil];
        CMFormatDescriptionRef format = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
        AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:track.mediaType
                                                                       outputSettings:nil
                                                                     sourceFormatHint:format];
        input.expectsMediaDataInRealTime = NO;
        if (turn && [track.mediaType isEqualToString:AVMediaTypeVideo]) {
            input.transform = CGAffineTransformMakeRotation(M_PI_2);
        }
        if (![reader canAddOutput:output] || ![writer canAddInput:input]) return NO;
        [reader addOutput:output];
        [writer addInput:input];
        [pairs addObject:@[ output, input ]];
    }
    if (![reader startReading] || ![writer startWriting]) {
        fprintf(stderr, "make-tagged-mp4: %s\n",
                (writer.error ?: reader.error).localizedDescription.UTF8String);
        return NO;
    }
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (NSArray *pair in pairs) {
        AVAssetReaderTrackOutput *output = pair[0];
        AVAssetWriterInput *input = pair[1];
        for (;;) {
            CMSampleBufferRef sample = [output copyNextSampleBuffer];
            if (sample == NULL) break;
            while (!input.readyForMoreMediaData) [NSThread sleepForTimeInterval:0.01];
            const BOOL appended = [input appendSampleBuffer:sample];
            CFRelease(sample);
            if (!appended) return NO;
        }
        [input markAsFinished];
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{
      dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (writer.status != AVAssetWriterStatusCompleted) {
        fprintf(stderr, "make-tagged-mp4: %s\n", writer.error.localizedDescription.UTF8String);
        return NO;
    }
    return YES;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4) {
            fprintf(stderr, "usage: make-tagged-mp4 <baseline.mp4> <artwork.png> <output directory>\n");
            return 2;
        }
        NSURL *source = [NSURL fileURLWithPath:@(argv[1])];
        NSData *artwork = [NSData dataWithContentsOfFile:@(argv[2])];
        NSString *out = @(argv[3]);
        if (artwork == nil) return 1;
        NSString *const itunes = AVMetadataKeySpaceiTunes;
        NSArray *tags = @[
            item(itunes, AVMetadataiTunesMetadataKeySongName, @"Harbour Lights", nil),
            item(itunes, AVMetadataiTunesMetadataKeyArtist, @"Minato Test Band", nil),
            item(itunes, AVMetadataiTunesMetadataKeyAlbumArtist, @"Minato Album Artist", nil),
            item(itunes, AVMetadataiTunesMetadataKeyAlbum, @"Gate of the Water", nil),
            item(itunes, AVMetadataiTunesMetadataKeyComposer, @"Minato Composer", nil),
            item(itunes, AVMetadataiTunesMetadataKeyReleaseDate, @"2026", nil),
            item(itunes, AVMetadataiTunesMetadataKeyUserGenre, @"Ambient", nil),
            item(itunes, AVMetadataiTunesMetadataKeyTrackNumber, pair(3, 12, YES),
                 (__bridge NSString *)kCMMetadataBaseDataType_RawData),
            item(itunes, AVMetadataiTunesMetadataKeyDiscNumber, pair(1, 2, NO),
                 (__bridge NSString *)kCMMetadataBaseDataType_RawData),
            item(itunes, @"cpil", @1, (__bridge NSString *)kCMMetadataBaseDataType_SInt8),
            item(itunes, AVMetadataiTunesMetadataKeyCoverArt, artwork,
                 (__bridge NSString *)kCMMetadataBaseDataType_PNG),
            item(AVMetadataKeySpaceQuickTimeUserData, AVMetadataQuickTimeUserDataKeyLocationISO6709,
                 @"+35.4437+139.6380+004.000/", nil),
        ];
        if (!copy_with_tags(source, [NSURL fileURLWithPath:[out stringByAppendingPathComponent:@"tagged.mp4"]],
                            AVFileTypeMPEG4, tags, YES)) {
            return 1;
        }
        NSString *const iso = AVMetadataKeySpaceISOUserData;
        NSArray *tags3gp = @[
            item(iso, AVMetadata3GPUserDataKeyTitle, @"Harbour Lights 3GP", nil),
            item(iso, AVMetadata3GPUserDataKeyPerformer, @"Minato 3GP Performer", nil),
            item(iso, AVMetadata3GPUserDataKeyAuthor, @"Minato 3GP Author", nil),
            item(iso, AVMetadata3GPUserDataKeyGenre, @"Chiptune", nil),
            item(iso, AVMetadata3GPUserDataKeyAlbumAndTrack, @"Minato 3GP Album", nil),
            item(iso, AVMetadata3GPUserDataKeyRecordingYear, @2025, nil),
        ];
        if (!copy_with_tags(source, [NSURL fileURLWithPath:[out stringByAppendingPathComponent:@"tagged.3gp"]],
                            AVFileType3GPP, tags3gp, NO)) {
            return 1;
        }
    }
    return 0;
}
