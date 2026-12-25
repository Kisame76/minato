// libpdfclient.so: the natives of android.graphics.pdf.PdfDocumentProxy, which framework-pdf's PdfProcessor loads by
// System.loadLibrary("pdfclient"), as Android 15's MediaProvider module ships them over pdfium. Ours read and draw
// through the runtime's pdf call (APKRT_NR_PDF, guest_interface.h: CoreGraphics' PDF reader on the iPhone and the
// Mac), with the contract of the module's pdfClient natives at the tag: createFromFd takes the descriptor and keeps it
// until destroy (closed on a failed load too) and answers a LoadPdfResult with pdfium's status numbers (PdfStatus),
// pages are measured in whole points (pdfium's FPDF_GetPageWidth, cut to an int), render draws into the Bitmap's own
// pixels with the clip and the affine Matrix it is given and answers false for a matrix with perspective, and
// retainPage and releasePage only keep pdfium's page cache, which Minato does not have.
// Not in Minato yet, each logged once as "Unwritten" with what it answers: the text, links, image text and form calls,
// and saveAs without its password (cloneWithoutSecurity).
#define LOG_TAG "pdf_document_jni"  // pdfClient's, for its lines

#include <android/bitmap.h>
#include <errno.h>
#include <jni.h>
#include <log/log.h>
#include <nativehelper/JNIHelp.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>

#include "APKRuntime/guest_interface.h"
#include "linearized.h"

namespace {

constexpr const char *kProxy = "android/graphics/pdf/PdfDocumentProxy";
constexpr const char *kResult = "android/graphics/pdf/models/jni/LoadPdfResult";

// pdfClient's Status (document.h), which LoadPdfResult maps to PdfStatus by number.
enum Status { kLoaded = 2, kRequiresPassword = 1, kPdfError = 3, kFileError = 4 };
// PdfRenderer.Page's RENDER_MODE_FOR_PRINT.
constexpr jint kRenderForPrint = 2;

struct Document {
    uint64_t id = 0;
    int fd = -1;              // the descriptor createFromFd took, closed by destroy
    uint32_t flags = 0;       // OPEN's APKRT_PDF_SCALE_FOR_PRINTING
    bool linearized = false;  // pdfium's FPDFAvail_IsLinearized, by the header rule of linearized.h
};

struct {
    jfieldID pointer;                 // PdfDocumentProxy.mPdfDocPtr
    jclass proxy, result;             // global
    jmethodID proxyInit, resultInit;  // PdfDocumentProxy(long, int), LoadPdfResult(int, PdfDocumentProxy, float)
} gJni;

long pdf(apkrt_pdf_op op, apkrt_pdf *record) {
    return syscall(APKRT_NR_PDF, op, record) == 0 ? 0 : -errno;
}

Document *document(JNIEnv *env, jobject proxy) {
    return reinterpret_cast<Document *>(env->GetLongField(proxy, gJni.pointer));
}

// The "Unwritten" line of a call Minato does not answer yet (com.android.minato.services.Unwritten's form), once each.
void unwritten(std::atomic<bool> &logged, const char *method, const char *returns) {
    if (!logged.exchange(true)) {
        ALOGW("Unwritten: android.graphics.pdf.PdfDocumentProxy.%s is not implemented, returns %s", method, returns);
    }
}

jobject createFromFd(JNIEnv *env, jclass, jint fd, jstring jpassword) {
    struct stat st {};
    const float sizeInKb = fstat(fd, &st) == 0 ? static_cast<float>(st.st_size) / 1024.0f : 0.0f;
    auto *doc = new (std::nothrow) Document;
    apkrt_pdf record {};
    long result = -ENOMEM;
    if (doc != nullptr) {
        record.fd = fd;
        const char *password = jpassword == nullptr ? nullptr : env->GetStringUTFChars(jpassword, nullptr);
        if (jpassword != nullptr && password == nullptr) {
            delete doc;
            close(fd);
            return nullptr;  // OutOfMemoryError pending
        }
        if (password != nullptr) {
            record.data = reinterpret_cast<uintptr_t>(password);
            record.size = strlen(password);
        }
        result = pdf(APKRT_PDF_OPEN, &record);
        if (password != nullptr) {
            env->ReleaseStringUTFChars(jpassword, password);
        }
    }
    Status status = kLoaded;
    if (result == -EACCES || (result == -EINVAL && record.size != 0)) {
        status = kRequiresPassword;  // pdfium refuses a password it cannot take as a wrong one
    } else if (result == -EBADMSG) {
        status = kPdfError;
    } else if (result != 0) {
        status = kFileError;
    }
    jobject proxy = nullptr;
    if (status == kLoaded) {
        doc->id = record.id;
        doc->fd = fd;
        doc->flags = record.flags;
        doc->linearized = minato::pdf::linearized(fd, st.st_size);
        proxy = env->NewObject(gJni.proxy, gJni.proxyInit, reinterpret_cast<jlong>(doc),
                               static_cast<jint>(record.pages));
        if (proxy == nullptr) {
            pdf(APKRT_PDF_CLOSE, &record);
            delete doc;
            close(fd);
            return nullptr;
        }
    } else {
        delete doc;
        close(fd);
    }
    jobject loaded = env->NewObject(gJni.result, gJni.resultInit, static_cast<jint>(status), proxy, sizeInKb);
    if (loaded == nullptr && proxy != nullptr) {  // no one will destroy the document: let it go here
        pdf(APKRT_PDF_CLOSE, &record);
        delete doc;
        close(fd);
    }
    return loaded;
}

void destroy(JNIEnv *env, jobject thiz) {
    Document *doc = document(env, thiz);
    if (doc == nullptr) {
        return;
    }
    apkrt_pdf record {};
    record.id = doc->id;
    pdf(APKRT_PDF_CLOSE, &record);
    close(doc->fd);
    delete doc;
    env->SetLongField(thiz, gJni.pointer, 0);
}

// pdfium writes the document out again; with no edits (Minato keeps none: the form calls are Unwritten) the file's
// own bytes are the same document. The descriptor is the callee's, closed at the end, as pdfClient's FDCloser does.
jboolean saveToFd(JNIEnv *env, jobject thiz, jint out) {
    Document *doc = document(env, thiz);
    constexpr size_t kChunk = 64 * 1024;
    std::unique_ptr<char[]> buffer(new (std::nothrow) char[kChunk]);
    bool ok = doc != nullptr && buffer != nullptr;
    for (off_t offset = 0; ok;) {
        const ssize_t got = pread(doc->fd, buffer.get(), kChunk, offset);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            ok = got == 0;
            break;
        }
        for (ssize_t done = 0; ok && done < got;) {
            const ssize_t put = write(out, buffer.get() + done, static_cast<size_t>(got - done));
            if (put < 0 && errno == EINTR) {
                continue;
            }
            ok = put > 0;
            done += put > 0 ? put : 0;
        }
        offset += got;
    }
    close(out);
    return ok;
}

