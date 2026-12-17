// The platform modules test's library. For each library of a fixed list (the platform libraries that android-walk-test
// finds different on the runtime than on Android 15) it asks what an app's own lookups answer, and logs one line per
// library, as classes and never as addresses:
//   lib <name>: loaded <yes|no> folder <system|system_ext|apex-<module>|vendor|other|-> nolload <yes|no>
//               path-nolload <yes|no> open <ok|not-accessible|not-found|other> file <file|absent|denied|other>
//   - loaded, folder: dl_iterate_phdr has a module whose name's last part is <name>; the folder it was loaded from, by
//     class (an apex module by AOSP's name of it);
//   - nolload: dlopen(<name>, RTLD_NOW | RTLD_NOLOAD) answers a handle (it is closed again);
//   - path-nolload: the same with "/system/lib64/<name>";
//   - open: dlopen(<name>, RTLD_NOW) from the app's namespace, by the words of dlerror (a handle is closed again):
//     "not accessible for the namespace", "not found", or another error;
//   - file: faccessat of "/system/lib64/<name>" with F_OK.
// The lookups that load nothing (loaded, nolload, path-nolload) are all made before the first plain dlopen, so that
// what one dlopen loads (and a dlclose unloads) cannot change another library's line. Lines that start with "device "
// are the shown ones; the Java side logs them with the tag platform-modules-test-device: the module count before the
// first dlopen, the full name of each module found, and dlerror's text of each failed dlopen with the app's code folder
// replaced by "<code>".
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char output[65536];
static size_t output_size;

static void say(const char *format, ...) {
    if (output_size >= sizeof output) return;
    va_list arguments;
    va_start(arguments, format);
    const int written = vsnprintf(output + output_size, sizeof output - output_size, format, arguments);
    va_end(arguments);
    if (written <= 0) return;
    const size_t room = sizeof output - output_size;
    output_size = (size_t)written < room ? output_size + (size_t)written : sizeof output - 1;
}

// The app's code folder, from the Java side.
static char code[512];

// The platform libraries of android-walk-test's module lines that differ between Android 15 and the runtime (its known
// gaps), AOSP names only.
static const char *const platform_modules[] = {
    "libc++.so",    "libicu.so",         "libneuralnetworks.so", "libandroidfw.so",  "libbase.so",
    "libutils.so",  "libbinder.so",      "libui.so",             "libgui.so",        "libgraphicsenv.so",
    "libvndksupport.so", "libssl.so",    "libcrypto.so",         "libicuuc.so",      "libicui18n.so",
    "libmedia.so",  "libaudioclient.so", "libcamera_client.so",  "libdebuggerd_client.so"};
#define MODULES (sizeof platform_modules / sizeof platform_modules[0])

#define NAME_SIZE 256

static struct {
    int count;
    // The first module whose name's last part is the library's, kept by name.
    bool found[MODULES];
    char name[MODULES][NAME_SIZE];
} walk;

static int collect_module(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    walk.count++;
    const char *name = info->dlpi_name != NULL ? info->dlpi_name : "";
    const char *slash = strrchr(name, '/');
    const char *last = slash != NULL ? slash + 1 : name;
    for (size_t index = 0; index < MODULES; ++index) {
        if (!walk.found[index] && strcmp(last, platform_modules[index]) == 0) {
            walk.found[index] = true;
            snprintf(walk.name[index], NAME_SIZE, "%s", name);
        }
    }
    return 0;
}

// The folder of a module's name, by class: "/apex/<module>/..." is apex-<module>.
static void folder_class(const char *name, char *out, size_t size) {
    if (strncmp(name, "/system/", 8) == 0) {
        snprintf(out, size, "system");
    } else if (strncmp(name, "/system_ext/", 12) == 0) {
        snprintf(out, size, "system_ext");
    } else if (strncmp(name, "/vendor/", 8) == 0) {
        snprintf(out, size, "vendor");
    } else if (strncmp(name, "/apex/", 6) == 0) {
        const char *module = name + 6;
        const char *end = strchr(module, '/');
        snprintf(out, size, "apex-%.*s", end != NULL ? (int)(end - module) : (int)strlen(module), module);
    } else {
        snprintf(out, size, "other");
    }
}

