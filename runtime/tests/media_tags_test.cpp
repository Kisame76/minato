// The tag reader of runtime/android/media_tags.cpp on the host: the values of whole tags, and that a cut or changed
// one never reads past its bytes (with ASan, each input in a block of its own size).
#include "media_tags.h"

#include "check.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace minato::tags;
using Bytes = std::string;

static Bytes be32(uint32_t value) {
    Bytes out;
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>(value >> shift);
    return out;
}

static Bytes le32(uint32_t value) {
    Bytes out;
    for (int shift = 0; shift < 32; shift += 8) out += static_cast<char>(value >> shift);
    return out;
}

static Bytes box(const Bytes &type, const Bytes &body) {
    return be32(static_cast<uint32_t>(body.size() + 8)) + type + body;
}

static Bytes item(const Bytes &type, uint32_t flags, const Bytes &value) {
    return box(type, box("data", be32(flags) + be32(0) + value));
}

static bool is(const Tags &tags, Key key, const Bytes &value) {
    return tags.has(key) && tags.values[key].size == value.size() &&
           memcmp(tags.values[key].data, value.data(), value.size()) == 0;
}

// Reads from a block of exactly the input's size, so that a read past it is a sanitizer's error.
template <typename Read>
static void read_exact(const Bytes &input, Tags *tags, Read read) {
    std::vector<uint8_t> block(input.begin(), input.end());
    block.shrink_to_fit();
    read(block.data(), block.size(), tags);
}

static void read_cover(const uint8_t *data, size_t size, Tags *tags) { read_flac_picture(data, size, true, tags); }
static void read_any_picture(const uint8_t *data, size_t size, Tags *tags) {
    read_flac_picture(data, size, false, tags);
}

static Bytes movie() {
    const Bytes zero(1, '\0');
    const Bytes items = item("\251nam", 1, "One\xC3\x9C") + item("\251nam", 1, "Two") +
                        item("\251ART", 1, "\xDC" "ber") +
                        item("trkn", 0, Bytes("\0\0\1\2\0\x0C\0\0", 8)) + item("disk", 0, Bytes("\0\0\0\1\0\2", 6)) +
                        item("cpil", 21, "\1") + item("gnre", 0, Bytes("\0\x12", 2)) +
                        item("covr", 14, Bytes("PNG\0bytes", 9)) +
                        item("\251day", 1, Bytes("2026\0past", 9));
    const Bytes meta = box("meta", be32(0) + box("hdlr", Bytes(25, '\0')) + box("ilst", items));
    const Bytes place = "+53.5+009.9";
    const Bytes location = box("\251xyz", Bytes("\0\x0B\x15\xC7", 4) + place);
    const Bytes album =
            box("albm", be32(0) + Bytes("\x15\xC7", 2) + Bytes("\xFE\xFF\0G\xD8\x3D\xDE\x00\0\0", 10) + "\5");
    const Bytes year = box("yrrc", be32(0) + Bytes("\x07\xEA", 2));
    const Bytes head = box("mvhd", be32(0) + be32(2082844800u + 86400) + Bytes(92, '\0'));
    return head + box("trak", "skipped") + box("udta", location + meta + album + year);
}

static Bytes comments(const std::vector<Bytes>& entries) {
    Bytes out = le32(6) + "vendor" + le32(static_cast<uint32_t>(entries.size()));
    for (const Bytes &entry : entries) out += le32(static_cast<uint32_t>(entry.size())) + entry;
    return out;
}

static Bytes picture() {
    return be32(3) + be32(9) + "image/png" + be32(5) + "front" + Bytes(16, '\1') + be32(3) + "PIC";
}