bool page(JNIEnv *env, jobject thiz, jint index, apkrt_pdf *record) {
    Document *doc = document(env, thiz);
    if (doc == nullptr || index < 0) {
        return false;
    }
    record->id = doc->id;
    record->page = static_cast<uint32_t>(index);
    return pdf(APKRT_PDF_PAGE, record) == 0;
}

jint pageWidth(JNIEnv *env, jobject thiz, jint index) {
    apkrt_pdf record {};
    return page(env, thiz, index, &record) ? static_cast<jint>(record.page_width) : 0;
}

jint pageHeight(JNIEnv *env, jobject thiz, jint index) {
    apkrt_pdf record {};
    return page(env, thiz, index, &record) ? static_cast<jint>(record.page_height) : 0;
}

jboolean render(JNIEnv *env, jobject thiz, jint index, jobject bitmap, jint left, jint top, jint right, jint bottom,
                jfloatArray jtransform, jint mode, jint, jboolean) {
    Document *doc = document(env, thiz);
    if (doc == nullptr || index < 0 || jtransform == nullptr || env->GetArrayLength(jtransform) < 9) {
        return false;
    }
    float m[9];
    env->GetFloatArrayRegion(jtransform, 0, 9, m);
    if (m[6] != 0 || m[7] != 0 || m[8] != 1) {
        ALOGE("Non-affine transform provided");
        return false;
    }
    AndroidBitmapInfo info {};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return false;
    }
    void *pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS) {
        ALOGE("Couldn't get bitmap pixel address");
        return false;
    }
    apkrt_pdf record {};
    record.id = doc->id;
    record.page = static_cast<uint32_t>(index);
    record.data = reinterpret_cast<uintptr_t>(pixels);
    record.size = static_cast<uint64_t>(info.stride) * info.height;
    record.width = info.width;
    record.height = info.height;
    record.stride = info.stride;
    record.left = left;
    record.top = top;
    record.right = right;
    record.bottom = bottom;
    // Matrix.getValues' order: MSCALE_X, MSKEW_X, MTRANS_X, MSKEW_Y, MSCALE_Y, MTRANS_Y, the call's.
    for (int i = 0; i < 6; i++) {
        record.matrix[i] = m[i];
    }
    record.flags = mode == kRenderForPrint ? APKRT_PDF_RENDER_PRINT : 0;
    const long result = pdf(APKRT_PDF_RENDER, &record);
    AndroidBitmap_unlockPixels(env, bitmap);
    return result == 0;
}

