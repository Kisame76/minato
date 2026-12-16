// The android walk test's library. It reports, by name where the name is Android's own (AOSP's) and as counts per
// class for the rest, four things an app's native code can read without a file or a call into the framework:
//   1. the module list of dl_iterate_phdr: for each library of a fixed list (the NDK's stable libraries and the
//      runtime's core ones) the folder it was loaded from, or "absent" (compared); the count, the count per class and
//      the names of the system, apex and system_ext modules (shown only: they differ by device);
//   2. the system properties __system_property_foreach gives an app: for each property of a fixed list whether it is
//      set, and the value of the few that are the same on every arm64 Android 15 device (compared); the count, the
//      count per prefix and the names outside the vendor's and the boot's prefixes (shown only);
//   3. the environment: the names, sorted, and the values of init's folder variables (compared); the entries of the
//      class path variables (shown only);
//   4. the auxiliary vector: which types getauxval knows (compared), each type's class or, for a fixed value, the
//      value (compared); the values that differ by device, as the page size's or the hardware capabilities' bit count
//      (shown only).
// Lines that start with "device " are the shown ones; the Java side logs them with the tag android-walk-test-device.
// No value of a property or of the environment that differs by device is ever logged.
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <link.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/system_properties.h>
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

// The app's code path, from the Java side.
static char code[512];
static size_t code_size;

// Names kept for sorting and listing: copies in one pool, so that no name points into memory that may go.
static char pool[131072];
static size_t pool_size;

static const char *kept(const char *text) {
    const size_t size = strlen(text) + 1;
    if (pool_size + size > sizeof pool) return NULL;
    char *copy = pool + pool_size;
    memcpy(copy, text, size);
    pool_size += size;
    return copy;
}

