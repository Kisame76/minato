/* graphics/host's PDF documents (android.graphics.pdf), which minato_graphics_set_providers gives the runtime
   (apkrt_set_pdf_documents, whose contract they keep): one CGPDFDocument of CoreGraphics' reader per document, in
   place of the pdfium that Android's framework-pdf links. Its bytes come through a direct data provider that reads the
   runtime's duplicate of the guest's file at offsets (pread): the guest's file offset never moves, no copy of the file
   is made, and what the reader keeps is the reader's, never a size taken from the file. A page is drawn with
   CGContextDrawPDFPage into a bitmap context on the runtime's staging (RGBA_8888 premultiplied, the bytes of Android's
   ARGB_8888 bitmap), over the pixels it holds, under the guest's matrix after the page's own crop box and /Rotate, so
   that the matrix sees the page as shown: origin top left, y down, in points. The runtime calls one function of a
   document at a time, on the guest's thread inside its syscall. The provider reads its own duplicate of the runtime's
   descriptor, which it closes when CoreGraphics lets the provider go, whenever that is. */
#define __STDC_WANT_LIB_EXT1__ 1  /* memset_s */
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "minato_graphics.h"

/* The runtime's answers are Linux's errnos: EBADMSG is 94 on Darwin. The others here are the same on both. */
enum { linux_ebadmsg = 74 };

/* The file a document reads: the provider's own duplicate of the runtime's descriptor and its size at OPEN; `failed`
   once a read came short (the file shrank) or failed, which turns OPEN's failure into -EIO, a file that could not be
   read, from -EBADMSG. */
struct source {
    int fd;
    int64_t size;
    int failed;
};

struct document {
    CGPDFDocumentRef pdf;
};

static size_t read_bytes(void *info, void *buffer, off_t position, size_t count) {
    struct source *source = info;
    if (position < 0 || position >= source->size) return 0;
    if ((uint64_t)count > (uint64_t)(source->size - position)) count = (size_t)(source->size - position);
    size_t done = 0;
    while (done < count) {
        const ssize_t got = pread(source->fd, (char *)buffer + done, count - done, position + (off_t)done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            source->failed = 1;
            break;
        }
        done += (size_t)got;
    }
    return done;
}

static void release_source(void *info) {
    struct source *source = info;
    close(source->fd);
    free(source);
}

static struct document *document_of(uint64_t handle) {
    return (struct document *)(uintptr_t)handle;
}

/* The document's /PrintScaling: pdfium's FPDF_VIEWERREF_GetPrintScaling, true unless it is /None. */
static int scales_for_printing(CGPDFDocumentRef pdf) {
    CGPDFDictionaryRef catalog = CGPDFDocumentGetCatalog(pdf), preferences = NULL;
    const char *scaling = NULL;
    if (catalog != NULL && CGPDFDictionaryGetDictionary(catalog, "ViewerPreferences", &preferences) &&
        CGPDFDictionaryGetName(preferences, "PrintScaling", &scaling) && strcmp(scaling, "None") == 0) {
        return 0;
    }
    return 1;
}

static int pdf_open(void *context, int fd, int64_t size, const char *password, size_t password_size,
                    uint64_t *handle, uint32_t *pages, uint32_t *flags) {
    (void)context;
    if (size <= 0) return -linux_ebadmsg;  // no byte of a PDF
    @autoreleasepool {
        struct source *source = calloc(1, sizeof *source);
        struct document *document = calloc(1, sizeof *document);
        if (source == NULL || document == NULL) {
            free(source);
            free(document);
            return -ENOMEM;
        }
        source->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        source->size = size;
        if (source->fd < 0) {
            free(source);
            free(document);
            return -EMFILE;
        }
        const CGDataProviderDirectCallbacks callbacks = {0, NULL, NULL, read_bytes, release_source};
        CGDataProviderRef provider = CGDataProviderCreateDirect(source, size, &callbacks);
        if (provider == NULL) {
            close(source->fd);
            free(source);
            free(document);
            return -ENOMEM;
        }
        CGPDFDocumentRef pdf = CGPDFDocumentCreateWithProvider(provider);
        const int failed = source->failed;  // before the provider's release, which may free the source
        CGDataProviderRelease(provider);    // the document keeps it while it lives
        if (pdf == NULL || failed) {
            CGPDFDocumentRelease(pdf);
            free(document);
            return failed ? -EIO : -linux_ebadmsg;
        }
        if (CGPDFDocumentIsEncrypted(pdf) && !CGPDFDocumentIsUnlocked(pdf)) {
            char key[APKRT_PDF_MAX_PASSWORD + 1];
            int opened = 0;
            if (password != NULL && password_size < sizeof key) {
                memcpy(key, password, password_size);
                key[password_size] = '\0';
                opened = CGPDFDocumentUnlockWithPassword(pdf, key);
                memset_s(key, sizeof key, 0, sizeof key);
            }
            if (!opened) {
                CGPDFDocumentRelease(pdf);
                free(document);
                return -EACCES;
            }
        }
        const size_t count = CGPDFDocumentGetNumberOfPages(pdf);
        if (count > UINT32_MAX) {
            CGPDFDocumentRelease(pdf);
            free(document);
            return -linux_ebadmsg;
        }
        document->pdf = pdf;
        *handle = (uint64_t)(uintptr_t)document;
        *pages = (uint32_t)count;
        *flags = scales_for_printing(pdf) ? APKRT_PDF_SCALE_FOR_PRINTING : 0;
        return 0;
    }
}