TEST(a_movies_tags_are_read_as_androids_extractor_reads_them) {
    Tags tags;
    read_exact(movie(), &tags, read_movie);
    CHECK(is(tags, kTitle, "One\xC3\x9C"));         // the first title counts
    CHECK(is(tags, kArtist, "\xC3\x9C" "ber"));      // Latin-1 becomes UTF-8
    CHECK(is(tags, kTrackNumber, "5"));             // the 3GPP album's number replaces the item's
    CHECK(is(tags, kDiscNumber, "1/2"));
    CHECK(is(tags, kCompilation, "1"));
    CHECK(is(tags, kGenre, "17"));                  // iTunes' genre code less 1
    CHECK(is(tags, kPicture, Bytes("PNG\0bytes", 9)));
    CHECK(is(tags, kLocation, "+53.5+009.9/"));     // with the last slash
    CHECK(is(tags, kAlbum, "G\xF0\x9F\x98\x80"));   // UTF-16 with a surrogate pair
    CHECK(is(tags, kYear, "2026"));
    CHECK(is(tags, kDate, "19700102T000000.000Z"));  // the movie's creation time

    // A cover is its covr box's bytes after the first 16, whatever its data box names (here 1 MiB more than it has),
    // and a later cover takes the place of an earlier one.
    const Bytes long_data = be32(19 + (1u << 20)) + "data" + be32(14) + be32(0) + "ART";
    const Bytes ilst = box("ilst", item("covr", 13, "JPG") + box("covr", long_data));
    Tags covers;
    read_exact(box("udta", box("meta", be32(0) + box("hdlr", Bytes(25, '\0')) + ilst)), &covers, read_movie);
    CHECK(is(covers, kPicture, "ART"));

    // A box of size 0 below the top level is skipped by its 4 size bytes, the next box read from there.
    const Bytes zero_ilst = box("ilst", Bytes(4, '\0') + item("\251nam", 1, "Zero"));
    Tags zero;
    read_exact(box("udta", box("meta", be32(0) + box("hdlr", Bytes(25, '\0')) + zero_ilst)), &zero, read_movie);
    CHECK(is(zero, kTitle, "Zero"));
}

TEST(vorbis_comments_and_flac_pictures_give_their_values) {
    Tags tags;
    read_exact(comments({"title=A", "TITLE=B", "Album Artist=C", "ARTIST=", "NOTHING", "X=1", "LYRICIST=L",
                         "METADATA_BLOCK_PICTURE=AAAAAwAAAAAAAAAAAQEBAQEBAQEBAQEBAQEBAQAAAANQSUM="}),
               &tags, read_comments);
    CHECK(is(tags, kTitle, "B"));  // the last comment counts
    CHECK(is(tags, kAlbumArtist, "C"));
    CHECK(is(tags, kArtist, ""));
    CHECK(is(tags, kWriter, "L"));  // Android 15's AVD gives a LYRICIST comment as METADATA_KEY_WRITER
    CHECK(is(tags, kPicture, "PIC"));
    Tags front;
    read_exact(picture(), &front, read_cover);
    CHECK(is(front, kPicture, "PIC"));
    Tags back;
    read_exact(be32(4) + picture().substr(4), &back, read_cover);
    CHECK(!back.has(kPicture));  // a comment's is only taken as a front cover
    read_exact(be32(4) + picture().substr(4), &back, read_any_picture);
    CHECK(is(back, kPicture, "PIC"));
}

TEST(a_text_is_valid_utf8_of_a_bounded_size) {
    Tags tags;
    CHECK(!tags.set_text(kTitle, Bytes(kMaxText + 1, 'a').data(), kMaxText + 1) && !tags.has(kTitle));
    for (const char *bad : {"\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xE2\x82", "\xFF"}) {
        tags.set_text(kTitle, bad, strlen(bad));
        CHECK(tags.values[kTitle].size == 2 * strlen(bad));  // taken as Latin-1: two bytes a character here
    }
}

