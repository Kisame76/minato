// See id3.h.
#include "id3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_format.h"

namespace minato::id3 {

namespace {

constexpr size_t kV1Bytes = 128;

uint32_t be32(const uint8_t* at) {
    return static_cast<uint32_t>(at[0]) << 24 | static_cast<uint32_t>(at[1]) << 16 |
           static_cast<uint32_t>(at[2]) << 8 | at[3];
}

// A size of four times seven bits, or false where a high bit is set.
bool syncsafe(const uint8_t* at, size_t* out) {
    if ((at[0] | at[1] | at[2] | at[3]) & 0x80) return false;
    *out = static_cast<size_t>(at[0]) << 21 | static_cast<size_t>(at[1]) << 14 | static_cast<size_t>(at[2]) << 7 |
           at[3];
    return true;
}

struct Tag {
    uint8_t* data = nullptr;
    size_t size = 0;
    size_t first = 0;  // the first frame's offset
    int version = 0;   // 1, or version 2's second number; 0 for no tag

    Tag() = default;
    Tag(const Tag&) = delete;
    Tag& operator=(const Tag&) = delete;
    ~Tag() { free(data); }
};

struct Frame {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

// Unsynchronization undone in `size` bytes: a 0 after an 0xff goes. The size that is left. A byte is only written at
// or before the one read last, so the byte before the next is still the tag's own.
size_t synchronize(uint8_t* data, size_t size) {
    size_t to = size == 0 ? 0 : 1;
    for (size_t from = 1; from < size; from++) {
        if (data[from - 1] == 0xff && data[from] == 0) continue;
        data[to++] = data[from];
    }
    return to;
}

// The frames of a version 2.4 tag rewritten in place without their data length indicators and unsynchronization, each
// with its size as a plain number. `plain` takes their sizes as plain numbers. False for a frame that does not fit.
bool settle_v24(Tag* tag, bool plain, bool all_unsynchronized) {
    size_t from = tag->first, to = tag->first;
    while (tag->size >= 10 && from <= tag->size - 10) {
        uint8_t header[10];
        memcpy(header, tag->data + from, sizeof header);
        if (be32(header) == 0) break;
        size_t size = 0;
        if (plain) {
            size = be32(header + 4);
        } else if (!syncsafe(header + 4, &size)) {
            return false;
        }
        if (size > tag->size - 10 - from) return false;
        const size_t next = from + 10 + size;
        const uint8_t flags = header[9];
        size_t skip = 0;
        if (flags & 1) {
            if (size < 4) return false;
            skip = 4;
        }
        size -= skip;
        memmove(tag->data + to + 10, tag->data + from + 10 + skip, size);
        if (all_unsynchronized || (flags & 2)) size = synchronize(tag->data + to + 10, size);
        memcpy(tag->data + to, header, 4);
        tag->data[to + 4] = static_cast<uint8_t>(size >> 24);
        tag->data[to + 5] = static_cast<uint8_t>(size >> 16);
        tag->data[to + 6] = static_cast<uint8_t>(size >> 8);
        tag->data[to + 7] = static_cast<uint8_t>(size);
        tag->data[to + 8] = header[8];
        tag->data[to + 9] = flags & 0xfc;
        to += 10 + size;
        from = next;
    }
    tag->size = to;
    return true;
}

// The offset of the first frame after an extended header, or false where that does not fit.
bool skip_extended(Tag* tag) {
    if (tag->size < 4) return false;
    if (tag->version == 4) {
        size_t size = 0;
        if (!syncsafe(tag->data, &size) || size < 6 || size > tag->size) return false;
        tag->first = size;
        return true;
    }
    const uint64_t size = static_cast<uint64_t>(be32(tag->data)) + 4;
    if (size > tag->size) return false;
    tag->first = static_cast<size_t>(size);
    if (size >= 10) {
        const uint32_t padding = be32(tag->data + 6);
        if (padding > tag->size - tag->first) return false;
        tag->size -= padding;
    }
    return true;
}

bool read_v2(const mp4::Source& source, Tag* tag) {
    uint8_t header[kHeaderBytes];
    if (source.read(source.context, 0, header, sizeof header) != static_cast<ssize_t>(sizeof header)) return false;
    if (memcmp(header, "ID3", 3) != 0 || header[4] == 0xff) return false;
    const uint8_t major = header[3], flags = header[5];
    // The bits a version does not define, and 2.2's compression.
    const uint8_t unknown = major == 2 ? 0x7f : major == 3 ? 0x1f : 0x0f;
    if (major < 2 || major > 4 || (flags & unknown) != 0) return false;
    size_t size = 0;
    if (!syncsafe(header + 6, &size) || size > kMaxTagBytes) return false;
    tag->data = static_cast<uint8_t*>(malloc(size + 1));
    if (tag->data == nullptr) return false;
    if (source.read(source.context, kHeaderBytes, tag->data, size) != static_cast<ssize_t>(size)) return false;
    tag->size = size;
    const bool unsynchronized = flags & 0x80;
    if (unsynchronized && major != 4) tag->size = synchronize(tag->data, tag->size);
    tag->version = major;
    if ((flags & 0x40) != 0 && !skip_extended(tag)) return false;
    if (major != 4) return true;
    auto* copy = static_cast<uint8_t*>(malloc(size + 1));
    if (copy == nullptr) return false;
    memcpy(copy, tag->data, size);
    bool settled = settle_v24(tag, false, unsynchronized);
    if (!settled) {
        memcpy(tag->data, copy, size);
        tag->size = size;
        settled = settle_v24(tag, true, unsynchronized);  // iTunes's plain sizes
    }
    free(copy);
    return settled;
}

bool read_v1(const mp4::Source& source, Tag* tag) {
    if (source.length < kV1Bytes) return false;
    tag->data = static_cast<uint8_t*>(malloc(kV1Bytes));
    if (tag->data == nullptr) return false;
    if (source.read(source.context, source.length - kV1Bytes, tag->data, kV1Bytes) !=
        static_cast<ssize_t>(kV1Bytes)) {
        return false;
    }
    if (memcmp(tag->data, "TAG", 3) != 0) return false;
    tag->size = kV1Bytes;
    tag->version = 1;
    return true;
}

// The tag into `tag`, or false.
bool read(const mp4::Source& source, bool with_v1, Tag* tag) {
    if (read_v2(source, tag)) return true;
    free(tag->data);
    tag->data = nullptr;
    tag->size = tag->first = 0;
    tag->version = 0;
    if (with_v1 && read_v1(source, tag)) return true;
    tag->version = 0;
    return false;
}

// The next frame named `id` of a version 2 tag from `*offset` on, which moves past it.
bool next_frame(const Tag& tag, const char* id, size_t* offset, Frame* frame) {
    const size_t name = tag.version == 2 ? 3 : 4, header = tag.version == 2 ? 6 : 10;
    if (strlen(id) != name) return false;
    while (tag.size >= header && *offset <= tag.size - header) {
        const uint8_t* at = tag.data + *offset;
        static const uint8_t kNone[4] = {0, 0, 0, 0};
        if (memcmp(at, kNone, name) == 0) return false;
        const size_t size = tag.version == 2 ? be32(at + 2) & 0xffffff : be32(at + 4);
        if (size == 0 || size > tag.size - *offset - header) return false;
        *offset += header + size;
        const uint8_t refused = tag.version == 3 ? 0xc0 : tag.version == 4 ? 0x0c : 0;  // compressed or encrypted
        if ((refused != 0 && (at[9] & refused) != 0) || memcmp(at, id, name) != 0) continue;
        *frame = Frame{at + header, size};
        return true;
    }
    return false;
}

bool find(const Tag& tag, const char* id, Frame* frame) {
    size_t offset = tag.first;
    return next_frame(tag, id, &offset, frame);
}

// A text frame: its encoding, then the text. A UTF-16 text with a byte order mark (encoding 1) whose units are all
// below 256 is one of 8-bit characters, whose encoding is guessed anew.
void read_text(const Frame& frame, tags::Key key, tags::Tags* out) {
    if (frame.size < 2) {
        out->set_text(key, "", 0);
        return;
    }
    const uint8_t encoding = frame.data[0];
    const uint8_t* text = frame.data + 1;
    size_t size = frame.size - 1;
    if (encoding == 0 || encoding == 3) {
        out->set_text(key, text, size);
        return;
    }
    if (encoding > 3) {
        out->set_text(key, "", 0);
        return;
    }
    bool little = encoding == 1;  // without a mark: the device's order
    size -= size % 2;
    if (encoding == 1 && size >= 2 && ((text[0] == 0xfe && text[1] == 0xff) || (text[0] == 0xff && text[1] == 0xfe))) {
        little = text[0] == 0xff;
        text += 2;
        size -= 2;
    }
    if (encoding == 1) {
        bool narrow = true;
        for (size_t at = 0; at < size && narrow; at += 2) narrow = text[at + (little ? 1 : 0)] == 0;
        if (narrow) {
            auto* bytes = static_cast<uint8_t*>(malloc(size / 2 + 1));
            if (bytes == nullptr) return;
            for (size_t at = 0; at < size; at += 2) bytes[at / 2] = text[at + (little ? 0 : 1)];
            out->set_text(key, bytes, size / 2);
            free(bytes);
            return;
        }
    }
    out->set_utf16(key, text, size, little);
}

// The bytes of the text at `data` and its end, of one byte or of two by its encoding; past `size` for one without end.
size_t text_size(const uint8_t* data, size_t size, uint8_t encoding) {
    if (encoding == 0 || encoding == 3) return strnlen(reinterpret_cast<const char*>(data), size) + 1;
    size_t at = 0;
    while (at + 1 < size && (data[at] != 0 || data[at + 1] != 0)) at += 2;
    return at + 2;
}

// The first APIC frame's picture, or for version 2.2 the first PIC frame's.
void read_picture(const Tag& tag, tags::Tags* out) {
    Frame frame;
    if (!find(tag, tag.version == 2 ? "PIC" : "APIC", &frame)) return;
    const uint8_t encoding = frame.data[0];
    size_t at = 1;
    if (tag.version == 2) {
        if (frame.size <= 5) return;
        const uint8_t* format = frame.data + 1;
        if (memcmp(format, "PNG", 3) != 0 && memcmp(format, "JPG", 3) != 0 && memcmp(format, "-->", 3) != 0) return;
        at = 5;  // the picture's type comes after its format
        const size_t text = text_size(frame.data + at, frame.size - at, encoding);
        if (text > frame.size - at) return;
        at += text;
    } else {
        const size_t mime = text_size(frame.data + at, frame.size - at, 0);
        if (mime > frame.size - at) return;
        at += mime + 1;  // and the picture's type
        if (at >= frame.size) return;
        const size_t text = text_size(frame.data + at, frame.size - at, encoding);
        if (text >= frame.size - at) return;
        at += text;
    }
    out->set_picture(frame.data + at, frame.size - at);
}

void read_v1_tags(const Tag& tag, tags::Tags* out) {
    out->set_text(tags::kTitle, tag.data + 3, 30);
    out->set_text(tags::kArtist, tag.data + 33, 30);
    out->set_text(tags::kAlbum, tag.data + 63, 30);
    out->set_text(tags::kYear, tag.data + 93, 4);
    char number[8];
    if (tag.data[125] == 0) {  // version 1.1
        snprintf(number, sizeof number, "%u", tag.data[126]);
        out->set_text(tags::kTrackNumber, number, strlen(number));
    }
    snprintf(number, sizeof number, "%u", tag.data[127]);
    out->set_text(tags::kGenre, number, strlen(number));
}

}  // namespace

uint64_t skip_size(const uint8_t header[kHeaderBytes]) {
    if (memcmp(header, "ID3", 3) != 0) return 0;
    return kHeaderBytes + (static_cast<uint64_t>(header[6] & 0x7f) << 21 |
                           static_cast<uint64_t>(header[7] & 0x7f) << 14 |
                           static_cast<uint64_t>(header[8] & 0x7f) << 7 | (header[9] & 0x7f));
}

bool skip_tags(const mp4::Source& source, uint64_t* start, uint8_t header[kHeaderBytes]) {
    for (int tags = 0; tags <= kMaxTagsSkipped; tags++) {
        if (!audio::read_all(source, *start, header, kHeaderBytes)) return false;
        const uint64_t tag = skip_size(header);
        if (tag == 0) return true;
        *start += tag;
    }
    return false;
}

void read_tags(const mp4::Source& source, bool sized, tags::Tags* out) {
    static const struct {
        tags::Key key;
        const char* names[2];
    } kFrames[] = {
        {tags::kAlbum, {"TALB", "TAL"}},      {tags::kArtist, {"TPE1", "TP1"}},
        {tags::kAlbumArtist, {"TPE2", "TP2"}}, {tags::kComposer, {"TCOM", "TCM"}},
        {tags::kGenre, {"TCON", "TCO"}},      {tags::kTitle, {"TIT2", "TT2"}},
        {tags::kYear, {"TYER", "TYE"}},       {tags::kAuthor, {"TEXT", "TXT"}},
        {tags::kTrackNumber, {"TRCK", "TRK"}}, {tags::kDiscNumber, {"TPOS", "TPA"}},
        {tags::kCompilation, {"TCMP", "TCP"}},
    };
    Tag tag;
    if (!read(source, sized, &tag)) return;
    if (tag.version == 1) {
        read_v1_tags(tag, out);
        return;
    }
    for (const auto& known : kFrames) {
        Frame frame;
        if (find(tag, known.names[tag.version == 2 ? 1 : 0], &frame)) read_text(frame, known.key, out);
    }
    read_picture(tag, out);
}

bool read_gapless(const mp4::Source& source, int32_t* delay, int32_t* padding) {
    Tag tag;
    if (!read(source, false, &tag)) return false;
    size_t offset = tag.first;
    Frame frame;
    while (next_frame(tag, tag.version == 2 ? "COM" : "COMM", &offset, &frame)) {
        // The encoding, a language of three characters, a description and its end, then the comment.
        static const char kName[] = "iTunSMPB";
        if (frame.size < 4 + sizeof kName || (frame.data[0] != 0 && frame.data[0] != 3) ||
            memcmp(frame.data + 4, kName, sizeof kName) != 0) {
            continue;
        }
        char text[64];
        size_t length = frame.size - 4 - sizeof kName;
        if (length > sizeof text - 1) length = sizeof text - 1;
        memcpy(text, frame.data + 4 + sizeof kName, length);
        text[length] = 0;
        unsigned values[2];
        if (sscanf(text, " %*x %x %x %*x", &values[0], &values[1]) != 2) return false;
        *delay = static_cast<int32_t>(values[0]);
        *padding = static_cast<int32_t>(values[1]);
        return true;
    }
    return false;
}

}  // namespace minato::id3