void retainPage(JNIEnv *, jobject, jint) {
}

void releasePage(JNIEnv *, jobject, jint) {
}

jboolean isPdfLinearized(JNIEnv *env, jobject thiz) {
    Document *doc = document(env, thiz);
    return doc != nullptr && doc->linearized;
}

jboolean scaleForPrinting(JNIEnv *env, jobject thiz) {
    Document *doc = document(env, thiz);
    return doc != nullptr && (doc->flags & APKRT_PDF_SCALE_FOR_PRINTING) != 0;
}

// --- Not written yet: each logs once and answers what pdfClient gives for a page with nothing on it

jboolean cloneWithoutSecurity(JNIEnv *, jobject, jint out) {
    static std::atomic<bool> logged;
    unwritten(logged, "cloneWithoutSecurity(int)", "false");
    close(out);
    return false;
}

jstring getPageText(JNIEnv *env, jobject, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getPageText(int)", "\"\"");
    return env->NewStringUTF("");
}

jobject emptyList(JNIEnv *env) {
    jclass type = env->FindClass("java/util/ArrayList");
    if (type == nullptr) {
        return nullptr;
    }
    jmethodID init = env->GetMethodID(type, "<init>", "()V");
    jobject list = init == nullptr ? nullptr : env->NewObject(type, init);
    env->DeleteLocalRef(type);
    return list;
}

jobject getPageAltText(JNIEnv *env, jobject, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getPageAltText(int)", "an empty list");
    return emptyList(env);
}

// A static field of the models' jni classes (MatchRects.NO_MATCHES, LinkRects.NO_LINKS): PdfProcessor reads their
// lists, so the empty answer is that object, not null.
jobject staticEmpty(JNIEnv *env, const char *type, const char *field) {
    jclass found = env->FindClass(type);
    if (found == nullptr) {
        return nullptr;
    }
    const std::string signature = std::string("L") + type + ";";
    jfieldID id = env->GetStaticFieldID(found, field, signature.c_str());
    jobject value = id == nullptr ? nullptr : env->GetStaticObjectField(found, id);
    env->DeleteLocalRef(found);
    return value;
}

jobject searchPageText(JNIEnv *env, jobject, jint, jstring) {
    static std::atomic<bool> logged;
    unwritten(logged, "searchPageText(int, String)", "MatchRects.NO_MATCHES");
    return staticEmpty(env, "android/graphics/pdf/models/jni/MatchRects", "NO_MATCHES");
}

jobject selectPageText(JNIEnv *, jobject, jint, jobject, jobject) {
    static std::atomic<bool> logged;
    unwritten(logged, "selectPageText(int, SelectionBoundary, SelectionBoundary)", "null (no text there)");
    return nullptr;
}

jobject getPageLinks(JNIEnv *env, jobject, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getPageLinks(int)", "LinkRects.NO_LINKS");
    return staticEmpty(env, "android/graphics/pdf/models/jni/LinkRects", "NO_LINKS");
}

jobject getPageGotoLinks(JNIEnv *env, jobject, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getPageGotoLinks(int)", "an empty list");
    return emptyList(env);
}

jint getFormType(JNIEnv *, jobject) {
    static std::atomic<bool> logged;
    unwritten(logged, "getFormType()", "0 (no form)");
    return 0;
}

jobject getFormWidgetInfoAt(JNIEnv *, jobject, jint, jint, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getFormWidgetInfo(int, int, int)", "null");
    return nullptr;
}

jobject getFormWidgetInfo(JNIEnv *, jobject, jint, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "getFormWidgetInfo(int, int)", "null");
    return nullptr;
}

jobject getFormWidgetInfos(JNIEnv *env, jobject, jint, jintArray) {
    static std::atomic<bool> logged;
    unwritten(logged, "getFormWidgetInfos(int, int[])", "an empty list");
    return emptyList(env);
}

// pdfClient answers null where no widget takes the edit; PdfProcessor turns that into its IllegalArgumentException.
jobject clickOnPage(JNIEnv *, jobject, jint, jint, jint) {
    static std::atomic<bool> logged;
    unwritten(logged, "clickOnPage(int, int, int)", "null (no widget there)");
    return nullptr;
}

jobject setFormFieldText(JNIEnv *, jobject, jint, jint, jstring) {
    static std::atomic<bool> logged;
    unwritten(logged, "setFormFieldText(int, int, String)", "null (no widget there)");
    return nullptr;
}