static int by_text(const void *left, const void *right) {
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

// "device <label> <k>/<n>: a, b, ..." lines of at most about 900 characters, so that no log line is cut.
static void say_names(const char *label, const char **names, int count) {
    int line = 0;
    int lines = 0;
    size_t width = 0;
    for (int index = 0; index < count; ++index) {
        const size_t size = strlen(names[index]) + 2;
        if (index == 0 || width + size > 900) {
            ++lines;
            width = 0;
        }
        width += size;
    }
    width = 0;
    for (int index = 0; index < count; ++index) {
        const size_t size = strlen(names[index]) + 2;
        if (index == 0 || width + size > 900) {
            if (index > 0) say("\n");
            say("device %s %d/%d: %s", label, ++line, lines, names[index]);
            width = size;
        } else {
            say(", %s", names[index]);
            width += size;
        }
    }
    if (count > 0) say("\n");
}

// --- 1. The module list ---------------------------------------------------------------------------------------------

#define MODULE_COUNT 1024

enum ModuleClass { system_class, apex_class, system_ext_class, partition_class, app_class, app_other_class,
                   apk_class, data_class, bracketed_class, bare_class, empty_class, other_class, module_classes };
static const char *const module_class_names[module_classes] = {
    "system", "apex", "system_ext", "partition", "app", "app-other", "apk", "data", "bracketed", "bare", "empty",
    "other"};

// The class of a module's name, by where Android keeps such files. "partition": /vendor, /odm, /product.
static enum ModuleClass module_class(const char *path) {
    if (path == NULL || path[0] == '\0') return empty_class;
    if (path[0] == '[') return bracketed_class;
    if (strchr(path, '/') == NULL) return bare_class;
    if (strstr(path, ".apk!/") != NULL) return apk_class;
    if (code_size > 0 && strncmp(path, code, code_size) == 0 && path[code_size] == '/') {
        return strncmp(path + code_size, "/lib/arm64/", 11) == 0 ? app_class : app_other_class;
    }
    if (strncmp(path, "/data/", 6) == 0) return data_class;
    if (strncmp(path, "/system/", 8) == 0) return system_class;
    if (strncmp(path, "/apex/", 6) == 0) return apex_class;
    if (strncmp(path, "/system_ext/", 12) == 0) return system_ext_class;
    if (strncmp(path, "/vendor/", 8) == 0 || strncmp(path, "/odm/", 5) == 0 || strncmp(path, "/product/", 9) == 0) {
        return partition_class;
    }
    return other_class;
}

static struct {
    int count;
    const char *name[MODULE_COUNT];
    unsigned char class_at[MODULE_COUNT];
} modules;

static int collect_module(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (modules.count < MODULE_COUNT) {
        const char *name = info->dlpi_name != NULL ? info->dlpi_name : "";
        modules.class_at[modules.count] = (unsigned char)module_class(name);
        modules.name[modules.count] = kept(name);
    }
    modules.count++;
    return 0;
}

// The NDK's stable libraries and the runtime's core ones: names a resolver may look a module up by.
static const char *const key_modules[] = {
    "libc.so", "libm.so", "libdl.so", "liblog.so", "libz.so", "libstdc++.so", "libc++.so", "libandroid.so",
    "libEGL.so", "libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so", "libvulkan.so", "libnativewindow.so",
    "libjnigraphics.so", "libOpenSLES.so", "libaaudio.so", "libamidi.so", "libmediandk.so", "libcamera2ndk.so",
    "libbinder_ndk.so", "libsync.so", "libicu.so", "libneuralnetworks.so", "libart.so", "libsigchain.so",
    "libnativeloader.so", "libnativehelper.so", "libnativebridge.so", "libandroid_runtime.so", "libhwui.so",
    "libandroidfw.so", "libbase.so", "libcutils.so", "libutils.so", "libbinder.so", "libui.so", "libgui.so",
    "libgraphicsenv.so", "libvndksupport.so", "libsqlite.so", "libssl.so", "libcrypto.so", "libicuuc.so",
    "libicui18n.so", "libexpat.so", "libmedia.so", "libaudioclient.so", "libcamera_client.so",
    "libdebuggerd_client.so"};

static void walk_modules(void) {
    dl_iterate_phdr(collect_module, NULL);
    const int count = modules.count < MODULE_COUNT ? modules.count : MODULE_COUNT;
    for (size_t key = 0; key < sizeof key_modules / sizeof key_modules[0]; ++key) {
        const char *found = NULL;
        for (int index = 0; index < count && found == NULL; ++index) {
            const char *name = modules.name[index];
            if (name == NULL) continue;
            const char *slash = strrchr(name, '/');
            if (strcmp(slash != NULL ? slash + 1 : name, key_modules[key]) == 0) found = name;
        }
        if (found == NULL) {
            say("module %s: absent\n", key_modules[key]);
        } else {
            const char *slash = strrchr(found, '/');
            const enum ModuleClass class = module_class(found);
            if (slash == NULL) {
                say("module %s: bare\n", key_modules[key]);
            } else if (class == system_class || class == apex_class || class == system_ext_class) {
                say("module %s: %.*s\n", key_modules[key], (int)(slash - found), found);
            } else {
                say("module %s: %s\n", key_modules[key], module_class_names[class]);
            }
        }
    }
    int per_class[module_classes] = {0};
    for (int index = 0; index < count; ++index) per_class[modules.class_at[index]]++;
    say("device modules: %d\n", modules.count);
    say("device module classes:");
    bool first = true;
    for (int class = 0; class < module_classes; ++class) {
        if (per_class[class] == 0) continue;
        say("%s %s %d", first ? "" : ",", module_class_names[class], per_class[class]);
        first = false;
    }
    say("\n");
    static const char *names[MODULE_COUNT];
    const enum ModuleClass listed[] = {system_class, apex_class, system_ext_class};
    for (size_t which = 0; which < sizeof listed / sizeof listed[0]; ++which) {
        int named = 0;
        for (int index = 0; index < count; ++index) {
            if (modules.class_at[index] == listed[which] && modules.name[index] != NULL) {
                names[named++] = modules.name[index];
            }
        }
        qsort(names, (size_t)named, sizeof names[0], by_text);
        char label[64];
        snprintf(label, sizeof label, "%s modules", module_class_names[listed[which]]);
        say_names(label, names, named);
    }
}

// --- 2. The system properties ---------------------------------------------------------------------------------------

#define PROPERTY_COUNT 2048

static struct {
    int count;
    const char *name[PROPERTY_COUNT];
} properties;

static void keep_property(void *cookie, const char *name, const char *value, uint32_t serial) {
    (void)cookie;
    (void)value;
    (void)serial;
    if (properties.count < PROPERTY_COUNT) properties.name[properties.count] = kept(name);
    properties.count++;
}

static void collect_property(const prop_info *info, void *cookie) {
    __system_property_read_callback(info, keep_property, cookie);
}

// Properties an app's native code reads to learn the device; compared as set or not.
static const char *const key_properties[] = {
    "ro.build.version.sdk", "ro.build.version.release", "ro.build.version.codename", "ro.build.version.incremental",
    "ro.build.version.security_patch", "ro.build.id", "ro.build.display.id", "ro.build.type", "ro.build.tags",
    "ro.build.fingerprint", "ro.build.date.utc", "ro.build.characteristics", "ro.build.flavor", "ro.product.model",
    "ro.product.brand", "ro.product.manufacturer", "ro.product.device", "ro.product.name", "ro.product.board",
    "ro.product.cpu.abi", "ro.product.cpu.abilist", "ro.product.cpu.abilist32", "ro.product.cpu.abilist64",
    "ro.product.first_api_level", "ro.hardware", "ro.board.platform", "ro.hardware.egl", "ro.hardware.vulkan",
    "ro.opengles.version", "ro.debuggable", "ro.secure", "ro.zygote", "ro.sf.lcd_density", "ro.vndk.version",
    "ro.soc.manufacturer", "ro.soc.model", "ro.arch", "ro.dalvik.vm.native.bridge", "dalvik.vm.heapsize",
    "dalvik.vm.heapgrowthlimit", "dalvik.vm.isa.arm64.variant", "dalvik.vm.isa.arm64.features",
    "persist.sys.timezone", "persist.sys.locale"};

// Of those, the ones whose value is the same on every arm64 Android 15 device: compared by value.
static const char *const fixed_properties[] = {
    "ro.build.version.sdk", "ro.build.version.release", "ro.product.cpu.abi", "ro.product.cpu.abilist",
    "ro.product.cpu.abilist32", "ro.product.cpu.abilist64", "ro.zygote"};

// Prefixes whose names a device's vendor or boot sets: counted, never named.
static const char *const unnamed_prefixes[] = {
    "vendor.", "ro.vendor.", "persist.vendor.", "ro.boot.", "ro.kernel.", "ro.odm.", "ro.product.vendor.",
    "ro.product.odm.", "init.svc.", "ro.boottime.", "ro.hardware."};

static bool unnamed(const char *name) {
    for (size_t index = 0; index < sizeof unnamed_prefixes / sizeof unnamed_prefixes[0]; ++index) {
        if (strncmp(name, unnamed_prefixes[index], strlen(unnamed_prefixes[index])) == 0) return true;
    }
    return false;
}

// The name up to its second dot ("ro.build"), or the whole name.
static size_t prefix_size(const char *name) {
    const char *dot = strchr(name, '.');
    if (dot == NULL) return strlen(name);
    const char *second = strchr(dot + 1, '.');
    return second != NULL ? (size_t)(second - name) : strlen(name);
}

static void walk_properties(void) {
    __system_property_foreach(collect_property, NULL);
    const int count = properties.count < PROPERTY_COUNT ? properties.count : PROPERTY_COUNT;
    for (size_t key = 0; key < sizeof key_properties / sizeof key_properties[0]; ++key) {
        char value[PROP_VALUE_MAX];
        const int size = __system_property_get(key_properties[key], value);
        bool fixed = false;
        for (size_t index = 0; index < sizeof fixed_properties / sizeof fixed_properties[0]; ++index) {
            if (strcmp(fixed_properties[index], key_properties[key]) == 0) fixed = true;
        }
        if (size <= 0) {
            say("prop %s: unset\n", key_properties[key]);
        } else if (fixed) {
            say("prop %s: %s\n", key_properties[key], value);
        } else {
            say("prop %s: set\n", key_properties[key]);
        }
    }
    static const char *names[PROPERTY_COUNT];
    for (int index = 0; index < count; ++index) {
        names[index] = properties.name[index] != NULL ? properties.name[index] : "";
    }
    qsort(names, (size_t)count, sizeof names[0], by_text);
    say("device properties: %d\n", properties.count);
    // The count per prefix, in the sorted order, so that one prefix is one run.
    say("device property prefixes:");
    for (int index = 0; index < count;) {
        const size_t size = prefix_size(names[index]);
        int run = 1;
        while (index + run < count && prefix_size(names[index + run]) == size &&
               strncmp(names[index + run], names[index], size) == 0) {
            ++run;
        }
        say("%s %.*s %d", index == 0 ? "" : ",", (int)size, names[index], run);
        index += run;
    }
    say("\n");
    int named = 0;
    int hidden = 0;
    for (int index = 0; index < count; ++index) {
        if (unnamed(names[index])) {
            ++hidden;
        } else {
            names[named++] = names[index];
        }
    }
    say_names("property names", names, named);
    say("device property names of the vendor and boot prefixes: %d\n", hidden);
}

// --- 3. The environment ---------------------------------------------------------------------------------------------

extern char **environ;

// init's folder variables (init.environ.rc): the same paths on every Android 15 device; compared by value.
static const char *const fixed_variables[] = {
    "PATH", "ANDROID_BOOTLOGO", "ANDROID_ROOT", "ANDROID_ASSETS", "ANDROID_DATA", "ANDROID_STORAGE",
    "ANDROID_ART_ROOT", "ANDROID_I18N_ROOT", "ANDROID_TZDATA_ROOT", "EXTERNAL_STORAGE", "ASEC_MOUNTPOINT",
    "DOWNLOAD_CACHE"};

// Class path variables: the jars differ by device; their entry counts are shown.
static const char *const listed_variables[] = {
    "BOOTCLASSPATH", "DEX2OATBOOTCLASSPATH", "SYSTEMSERVERCLASSPATH", "STANDALONE_SYSTEMSERVER_JARS"};

static void walk_environment(void) {
    static const char *names[512];
    int count = 0;
    for (char **entry = environ; entry != NULL && *entry != NULL && count < 512; ++entry) {
        const char *equals = strchr(*entry, '=');
        char name[256];
        const size_t size = equals != NULL ? (size_t)(equals - *entry) : strlen(*entry);
        snprintf(name, sizeof name, "%.*s", (int)size, *entry);
        const char *copy = kept(name);
        if (copy != NULL) names[count++] = copy;
    }
    qsort(names, (size_t)count, sizeof names[0], by_text);
    say("env names:");
    for (int index = 0; index < count; ++index) say("%s %s", index == 0 ? "" : ",", names[index]);
    say("\n");
    for (size_t index = 0; index < sizeof fixed_variables / sizeof fixed_variables[0]; ++index) {
        const char *value = getenv(fixed_variables[index]);
        say("env %s: %s\n", fixed_variables[index], value != NULL ? value : "unset");
    }
    for (size_t index = 0; index < sizeof listed_variables / sizeof listed_variables[0]; ++index) {
        const char *value = getenv(listed_variables[index]);
        if (value == NULL) {
            say("device env %s: unset\n", listed_variables[index]);
            continue;
        }
        int entries = value[0] != '\0' ? 1 : 0;
        for (const char *at = value; *at != '\0'; ++at) entries += *at == ':';
        say("device env %s: %d entries\n", listed_variables[index], entries);
    }
}

// --- 4. The auxiliary vector ----------------------------------------------------------------------------------------

enum AuxKind { aux_value, aux_device_value, aux_address, aux_uid, aux_string, aux_bits, aux_present };

static const struct {
    unsigned long type;
    const char *name;
    enum AuxKind kind;
} aux_types[] = {
    {3, "AT_PHDR", aux_address},           {4, "AT_PHENT", aux_value},
    {5, "AT_PHNUM", aux_device_value},     {6, "AT_PAGESZ", aux_device_value},
    {7, "AT_BASE", aux_address},           {8, "AT_FLAGS", aux_value},
    {9, "AT_ENTRY", aux_address},          {11, "AT_UID", aux_uid},
    {12, "AT_EUID", aux_uid},              {13, "AT_GID", aux_uid},
    {14, "AT_EGID", aux_uid},              {15, "AT_PLATFORM", aux_string},
    {16, "AT_HWCAP", aux_bits},            {17, "AT_CLKTCK", aux_value},
    {23, "AT_SECURE", aux_value},          {24, "AT_BASE_PLATFORM", aux_string},
    {25, "AT_RANDOM", aux_address},        {26, "AT_HWCAP2", aux_bits},
    {27, "AT_RSEQ_FEATURE_SIZE", aux_value}, {28, "AT_RSEQ_ALIGN", aux_value},
    {29, "AT_HWCAP3", aux_bits},           {30, "AT_HWCAP4", aux_bits},
    {31, "AT_EXECFN", aux_string},         {33, "AT_SYSINFO_EHDR", aux_address},
    {51, "AT_MINSIGSTKSZ", aux_device_value},
};

static const char *aux_name(unsigned long type) {
    for (size_t index = 0; index < sizeof aux_types / sizeof aux_types[0]; ++index) {
        if (aux_types[index].type == type) return aux_types[index].name;
    }
    return NULL;
}

static void walk_auxv(void) {
    // Which types getauxval knows: bionic's sets ENOENT for a type the vector does not hold.
    say("auxv types:");
    bool first = true;
    for (unsigned long type = 1; type < 64; ++type) {
        errno = 0;
        const unsigned long value = getauxval(type);
        if (value == 0 && errno == ENOENT) continue;
        const char *name = aux_name(type);
        if (name != NULL) {
            say("%s %s", first ? "" : ",", name);
        } else {
            say("%s %lu", first ? "" : ",", type);
        }
        first = false;
    }
    say("\n");
    for (size_t index = 0; index < sizeof aux_types / sizeof aux_types[0]; ++index) {
        errno = 0;
        const unsigned long value = getauxval(aux_types[index].type);
        if (value == 0 && errno == ENOENT) continue;
        const char *name = aux_types[index].name;
        switch (aux_types[index].kind) {
            case aux_value: say("auxv %s: %lu\n", name, value); break;
            case aux_device_value:
                say("auxv %s: %s\n", name, value == 0 ? "zero" : "nonzero");
                say("device auxv %s: %lu\n", name, value);
                break;
            case aux_address: say("auxv %s: %s\n", name, value == 0 ? "zero" : "address"); break;
            case aux_uid: {
                const unsigned long own = aux_types[index].type == 11 ? (unsigned long)getuid()
                                          : aux_types[index].type == 12 ? (unsigned long)geteuid()
                                          : aux_types[index].type == 13 ? (unsigned long)getgid()
                                                                         : (unsigned long)getegid();
                say("auxv %s: %s\n", name, value == own ? "the process's" : "other");
                break;
            }
            case aux_string: say("auxv %s: %s\n", name, value == 0 ? "zero" : (const char *)value); break;
            case aux_bits:
                say("auxv %s: %s\n", name, value == 0 ? "zero" : "bits");
                say("device auxv %s: %d bits\n", name, __builtin_popcountl(value));
                break;
            case aux_present: say("auxv %s: present\n", name); break;
        }
    }
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_androidwalk_AndroidWalkApplication_walk(JNIEnv *env,
                                                                                                    jclass type,
                                                                                                    jstring path) {
    (void)type;
    const char *chars = (*env)->GetStringUTFChars(env, path, NULL);
    if (chars != NULL) {
        snprintf(code, sizeof code, "%s", chars);
        code_size = strlen(code);
        (*env)->ReleaseStringUTFChars(env, path, chars);
    }
    output_size = 0;
    output[0] = '\0';
    walk_modules();
    walk_properties();
    walk_environment();
    walk_auxv();
    return (*env)->NewStringUTF(env, output);
}
