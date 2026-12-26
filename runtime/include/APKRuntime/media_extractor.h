/* libmediandk's private functions for the framework's MediaMetadataRetriever natives, which run over libmediandk's
   AMediaExtractor (runtime/android/media_extractor.cpp) and reach these through dlsym, as the NDK's stub lacks them.
   Guest code; libmediandk.so exports them with the version APKRT_PRIVATE (runtime/android/stubgen.py). */
#ifndef APKRUNTIME_MEDIA_EXTRACTOR_H
#define APKRUNTIME_MEDIA_EXTRACTOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct AMediaExtractor;

/* A file's tags (media_tags.h). */
enum minato_media_tag {
    MINATO_MEDIA_TAG_TITLE,
    MINATO_MEDIA_TAG_ARTIST,
    MINATO_MEDIA_TAG_ALBUM,
    MINATO_MEDIA_TAG_ALBUM_ARTIST,
    MINATO_MEDIA_TAG_AUTHOR,
    MINATO_MEDIA_TAG_COMPOSER,
    MINATO_MEDIA_TAG_WRITER,
    MINATO_MEDIA_TAG_GENRE,
    MINATO_MEDIA_TAG_YEAR,
    MINATO_MEDIA_TAG_DATE,
    MINATO_MEDIA_TAG_TRACK_NUMBER,
    MINATO_MEDIA_TAG_DISC_NUMBER,
    MINATO_MEDIA_TAG_COMPILATION,
    MINATO_MEDIA_TAG_LOCATION,
    MINATO_MEDIA_TAG_PICTURE, /* the cover's bytes, as the file has them */
    MINATO_MEDIA_TAG_COUNT,
};

/* The value of the file's tag `tag`, which lives as long as the extractor: a text is UTF-8 and ends with a NUL that
   `size` does not count. 1, or 0 for a tag the file has not. */
int minato_AMediaExtractor_getTag(struct AMediaExtractor *extractor, int tag, const uint8_t **data, size_t *size);

/* The source's size in bytes, -1 for an unknown one. */
int64_t minato_AMediaExtractor_getSourceSize(struct AMediaExtractor *extractor);

#ifdef __cplusplus
}
#endif

#endif /* APKRUNTIME_MEDIA_EXTRACTOR_H */
