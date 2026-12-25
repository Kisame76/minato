package android.graphics.pdf.flags;

/**
 * The pdf module's feature flags, as aconfig's Java class names them, with Android 15's values (build/release's
 * aconfig/ap3a: both ENABLED, read-only). Written by hand: the module's flag declarations are not among the fetched
 * sources, and the pdf classes name only the FLAG_ constants (in @FlaggedApi).
 */
public final class Flags {
    public static final String FLAG_ENABLE_FORM_FILLING = "android.graphics.pdf.flags.enable_form_filling";
    public static final String FLAG_ENABLE_PDF_VIEWER = "android.graphics.pdf.flags.enable_pdf_viewer";

    private Flags() {
    }

    public static boolean enableFormFilling() {
        return true;
    }

    public static boolean enablePdfViewer() {
        return true;
    }
}
