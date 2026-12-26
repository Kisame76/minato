// libandroid's system font iterator (system_fonts.h) and its fonts (font.h), as Android 15's
// frameworks/base/native/android/system_fonts.cpp answers when minikin's font set is empty, as it is in a process
// without Java: the fonts of /system/etc/fonts.xml, then of /product/etc/fonts_customization.xml, in the files'
// order. A font is a <font> element of a <family> under the root, its file the element's own text, trimmed, under
// /system/fonts/ or /product/fonts/, skipped unless that is a regular file; its weight (400 without one), style
// ("italic" or not) and collection index (0 without one) are its attributes, its locale its family's lang (NULL
// without one), its axes its <axis> elements with a tag of four characters and a stylevalue. A file that is not
// well-formed XML gives no fonts, as libxml2 reads none from it, and one that cannot be read gives libxml2's line on
// stderr. App processes answer the same: there Android 15
// walks minikin's set, a hash set whose order no app can rely on, built from the same families.
//
// No XML library ships in the guest, so a small reader of its own reads the files: elements, attributes, text,
// CDATA, comments, processing instructions, a DOCTYPE without an internal subset, and the five predefined and the
// numeric character references.
#include <android/font.h>
#include <android/log.h>
#include <android/system_fonts.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct Axis {
    uint32_t tag;
    float value;
};

struct AFont {
    char* path;
    char* locale;  // NULL: no lang
    uint16_t weight;
    bool italic;
    size_t index;
    size_t axis_count;
    struct Axis* axes;
};

struct ASystemFontIterator {
    AFont* fonts;  // every <font> of both files, in their order; their files are checked as _next reaches them
    size_t count;
    size_t next;
};

static const char kTag[] = "SystemFont";
enum { kMaxFile = 8 << 20 };

// --- a growing byte string

struct Text {
    char* bytes;
    size_t length, capacity;
};

static bool text_add(struct Text* text, const char* bytes, size_t length) {
    if (text->length + length + 1 > text->capacity) {
        size_t capacity = text->capacity ? text->capacity * 2 : 64;
        while (capacity < text->length + length + 1) capacity *= 2;
        char* grown = realloc(text->bytes, capacity);
        if (grown == NULL) return false;
        text->bytes = grown;
        text->capacity = capacity;
    }
    memcpy(text->bytes + text->length, bytes, length);
    text->length += length;
    text->bytes[text->length] = '\0';
    return true;
}

static bool text_add_char(struct Text* text, uint32_t code) {  // as UTF-8
    char bytes[4];
    size_t length;
    if (code < 0x80) {
        bytes[0] = (char)code;
        length = 1;
    } else if (code < 0x800) {
        bytes[0] = (char)(0xc0 | code >> 6);
        bytes[1] = (char)(0x80 | (code & 0x3f));
        length = 2;
    } else if (code < 0x10000) {
        bytes[0] = (char)(0xe0 | code >> 12);
        bytes[1] = (char)(0x80 | (code >> 6 & 0x3f));
        bytes[2] = (char)(0x80 | (code & 0x3f));
        length = 3;
    } else {
        bytes[0] = (char)(0xf0 | code >> 18);
        bytes[1] = (char)(0x80 | (code >> 12 & 0x3f));
        bytes[2] = (char)(0x80 | (code >> 6 & 0x3f));
        bytes[3] = (char)(0x80 | (code & 0x3f));
        length = 4;
    }
    return text_add(text, bytes, length);
}

// --- the reader

struct Reader {
    const char* at;
    const char* end;
};

static bool starts(const struct Reader* reader, const char* prefix) {
    const size_t length = strlen(prefix);
    return (size_t)(reader->end - reader->at) >= length && memcmp(reader->at, prefix, length) == 0;
}

