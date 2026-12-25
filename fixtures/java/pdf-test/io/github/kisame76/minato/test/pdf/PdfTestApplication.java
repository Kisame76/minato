package io.github.kisame76.minato.test.pdf;

import android.app.Application;
import android.graphics.Bitmap;
import android.graphics.Matrix;
import android.graphics.Rect;
import android.graphics.pdf.LoadParams;
import android.graphics.pdf.PdfRenderer;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.concurrent.Callable;

/**
 * The test of android.graphics.pdf.PdfRenderer: it opens the PDFs of its assets
 * (tools/make-pdf-fixtures.py writes them; copied into the files folder first, as PdfRenderer needs a seekable
 * descriptor of the whole file), logs the page counts and sizes, every refusal of the renderer's rules with its
 * exception, and renders pages into bitmaps. A render is checked by regions, not pixel by pixel: each rectangle the PDF
 * fills must have its color on every pixel 2 px inside its edges (a channel may differ by 2), pixels outside the clip
 * and outside the page's content must keep what the bitmap held, and the edges themselves are left out, since
 * renderers anti-alias them differently. Only public API (LoadParams is API 35's). From Application.onCreate, on the
 * main thread, it logs with the tag pdf-test and ends with "done"; tools/android-reference.sh compares it with
 * fixtures/expected/pdf-test.logcat.
 */
public class PdfTestApplication extends Application {
    private static final String TAG = "pdf-test";
    private static final int TRANSPARENT = 0x00000000, GRAY = 0xff808080;
    private static final int RED = 0xffff0000, BLUE = 0xff0000ff, GREEN = 0xff00ff00, YELLOW = 0xffffff00;
    private static final int MAGENTA = 0xffff00ff, BLACK = 0xff000000;

    @Override
    public void onCreate() {
        super.onCreate();
        try {
            File shapes = copy("shapes.pdf"), plain = copy("plain.pdf"), locked = copy("locked.pdf");
            File notPdf = copy("not-a-pdf.pdf"), noBox = copy("no-box.pdf");
            documents(shapes, plain);
            noBox(noBox);
            hostile(copy("xref-loop.pdf"), copy("pages-loop.pdf"), copy("shared-pages.pdf"), manyPages());
            opening(locked, notPdf);
            rules(shapes);
            renders(shapes);
        } catch (Exception e) {
            Log.i(TAG, "failed: " + e);
        }
        Log.i(TAG, "done");
    }

    private File copy(String name) throws IOException {
        File file = new File(getFilesDir(), name);
        try (InputStream in = getAssets().open(name); OutputStream out = new FileOutputStream(file)) {
            byte[] buffer = new byte[4096];
            for (int read; (read = in.read(buffer)) > 0; ) out.write(buffer, 0, read);
        }
        return file;
    }

