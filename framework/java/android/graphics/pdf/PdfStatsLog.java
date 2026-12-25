package android.graphics.pdf;

/**
 * The pdf module's statsd atoms, which PdfEventLogger writes. On Android the generated class sends them to statsd,
 * which no app reads; Minato has no statsd, so write() does nothing. The values are ours (the atom declarations are
 * not among the fetched sources): only PdfEventLogger's own constants take them, inside the process.
 */
public final class PdfStatsLog {
    public static final int PDF_LOAD_REPORTED = 1;
    public static final int PDF_API_USAGE_REPORTED = 2;
    public static final int PDF_SEARCH_REPORTED = 3;

    public static final int PDF_LOAD_REPORTED__TYPE__UNKNOWN_TYPE = 0;
    public static final int PDF_LOAD_REPORTED__TYPE__LINEARIZED_TYPE = 1;
    public static final int PDF_LOAD_REPORTED__TYPE__NON_LINEARIZED_TYPE = 2;

    public static final int PDF_LOAD_REPORTED__LOAD_RESULT__RESULT_UNKNOWN = 0;
    public static final int PDF_LOAD_REPORTED__LOAD_RESULT__RESULT_LOADED = 1;
    public static final int PDF_LOAD_REPORTED__LOAD_RESULT__RESULT_ERROR = 2;
    public static final int PDF_LOAD_REPORTED__LOAD_RESULT__RESULT_WRONG_PASSWORD = 3;

    public static final int PDF_API_USAGE_REPORTED__API_TYPE__API_TYPE_UNKNOWN = 0;
    public static final int PDF_API_USAGE_REPORTED__API_TYPE__API_TYPE_SELECT_CONTENT = 1;

    public static final int PDF_API_USAGE_REPORTED__API_RESPONSE_STATUS__RESPONSE_UNKNOWN = 0;
    public static final int PDF_API_USAGE_REPORTED__API_RESPONSE_STATUS__RESPONSE_SUCCESS = 1;
    public static final int PDF_API_USAGE_REPORTED__API_RESPONSE_STATUS__RESPONSE_FAILURE = 2;

    private PdfStatsLog() {
    }

    /** An atom and its fields: nothing is sent. */
    public static void write(int code, Object... fields) {
    }
}