// Moves past the first `marker` from here; false when there is none.
static bool skip_past(struct Reader* reader, const char* marker) {
    const size_t length = strlen(marker);
    for (const char* at = reader->at; (size_t)(reader->end - at) >= length; ++at) {
        if (memcmp(at, marker, length) == 0) {
            reader->at = at + length;
            return true;
        }
    }
    return false;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static void skip_spaces(struct Reader* reader) {
    while (reader->at < reader->end && is_space(*reader->at)) ++reader->at;
}

static bool is_name_char(char c) {
    return c == ':' || c == '_' || c == '-' || c == '.' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || (unsigned char)c >= 0x80;
}

// A name from here, as [start, start + length).
static bool read_name(struct Reader* reader, const char** start, size_t* length) {
    *start = reader->at;
    while (reader->at < reader->end && is_name_char(*reader->at)) ++reader->at;
    *length = (size_t)(reader->at - *start);
    return *length != 0 && !(**start == '-' || **start == '.' || (**start >= '0' && **start <= '9'));
}

// Appends a character reference or one of the five predefined entities, `reader` just past its '&'.
static bool read_reference(struct Reader* reader, struct Text* text) {
    const char* semicolon = memchr(reader->at, ';', (size_t)(reader->end - reader->at));
    if (semicolon == NULL) return false;
    const size_t length = (size_t)(semicolon - reader->at);
    const char* name = reader->at;
    reader->at = semicolon + 1;
    if (length >= 2 && name[0] == '#') {
        const bool hex = name[1] == 'x';
        uint32_t code = 0;
        size_t i = hex ? 2 : 1;
        if (i == length) return false;
        for (; i < length; ++i) {
            const char c = name[i];
            uint32_t digit;
            if (c >= '0' && c <= '9') {
                digit = (uint32_t)(c - '0');
            } else if (hex && c >= 'a' && c <= 'f') {
                digit = (uint32_t)(c - 'a' + 10);
            } else if (hex && c >= 'A' && c <= 'F') {
                digit = (uint32_t)(c - 'A' + 10);
            } else {
                return false;
            }
            code = code * (hex ? 16 : 10) + digit;
            if (code > 0x10ffff) return false;
        }
        if (code == 0 || (code >= 0xd800 && code <= 0xdfff)) return false;
        return text_add_char(text, code);
    }
    static const struct {
        const char* name;
        char c;
    } kEntities[] = {{"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};
    for (size_t i = 0; i < sizeof kEntities / sizeof kEntities[0]; ++i) {
        if (strlen(kEntities[i].name) == length && memcmp(kEntities[i].name, name, length) == 0) {
            return text_add(text, &kEntities[i].c, 1);
        }
    }
    return false;  // an entity no DTD declared: not well-formed
}

// --- the fonts of one file

struct Element {
    char name[16];  // the name, cut: only family, font and axis matter
    bool cut;
};

struct Fonts {
    AFont* fonts;
    size_t count, capacity;
};

struct Attributes {
    struct Text lang, weight, style, index, tag, stylevalue;
    bool has_lang, has_weight, has_style, has_index, has_tag, has_stylevalue;
};

static void attributes_clear(struct Attributes* attributes) {
    free(attributes->lang.bytes);
    free(attributes->weight.bytes);
    free(attributes->style.bytes);
    free(attributes->index.bytes);
    free(attributes->tag.bytes);
    free(attributes->stylevalue.bytes);
    memset(attributes, 0, sizeof *attributes);
}

static void font_clear(AFont* font) {
    free(font->path);
    free(font->locale);
    free(font->axes);
    memset(font, 0, sizeof *font);
}

static bool is(const struct Element* element, const char* name) {
    return !element->cut && strcmp(element->name, name) == 0;
}

// Reads the attributes of a start tag up to its '>' or "/>", keeping the six the fonts need; `empty` says "/>".
static bool read_attributes(struct Reader* reader, struct Attributes* attributes, bool* empty) {
    for (;;) {
        const char* before = reader->at;
        skip_spaces(reader);
        if (starts(reader, "/>")) {
            reader->at += 2;
            *empty = true;
            return true;
        }
        if (starts(reader, ">")) {
            reader->at += 1;
            *empty = false;
            return true;
        }
        if (reader->at == before) return false;  // attributes are separated by spaces
        const char* name;
        size_t length;
        if (!read_name(reader, &name, &length)) return false;
        skip_spaces(reader);
        if (!starts(reader, "=")) return false;
        ++reader->at;
        skip_spaces(reader);
        if (reader->at == reader->end || (*reader->at != '"' && *reader->at != '\'')) return false;
        const char quote = *reader->at++;
        struct Text value = {0};
        bool ok = true;
        while (ok && reader->at < reader->end && *reader->at != quote) {
            const char c = *reader->at++;
            if (c == '<') {
                ok = false;
            } else if (c == '&') {
                ok = read_reference(reader, &value);
            } else {
                const char normal = is_space(c) ? ' ' : c;  // attribute-value normalization
                ok = text_add(&value, &normal, 1);
            }
        }
        if (!ok || reader->at == reader->end) {
            free(value.bytes);
            return false;
        }
        ++reader->at;
        if (value.bytes == NULL && !text_add(&value, "", 0)) return false;
        struct Text* slot = NULL;
        bool* has = NULL;
#define WANT(field)                                                                       \
    if (length == sizeof #field - 1 && memcmp(name, #field, length) == 0) {               \
        slot = &attributes->field;                                                        \
        has = &attributes->has_##field;                                                   \
    }
        WANT(lang)
        WANT(weight)
        WANT(style)
        WANT(index)
        WANT(tag)
        WANT(stylevalue)
#undef WANT
        if (slot != NULL && !*has) {
            *slot = value;
            *has = true;
        } else {
            free(value.bytes);
        }
    }
}

static char* trimmed_copy(const char* bytes, size_t length) {
    while (length != 0 && is_space(*bytes)) {
        ++bytes;
        --length;
    }
    while (length != 0 && is_space(bytes[length - 1])) --length;
    char* copy = malloc(length + 1);
    if (copy == NULL) return NULL;
    memcpy(copy, bytes, length);
    copy[length] = '\0';
    return copy;
}

// Ends `font`, whose element's text is `text`, and moves it to `fonts`. False when memory ran out.
static bool add_font(struct Fonts* fonts, AFont* font, const struct Text* text, const char* folder, const char* lang) {
    char* file = trimmed_copy(text->bytes ? text->bytes : "", text->length);
    const size_t length = file ? strlen(folder) + strlen(file) + 1 : 0;
    font->path = file ? malloc(length) : NULL;
    if (font->path != NULL) snprintf(font->path, length, "%s%s", folder, file);
    free(file);
    if (lang != NULL && font->path != NULL) font->locale = strdup(lang);
    bool memory = font->path != NULL && (lang == NULL || font->locale != NULL);
    if (memory && fonts->count == fonts->capacity) {
        const size_t capacity = fonts->capacity ? fonts->capacity * 2 : 32;
        AFont* grown = realloc(fonts->fonts, capacity * sizeof *grown);
        memory = grown != NULL;
        if (memory) {
            fonts->fonts = grown;
            fonts->capacity = capacity;
        }
    }
    if (memory) {
        fonts->fonts[fonts->count++] = *font;
        memset(font, 0, sizeof *font);
    } else {
        font_clear(font);
    }
    return memory;
}

// The fonts of file `bytes`, their files under `folder`, added to `out`; nothing is added when the file is not
// well-formed. False only when memory ran out.
static bool read_fonts(const char* bytes, size_t size, const char* folder, struct Fonts* out) {
    enum { kMaxDepth = 64 };
    struct Element stack[kMaxDepth];
    size_t depth = 0;
    bool root_seen = false, well_formed = true, memory = true;
    struct Reader reader = {bytes, bytes + size};
    struct Fonts fonts = {0};
    AFont font = {0};  // the <font> being read
    struct Text font_text = {0};
    char* lang = NULL;  // the <family>'s, NULL: none
    size_t font_depth = 0;  // the depth of the <font> being read, 0: none

    if (starts(&reader, "\xef\xbb\xbf")) reader.at += 3;
    while (well_formed && memory && reader.at < reader.end) {
        if (*reader.at != '<') {  // text
            const char* start = reader.at;
            if (depth == 0) {
                skip_spaces(&reader);
                if (reader.at == start) well_formed = false;  // no text outside the root
                continue;
            }
            struct Text text = {0};
            while (well_formed && memory && reader.at < reader.end && *reader.at != '<') {
                if (*reader.at == '&') {
                    ++reader.at;
                    well_formed = read_reference(&reader, &text);
                } else {
                    const char* run = reader.at;
                    while (reader.at < reader.end && *reader.at != '<' && *reader.at != '&') ++reader.at;
                    memory = text_add(&text, run, (size_t)(reader.at - run));
                }
            }
            if (well_formed && memory && font_depth != 0 && depth == font_depth && text.length != 0) {
                memory = text_add(&font_text, text.bytes, text.length);
            }
            free(text.bytes);
        } else if (starts(&reader, "<!--")) {
            reader.at += 4;
            well_formed = skip_past(&reader, "-->");
        } else if (starts(&reader, "<![CDATA[")) {
            reader.at += 9;
            const char* start = reader.at;
            well_formed = depth != 0 && skip_past(&reader, "]]>");
            if (well_formed && font_depth != 0 && depth == font_depth) {
                memory = text_add(&font_text, start, (size_t)(reader.at - 3 - start));
            }
        } else if (starts(&reader, "<?")) {
            reader.at += 2;
            well_formed = skip_past(&reader, "?>");
        } else if (starts(&reader, "<!DOCTYPE")) {
            well_formed = depth == 0 && !root_seen && skip_past(&reader, ">");
        } else if (starts(&reader, "</")) {  // an end tag
            reader.at += 2;
            const char* name;
            size_t length;
            well_formed = depth != 0 && read_name(&reader, &name, &length);
            if (!well_formed) break;
            skip_spaces(&reader);
            const struct Element* open = &stack[depth - 1];
            well_formed = starts(&reader, ">") && !open->cut && strlen(open->name) == length &&
                          memcmp(open->name, name, length) == 0;
            if (!well_formed) break;
            ++reader.at;
            if (font_depth != 0 && depth == font_depth) {  // </font>
                memory = add_font(&fonts, &font, &font_text, folder, lang);
                free(font_text.bytes);
                memset(&font_text, 0, sizeof font_text);
                font_depth = 0;
            } else if (depth == 2 && is(open, "family")) {
                free(lang);
                lang = NULL;
            }
            --depth;
        } else {  // a start tag
            ++reader.at;
            const char* name;
            size_t length;
            well_formed = read_name(&reader, &name, &length) && depth < kMaxDepth && !(depth == 0 && root_seen);
            if (!well_formed) break;
            struct Element* element = &stack[depth];
            element->cut = length >= sizeof element->name;
            if (!element->cut) {
                memcpy(element->name, name, length);
                element->name[length] = '\0';
            }
            struct Attributes attributes = {0};
            bool empty = false;
            well_formed = read_attributes(&reader, &attributes, &empty);
            if (well_formed) {
                const size_t level = depth + 1;  // the root is at 1
                if (level == 1) root_seen = true;
                if (level == 2 && is(element, "family")) {
                    lang = attributes.has_lang ? attributes.lang.bytes : NULL;
                    if (attributes.has_lang) attributes.lang.bytes = NULL;
                } else if (level == 3 && is(element, "font") && is(&stack[1], "family")) {
                    font.weight = attributes.has_weight ? (uint16_t)strtol(attributes.weight.bytes, NULL, 10) : 400;
                    font.italic = attributes.has_style && strcmp(attributes.style.bytes, "italic") == 0;
                    font.index = attributes.has_index ? (size_t)strtol(attributes.index.bytes, NULL, 10) : 0;
                    font_depth = level;
                } else if (level == 4 && font_depth == 3 && is(element, "axis") && attributes.has_tag &&
                           strlen(attributes.tag.bytes) == 4 && attributes.has_stylevalue) {
                    struct Axis* grown = realloc(font.axes, (font.axis_count + 1) * sizeof *grown);
                    memory = grown != NULL;
                    if (memory) {
                        const unsigned char* tag = (const unsigned char*)attributes.tag.bytes;
                        font.axes = grown;
                        font.axes[font.axis_count].tag =
                            (uint32_t)tag[0] << 24 | (uint32_t)tag[1] << 16 | (uint32_t)tag[2] << 8 | tag[3];
                        font.axes[font.axis_count].value = strtof(attributes.stylevalue.bytes, NULL);
                        ++font.axis_count;
                    }
                }
                ++depth;
                if (empty) {  // as its end tag; a <font/> names no file: the folder, which no regular file is
                    if (font_depth != 0 && depth == font_depth) {
                        memory = add_font(&fonts, &font, &font_text, folder, lang);
                        font_depth = 0;
                    } else if (depth == 2 && is(element, "family")) {
                        free(lang);
                        lang = NULL;
                    }
                    --depth;
                }
            }
            attributes_clear(&attributes);
        }
    }
    well_formed = well_formed && depth == 0 && root_seen;
    font_clear(&font);
    free(font_text.bytes);
    free(lang);
    if (!well_formed || !memory) {
        for (size_t i = 0; i < fonts.count; ++i) font_clear(&fonts.fonts[i]);
        free(fonts.fonts);
        return memory;
    }
    for (size_t i = 0; i < fonts.count && memory; ++i) {
        if (out->count == out->capacity) {
            const size_t capacity = out->capacity ? out->capacity * 2 : 64;
            AFont* grown = realloc(out->fonts, capacity * sizeof *grown);
            memory = grown != NULL;
            if (!memory) break;
            out->fonts = grown;
            out->capacity = capacity;
        }
        out->fonts[out->count++] = fonts.fonts[i];
        memset(&fonts.fonts[i], 0, sizeof fonts.fonts[i]);
    }
    for (size_t i = 0; i < fonts.count; ++i) font_clear(&fonts.fonts[i]);
    free(fonts.fonts);
    return memory;
}

// The fonts of the file at `path`, if it can be read, added to `out`. False only when memory ran out.
static bool read_file(const char* path, const char* folder, struct Fonts* out) {
    FILE* file = fopen(path, "rbe");
    if (file == NULL) {  // libxml2's own words, on stderr
        fprintf(stderr, "I/O error : failed to load \"%s\": %s\n", path, strerror(errno));
        return true;
    }
    struct Text bytes = {0};
    char chunk[16384];
    size_t got;
    bool memory = true;
    bool too_big = false;  // over kMaxFile: skipped as a file that cannot be read, not as memory that ran out
    while (memory && !too_big && (got = fread(chunk, 1, sizeof chunk, file)) != 0) {
        if (bytes.length + got > kMaxFile) {
            too_big = true;
        } else {
            memory = text_add(&bytes, chunk, got);
        }
    }
    const bool failed = ferror(file) != 0;
    fclose(file);
    if (memory && !too_big && !failed && bytes.bytes != NULL) {
        memory = read_fonts(bytes.bytes, bytes.length, folder, out);
    }
    free(bytes.bytes);
    return memory;
}

ASystemFontIterator* ASystemFontIterator_open(void) {
    ASystemFontIterator* iterator = calloc(1, sizeof *iterator);
    if (iterator == NULL) return NULL;
    struct Fonts fonts = {0};
    if (read_file("/system/etc/fonts.xml", "/system/fonts/", &fonts)) {
        read_file("/product/etc/fonts_customization.xml", "/product/fonts/", &fonts);
    }
    iterator->fonts = fonts.fonts;
    iterator->count = fonts.count;
    return iterator;
}

void ASystemFontIterator_close(ASystemFontIterator* iterator) {
    if (iterator == NULL) return;
    for (size_t i = 0; i < iterator->count; ++i) font_clear(&iterator->fonts[i]);
    free(iterator->fonts);
    free(iterator);
}

AFont* ASystemFontIterator_next(ASystemFontIterator* iterator) {
    if (iterator == NULL) __android_log_assert(NULL, kTag, "nullptr has passed as iterator argument");
    while (iterator->next < iterator->count) {
        const AFont* font = &iterator->fonts[iterator->next++];
        struct stat status;
        if (stat(font->path, &status) != 0 || !S_ISREG(status.st_mode)) continue;
        AFont* copy = calloc(1, sizeof *copy);
        if (copy == NULL) return NULL;
        *copy = *font;
        copy->path = strdup(font->path);
        copy->locale = font->locale ? strdup(font->locale) : NULL;
        copy->axes = font->axis_count ? malloc(font->axis_count * sizeof *copy->axes) : NULL;
        if (copy->path == NULL || (font->locale && copy->locale == NULL) || (font->axis_count && copy->axes == NULL)) {
            font_clear(copy);
            free(copy);
            return NULL;
        }
        if (font->axis_count) memcpy(copy->axes, font->axes, font->axis_count * sizeof *copy->axes);
        return copy;
    }
    return NULL;
}

void AFont_close(AFont* font) {
    if (font == NULL) return;
    font_clear(font);
    free(font);
}

static const AFont* checked(const AFont* font) {
    if (font == NULL) __android_log_assert(NULL, kTag, "nullptr has passed as font argument");
    return font;
}

const char* AFont_getFontFilePath(const AFont* font) {
    return checked(font)->path;
}

uint16_t AFont_getWeight(const AFont* font) {
    return checked(font)->weight;
}

bool AFont_isItalic(const AFont* font) {
    return checked(font)->italic;
}

const char* AFont_getLocale(const AFont* font) {
    return checked(font)->locale;
}

size_t AFont_getCollectionIndex(const AFont* font) {
    return checked(font)->index;
}

size_t AFont_getAxisCount(const AFont* font) {
    return checked(font)->axis_count;
}

static const struct Axis* axis_of(const AFont* font, uint32_t axisIndex) {
    if (axisIndex >= checked(font)->axis_count) {
        __android_log_assert(NULL, kTag, "given axis index is out of bounds. (< %zu)", font->axis_count);
    }
    return &font->axes[axisIndex];
}

uint32_t AFont_getAxisTag(const AFont* font, uint32_t axisIndex) {
    return axis_of(font, axisIndex)->tag;
}

float AFont_getAxisValue(const AFont* font, uint32_t axisIndex) {
    return axis_of(font, axisIndex)->value;
}