// As MPEG4Extractor: udta's meta box is read only with version and flags 0 (QuickTime's form, hdlr first, is
// skipped), a 3GPP UTF-16 text ends one unit before its box, where its terminator stands, and auth gives nothing.
TEST(a_meta_box_needs_version_0_and_a_utf16_text_ends_before_its_last_unit) {
    const Bytes ilst = box("ilst", item("\251nam", 1, "Meta"));
    const Bytes hdlr = box("hdlr", Bytes(25, '\0'));
    for (const Bytes &body : {be32(1) + hdlr + ilst, hdlr + ilst}) {
        Tags tags;
        read_exact(box("udta", box("meta", body)), &tags, read_movie);
        CHECK(!tags.has(kTitle));
    }
    Tags tags;
    read_exact(box("udta", box("titl", be32(0) + Bytes("\x15\xC7\xFE\xFF\0A\0B", 8)) +
                               box("perf", be32(0) + Bytes("\x15\xC7\xFF\xFE" "C\0D\0\0\0", 10)) +
                               box("auth", be32(0) + Bytes("\x15\xC7", 2) + "Author")),
               &tags, read_movie);
    CHECK(is(tags, kTitle, "A"));  // B, its last unit, stands where the terminator belongs
    CHECK(is(tags, kArtist, "CD"));
    CHECK(!tags.has(kWriter) && !tags.has(kAuthor));  // auth gives no value on Android 15's AVD
}

// A file's boxes and comments share one budget, whatever box or packet holds them: past kMaxItems none is read.
TEST(a_files_boxes_and_comments_count_against_one_budget) {
    const Bytes title = box("titl", be32(0) + Bytes("\x15\xC7", 2) + "late");
    Bytes empty;
    for (size_t i = 0; i < kMaxItems; i++) empty += box("free", "");
    Tags movie_tags;
    read_exact(box("udta", empty + title), &movie_tags, read_movie);
    CHECK(!movie_tags.has(kTitle));
    Tags early;
    read_exact(box("udta", title + empty), &early, read_movie);
    CHECK(is(early, kTitle, "late"));
    std::vector<Bytes> entries(kMaxItems, "X=1");
    entries.push_back("TITLE=late");
    Tags comment_tags;
    read_exact(comments(entries), &comment_tags, read_comments);
    CHECK(!comment_tags.has(kTitle));
}

// The bytes a file's tags copy or decode share one budget too: comments that repeat a title at its cap use it up.
TEST(the_bytes_a_files_tags_copy_count_against_one_budget) {
    const Bytes value(kMaxText, 'a');
    static_assert(kMaxWork % kMaxText == 0, "the titles fill the budget to its last byte");
    std::vector<Bytes> entries(kMaxWork / kMaxText, "TITLE=" + value);
    entries.push_back("ARTIST=late");
    Tags tags;
    read_exact(comments(entries), &tags, read_comments);
    CHECK(is(tags, kTitle, value) && !tags.has(kArtist));
    Tags one;
    read_exact(comments({"TITLE=" + value, "ARTIST=late"}), &one, read_comments);
    CHECK(is(one, kArtist, "late"));
}

// Every cut of each input, and every byte replaced by values that move sizes: no read past the block, which ASan sees.
TEST(cut_and_changed_tags_are_read_within_their_bytes) {
    const struct {
        Bytes input;
        void (*read)(const uint8_t *, size_t, Tags *);
    } kInputs[] = {{movie(), read_movie},
                   {comments({"TITLE=B", "METADATA_BLOCK_PICTURE=AAAA"}), read_comments},
                   {picture(), read_cover},
                   {picture(), read_any_picture}};
    size_t runs = 0;
    for (const auto &known : kInputs) {
        for (size_t size = 0; size < known.input.size(); size++, runs++) {
            Tags tags;
            read_exact(known.input.substr(0, size), &tags, known.read);
        }
        for (size_t at = 0; at < known.input.size(); at++) {
            for (const int value : {0, 1, 7, 8, 9, 0x7F, 0x80, 0xFF}) {
                Bytes changed = known.input;
                changed[at] = static_cast<char>(value);
                Tags tags;
                read_exact(changed, &tags, known.read);
                runs++;
            }
        }
    }
    CHECK(runs > 5000);
}

int main() { return apk::testing::run_all(); }