/* The page's box and its /Rotate as 0, 90, 180 or 270: the crop box, which CoreGraphics bounds by the media box, and
   for a page whose media box is missing or empty US Letter (612 x 792), as pdfium's CPDF_Page::UpdateDimensions has
   it (its crop box is then not read). */
static CGRect page_box(CGPDFPageRef page, uint32_t *rotation) {
    const int angle = ((CGPDFPageGetRotationAngle(page) % 360) + 360) % 360;
    *rotation = angle % 90 == 0 ? (uint32_t)angle : 0;
    const CGRect media = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
    if (CGRectIsEmpty(media) || !isfinite(media.size.width) || !isfinite(media.size.height)) {
        return CGRectMake(0, 0, 612, 792);
    }
    return CGPDFPageGetBoxRect(page, kCGPDFCropBox);
}

static int pdf_page(void *context, uint64_t handle, uint32_t index, struct apkrt_pdf_page *size) {
    (void)context;
    @autoreleasepool {
        CGPDFPageRef page = CGPDFDocumentGetPage(document_of(handle)->pdf, (size_t)index + 1);
        if (page == NULL) {
            // A kid the page count names that is no page (a page tree that lists itself): 0 x 0, as pdfium gives it.
            size->width = size->height = 0;
            size->rotation = 0;
            return 0;
        }
        const CGRect box = page_box(page, &size->rotation);
        const int turned = size->rotation == 90 || size->rotation == 270;
        size->width = turned ? box.size.height : box.size.width;
        size->height = turned ? box.size.width : box.size.height;
        return 0;
    }
}

/* From the PDF's user space to the page as shown (origin top left, y down, points), for the box at (x, y) of w x h
   and the clockwise rotation: at 90 the box's bottom left corner is shown at the top left. */
static CGAffineTransform shown_from_user(CGRect box, uint32_t rotation) {
    const CGFloat x = box.origin.x, y = box.origin.y, w = box.size.width, h = box.size.height;
    switch (rotation) {
        case 90:
            return CGAffineTransformMake(0, 1, 1, 0, -y, -x);
        case 180:
            return CGAffineTransformMake(-1, 0, 0, 1, w + x, -y);
        case 270:
            return CGAffineTransformMake(0, -1, -1, 0, h + y, w + x);
        default:
            return CGAffineTransformMake(1, 0, 0, -1, -x, h + y);
    }
}

static int pdf_render(void *context, uint64_t handle, uint32_t index, const struct apkrt_pdf_target *target) {
    (void)context;
    @autoreleasepool {
        CGPDFPageRef page = CGPDFDocumentGetPage(document_of(handle)->pdf, (size_t)index + 1);
        if (page == NULL) return 0;  // nothing to draw, as for the page of 0 x 0 above
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef cg = CGBitmapContextCreate(target->pixels, target->width, target->height, 8, target->stride,
                                                space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast |
                                                           kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(space);
        if (cg == NULL) return -ENOMEM;
        // The bitmap's pixels as Android's: origin top left, y down.
        CGContextTranslateCTM(cg, 0, target->height);
        CGContextScaleCTM(cg, 1, -1);
        // The guest's matrix (Matrix's order: MSCALE_X, MSKEW_X, MTRANS_X, MSKEW_Y, MSCALE_Y, MTRANS_Y), then the page.
        const double *m = target->matrix;
        CGContextConcatCTM(cg, CGAffineTransformMake(m[0], m[3], m[1], m[4], m[2], m[5]));
        uint32_t rotation = 0;
        const CGRect box = page_box(page, &rotation);
        if (CGRectIsEmpty(box) || !isfinite(box.origin.x) || !isfinite(box.origin.y) || !isfinite(box.size.width) ||
            !isfinite(box.size.height)) {
            CGContextRelease(cg);
            return 0;  // nothing of the page to draw: the bitmap keeps its pixels
        }
        CGContextConcatCTM(cg, shown_from_user(box, rotation));
        CGContextClipToRect(cg, box);
        CGContextDrawPDFPage(cg, page);  // the same for the screen and for printing (APKRT_PDF_RENDER_PRINT)
        CGContextRelease(cg);
        return 0;
    }
}

static void pdf_close(void *context, uint64_t handle) {
    (void)context;
    @autoreleasepool {
        struct document *document = document_of(handle);
        CGPDFDocumentRelease(document->pdf);
        free(document);
    }
}

static const struct apkrt_pdf_documents functions = {pdf_open, pdf_page, pdf_render, pdf_close, NULL};

const struct apkrt_pdf_documents *minato_graphics_pdf_documents(void) {
    return &functions;
}

int minato_graphics_set_pdf_documents(void) {
    return apkrt_set_pdf_documents(&functions) == 0 ? 0 : -1;
}
