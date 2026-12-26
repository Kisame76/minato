// libandroid's system font iterator (system_fonts.h) and its fonts (font.h) in a program without Java: what holds
// for every font the iterator gives, then each font of the files the guest system ships, in the iterator's order,
// with its weight, style, collection index, locale and axes; the end of the iteration, a second iterator, and the
// closes that take NULL. Without /product/etc/fonts_customization.xml, as on the emulator and in the guest, libxml2
// says on stderr, at each iterator, that it cannot load it.
#include <android/font.h>
#include <android/system_fonts.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static const char* const kShipped[] = {
    "Roboto-Regular.ttf",          "RobotoStatic-Regular.ttf",    "DroidSansMono.ttf",
    "NotoNaskhArabic-Regular.ttf", "NotoSansHebrew-Regular.ttf", "NotoSansThai-Regular.ttf",
    "NotoSansDevanagari-VF.ttf",   "NotoColorEmoji.ttf",
};

static const char* file_of(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool shipped(const char* path) {
    for (size_t i = 0; i < sizeof kShipped / sizeof kShipped[0]; ++i) {
        if (strcmp(file_of(path), kShipped[i]) == 0) return true;
    }
    return false;
}

static bool in_font_folder(const char* path) {
    struct stat status;
    return (strncmp(path, "/system/fonts/", 14) == 0 || strncmp(path, "/product/fonts/", 15) == 0) &&
           stat(path, &status) == 0 && S_ISREG(status.st_mode);
}

static bool printable_tag(uint32_t tag) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        const unsigned c = tag >> shift & 0xff;
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

int main(void) {
    ASystemFontIterator* iterator = ASystemFontIterator_open();
    printf("ASystemFontIterator_open: %s\n", iterator ? "an iterator" : "NULL");
    if (iterator == NULL) return 1;
    size_t count = 0;
    bool files = true, weights = true, locales = true, tags = true;
    char lines[256][160];
    size_t listed = 0;
    for (AFont* font; (font = ASystemFontIterator_next(iterator)) != NULL; ++count) {
        const char* path = AFont_getFontFilePath(font);
        const char* locale = AFont_getLocale(font);
        files = files && in_font_folder(path);
        weights = weights && AFont_getWeight(font) >= 1 && AFont_getWeight(font) <= 1000;
        locales = locales && (locale == NULL || (locale[0] != '\0' && strchr(locale, ' ') == NULL));
        for (uint32_t i = 0; i < AFont_getAxisCount(font); ++i) {
            tags = tags && printable_tag(AFont_getAxisTag(font, i));
        }
        if (shipped(path) && listed < sizeof lines / sizeof lines[0]) {
            int at = snprintf(lines[listed], sizeof lines[0], "%s: weight %u, %s, index %zu, locale %s, axes",
                              file_of(path), AFont_getWeight(font), AFont_isItalic(font) ? "italic" : "upright",
                              AFont_getCollectionIndex(font), locale ? locale : "NULL");
            if (AFont_getAxisCount(font) == 0) {
                at += snprintf(lines[listed] + at, sizeof lines[0] - (size_t)at, " none");
            }
            for (uint32_t i = 0; i < AFont_getAxisCount(font) && at < (int)sizeof lines[0]; ++i) {
                const uint32_t tag = AFont_getAxisTag(font, i);
                at += snprintf(lines[listed] + at, sizeof lines[0] - (size_t)at, " %c%c%c%c=%g", (char)(tag >> 24),
                               (char)(tag >> 16), (char)(tag >> 8), (char)tag, (double)AFont_getAxisValue(font, i));
            }
            ++listed;
        }
        AFont_close(font);
    }
    printf("fonts: %s\n", count ? "some" : "none");
    printf("every font's file: a regular file under /system/fonts/ or /product/fonts/: %s\n", files ? "yes" : "no");
    printf("every weight within 1 to 1000: %s\n", weights ? "yes" : "no");
    printf("every locale NULL or one tag: %s\n", locales ? "yes" : "no");
    printf("every axis tag four printable characters: %s\n", tags ? "yes" : "no");
    printf("the fonts of the files the guest ships, in order:\n");
    for (size_t i = 0; i < listed; ++i) printf("  %s\n", lines[i]);
    printf("next after the end: %s\n", ASystemFontIterator_next(iterator) ? "a font" : "NULL");
    ASystemFontIterator_close(iterator);

    ASystemFontIterator* again = ASystemFontIterator_open();
    size_t second = 0;
    for (AFont* font; again && (font = ASystemFontIterator_next(again)) != NULL; ++second) AFont_close(font);
    ASystemFontIterator_close(again);
    printf("a second iterator: %s\n", second == count ? "as many fonts" : "a different count");
    ASystemFontIterator_close(NULL);
    AFont_close(NULL);
    printf("ASystemFontIterator_close and AFont_close of NULL: returned\n");
    printf("done\n");
    return 0;
}