// dlopen with RTLD_NOLOAD: a handle is closed again.
static bool noload(const char *name) {
    void *handle = dlopen(name, RTLD_NOW | RTLD_NOLOAD);
    if (handle == NULL) return false;
    dlclose(handle);
    return true;
}

static const char *open_class(const char *error) {
    if (error == NULL) return "other";
    if (strstr(error, "not accessible for the namespace") != NULL) return "not-accessible";
    if (strstr(error, "not found") != NULL) return "not-found";
    return "other";
}

// The error text with the code folder replaced, on one line.
static void clean(const char *error, char *out, size_t size) {
    size_t used = 0;
    const size_t code_size = strlen(code);
    for (const char *at = error; *at != '\0' && used + 8 < size;) {
        if (code_size > 0 && strncmp(at, code, code_size) == 0) {
            used += (size_t)snprintf(out + used, size - used, "<code>");
            at += code_size;
        } else {
            out[used++] = (*at == '\n') ? ' ' : *at;
            ++at;
        }
    }
    out[used] = '\0';
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_platformmodules_PlatformModulesApplication_walk(
    JNIEnv *env, jclass type, jstring path) {
    (void)type;
    const char *chars = (*env)->GetStringUTFChars(env, path, NULL);
    if (chars != NULL) {
        snprintf(code, sizeof code, "%s", chars);
        (*env)->ReleaseStringUTFChars(env, path, chars);
    }
    output_size = 0;
    output[0] = '\0';

    // First, everything that loads nothing.
    dl_iterate_phdr(collect_module, NULL);
    bool by_name[MODULES];
    bool by_path[MODULES];
    for (size_t index = 0; index < MODULES; ++index) {
        by_name[index] = noload(platform_modules[index]);
        char path_name[NAME_SIZE];
        snprintf(path_name, sizeof path_name, "/system/lib64/%s", platform_modules[index]);
        by_path[index] = noload(path_name);
    }
    say("device modules %d\n", walk.count);

    // Then the plain dlopen of each, and the file.
    const char *open_answer[MODULES];
    char error_text[MODULES][512];
    for (size_t index = 0; index < MODULES; ++index) {
        error_text[index][0] = '\0';
        dlerror();
        void *handle = dlopen(platform_modules[index], RTLD_NOW);
        if (handle != NULL) {
            open_answer[index] = "ok";
            dlclose(handle);
        } else {
            const char *error = dlerror();
            open_answer[index] = open_class(error);
            if (error != NULL) clean(error, error_text[index], sizeof error_text[index]);
        }
    }
    for (size_t index = 0; index < MODULES; ++index) {
        char path_name[NAME_SIZE];
        snprintf(path_name, sizeof path_name, "/system/lib64/%s", platform_modules[index]);
        const char *file = "file";
        if (faccessat(AT_FDCWD, path_name, F_OK, 0) != 0) {
            file = errno == ENOENT ? "absent" : (errno == EACCES || errno == EPERM) ? "denied" : "other";
        }
        char folder[NAME_SIZE] = "-";
        if (walk.found[index]) folder_class(walk.name[index], folder, sizeof folder);
        say("lib %s: loaded %s folder %s nolload %s path-nolload %s open %s file %s\n", platform_modules[index],
            walk.found[index] ? "yes" : "no", folder, by_name[index] ? "yes" : "no", by_path[index] ? "yes" : "no",
            open_answer[index], file);
        if (walk.found[index]) say("device name %s: %s\n", platform_modules[index], walk.name[index]);
        if (error_text[index][0] != '\0') say("device error %s: %s\n", platform_modules[index], error_text[index]);
    }
    return (*env)->NewStringUTF(env, output);
}
