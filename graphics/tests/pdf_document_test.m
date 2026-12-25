/* graphics.pdf_document: graphics/host's PDF documents (pdf_document.m) behind the functions
   minato_graphics_set_pdf_documents gives the runtime, without the runtime: pdf-test's PDFs
   (tools/make-pdf-fixtures.py) open with their page counts, print scaling and sizes (a page turned by /Rotate 90 shown
   turned), a password that is missing or wrong refused and the user's and the owner's taken, bytes that are not a PDF
   and a file shorter than its size refused, the descriptor's offset left alone, pages drawn where the guest's matrix
   puts them over the pixels there (the empty parts keep them) and without annotations, as Android 15 draws none, a page
   drawn in two bands of rows the same as in one, and hostile PDFs of its own (a huge page, a page count the tree does
   not hold, a form that draws itself, a page tree that holds itself) answered without a crash; pages-loop.pdf's kid
   that is no page is 0 x 0 and draws nothing, as pdfium has it. Usage: graphics-pdf-document-test. Exits 1 after the
   cases when one failed. */
#import <Foundation/Foundation.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"

#ifndef MINATO_PDF_FIXTURES
#error "MINATO_PDF_FIXTURES names fixtures/apps/pdf-test/assets"
#endif

enum { linux_eacces = 13, linux_eio = 5, linux_ebadmsg = 74 };

static int failures;

#define EXPECT(condition)                                                                    \
    do {                                                                                     \
        if (!(condition)) {                                                                  \
            fprintf(stderr, "FAILED  %s:%d: %s\n", __func__, __LINE__, #condition);          \
            failures++;                                                                      \
        }                                                                                    \
    } while (0)

static const struct apkrt_pdf_documents *table;

/* A descriptor of the fixture `name`. */
static int fixture(const char *name) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", MINATO_PDF_FIXTURES, name);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "FAILED  cannot open %s (tools/make-pdf-fixtures.py writes it)\n", path);
        exit(1);
    }
    return fd;
}

/* A descriptor of a file of `bytes`. */
static int file_of(NSData *bytes) {
    char name[] = "/tmp/pdf-document-test-XXXXXX";
    const int fd = mkstemp(name);
    unlink(name);
    if (fd < 0 || write(fd, bytes.bytes, bytes.length) != (ssize_t)bytes.length) exit(1);
    return fd;
}

static int64_t size_of(int fd) {
    const off_t end = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    return end;
}

/* open of `fd` at its size and `password` (NULL: none); the handle in `handle`. */
static int open_pdf(int fd, const char *password, uint64_t *handle, uint32_t *pages, uint32_t *flags) {
    return table->open(table->context, fd, size_of(fd), password, password ? strlen(password) : 0, handle, pages,
                       flags);
}

/* A bitmap of width x height RGBA pixels, every pixel `fill` (0xRRGGBBAA). */
typedef struct {
    uint32_t width, height;
    uint8_t *pixels;
} Bitmap;

static Bitmap bitmap(uint32_t width, uint32_t height, uint32_t fill) {
    Bitmap made = {width, height, malloc((size_t)width * height * 4)};
    for (size_t at = 0; at < (size_t)width * height; at++) {
        const uint8_t bytes[4] = {fill >> 24, (fill >> 16) & 0xff, (fill >> 8) & 0xff, fill & 0xff};
        memcpy(made.pixels + at * 4, bytes, 4);
    }
    return made;
}

static int draw(uint64_t handle, uint32_t page, Bitmap *into, const double matrix[6]) {
    struct apkrt_pdf_target target = {into->pixels, into->width, into->height, into->width * 4, 0, {0}};
    memcpy(target.matrix, matrix, sizeof target.matrix);
    return table->render(table->context, handle, page, &target);
}

/* Whether every pixel 2 px inside [left, right) x [top, bottom) is `color` (0xRRGGBBAA) within 2 per channel. */
static int region(const Bitmap *in, uint32_t left, uint32_t top, uint32_t right, uint32_t bottom, uint32_t color) {
    for (uint32_t y = top + 2; y < bottom - 2; y++) {
        for (uint32_t x = left + 2; x < right - 2; x++) {
            const uint8_t *pixel = in->pixels + ((size_t)y * in->width + x) * 4;
            for (int channel = 0; channel < 4; channel++) {
                const int want = (int)((color >> (24 - 8 * channel)) & 0xff);
                if (abs(pixel[channel] - want) > 2) return 0;
            }
        }
    }
    return 1;
}

static const double identity[6] = {1, 0, 0, 0, 1, 0};

