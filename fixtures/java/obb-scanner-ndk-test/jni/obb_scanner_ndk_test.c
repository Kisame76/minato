// libandroid's AObbScanner (obb.h) on OBB files written into the app's files folder, one line each: what
// AObbScanner_getObbInfo answers and, for an OBB it reads, its package name, version and flags. An OBB ends with the
// footer the jobb tool writes and libandroidfw's ObbFile reads: the signature version, the package's version, the
// flags, an 8-byte salt, the package name's length and the name, then the footer's size and the signature 0x01059983,
// all little-endian. Besides well-formed files, the ones an app may meet in a broken download: cut short, a wrong
// signature, an unknown signature version, a name longer than the footer, a name of no bytes, a footer larger than the
// file, a file shorter than any footer; then a missing file and no path.
#include <android/obb.h>
#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { kLines = 16 };
static const char kPackage[] = "io.github.kisame76.minato.test.obbscannerndk";
static const uint32_t kSignature = 0x01059983u;

static char lines[kLines][192];
static int count;
static char folder[512];

static size_t put4(unsigned char *at, uint32_t value) {
    at[0] = (unsigned char)value;
    at[1] = (unsigned char)(value >> 8);
    at[2] = (unsigned char)(value >> 16);
    at[3] = (unsigned char)(value >> 24);
    return 4;
}

static const char *path_of(const char *name, char *path, size_t size) {
    snprintf(path, size, "%s/%s", folder, name);
    return path;
}

// Writes `name`: 1024 bytes of data, then a footer naming `package` with the given fields (footer_size < 0: the
// footer's own size), `cut` bytes off its end.
static void write_obb(const char *name, uint32_t sig_version, uint32_t version, uint32_t flags, const char *package,
                      uint32_t name_length, int footer_size, uint32_t signature, size_t cut) {
    unsigned char file[1024 + 32 + 64];
    memset(file, 0x5a, 1024);
    unsigned char *at = file + 1024;
    const size_t length = strlen(package);
    at += put4(at, sig_version);
    at += put4(at, version);
    at += put4(at, flags);
    for (unsigned char i = 1; i <= 8; ++i) *at++ = i;
    at += put4(at, name_length);
    memcpy(at, package, length);
    at += length;
    at += put4(at, footer_size >= 0 ? (uint32_t)footer_size : (uint32_t)(24 + length));
    at += put4(at, signature);
    char path[600];
    FILE *out = fopen(path_of(name, path, sizeof path), "wb");
    if (out == NULL) return;
    fwrite(file, 1, (size_t)(at - file) - cut, out);
    fclose(out);
}

static void scan(const char *what, const char *name) {
    char path[600];
    AObbInfo *info = AObbScanner_getObbInfo(name == NULL ? NULL : path_of(name, path, sizeof path));
    if (count == kLines) return;
    if (info == NULL) {
        snprintf(lines[count++], sizeof lines[0], "%s: NULL", what);
        return;
    }
    snprintf(lines[count++], sizeof lines[0], "%s: package %s, version %d, flags %d", what,
             AObbInfo_getPackageName(info), AObbInfo_getVersion(info), AObbInfo_getFlags(info));
    AObbInfo_delete(info);
}

JNIEXPORT jobjectArray JNICALL Java_io_github_kisame76_minato_test_obbscannerndk_ObbScannerNdkApplication_check(
    JNIEnv *env, jclass clazz, jstring files) {
    (void)clazz;
    const char *chars = (*env)->GetStringUTFChars(env, files, NULL);
    snprintf(folder, sizeof folder, "%s", chars);
    (*env)->ReleaseStringUTFChars(env, files, chars);
    count = 0;

    const uint32_t length = (uint32_t)strlen(kPackage);
    write_obb("main.obb", 1, 7, AOBBINFO_OVERLAY, kPackage, length, -1, kSignature, 0);
    scan("well-formed", "main.obb");
    write_obb("short-name.obb", 1, 3, 0, "x", 1, -1, kSignature, 0);
    scan("a name of one byte", "short-name.obb");
    write_obb("cut.obb", 1, 7, AOBBINFO_OVERLAY, kPackage, length, -1, kSignature, 4);
    scan("cut short", "cut.obb");
    write_obb("wrong-signature.obb", 1, 7, 0, kPackage, length, -1, kSignature + 1, 0);
    scan("wrong signature", "wrong-signature.obb");
    write_obb("version-2.obb", 2, 7, 0, kPackage, length, -1, kSignature, 0);
    scan("signature version 2", "version-2.obb");
    write_obb("long-name.obb", 1, 7, 0, kPackage, 0x7fffffff, -1, kSignature, 0);
    scan("name longer than the footer", "long-name.obb");
    write_obb("no-name.obb", 1, 7, 0, kPackage, 0, -1, kSignature, 0);
    scan("name of no bytes", "no-name.obb");
    write_obb("large-footer.obb", 1, 7, 0, kPackage, length, 0x7000, kSignature, 0);
    scan("footer larger than the file", "large-footer.obb");
    char path[600];
    FILE *tiny = fopen(path_of("tiny.obb", path, sizeof path), "wb");
    if (tiny != NULL) {
        fwrite("0123456789", 1, 10, tiny);
        fclose(tiny);
    }
    scan("shorter than a footer", "tiny.obb");
    scan("missing file", "none.obb");
    scan("no path", NULL);
    const char *written[] = {"main.obb", "short-name.obb", "cut.obb", "wrong-signature.obb", "version-2.obb",
                             "long-name.obb", "no-name.obb", "large-footer.obb", "tiny.obb"};
    for (size_t i = 0; i < sizeof written / sizeof written[0]; ++i) unlink(path_of(written[i], path, sizeof path));

    jobjectArray result = (*env)->NewObjectArray(env, count, (*env)->FindClass(env, "java/lang/String"), NULL);
    for (int i = 0; i < count; ++i) {
        jstring line = (*env)->NewStringUTF(env, lines[i]);
        (*env)->SetObjectArrayElement(env, result, i, line);
        (*env)->DeleteLocalRef(env, line);
    }
    return result;
}