    private static ParcelFileDescriptor open(File file) throws IOException {
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    private static String outcome(Callable<Object> call) {
        try {
            return String.valueOf(call.call());
        } catch (Throwable e) {
            return e.getClass().getName() + ": " + e.getMessage();
        }
    }

    /** A page without a /MediaBox: the size the renderer gives it. */
    private void noBox(File noBox) throws IOException {
        try (PdfRenderer renderer = new PdfRenderer(open(noBox));
                PdfRenderer.Page page = renderer.openPage(0)) {
            Log.i(TAG, "no-box.pdf: page 0: " + page.getWidth() + " x " + page.getHeight());
        }
    }

    /** Each page's size, or what the page throws, of the pages at `indices` that the document has. */
    private static String pages(PdfRenderer renderer, int... indices) {
        StringBuilder out = new StringBuilder(renderer.getPageCount() + " pages");
        for (int index : indices) {
            if (index >= renderer.getPageCount()) continue;
            out.append("; page ").append(index).append(": ").append(outcome(() -> {
                try (PdfRenderer.Page page = renderer.openPage(index)) {
                    return page.getWidth() + " x " + page.getHeight();
                }
            }));
        }
        return out.toString();
    }

    /** 100,000 pages, each its own object, of one shared content stream: a well-formed file of about 12 MB. */
    private File manyPages() throws IOException {
        final int count = 100000;
        File file = new File(getFilesDir(), "many-pages.pdf");
        byte[] content = "1 0 0 rg 0 0 200 100 re f\n".getBytes(StandardCharsets.US_ASCII);
        long[] offsets = new long[count + 3];
        try (CountingStream out = new CountingStream(new FileOutputStream(file))) {
            out.text("%PDF-1.4\n");
            offsets[0] = out.count;
            out.text("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
            offsets[1] = out.count;
            out.text("2 0 obj\n<< /Type /Pages /Kids [");
            for (int i = 0; i < count; i++) out.text((i == 0 ? "" : " ") + (i + 4) + " 0 R");
            out.text("] /Count " + count + " >>\nendobj\n");
            offsets[2] = out.count;
            out.text("3 0 obj\n<< /Length " + content.length + " >>\nstream\n");
            out.write(content);
            out.text("\nendstream\nendobj\n");
            for (int i = 0; i < count; i++) {
                offsets[i + 3] = out.count;
                out.text((i + 4) + " 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 3 0 R >>"
                        + "\nendobj\n");
            }
            long xref = out.count;
            out.text("xref\n0 " + (count + 4) + "\n0000000000 65535 f \n");
            for (long offset : offsets) out.text(String.format(Locale.ROOT, "%010d 00000 n \n", offset));
            out.text("trailer\n<< /Size " + (count + 4) + " /Root 1 0 R >>\nstartxref\n" + xref + "\n%%EOF\n");
        }
        return file;
    }

    /** A file's stream that counts what it wrote, for the cross-reference table's offsets. */
    private static final class CountingStream extends java.io.BufferedOutputStream {
        long count;

        CountingStream(OutputStream out) {
            super(out, 1 << 16);
        }

        @Override
        public synchronized void write(byte[] bytes, int offset, int length) throws IOException {
            super.write(bytes, offset, length);
            count += length;
        }

        void text(String text) throws IOException {
            write(text.getBytes(StandardCharsets.US_ASCII));
        }
    }

    /**
     * Files built to make a parser loop or blow up (tools/make-pdf-fixtures.py): a cross-reference section that names
     * itself as the previous one, a page tree that lists itself among its kids, and 100,000 pages that are one page
     * object listed ten times on each of five levels; and 100,000 well-formed pages (manyPages). Each opens, or is
     * refused, without a hang. Android's pdfium opens the shared pages as 100,000 and CoreGraphics refuses the file,
     * so that answer is a line of pdf-test-device, which is only shown; the checked line says that it came.
     */
    private void hostile(File xrefLoop, File pagesLoop, File sharedPages, File manyPages) {
        Log.i(TAG, "xref-loop.pdf: " + outcome(() -> {
            try (PdfRenderer renderer = new PdfRenderer(open(xrefLoop))) {
                return pages(renderer, 0);
            }
        }));
        Log.i(TAG, "pages-loop.pdf: " + outcome(() -> {
            try (PdfRenderer renderer = new PdfRenderer(open(pagesLoop))) {
                return pages(renderer, 0, 1);
            }
        }));
        Log.i(TAG + "-device", "shared-pages.pdf: " + outcome(() -> {
            try (PdfRenderer renderer = new PdfRenderer(open(sharedPages))) {
                return pages(renderer, 0, 99999);
            }
        }));
        Log.i(TAG, "shared-pages.pdf: answered");
        Log.i(TAG, "many-pages.pdf: " + outcome(() -> {
            try (PdfRenderer renderer = new PdfRenderer(open(manyPages))) {
                return pages(renderer, 0, 99999);
            }
        }));
    }

    private void documents(File shapes, File plain) throws IOException {
        try (PdfRenderer renderer = new PdfRenderer(open(shapes))) {
            Log.i(TAG, "shapes.pdf: " + renderer.getPageCount() + " pages, scale for printing "
                    + renderer.shouldScaleForPrinting());
            // API 35: the file's first object is no linearization dictionary, and it has no form.
            Log.i(TAG, "shapes.pdf: linearization type " + renderer.getDocumentLinearizationType()
                    + ", form type " + renderer.getPdfFormType());
            for (int i = 0; i < renderer.getPageCount(); ++i) {
                try (PdfRenderer.Page page = renderer.openPage(i)) {
                    Log.i(TAG, "page " + page.getIndex() + ": " + page.getWidth() + " x " + page.getHeight());
                }
            }
        }
        try (PdfRenderer renderer = new PdfRenderer(open(plain))) {
            Log.i(TAG, "plain.pdf: " + renderer.getPageCount() + " pages, scale for printing "
                    + renderer.shouldScaleForPrinting());
        }
    }

    private void opening(File locked, File notPdf) throws IOException {
        Log.i(TAG, "locked.pdf: " + outcome(() -> new PdfRenderer(open(locked)).getPageCount()));
        Log.i(TAG, "locked.pdf, wrong password: " + outcome(() -> new PdfRenderer(open(locked),
                new LoadParams.Builder().setPassword("harbour").build()).getPageCount()));
        Log.i(TAG, "locked.pdf, user password: " + outcome(() -> {
            try (PdfRenderer renderer = new PdfRenderer(open(locked),
                    new LoadParams.Builder().setPassword("minato").build())) {
                Bitmap bitmap = Bitmap.createBitmap(200, 100, Bitmap.Config.ARGB_8888);
                try (PdfRenderer.Page page = renderer.openPage(0)) {
                    page.render(bitmap, null, null, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
                }
                return renderer.getPageCount() + " page, " + region(bitmap, 0, 50, 100, 100, RED);
            }
        }));
        Log.i(TAG, "not-a-pdf.pdf: " + outcome(() -> new PdfRenderer(open(notPdf)).getPageCount()));
        Log.i(TAG, "a pipe: " + outcome(() -> {
            ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
            pipe[1].close();
            return new PdfRenderer(pipe[0]).getPageCount();
        }));
        Log.i(TAG, "null: " + outcome(() -> new PdfRenderer(null).getPageCount()));
    }

    private void rules(File shapes) throws IOException {
        PdfRenderer renderer = new PdfRenderer(open(shapes));
        Log.i(TAG, "openPage(-1): " + outcome(() -> renderer.openPage(-1)));
        Log.i(TAG, "openPage(3): " + outcome(() -> renderer.openPage(3)));
        PdfRenderer.Page first = renderer.openPage(0);
        Log.i(TAG, "a second page while one is open: " + outcome(() -> {
            PdfRenderer.Page second = renderer.openPage(1);
            int index = second.getIndex();
            second.close();
            return "page " + index;
        }));
        Bitmap bitmap = Bitmap.createBitmap(200, 100, Bitmap.Config.ARGB_8888);
        Log.i(TAG, "RGB_565: " + outcome(() -> {
            first.render(Bitmap.createBitmap(200, 100, Bitmap.Config.RGB_565), null, null,
                    PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
            return "rendered";
        }));
        Log.i(TAG, "a clip outside the bitmap: " + outcome(() -> {
            first.render(bitmap, new Rect(150, 50, 250, 150), null, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
            return "rendered";
        }));
        Log.i(TAG, "a perspective matrix: " + outcome(() -> {
            Matrix perspective = new Matrix();
            perspective.setValues(new float[] {1, 0, 0, 0, 1, 0, 0.001f, 0, 1});
            first.render(bitmap, null, perspective, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
            return "rendered";
        }));
        Log.i(TAG, "both render modes: " + outcome(() -> {
            first.render(bitmap, null, null, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY
                    | PdfRenderer.Page.RENDER_MODE_FOR_PRINT);
            return "rendered";
        }));
        Log.i(TAG, "render mode 0: " + outcome(() -> {
            first.render(bitmap, null, null, 0);
            return "rendered";
        }));
        Log.i(TAG, "a page closed: " + outcome(() -> {
            first.close();
            return "closed";
        }));
        Log.i(TAG, "a page closed twice: " + outcome(() -> {
            first.close();
            return "closed";
        }));
        Log.i(TAG, "render on a closed page: " + outcome(() -> {
            first.render(bitmap, null, null, PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY);
            return "rendered";
        }));
        PdfRenderer.Page open = renderer.openPage(2);
        Log.i(TAG, "close with a page open: " + outcome(() -> {
            renderer.close();
            return "closed";
        }));
        Log.i(TAG, "that page's index after close: " + outcome(open::getIndex));
        Log.i(TAG, "that page closed after close: " + outcome(() -> {
            open.close();
            return "closed";
        }));
        Log.i(TAG, "getPageCount after close: " + outcome(renderer::getPageCount));
        Log.i(TAG, "openPage after close: " + outcome(() -> renderer.openPage(0)));
        Log.i(TAG, "close twice: " + outcome(() -> {
            renderer.close();
            return "closed";
        }));
    }

    private void renders(File shapes) throws IOException {
        try (PdfRenderer renderer = new PdfRenderer(open(shapes))) {
            // Page 0 at 1:1 over transparent pixels: the four rectangles, and nothing drawn where the page has none.
            final int display = PdfRenderer.Page.RENDER_MODE_FOR_DISPLAY;
            Bitmap plain = render(renderer, 0, 200, 100, TRANSPARENT, null, null, display);
            Log.i(TAG, "page 0, 200 x 100: " + rectangles(plain, 1) + "; empty "
                    + region(plain, 100, 50, 140, 100, TRANSPARENT));
            // The default transform at twice the size.
            Bitmap twice = render(renderer, 0, 400, 200, TRANSPARENT, null, null, display);
            Log.i(TAG, "page 0, 400 x 200: " + rectangles(twice, 2));
            // A clip: outside it the gray stays.
            Bitmap clipped = render(renderer, 0, 200, 100, GRAY, new Rect(50, 25, 150, 75), null, display);
            Log.i(TAG, "page 0, clip [50,25][150,75]: red " + region(clipped, 50, 50, 100, 75, RED) + ", blue "
                    + region(clipped, 100, 25, 150, 50, BLUE) + ", outside " + region(clipped, 0, 0, 50, 100, GRAY)
                    + " " + region(clipped, 150, 0, 200, 100, GRAY) + " " + region(clipped, 50, 0, 150, 25, GRAY)
                    + " " + region(clipped, 50, 75, 150, 100, GRAY));
            // A matrix: half the size, moved right by 100 px.
            Matrix half = new Matrix();
            half.setScale(0.5f, 0.5f);
            half.postTranslate(100, 0);
            Bitmap moved = render(renderer, 0, 200, 100, TRANSPARENT, null, half, display);
            Log.i(TAG, "page 0, scale 0.5, translate 100: red " + region(moved, 100, 25, 150, 50, RED) + ", blue "
                    + region(moved, 150, 0, 200, 25, BLUE) + ", left " + region(moved, 0, 0, 100, 100, TRANSPARENT)
                    + ", below " + region(moved, 100, 50, 200, 100, TRANSPARENT));
            // The page turned by /Rotate 90: where its corner rectangle lands, in each quadrant of a 200 x 100 bitmap.
            Bitmap turned = render(renderer, 1, 200, 100, TRANSPARENT, null, null, display);
            Log.i(TAG, "page 1, 200 x 100: " + quadrants(turned));
            // The third page in both modes: the black square of its content, and the square annotation's area.
            for (int mode : new int[] {display, PdfRenderer.Page.RENDER_MODE_FOR_PRINT}) {
                Bitmap third = render(renderer, 2, 300, 300, TRANSPARENT, null, null, mode);
                Log.i(TAG, "page 2, mode " + mode + ": black " + region(third, 20, 220, 80, 280, BLACK)
                        + ", annotation " + colors(third, 200, 200, 280, 280));
            }
        }
    }

    private static Bitmap render(PdfRenderer renderer, int index, int width, int height, int fill, Rect clip,
            Matrix transform, int mode) {
        Bitmap bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        bitmap.eraseColor(fill);
        try (PdfRenderer.Page page = renderer.openPage(index)) {
            page.render(bitmap, clip, transform, mode);
        }
        return bitmap;
    }

    /** The four rectangles of tools/make-pdf-fixtures.py at `scale`, in the bitmap's space (y down). */
    private static String rectangles(Bitmap bitmap, int scale) {
        return "red " + region(bitmap, 0, 50 * scale, 100 * scale, 100 * scale, RED)
                + ", blue " + region(bitmap, 100 * scale, 0, 200 * scale, 50 * scale, BLUE)
                + ", green " + region(bitmap, 20 * scale, 10 * scale, 60 * scale, 40 * scale, GREEN)
                + ", yellow " + region(bitmap, 140 * scale, 70 * scale, 180 * scale, 90 * scale, YELLOW);
    }

    /** "ok" when every pixel 2 px inside [left, right) x [top, bottom) is `color` within 2 per channel. */
    private static String region(Bitmap bitmap, int left, int top, int right, int bottom, int color) {
        int differ = 0, first = 0, firstX = 0, firstY = 0;
        for (int y = top + 2; y < bottom - 2; ++y) {
            for (int x = left + 2; x < right - 2; ++x) {
                int pixel = bitmap.getPixel(x, y);
                if (!close(pixel, color)) {
                    if (differ++ == 0) {
                        first = pixel;
                        firstX = x;
                        firstY = y;
                    }
                }
            }
        }
        return differ == 0 ? "ok" : differ + " differ, first (" + firstX + "," + firstY + ") "
                + String.format("%08x", first);
    }

    private static boolean close(int a, int b) {
        for (int shift = 0; shift < 32; shift += 8) {
            if (Math.abs(((a >>> shift) & 0xff) - ((b >>> shift) & 0xff)) > 2) return false;
        }
        return true;
    }

    /** The colors of the named set that the region inside its 2 px border holds, in order of first appearance. */
    private static String colors(Bitmap bitmap, int left, int top, int right, int bottom) {
        StringBuilder seen = new StringBuilder();
        int[] named = {TRANSPARENT, MAGENTA, BLACK, RED, BLUE, GREEN, YELLOW};
        String[] names = {"transparent", "magenta", "black", "red", "blue", "green", "yellow"};
        boolean[] found = new boolean[named.length];
        boolean other = false;
        for (int y = top + 2; y < bottom - 2; ++y) {
            for (int x = left + 2; x < right - 2; ++x) {
                int pixel = bitmap.getPixel(x, y);
                boolean matched = false;
                for (int i = 0; i < named.length; ++i) {
                    if (close(pixel, named[i])) {
                        matched = true;
                        if (!found[i]) {
                            found[i] = true;
                            seen.append(seen.length() == 0 ? "" : "+").append(names[i]);
                        }
                    }
                }
                other |= !matched;
            }
        }
        return seen + (other ? "+other" : "");
    }

    /** The colors of each quadrant of the bitmap: top left, top right, bottom left, bottom right. */
    private static String quadrants(Bitmap bitmap) {
        int w = bitmap.getWidth(), h = bitmap.getHeight();
        return "top left " + colors(bitmap, 0, 0, w / 2, h / 2) + ", top right " + colors(bitmap, w / 2, 0, w, h / 2)
                + ", bottom left " + colors(bitmap, 0, h / 2, w / 2, h) + ", bottom right "
                + colors(bitmap, w / 2, h / 2, w, h);
    }
}
