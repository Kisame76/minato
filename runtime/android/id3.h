// ID3 tags (version 1, 2.2, 2.3 and 2.4) of an MP3 file, for its file metadata and its encoder's delay, read as
// Android 15's ID3 reads them [verified at android-15.0.0_r1: ID3.cpp and MP3Extractor.cpp's getMetaData and its
// iTunSMPB comment]:
// - The version 2 tag at the source's start: unsynchronization undone (per frame for 2.4, whose frames' sizes may be
//   plain numbers as iTunes wrote them), an extended header skipped, compressed and encrypted frames left out. A tag
//   with flags its version does not define, of a size past 3 MiB or past the source's end is none.
// - Without one, a version 1 tag in the last 128 bytes, where the caller wants it and the source's size is known.
// The input is the app's file and untrusted: every size is checked against the tag that holds it. Bionic's C library
// alone, as the rest of runtime/android.
#ifndef MINATO_ID3_H
#define MINATO_ID3_H

#include <stddef.h>
#include <stdint.h>

#include "media_tags.h"
#include "mp4_extractor.h"

namespace minato::id3 {

constexpr size_t kMaxTagBytes = 3u << 20;  // ID3's kMaxMetadataSize
constexpr size_t kHeaderBytes = 10;

// The bytes of the version 2 tag whose first 10 bytes are `header`, these included, or 0 where it starts no tag. The
// size's high bits are ignored, as MP3Extractor and FLACExtractor skip a tag.
uint64_t skip_size(const uint8_t header[kHeaderBytes]);

// `*start` moves past the version 2 tags there, to the first 10 bytes that start none, which `header` gets. False where
// there are no 10 bytes and for more than kMaxTagsSkipped tags (a named departure: Android skips on).
constexpr int kMaxTagsSkipped = 1024;
bool skip_tags(const mp4::Source& source, uint64_t* start, uint8_t header[kHeaderBytes]);

// The tags of an MP3 file into `out`: titles and names, year, numbers and the first picture, of whatever type.
void read_tags(const mp4::Source& source, bool sized, tags::Tags* out);

// The encoder's delay and padding in frames from iTunes's comment iTunSMPB of the version 2 tag, or false.
bool read_gapless(const mp4::Source& source, int32_t* delay, int32_t* padding);

}  // namespace minato::id3

#endif  // MINATO_ID3_H