jobject setFormFieldSelectedIndices(JNIEnv *, jobject, jint, jint, jintArray) {
    static std::atomic<bool> logged;
    unwritten(logged, "setFormFieldSelectedIndices(int, int, int[])", "null (no widget there)");
    return nullptr;
}

#define PDF_MODELS "Landroid/graphics/pdf/models/"
const JNINativeMethod kMethods[] = {
    {"createFromFd", "(ILjava/lang/String;)" PDF_MODELS "jni/LoadPdfResult;", reinterpret_cast<void *>(createFromFd)},
    {"destroy", "()V", reinterpret_cast<void *>(destroy)},
    {"saveToFd", "(I)Z", reinterpret_cast<void *>(saveToFd)},
    {"getPageWidth", "(I)I", reinterpret_cast<void *>(pageWidth)},
    {"getPageHeight", "(I)I", reinterpret_cast<void *>(pageHeight)},
    {"render", "(ILandroid/graphics/Bitmap;IIII[FIIZ)Z", reinterpret_cast<void *>(render)},
    {"cloneWithoutSecurity", "(I)Z", reinterpret_cast<void *>(cloneWithoutSecurity)},
    {"getPageText", "(I)Ljava/lang/String;", reinterpret_cast<void *>(getPageText)},
    {"getPageAltText", "(I)Ljava/util/List;", reinterpret_cast<void *>(getPageAltText)},
    {"searchPageText", "(ILjava/lang/String;)" PDF_MODELS "jni/MatchRects;", reinterpret_cast<void *>(searchPageText)},
    {"selectPageText", "(I" PDF_MODELS "jni/SelectionBoundary;" PDF_MODELS "jni/SelectionBoundary;)" PDF_MODELS
     "jni/PageSelection;", reinterpret_cast<void *>(selectPageText)},
    {"getPageLinks", "(I)" PDF_MODELS "jni/LinkRects;", reinterpret_cast<void *>(getPageLinks)},
    {"getPageGotoLinks", "(I)Ljava/util/List;", reinterpret_cast<void *>(getPageGotoLinks)},
    {"retainPage", "(I)V", reinterpret_cast<void *>(retainPage)},
    {"releasePage", "(I)V", reinterpret_cast<void *>(releasePage)},
    {"isPdfLinearized", "()Z", reinterpret_cast<void *>(isPdfLinearized)},
    {"scaleForPrinting", "()Z", reinterpret_cast<void *>(scaleForPrinting)},
    {"getFormType", "()I", reinterpret_cast<void *>(getFormType)},
    {"getFormWidgetInfo", "(III)" PDF_MODELS "FormWidgetInfo;", reinterpret_cast<void *>(getFormWidgetInfoAt)},
    {"getFormWidgetInfo", "(II)" PDF_MODELS "FormWidgetInfo;", reinterpret_cast<void *>(getFormWidgetInfo)},
    {"getFormWidgetInfos", "(I[I)Ljava/util/List;", reinterpret_cast<void *>(getFormWidgetInfos)},
    {"clickOnPage", "(III)Ljava/util/List;", reinterpret_cast<void *>(clickOnPage)},
    {"setFormFieldText", "(IILjava/lang/String;)Ljava/util/List;", reinterpret_cast<void *>(setFormFieldText)},
    {"setFormFieldSelectedIndices", "(II[I)Ljava/util/List;",
     reinterpret_cast<void *>(setFormFieldSelectedIndices)},
};
#undef PDF_MODELS

}  // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *) {
    JNIEnv *env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        return JNI_ERR;
    }
    jclass proxy = env->FindClass(kProxy);
    jclass result = env->FindClass(kResult);
    if (proxy == nullptr || result == nullptr) {
        return JNI_ERR;
    }
    gJni.pointer = env->GetFieldID(proxy, "mPdfDocPtr", "J");
    gJni.proxyInit = env->GetMethodID(proxy, "<init>", "(JI)V");
    gJni.resultInit = env->GetMethodID(result, "<init>", "(IL" "android/graphics/pdf/PdfDocumentProxy;F)V");
    gJni.proxy = static_cast<jclass>(env->NewGlobalRef(proxy));
    gJni.result = static_cast<jclass>(env->NewGlobalRef(result));
    if (gJni.pointer == nullptr || gJni.proxyInit == nullptr || gJni.resultInit == nullptr || gJni.proxy == nullptr ||
        gJni.result == nullptr ||
        env->RegisterNatives(proxy, kMethods, sizeof kMethods / sizeof kMethods[0]) != JNI_OK) {
        return JNI_ERR;
    }
    return JNI_VERSION_1_6;
}
