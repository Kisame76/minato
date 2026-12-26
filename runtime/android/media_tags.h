// The tags of a media file (title, artist, a cover...) for MediaMetadataRetriever, as Android 15's extractors put them
// into their file metadata [verified at android-15.0.0_r1: MPEG4Extractor.cpp's parseITunesMetaData, parse3GPPMetaData
// and its mvhd, covr and location cases, MetaDataUtils.cpp's parseVorbisComment and extractAlbumArt; the answers
// checked against the emulator by media-retriever-test]. An MP3 file's are id3.h's, a FLAC file's flac_reader.h's.
// The input is the app's file and untrusted: every size is checked against the box, packet or block that holds it, a
// text is at most kMaxText bytes and a picture at most kMaxPicture, a larger one is left out, and every text comes out
// as valid UTF-8 without a NUL. A file's tags are read within budgets for the whole file, not for each box:
//   bytes read from the source   none: the movie box (at most mp4's kMaxMovieBytes, 64 MiB) and the comment packet
//                                (at most the Ogg reader's kMaxPacket, 16 MiB) are the extractor's, already in memory.
//                                An MP3 file's ID3 tag (at most id3's kMaxTagBytes, 3 MiB) and a FLAC file's comment
//                                and picture blocks (at most 16 MiB each) are read once each, by their readers
//   depth                        fixed: moov, udta, meta, ilst, an item and its data box; no recursion
//   boxes, comments and FLAC     kMaxItems (65536) for the whole file, whatever holds them
//   blocks visited
//   bytes copied or decoded      kMaxWork (40 MiB) for the whole file: each text, picture and Base64 picture counts,
//                                also when a later one replaces it; one picture at its cap (16 MiB, 21.4 MiB in
//                                Base64) and every text at its cap still fit
// Past a budget nothing more is read; what was read stays (a named departure: Android has no such budgets, and no
// file made by a recorder or tagger reaches them).
// Bionic's C library alone, as the rest of runtime/android.
// Named limits: a text that is not UTF-8 is taken as Latin-1, where Android's CharacterEncodingDetector guesses among
// more encodings; ID32 boxes and the "mdta" keys of a movie's own meta box are not read.
#ifndef MINATO_MEDIA_TAGS_H
#define MINATO_MEDIA_TAGS_H

#include <stddef.h>
#include <stdint.h>

#include "APKRuntime/media_extractor.h"

namespace minato::tags {

using Key = minato_media_tag;
constexpr Key kTitle = MINATO_MEDIA_TAG_TITLE, kArtist = MINATO_MEDIA_TAG_ARTIST, kAlbum = MINATO_MEDIA_TAG_ALBUM,
              kAlbumArtist = MINATO_MEDIA_TAG_ALBUM_ARTIST, kAuthor = MINATO_MEDIA_TAG_AUTHOR,
              kComposer = MINATO_MEDIA_TAG_COMPOSER, kWriter = MINATO_MEDIA_TAG_WRITER,
              kGenre = MINATO_MEDIA_TAG_GENRE, kYear = MINATO_MEDIA_TAG_YEAR, kDate = MINATO_MEDIA_TAG_DATE,
              kTrackNumber = MINATO_MEDIA_TAG_TRACK_NUMBER, kDiscNumber = MINATO_MEDIA_TAG_DISC_NUMBER,
              kCompilation = MINATO_MEDIA_TAG_COMPILATION, kLocation = MINATO_MEDIA_TAG_LOCATION,
              kPicture = MINATO_MEDIA_TAG_PICTURE;
constexpr int kKeyCount = MINATO_MEDIA_TAG_COUNT;

constexpr size_t kMaxText = 1u << 16;
constexpr size_t kMaxPicture = 16u << 20;
constexpr size_t kMaxItems = 1u << 16;
constexpr size_t kMaxWork = 40u << 20;

// A file's tags: each value is owned, a text ends with a NUL that `size` does not count.
struct Tags {
    struct Value {
        uint8_t* data = nullptr;
        size_t size = 0;
    };

    Tags() = default;
    Tags(const Tags&) = delete;
    Tags& operator=(const Tags&) = delete;
    ~Tags() { clear(); }

    void clear();
    // One more box or comment within kMaxItems, else false.
    bool take_item();
    // `size` more bytes copied or decoded within kMaxWork, else false.
    bool charge(size_t size);
    bool has(Key key) const { return values[key].data != nullptr; }
    // Replaces `key`'s value. A text ends at its first NUL and becomes UTF-8. False, with the value as it was, for one
    // over its cap or without memory.
    bool set_text(Key key, const void* data, size_t size);
    // As set_text, for UTF-16 of little or big endian, a lone surrogate as U+FFFD.
    void set_utf16(Key key, const uint8_t* data, size_t size, bool little);
    bool set_picture(const void* data, size_t size);

    Value values[kKeyCount];
    // What the budgets have spent: zero in a new Tags, also in zeroed memory, as libmediandk's extractor has it.
    size_t items = 0;
    size_t work = 0;
};

// The tags of a movie box's body: mvhd's creation time as the date, udta's ISO 6709 location and 3GPP boxes, and the
// iTunes items of udta/meta/ilst, of which the first of a kind counts, but the last cover (covr: its box's bytes after
// the first 16, as MPEG4Extractor's covr case reads it; one over a cap leaves the earlier cover). Boxes past a
// malformed one are left out; a box of size 0 is skipped by its 4 size bytes, as parseChunk skips one below the top.
void read_movie(const uint8_t* movie, size_t size, Tags* out);

// The comments of an Ogg Vorbis or Opus file or a FLAC file, from their vendor string on, of which the last of a kind
// counts, and METADATA_BLOCK_PICTURE's front cover.
void read_comments(const uint8_t* data, size_t size, Tags* out);

// The picture of a FLAC PICTURE block's body; with `cover_only` when it is a front cover and no link, as
// METADATA_BLOCK_PICTURE's is taken, where a FLAC file's own block gives any picture.
void read_flac_picture(const uint8_t* data, size_t size, bool cover_only, Tags* out);

}  // namespace minato::tags

#endif  // MINATO_MEDIA_TAGS_H
