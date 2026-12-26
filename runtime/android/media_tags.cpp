// See media_tags.h.
#include "media_tags.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

namespace minato::tags {

namespace {

constexpr uint32_t type_of(const char (&name)[5]) {
    uint32_t type = 0;
    for (int i = 0; i < 4; i++) type = type << 8 | static_cast<uint8_t>(name[i]);
    return type;
}

uint16_t be16(const uint8_t* at) { return static_cast<uint16_t>(at[0] << 8 | at[1]); }

uint32_t be32(const uint8_t* at) {
    return static_cast<uint32_t>(at[0]) << 24 | static_cast<uint32_t>(at[1]) << 16 |
           static_cast<uint32_t>(at[2]) << 8 | at[3];
}

uint64_t be64(const uint8_t* at) { return static_cast<uint64_t>(be32(at)) << 32 | be32(at + 4); }

uint32_t le32(const uint8_t* at) {
    return static_cast<uint32_t>(at[3]) << 24 | static_cast<uint32_t>(at[2]) << 16 |
           static_cast<uint32_t>(at[1]) << 8 | at[0];
}

// Bytes of the file that are still to be read.
struct View {
    const uint8_t* at;
    size_t size;

    void skip(size_t count) {
        at += count;
        size -= count;
    }
};

// The next box of `in`, which moves past it: false at the end and for a box that does not fit. Every box here is
// below the file's top level, where parseChunk skips the 4 bytes of a size 0 and reads the next box from there.
bool next_box(View* in, uint32_t* type, View* body) {
    while (in->size >= 4 && be32(in->at) == 0) in->skip(4);
    if (in->size < 8) return false;
    uint64_t size = be32(in->at);
    size_t header = 8;
    *type = be32(in->at + 4);
    if (size == 1) {
        if (in->size < 16) return false;
        size = be64(in->at + 8);
        header = 16;
    }
    if (size < header || size > in->size) return false;
    *body = View{in->at + header, static_cast<size_t>(size) - header};
    in->skip(static_cast<size_t>(size));
    return true;
}

// The length of the UTF-8 sequence at `at`, at most `size` bytes: 0 for a malformed one (overlong, a surrogate, past
// U+10FFFF or cut).
size_t sequence(const uint8_t* at, size_t size) {
    const uint8_t first = at[0];
    if (first < 0x80) return 1;
    const size_t length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : 2;
    if (first < 0xC2 || first > 0xF4 || size < length) return 0;
    for (size_t i = 1; i < length; i++) {
        if ((at[i] & 0xC0) != 0x80) return 0;
    }
    if ((first == 0xE0 && at[1] < 0xA0) || (first == 0xED && at[1] > 0x9F) || (first == 0xF0 && at[1] < 0x90) ||
        (first == 0xF4 && at[1] > 0x8F)) {
        return 0;
    }
    return length;
}

bool is_utf8(const uint8_t* data, size_t size) {
    for (size_t at = 0; at < size;) {
        const size_t length = sequence(data + at, size - at);
        if (length == 0) return false;
        at += length;
    }
    return true;
}

// Appends a code point as UTF-8 and answers its length.
size_t put(uint8_t* out, uint32_t point) {
    if (point < 0x80) {
        out[0] = static_cast<uint8_t>(point);
        return 1;
    }
    if (point < 0x800) {
        out[0] = static_cast<uint8_t>(0xC0 | point >> 6);
        out[1] = static_cast<uint8_t>(0x80 | (point & 0x3F));
        return 2;
    }
    if (point < 0x10000) {
        out[0] = static_cast<uint8_t>(0xE0 | point >> 12);
        out[1] = static_cast<uint8_t>(0x80 | (point >> 6 & 0x3F));
        out[2] = static_cast<uint8_t>(0x80 | (point & 0x3F));
        return 3;
    }
    out[0] = static_cast<uint8_t>(0xF0 | point >> 18);
    out[1] = static_cast<uint8_t>(0x80 | (point >> 12 & 0x3F));
    out[2] = static_cast<uint8_t>(0x80 | (point >> 6 & 0x3F));
    out[3] = static_cast<uint8_t>(0x80 | (point & 0x3F));
    return 4;
}

void set_number(Tags* out, Key key, unsigned number) {
    char text[16];
    snprintf(text, sizeof text, "%u", number);
    out->set_text(key, text, strlen(text));
}

// UTF-16 text (`little` or big endian) as a value, a lone surrogate as U+FFFD.
void set_utf16(Tags* out, Key key, const uint8_t* data, size_t size, bool little) {
    const size_t units = size / 2;
    if (units > kMaxText / 3) return;
    auto* text = static_cast<uint8_t*>(malloc(units * 3 + 1));
    if (text == nullptr) return;
    size_t length = 0;
    auto unit = [&](size_t index) -> uint32_t {
        const uint8_t* at = data + index * 2;
        return little ? static_cast<uint32_t>(at[1] << 8 | at[0]) : be16(at);
    };
    for (size_t i = 0; i < units; i++) {
        uint32_t point = unit(i);
        if (point == 0) break;
        if (point >= 0xD800 && point < 0xE000) {
            const uint32_t low = i + 1 < units ? unit(i + 1) : 0;
            if (point < 0xDC00 && low >= 0xDC00 && low < 0xE000) {
                point = 0x10000 + ((point - 0xD800) << 10) + (low - 0xDC00);
                i++;
            } else {
                point = 0xFFFD;
            }
        }
        length += put(text + length, point);
    }
    out->set_text(key, text, length);
    free(text);
}

// mvhd's creation time, seconds since 1904, as MPEG4Extractor's convertTimeToDate writes it.
void read_mvhd(View body, Tags* out) {
    if (body.size < 32 || body.at[0] > 1) return;
    const uint64_t created = body.at[0] == 1 ? be64(body.at + 4) : be32(body.at + 4);
    const int64_t epoch = static_cast<int64_t>((66 * 365 + 17) * 24) * 3600;
    const auto seconds = static_cast<int64_t>(created);
    if (seconds < INT64_MIN + epoch) return;
    const time_t unix_time = static_cast<time_t>(seconds - epoch);
    struct tm parts;
    char text[32];
    if (gmtime_r(&unix_time, &parts) == nullptr) return;
    const size_t length = strftime(text, sizeof text, "%Y%m%dT%H%M%S.000Z", &parts);
    if (length > 0) out->set_text(kDate, text, length);
}

// \xA9xyz: a length, a language and an ISO 6709 location, whose missing last slash is added.
void read_location(View body, Tags* out) {
    if (body.size < 8) return;
    const size_t length = be16(body.at);
    if (length < 4 || length > body.size - 4) return;
    const size_t end = strnlen(reinterpret_cast<const char*>(body.at + 4), length);
    if (end < 4) return;
    auto* text = static_cast<char*>(malloc(end + 1));
    if (text == nullptr) return;
    memcpy(text, body.at + 4, end);
    text[end] = '/';
    out->set_text(kLocation, text, text[end - 1] == '/' ? end : end + 1);
    free(text);
}

// A 3GPP asset box: version and flags, a language, and UTF-8, or UTF-16 with a byte order mark. As
// parse3GPPMetaData, a UTF-16 text ends one unit before the box (where its terminator stands), and albm's track
// number byte counts in that box.
void read_3gpp(uint32_t type, View body, Tags* out) {
    if (type == type_of("yrrc")) {
        if (body.size >= 6 && be16(body.at + 4) < 10000) set_number(out, kYear, be16(body.at + 4));
        return;
    }
    const Key key = type == type_of("titl")   ? kTitle
                    : type == type_of("perf") ? kArtist
                    : type == type_of("gnre") ? kGenre
                                              : kAlbum;
    if (type == type_of("albm") && body.size >= 4 && body.at[body.size - 1] != 0) {
        set_number(out, kTrackNumber, body.at[body.size - 1]);
    }
    if (body.size < 6) return;
    const View text{body.at + 6, body.size - 6};
    if (text.size >= 4 && text.at[0] == 0xFE && text.at[1] == 0xFF) {
        set_utf16(out, key, text.at + 2, text.size - 4, false);
    } else if (text.size >= 4 && text.at[0] == 0xFF && text.at[1] == 0xFE) {
        set_utf16(out, key, text.at + 2, text.size - 4, true);
    } else {
        out->set_text(key, text.at, text.size);
    }
}

// The data box of the ilst item `item`: its type (flags), a locale and the value.
void read_item(uint32_t item, View data, Tags* out) {
    if (data.size < 8) return;
    const uint32_t flags = be32(data.at);
    const View value{data.at + 8, data.size - 8};
    if (item == type_of("cpil")) {
        // Its last byte, as MPEG4Extractor's, which takes a data box of 9 bytes with the type 21 alone.
        if (data.size == 9 && flags == 21) set_number(out, kCompilation, value.at[0]);
        return;
    }
    if (item == type_of("trkn") || item == type_of("disk")) {
        const bool track = item == type_of("trkn");
        if ((data.size != 16 && (track || data.size != 14)) || flags != 0) return;
        char text[16];
        snprintf(text, sizeof text, "%u/%u", be16(value.at + 2), be16(value.at + 4));
        out->set_text(track ? kTrackNumber : kDiscNumber, text, strlen(text));
        return;
    }
    Key key;
    if (item == type_of("\251nam")) {
        key = kTitle;
    } else if (item == type_of("\251ART")) {
        key = kArtist;
    } else if (item == type_of("aART")) {
        key = kAlbumArtist;
    } else if (item == type_of("\251alb")) {
        key = kAlbum;
    } else if (item == type_of("\251wrt")) {
        key = kComposer;
    } else if (item == type_of("\251day")) {
        key = kYear;
    } else if (item == type_of("\251gen") || item == type_of("gnre")) {
        key = kGenre;
    } else {
        return;
    }
    if (out->has(key)) return;
    if (key == kGenre && flags != 1) {
        // iTunes's genre codes are ID3's plus 1, 0 the unknown genre's 255; other types give none.
        if (flags == 0 && value.size > 0) {
            const unsigned code = value.at[value.size - 1];
            set_number(out, kGenre, code == 0 ? 255 : code - 1);
        }
    } else {
        out->set_text(key, value.at, value.size);
    }
}

void read_ilst(View list, Tags* out) {
    uint32_t item = 0, type = 0;
    View body, data;
    while (out->take_item() && next_box(&list, &item, &body)) {
        if (item == type_of("covr")) {
            // As MPEG4Extractor's covr: the box's bytes after the first 16 (its data box's header, type and locale),
            // whatever that data box names; a later cover takes the place of an earlier one, unless it is over a cap.
            // Named limits: a covr of 16 bytes or fewer, which ends Android's parse with ERROR_MALFORMED, is skipped,
            // and a covr outside ilst, which Android takes too, is not read.
            if (body.size > 16) out->set_picture(body.at + 16, body.size - 16);
            continue;
        }
        while (out->take_item() && next_box(&body, &type, &data)) {
            if (type == type_of("data")) read_item(item, data, out);
        }
    }
}

// udta's meta box: version and flags, then boxes. As MPEG4Extractor, a box whose version and flags are not 0 is
// skipped, QuickTime's form without them (hdlr first) too.
void read_meta(View meta, Tags* out) {
    if (meta.size < 4 || be32(meta.at) != 0) return;
    meta.skip(4);
    uint32_t type = 0;
    View body;
    while (out->take_item() && next_box(&meta, &type, &body)) {
        if (type == type_of("ilst")) read_ilst(body, out);
    }
}

void read_udta(View udta, Tags* out) {
    uint32_t type = 0;
    View body;
    while (out->take_item() && next_box(&udta, &type, &body)) {
        if (type == type_of("meta")) {
            read_meta(body, out);
        } else if (type == type_of("\251xyz")) {
            read_location(body, out);
        } else if (type == type_of("titl") || type == type_of("perf") || type == type_of("gnre") ||
                   type == type_of("albm") || type == type_of("yrrc")) {
            // Not auth: Android 15's retriever gives no value for it (its AVD, on a file with auth beside perf).
            read_3gpp(type, body, out);
        }
    }
}

// Base64 in place of decodeBase64 (foundation/base64.cpp): the bytes in `out`, or false for a length that is no
// multiple of 4 or another character.
bool decode_base64(const uint8_t* text, size_t size, uint8_t* out, size_t* length) {
    if (size % 4 != 0) return false;
    size_t padding = 0;
    if (size >= 1 && text[size - 1] == '=') padding = size >= 2 && text[size - 2] == '=' ? 2 : 1;
    *length = size / 4 * 3 - padding;
    uint32_t bits = 0;
    size_t at = 0;
    for (size_t i = 0; i < size; i++) {
        const uint8_t c = text[i];
        uint32_t value;
        if (c >= 'A' && c <= 'Z') {
            value = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            value = 26u + c - 'a';
        } else if (c >= '0' && c <= '9') {
            value = 52u + c - '0';
        } else if (c == '+' || c == '-') {
            value = 62;
        } else if (c == '/' || c == '_') {
            value = 63;
        } else if (c == '=' && i >= size - padding) {
            value = 0;
        } else {
            return false;
        }
        bits = bits << 6 | value;
        if (i % 4 == 3) {
            for (int shift = 16; shift >= 0 && at < *length; shift -= 8) {
                out[at++] = static_cast<uint8_t>(bits >> shift);
            }
            bits = 0;
        }
    }
    return true;
}

// METADATA_BLOCK_PICTURE's value: a FLAC PICTURE block's body in Base64.
void read_encoded_picture(const uint8_t* text, size_t size, Tags* out) {
    // A picture at its cap with the block's fields, a third larger in Base64.
    if (size > (kMaxPicture + (1u << 16)) / 3 * 4 || !out->charge(size)) return;
    auto* block = static_cast<uint8_t*>(malloc(size / 4 * 3 + 1));
    if (block == nullptr) return;
    size_t length = 0;
    if (decode_base64(text, size, block, &length)) read_flac_picture(block, length, out);
    free(block);
}

}  // namespace

void Tags::clear() {
    for (Value& value : values) {
        free(value.data);
        value = Value{};
    }
    items = 0;
    work = 0;
}

bool Tags::take_item() {
    if (items >= kMaxItems) return false;
    items++;
    return true;
}

bool Tags::charge(size_t size) {
    if (size > kMaxWork - work) return false;
    work += size;
    return true;
}

bool Tags::set_text(Key key, const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    const size_t length = size == 0 ? 0 : strnlen(reinterpret_cast<const char*>(bytes), size);
    if (length > kMaxText || !charge(length)) return false;
    const bool utf8 = is_utf8(bytes, length);
    auto* text = static_cast<uint8_t*>(malloc((utf8 ? length : length * 2) + 1));
    if (text == nullptr) return false;
    size_t at = 0;
    if (utf8) {
        if (length > 0) memcpy(text, bytes, length);
        at = length;
    } else {
        for (size_t i = 0; i < length; i++) at += put(text + at, bytes[i]);
    }
    text[at] = 0;
    free(values[key].data);
    values[key] = Value{text, at};
    return true;
}

bool Tags::set_picture(const void* data, size_t size) {
    if (size > kMaxPicture || !charge(size)) return false;
    auto* copy = static_cast<uint8_t*>(malloc(size + 1));
    if (copy == nullptr) return false;
    if (size > 0) memcpy(copy, data, size);
    free(values[kPicture].data);
    values[kPicture] = Value{copy, size};
    return true;
}

void read_movie(const uint8_t* movie, size_t size, Tags* out) {
    View rest{movie, size};
    uint32_t type = 0;
    View body;
    while (out->take_item() && next_box(&rest, &type, &body)) {
        if (type == type_of("mvhd")) {
            read_mvhd(body, out);
        } else if (type == type_of("udta")) {
            read_udta(body, out);
        }
    }
}

void read_comments(const uint8_t* data, size_t size, Tags* out) {
    static const struct {
        const char* name;
        Key key;
    } kNames[] = {
        {"TITLE", kTitle},          {"ARTIST", kArtist},           {"ALBUMARTIST", kAlbumArtist},
        {"ALBUM ARTIST", kAlbumArtist}, {"COMPILATION", kCompilation}, {"ALBUM", kAlbum},
        {"COMPOSER", kComposer},    {"GENRE", kGenre},             {"AUTHOR", kAuthor},
        {"TRACKNUMBER", kTrackNumber}, {"DISCNUMBER", kDiscNumber}, {"DATE", kDate},
        {"YEAR", kYear},            {"LYRICIST", kWriter},         {"METADATA_BLOCK_PICTURE", kPicture},
    };
    View rest{data, size};
    if (rest.size < 4 || le32(rest.at) > rest.size - 4) return;
    rest.skip(4 + size_t{le32(rest.at)});  // the vendor string
    if (rest.size < 4) return;
    const uint32_t count = le32(rest.at);
    rest.skip(4);
    for (uint32_t index = 0; index < count && rest.size >= 4 && out->take_item(); index++) {
        const uint32_t length = le32(rest.at);
        rest.skip(4);
        if (length > rest.size) return;
        const View comment{rest.at, length};
        rest.skip(length);
        for (const auto& known : kNames) {
            const size_t name = strlen(known.name);
            if (comment.size <= name || comment.at[name] != '=' ||
                strncasecmp(known.name, reinterpret_cast<const char*>(comment.at), name) != 0) {
                continue;
            }
            const View value{comment.at + name + 1, comment.size - name - 1};
            if (known.key == kPicture) {
                read_encoded_picture(value.at, value.size, out);
            } else {
                out->set_text(known.key, value.at, value.size);
            }
            break;
        }
    }
}

void read_flac_picture(const uint8_t* data, size_t size, Tags* out) {
    View rest{data, size};
    if (rest.size < 8 || be32(rest.at) != 3) return;  // the front cover
    const uint32_t type = be32(rest.at + 4);
    rest.skip(8);
    if (type > 127 || type > rest.size) return;
    if (type == 3 && memcmp(rest.at, "-->", 3) == 0) return;  // a link in place of the picture
    rest.skip(type);
    if (rest.size < 4 || be32(rest.at) > rest.size - 4) return;
    rest.skip(4 + size_t{be32(rest.at)});  // the description
    if (rest.size < 20) return;    // width, height, depth and colors, then the picture's length
    const uint32_t length = be32(rest.at + 16);
    rest.skip(20);
    if (length > rest.size) return;
    out->set_picture(rest.at, length);
}

}  // namespace minato::tags