static void documents_open_with_their_pages(void) {
    const int fd = fixture("shapes.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 9;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == 0);
    EXPECT(handle != 0 && pages == 3 && flags == 0);  // /PrintScaling /None
    struct apkrt_pdf_page size;
    EXPECT(table->page(table->context, handle, 0, &size) == 0);
    EXPECT(size.width == 200 && size.height == 100 && size.rotation == 0);
    EXPECT(table->page(table->context, handle, 1, &size) == 0);
    EXPECT(size.width == 200 && size.height == 100 && size.rotation == 90);  // a 100 x 200 box, turned
    EXPECT(table->page(table->context, handle, 2, &size) == 0);
    EXPECT(size.width == 300 && size.height == 300 && size.rotation == 0);
    table->close(table->context, handle);
    close(fd);
    const int plain = fixture("plain.pdf");
    EXPECT(open_pdf(plain, NULL, &handle, &pages, &flags) == 0);
    EXPECT(pages == 1 && flags == APKRT_PDF_SCALE_FOR_PRINTING);
    table->close(table->context, handle);
    close(plain);
}

/* A page without a /MediaBox has pdfium's US Letter (612 x 792), which PdfRenderer's apps make their bitmaps of. */
static void a_page_without_a_media_box_is_letter(void) {
    const int fd = fixture("no-box.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == 0 && pages == 1);
    struct apkrt_pdf_page size;
    EXPECT(table->page(table->context, handle, 0, &size) == 0);
    EXPECT(size.width == 612 && size.height == 792 && size.rotation == 0);
    Bitmap letter = bitmap(612, 792, 0);
    EXPECT(draw(handle, 0, &letter, identity) == 0);
    EXPECT(region(&letter, 0, 742, 100, 792, 0xff0000ff));  // plain.pdf's red rectangle, at the bottom left
    free(letter.pixels);
    table->close(table->context, handle);
    close(fd);
}

/* pages-loop.pdf's root lists itself as its second kid: that page is 0 x 0 and draws nothing, as pdfium has it. */
static void a_kid_that_is_no_page_is_empty(void) {
    const int fd = fixture("pages-loop.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == 0 && pages == 2);
    struct apkrt_pdf_page size = {.width = 1, .height = 1, .rotation = 90};
    EXPECT(table->page(table->context, handle, 1, &size) == 0);
    EXPECT(size.width == 0 && size.height == 0 && size.rotation == 0);
    Bitmap empty = bitmap(64, 64, 0);
    EXPECT(draw(handle, 1, &empty, identity) == 0);
    EXPECT(region(&empty, 0, 0, 64, 64, 0));
    free(empty.pixels);
    table->close(table->context, handle);
    close(fd);
}

/* The documents read a descriptor of their own: the runtime closes its duplicate after close, and CoreGraphics may
   keep the reader longer; a page is drawn after the caller's descriptor is gone. */
static void documents_read_their_own_descriptor(void) {
    const int fd = fixture("plain.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == 0);
    close(fd);
    Bitmap drawn = bitmap(200, 100, 0);
    EXPECT(draw(handle, 0, &drawn, identity) == 0);
    EXPECT(region(&drawn, 0, 50, 100, 100, 0xff0000ff) && region(&drawn, 100, 0, 200, 50, 0x0000ffff));
    free(drawn.pixels);
    table->close(table->context, handle);
}

static void passwords_and_bytes_that_are_refused(void) {
    const int fd = fixture("locked.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == -linux_eacces);
    EXPECT(open_pdf(fd, "harbour", &handle, &pages, &flags) == -linux_eacces);
    EXPECT(open_pdf(fd, "minato", &handle, &pages, &flags) == 0 && pages == 1);
    Bitmap drawn = bitmap(200, 100, 0);
    EXPECT(draw(handle, 0, &drawn, identity) == 0 && region(&drawn, 0, 50, 100, 100, 0xff0000ff));
    free(drawn.pixels);
    table->close(table->context, handle);
    EXPECT(open_pdf(fd, "harbor", &handle, &pages, &flags) == 0);  // the owner's
    table->close(table->context, handle);
    close(fd);
    const int not_pdf = fixture("not-a-pdf.pdf");
    EXPECT(open_pdf(not_pdf, NULL, &handle, &pages, &flags) == -linux_ebadmsg);
    close(not_pdf);
    const int empty = file_of([NSData data]);
    EXPECT(open_pdf(empty, NULL, &handle, &pages, &flags) == -linux_ebadmsg);
    close(empty);
    const int shapes = fixture("shapes.pdf");
    const int64_t size = size_of(shapes);
    EXPECT(table->open(table->context, shapes, size + 64, NULL, 0, &handle, &pages, &flags) == -linux_eio);
    close(shapes);
}

static void pages_are_drawn_where_the_matrix_puts_them(void) {
    const int fd = fixture("shapes.pdf");
    const int64_t size = size_of(fd);
    EXPECT(lseek(fd, 7, SEEK_SET) == 7);
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(table->open(table->context, fd, size, NULL, 0, &handle, &pages, &flags) == 0);
    Bitmap plain = bitmap(200, 100, 0);
    EXPECT(draw(handle, 0, &plain, identity) == 0);
    EXPECT(region(&plain, 0, 50, 100, 100, 0xff0000ff) && region(&plain, 100, 0, 200, 50, 0x0000ffff));
    EXPECT(region(&plain, 20, 10, 60, 40, 0x00ff00ff) && region(&plain, 140, 70, 180, 90, 0xffff00ff));
    EXPECT(region(&plain, 100, 50, 140, 100, 0));  // nothing there: the pixels stay
    const double half[6] = {0.5, 0, 100, 0, 0.5, 0};
    Bitmap moved = bitmap(200, 100, 0x808080ff);
    EXPECT(draw(handle, 0, &moved, half) == 0);
    EXPECT(region(&moved, 100, 25, 150, 50, 0xff0000ff) && region(&moved, 150, 0, 200, 25, 0x0000ffff));
    EXPECT(region(&moved, 0, 0, 100, 100, 0x808080ff) && region(&moved, 100, 50, 200, 100, 0x808080ff));
    Bitmap turned = bitmap(200, 100, 0);
    EXPECT(draw(handle, 1, &turned, identity) == 0);
    EXPECT(region(&turned, 0, 0, 20, 30, 0xff00ffff));  // the box's bottom left corner, shown at the top left
    EXPECT(region(&turned, 20, 0, 200, 100, 0) && region(&turned, 0, 30, 20, 100, 0));
    // Android 15 draws no annotation in either render mode, and neither does CoreGraphics: the third page's square
    // annotation, which has an appearance, leaves its area as it was; its content's black square is drawn.
    Bitmap third = bitmap(300, 300, 0);
    EXPECT(draw(handle, 2, &third, identity) == 0);
    EXPECT(region(&third, 20, 220, 80, 280, 0x000000ff) && region(&third, 200, 200, 280, 280, 0));
    EXPECT(lseek(fd, 0, SEEK_CUR) == 7);  // read at offsets only
    free(plain.pixels);
    free(moved.pixels);
    free(turned.pixels);
    free(third.pixels);
    table->close(table->context, handle);
    close(fd);
}

static void bands_draw_what_one_draw_does(void) {
    const int fd = fixture("shapes.pdf");
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    EXPECT(open_pdf(fd, NULL, &handle, &pages, &flags) == 0);
    const double twice[6] = {2.13, 0, 0.4, 0, 2.13, 0.3};  // off the pixel grid, so edges are blended
    Bitmap whole = bitmap(400, 200, 0), banded = bitmap(400, 200, 0);
    EXPECT(draw(handle, 2, &whole, twice) == 0);
    for (uint32_t top = 0; top < 200; top += 70) {
        const uint32_t rows = top + 70 <= 200 ? 70 : 200 - top;
        Bitmap band = {400, rows, banded.pixels + (size_t)top * 400 * 4};
        double shifted[6];
        memcpy(shifted, twice, sizeof shifted);
        shifted[5] -= top;
        EXPECT(draw(handle, 2, &band, shifted) == 0);
    }
    EXPECT(memcmp(whole.pixels, banded.pixels, (size_t)400 * 200 * 4) == 0);
    free(whole.pixels);
    free(banded.pixels);
    table->close(table->context, handle);
    close(fd);
}

/* A PDF of the objects `bodies` (numbered from 1, the catalog first), with its cross-reference table. */
static NSData *pdf_of(NSArray<NSString *> *bodies) {
    NSMutableData *out = [NSMutableData dataWithData:[@"%PDF-1.4\n" dataUsingEncoding:NSASCIIStringEncoding]];
    NSMutableArray<NSNumber *> *offsets = [NSMutableArray array];
    for (NSUInteger at = 0; at < bodies.count; at++) {
        [offsets addObject:@(out.length)];
        NSString *object = [NSString stringWithFormat:@"%lu 0 obj\n%@\nendobj\n", (unsigned long)at + 1, bodies[at]];
        [out appendData:[object dataUsingEncoding:NSASCIIStringEncoding]];
    }
    const NSUInteger xref = out.length;
    NSMutableString *tail = [NSMutableString stringWithFormat:@"xref\n0 %lu\n0000000000 65535 f \n",
                                                               (unsigned long)bodies.count + 1];
    for (NSNumber *offset in offsets) [tail appendFormat:@"%010lu 00000 n \n", offset.unsignedLongValue];
    [tail appendFormat:@"trailer\n<< /Size %lu /Root 1 0 R >>\nstartxref\n%lu\n%%%%EOF\n",
                       (unsigned long)bodies.count + 1, (unsigned long)xref];
    [out appendData:[tail dataUsingEncoding:NSASCIIStringEncoding]];
    return out;
}

static NSString *stream(NSString *dictionary, NSString *content) {
    return [NSString stringWithFormat:@"<< %@ /Length %lu >>\nstream\n%@\nendstream", dictionary,
                                      (unsigned long)content.length, content];
}

/* Opens `bytes`; then each page it says it has, up to 3 and the last, gives a size or -EBADMSG, and draws into a
   small bitmap at `scale` without a crash. */
static void survives(const char *what, NSData *bytes, double scale) {
    const int fd = file_of(bytes);
    uint64_t handle = 0;
    uint32_t pages = 0, flags = 0;
    const int opened = open_pdf(fd, NULL, &handle, &pages, &flags);
    if (opened != 0) {
        EXPECT(opened == -linux_ebadmsg);
        printf("  %s: not opened (EBADMSG)\n", what);
        close(fd);
        return;
    }
    const double matrix[6] = {scale, 0, 0, 0, scale, 0};
    for (uint32_t page = 0; page < pages && page < 4; page = page < 2 ? page + 1 : pages - 1) {
        struct apkrt_pdf_page size;
        const int sized = table->page(table->context, handle, page, &size);
        EXPECT(sized == 0 || sized == -linux_ebadmsg);
        Bitmap small = bitmap(64, 64, 0);
        const int drawn = draw(handle, page, &small, matrix);
        EXPECT(drawn == 0 || drawn == -linux_ebadmsg);
        free(small.pixels);
        if (page == pages - 1) break;
    }
    printf("  %s: %u pages, answered\n", what, pages);
    table->close(table->context, handle);
    close(fd);
}

static void hostile_pdfs_are_answered_without_a_crash(void) {
    NSString *box = @"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 1000000000 1000000000] /Contents 4 0 R >>";
    survives("a page of 10^9 points", pdf_of(@[
        @"<< /Type /Catalog /Pages 2 0 R >>", @"<< /Type /Pages /Kids [3 0 R] /Count 1 >>", box,
        stream(@"", @"1 0 0 rg 0 0 1000000000 1000000000 re f")
    ]), 1e-7);
    survives("a count the tree does not hold", pdf_of(@[
        @"<< /Type /Catalog /Pages 2 0 R >>", @"<< /Type /Pages /Kids [3 0 R] /Count 2000000000 >>",
        @"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>"
    ]), 1);
    survives("a form that draws itself", pdf_of(@[
        @"<< /Type /Catalog /Pages 2 0 R >>", @"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        [@"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] /Contents 4 0 R "
            stringByAppendingString:@"/Resources << /XObject << /X 5 0 R >> >> >>"],
        stream(@"", @"/X Do"),
        stream(@"/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources << /XObject << /X 5 0 R >> >>",
               @"0 0 1 rg 0 0 5 5 re f /X Do")
    ]), 1);
    survives("a page tree that holds itself", pdf_of(@[
        @"<< /Type /Catalog /Pages 2 0 R >>", @"<< /Type /Pages /Kids [2 0 R 3 0 R] /Count 2 >>",
        @"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>"
    ]), 1);
}

int main(void) {
    @autoreleasepool {
        table = minato_graphics_pdf_documents();
        documents_open_with_their_pages();
        a_page_without_a_media_box_is_letter();
        a_kid_that_is_no_page_is_empty();
        documents_read_their_own_descriptor();
        passwords_and_bytes_that_are_refused();
        pages_are_drawn_where_the_matrix_puts_them();
        bands_draw_what_one_draw_does();
        hostile_pdfs_are_answered_without_a_crash();
        EXPECT(minato_graphics_set_pdf_documents() == 0);
    }
    if (failures == 0) printf("graphics.pdf_document: ok\n");
    return failures == 0 ? 0 : 1;
}
